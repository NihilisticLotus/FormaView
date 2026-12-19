#include "archive_browser.hpp"
#include "desktop.hpp"
#include <QCollator>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLibrary>
#include <QPointer>
#include <QRegularExpression>
#include <QStorageInfo>
#include <QUrl>
#include <QtEndian>
#include <array>
#include <optional>
#ifdef Q_OS_WIN
#include <windows.h>
#else
#include <sys/types.h>
#endif

struct ArchiveDirectory {
  QStringList members;
  QHash<QString, QStringList>
      children; // directory keys include the trailing slash
};
namespace {
QString parentFolder(const QString &name) {
  const auto end = name.size() - (name.endsWith('/') ? 1 : 0);
  return name.left(name.left(end).lastIndexOf('/') + 1);
}
bool previewable(const QString &member) {
  if (member.endsWith('/'))
    return false;
  const auto kind = Desktop::assetKind(member);
  return kind == "image" || kind == "video" || kind == "model" ||
         kind == "animation" || kind == "cache";
}
// libarchive's public reader ABI. Resolve it at runtime so an older Windows
// installation without the inbox reader can still use all other previews.
struct archive;
struct archive_entry;
#ifdef Q_OS_WIN
using EntryMode = unsigned short;
#else
using EntryMode = mode_t;
#endif
struct ReaderApi {
  QLibrary library;
  archive *(*create)(){};
  int (*freeReader)(archive *){};
  int (*gzip)(archive *){};
  int (*bzip2)(archive *){};
  int (*xz)(archive *){};
  int (*zip)(archive *){};
  int (*sevenZip)(archive *){};
  int (*rar)(archive *){};
  int (*rar5)(archive *){};
  int (*tar)(archive *){};
  int (*formatOption)(archive *, const char *, const char *, const char *){};
  int (*openFile)(archive *, const wchar_t *, size_t){};
  int (*next)(archive *, archive_entry **){};
  const wchar_t *(*name)(archive_entry *){};
  EntryMode (*type)(archive_entry *){};
  const wchar_t *(*hardlink)(archive_entry *){};
  qint64 (*size)(archive_entry *){};
  qintptr (*data)(archive *, void *, size_t){};
  const char *(*message)(archive *){};
  bool available{};
  template <class T> bool bind(T &target, const char *symbol) {
    target = reinterpret_cast<T>(library.resolve(symbol));
    return target != nullptr;
  }
  ReaderApi() {
#ifdef Q_OS_WIN
    wchar_t system[MAX_PATH]{};
    const auto count = GetSystemDirectoryW(system, MAX_PATH);
    if (!count || count >= MAX_PATH)
      return;
    library.setFileName(QString::fromWCharArray(system) + "/archiveint.dll");
#else
    library.setFileName("archive");
#endif
    available = library.load() && bind(create, "archive_read_new") &&
                bind(freeReader, "archive_read_free") &&
                bind(gzip, "archive_read_support_filter_gzip") &&
                bind(bzip2, "archive_read_support_filter_bzip2") &&
                bind(xz, "archive_read_support_filter_xz") &&
                bind(zip, "archive_read_support_format_zip") &&
                bind(sevenZip, "archive_read_support_format_7zip") &&
                bind(rar, "archive_read_support_format_rar") &&
                bind(rar5, "archive_read_support_format_rar5") &&
                bind(tar, "archive_read_support_format_tar") &&
                bind(formatOption, "archive_read_set_format_option") &&
                bind(openFile, "archive_read_open_filename_w") &&
                bind(next, "archive_read_next_header") &&
                bind(name, "archive_entry_pathname_w") &&
                bind(type, "archive_entry_filetype") &&
                bind(hardlink, "archive_entry_hardlink_w") &&
                bind(size, "archive_entry_size") &&
                bind(data, "archive_read_data") &&
                bind(message, "archive_error_string");
  }
};
constexpr qint64 cacheBudget = qint64{32} << 30;
struct ReadResult {
  QString error;
  QStringList names;
  std::shared_ptr<ArchiveDirectory> index;
  qint64 bytes{};
  bool partial{};
  std::shared_ptr<QTemporaryDir> directory;
};
QString safeName(QString path) {
  path.replace('\\', '/');
  while (path.startsWith("./"))
    path.remove(0, 2);
  if (path.endsWith('/'))
    path.chop(1);
  static const QRegularExpression invalid(R"([<>:"|?*\x00-\x1f])");
  static const QRegularExpression device(
      R"(^(CON|PRN|AUX|NUL|CONIN\$|CONOUT\$|(?:COM|LPT)[1-9¹²³])(?:\.|$))",
      QRegularExpression::CaseInsensitiveOption);
  if (path.isEmpty() || path.size() > 2048 || path.contains(invalid))
    return {};
  for (const auto &part : path.split('/')) {
    if (part.isEmpty() || part.endsWith('.') || part.endsWith(' ') ||
        part.contains(device))
      return {};
  }
  return path;
}
bool modelResource(const QString &name) {
  const auto ext = QFileInfo(name).suffix().toLower();
  return ext == "mtl" || ext == "bin" || ext == "ktx" || ext == "ktx2" ||
         ext == "basis" || Desktop::assetKind(name) == "image";
}
// A glTF buffer or texture can precede the scene in the archive and can have
// any extension. Resolve its URI relative to the model's archive directory.
std::optional<QSet<QString>> gltfResources(const QString &member,
                                           const QTemporaryDir &directory) {
  QFile file(directory.filePath(member));
  if (!file.open(QIODevice::ReadOnly))
    return std::nullopt;
  qint64 length = file.size();
  if (member.endsWith(".glb", Qt::CaseInsensitive)) {
    const auto header = file.read(20);
    if (header.size() != 20 || !header.startsWith("glTF") ||
        header.mid(16, 4) != "JSON")
      return std::nullopt;
    length = qFromLittleEndian<quint32>(header.constData() + 12);
  }
  if (length > (32 << 20))
    return std::nullopt;
  const auto document = QJsonDocument::fromJson(file.read(length));
  if (!document.isObject())
    return std::nullopt;
  QSet<QString> files;
  for (const auto *group : {"buffers", "images"}) {
    for (const auto &entry : document.object().value(group).toArray()) {
      const auto uri = QUrl(entry.toObject().value("uri").toString());
      if (uri.isEmpty() || !uri.isRelative() || !uri.authority().isEmpty())
        continue;
      const auto path = uri.path(QUrl::FullyDecoded);
      if (path.startsWith('/') || path.startsWith('\\'))
        continue;
      const auto relative =
          safeName(QDir::cleanPath(QFileInfo(member).path() + "/" + path));
      if (!relative.isEmpty() && relative != member)
        files.insert(relative.toCaseFolded());
    }
  }
  return files;
}
void readPass(ReadResult &result, const QString &path, const QString &member,
              qint64 budget, std::stop_token stop, bool sidecars,
              const std::optional<QSet<QString>> &references,
              qint64 prefix = 0) {
  static const ReaderApi api;
  if (!api.available) {
    result.error = QObject::tr("此系统没有可用的压缩包读取组件。");
    return;
  }
  std::unique_ptr<archive, decltype(api.freeReader)> reader(api.create(),
                                                            api.freeReader);
  if (!reader) {
    result.error = QObject::tr("无法初始化压缩包读取组件。");
    return;
  }
  auto *a = reader.get();
  const auto archiveError = [&] {
    const auto *detail = api.message(a);
    return QObject::tr("无法读取压缩包。") +
           (detail ? QString::fromUtf8(detail) : QString{});
  };
  api.gzip(a);
  api.bzip2(a);
  api.xz(a);
  api.zip(a);
  api.sevenZip(a);
  api.rar(a);
  api.rar5(a);
  api.tar(a);
#ifdef Q_OS_WIN
  // Windows ZIP writers may use the active code page without the UTF-8 flag.
  const auto codePage = GetACP();
  const auto encoding = codePage == CP_UTF8
                            ? QByteArray("UTF-8")
                            : "CP" + QByteArray::number(codePage);
  api.formatOption(a, "zip", "hdrcharset", encoding.constData());
#endif
  if (api.openFile(a, path.toStdWString().c_str(), 65536) != 0) {
    result.error = archiveError();
    return;
  }
  const bool listing = member.isEmpty();
  QSet<QString> seen;
  int count = 0;
  qsizetype nameChars = 0;
  bool found = false;
  while (!stop.stop_requested()) {
    archive_entry *entry{};
    const int status = api.next(a, &entry);
    if (status == 1)
      break; // ARCHIVE_EOF
    if (status != 0) {
      result.error = archiveError();
      return;
    }
    if (++count > 100000) {
      result.error = QObject::tr("压缩包条目超过 100000 项。");
      return;
    }
    const auto type = api.type(entry);
    if ((type != 0100000 && type != 0040000) || api.hardlink(entry))
      continue;
    auto name = safeName(QString::fromWCharArray(api.name(entry)));
    if (name.isEmpty())
      continue;
    const bool folder = type == 0040000;
    if (folder)
      name += '/';
    if (!listing) {
      const bool wanted = references ? references->contains(name.toCaseFolded())
                                     : modelResource(name);
      if (folder || (sidecars ? name == member || !wanted : name != member))
        continue;
    }
    nameChars += name.size();
    if (nameChars > 8 * 1024 * 1024) {
      result.error = QObject::tr("压缩包目录过大。");
      return;
    }
    const auto key = name.toCaseFolded();
    if (seen.contains(key)) {
      result.error = QObject::tr("压缩包中存在重名路径：") + name;
      return;
    }
    seen.insert(key);
    if (listing) {
      result.names.append(name);
      continue;
    }
    if ((prefix ? std::min(prefix, api.size(entry)) : api.size(entry)) >
        budget - result.bytes) {
      result.error = QObject::tr("预览缓存空间不足。");
      return;
    }
    const auto output = result.directory->filePath(name);
    QFile file(output);
    if (!QDir().mkpath(QFileInfo(output).absolutePath()) ||
        !file.open(QIODevice::WriteOnly | QIODevice::NewOnly)) {
      result.error = QObject::tr("无法写入预览缓存：") + name;
      return;
    }
    std::array<char, 128 * 1024> buffer;
    while (!stop.stop_requested()) {
      if (prefix && result.bytes == prefix) {
        result.partial = api.size(entry) != prefix;
        break;
      }
      const auto chunkSize = prefix ? static_cast<size_t>(std::min<qint64>(
                                          prefix - result.bytes, buffer.size()))
                                    : buffer.size();
      const auto size = api.data(a, buffer.data(), chunkSize);
      if (size == 0)
        break;
      if (size < 0) {
        result.error = archiveError();
        return;
      }
      if (size > budget - result.bytes ||
          file.write(buffer.data(), size) != size) {
        result.error = QObject::tr("预览缓存空间不足。");
        return;
      }
      result.bytes += size;
    }
    if (!file.flush()) {
      result.error = file.errorString();
      return;
    }
    if (name == member)
      found = true;
    if (found && !sidecars)
      break;
  }
  if (!listing && !sidecars && !found)
    result.error = QObject::tr("压缩包中找不到选中的文件。");
}
void indexDirectory(ReadResult &result, std::stop_token stop) {
  auto index = std::make_shared<ArchiveDirectory>();
  QSet<QString> included;
  qsizetype chars = 0;
  for (auto name : result.names) {
    if (stop.stop_requested())
      return;
    while (!name.isEmpty() && !included.contains(name)) {
      chars += name.size();
      if (included.size() >= 100000 || chars > 8 * 1024 * 1024) {
        result.error = QObject::tr("压缩包目录过大。");
        return;
      }
      included.insert(name);
      const auto parent = parentFolder(name);
      index->children[parent].append(name);
      name = parent;
    }
  }
  QCollator order;
  order.setNumericMode(true);
  order.setCaseSensitivity(Qt::CaseInsensitive);
  for (auto &group : index->children) {
    if (stop.stop_requested())
      return;
    std::sort(group.begin(), group.end(),
              [&order](const QString &a, const QString &b) {
                if (a.endsWith('/') != b.endsWith('/'))
                  return a.endsWith('/');
                const int compared = order.compare(a, b);
                return compared ? compared < 0 : a < b;
              });
  }
  index->members = std::move(result.names);
  result.index = std::move(index);
}
ReadResult readArchive(const QString &path, const QString &member,
                       qint64 budget, std::stop_token stop, qint64 prefix = 0) {
  ReadResult result;
  const bool listing = member.isEmpty();
  if (!listing) {
    result.directory = std::make_shared<QTemporaryDir>(
        QDir::tempPath() + "/FormaView-preview-XXXXXX");
    if (!result.directory->isValid()) {
      result.error = result.directory->errorString();
      return result;
    }
    QStorageInfo storage(result.directory->path());
    if (storage.isValid() && storage.bytesAvailable() >= 0)
      budget = std::min(budget, storage.bytesAvailable() - (qint64{64} << 20));
  }
  readPass(result, path, member, budget, stop, false, std::nullopt, prefix);
  if (listing && result.error.isEmpty() && !stop.stop_requested())
    indexDirectory(result, stop);
  if (result.error.isEmpty() && !stop.stop_requested() && !listing &&
      Desktop::assetKind(member) == "model") {
    std::optional<QSet<QString>> references;
    if (member.endsWith(".gltf", Qt::CaseInsensitive) ||
        member.endsWith(".glb", Qt::CaseInsensitive))
      references = gltfResources(member, *result.directory);
    if (!references || !references->isEmpty())
      readPass(result, path, member, budget, stop, true, references);
  }
  return result;
}
} // namespace

ArchiveBrowser::ArchiveBrowser() { pool_.setMaxThreadCount(1); }
ArchiveBrowser::~ArchiveBrowser() {
  stop_.request_stop();
  pool_.clear();
  pool_.waitForDone();
}
bool ArchiveBrowser::supports(const QString &path) {
  static const QRegularExpression suffix(
      R"(\.(zip|cbz|7z|rar|cbr|tar|tgz|tbz2?|txz|tar\.(gz|bz2|xz))$)",
      QRegularExpression::CaseInsensitiveOption);
  return suffix.match(path).hasMatch();
}
QString ArchiveBrowser::sourceFor(const QString &file) const {
  const auto it = cache_.constFind(file);
  return it == cache_.cend() ? QString{} : it->archive;
}
bool ArchiveBrowser::containsPreviewFile(const QString &file) const {
  if (cache_.isEmpty()) return false;
  const QString resolved = QFileInfo(file).canonicalFilePath();
  for (const auto &cached : cache_) {
    const QString relative = QDir(cached.directory->path()).relativeFilePath(resolved);
    if (!relative.isEmpty() && !QDir::isAbsolutePath(relative) &&
        relative != ".." && !relative.startsWith("../"))
      return true;
  }
  return false;
}
void ArchiveBrowser::release(const QString &file) { cache_.remove(file); }
QString ArchiveBrowser::resourceRoot(const QString &file) const {
  const auto it = cache_.constFind(file);
  return it == cache_.cend() ? QString{} : it->directory->path();
}
void ArchiveBrowser::cancel() {
  stop_.request_stop();
  pool_.clear();
  ++revision_;
  if (busy_) {
    busy_ = false;
    emit changed();
  }
}
void ArchiveBrowser::dismiss() {
  cancel();
  emit hideContents();
}
void ArchiveBrowser::open(const QString &path) {
  cancel();
  const QFileInfo info(path);
  if (listed_ && path == path_ && size_ == info.size() &&
      modified_ == info.lastModified().toMSecsSinceEpoch()) {
    error_.clear();
    emit changed();
    emit showContents();
    return;
  }
  path_ = path;
  listed_ = false;
  index_.reset();
  expanded_.clear();
  updateRows();
  read({});
  emit showContents();
}
QStringList ArchiveBrowser::members() const {
  return index_ ? index_->members : QStringList{};
}
void ArchiveBrowser::filter(const QString &text) {
  if (filter_ == text.trimmed())
    return;
  filter_ = text.trimmed();
  updateRows();
}
bool ArchiveBrowser::expanded(const QString &folder) const {
  return expanded_.contains(folder);
}
void ArchiveBrowser::toggleFolder(const QString &folder) {
  if (!index_ || !folder.endsWith('/') || !filter_.isEmpty())
    return;
  if (!expanded_.remove(folder))
    expanded_.insert(folder);
  updateRows();
}
void ArchiveBrowser::updateRows() {
  rows_.clear();
  if (index_) {
    QStringList stack;
    auto appendChildren = [&](const QString &folder) {
      const auto it = index_->children.constFind(folder);
      if (it != index_->children.cend())
        for (auto r = it->crbegin(); r != it->crend(); ++r)
          stack.append(*r);
    };
    appendChildren({});
    while (!stack.isEmpty()) {
      const auto name = stack.takeLast();
      const bool folder = name.endsWith('/');
      if (filter_.isEmpty() ||
          (!folder && name.contains(filter_, Qt::CaseInsensitive)))
        rows_.append(name);
      if (folder && (!filter_.isEmpty() || expanded(name)))
        appendChildren(name);
    }
  }
  emit rowsChanged();
}
QString ArchiveBrowser::thumbnailUrl(const QString &member) const {
  const auto enc = [](const QString &s) {
    return QString::fromLatin1(s.toUtf8().toBase64(
        QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals));
  };
  return "image://thumb/archive/" + enc(path_) + "/" + enc(member) + "?" +
         QString::number(size_) + "-" + QString::number(modified_);
}
std::shared_ptr<QTemporaryDir>
ArchiveBrowser::thumbnailInput(const QString &path, const QString &member,
                               qint64 budget, std::stop_token stop,
                               bool *partial) {
  const auto kind = Desktop::assetKind(member);
  if (!supports(path) || member.isEmpty() || safeName(member) != member ||
      (kind != "video" && kind != "image"))
    return {};
  auto result =
      readArchive(path, member, budget, stop, partial ? (qint64{16} << 20) : 0);
  if (partial)
    *partial = result.partial;
  return result.error.isEmpty() && !stop.stop_requested() ? result.directory
                                                          : nullptr;
}
QString ArchiveBrowser::adjacent(const QString &file, int direction) const {
  const auto it = cache_.constFind(file);
  if (it == cache_.cend() || (direction != 1 && direction != -1))
    return {};
  const auto group = it->index->children.constFind(parentFolder(it->member));
  if (group == it->index->children.cend())
    return {};
  const auto current = group->indexOf(it->member);
  if (current < 0)
    return {};
  for (auto i = current + direction; i >= 0 && i < group->size();
       i += direction)
    if (previewable(group->at(i)))
      return group->at(i);
  return {};
}
void ArchiveBrowser::previewAdjacent(const QString &file, int direction) {
  if (busy_)
    return;
  const auto target = adjacent(file, direction);
  if (target.isEmpty())
    return;
  const auto &item = cache_.constFind(file).value();
  if (item.index != index_) {
    path_ = item.archive;
    index_ = item.index;
    size_ = item.size;
    modified_ = item.modified;
    listed_ = true;
    expanded_.clear();
    updateRows();
  }
  read(target, true);
}
void ArchiveBrowser::preview(const QString &member) {
  if (!busy_ && index_ && index_->members.contains(member) &&
      previewable(member))
    read(member);
}
void ArchiveBrowser::read(const QString &member, bool fromPreview) {
  const QFileInfo info(path_);
  const qint64 size = info.size(),
               modified = info.lastModified().toMSecsSinceEpoch();
  error_.clear();
  if (!member.isEmpty() && (size != size_ || modified != modified_)) {
    error_ = tr("压缩包已更改，请重新打开。");
    emit changed();
    if (fromPreview)
      emit showContents();
    return;
  }
  size_ = size;
  modified_ = modified;
  qint64 budget = cacheBudget;
  QString cachedKey;
  for (auto it = cache_.cbegin(); it != cache_.cend(); ++it) {
    if (it->archive == path_ && it->member == member && it->size == size &&
        it->modified == modified) {
      cachedKey = it.key();
      break;
    }
    budget -= it->extracted;
  }
  if (!cachedKey.isEmpty()) {
    emit ready(cachedKey);
    return;
  }
  stop_ = std::stop_source{};
  const auto revision = ++revision_;
  busy_ = true;
  emit changed();
  pool_.start([this, path = path_, member, budget, size, modified, revision,
               fromPreview, stop = stop_.get_token()] {
    auto result = readArchive(path, member, budget, stop);
    if (stop.stop_requested())
      return;
    const QFileInfo after(path);
    if (after.size() != size ||
        after.lastModified().toMSecsSinceEpoch() != modified)
      result.error = tr("压缩包已更改，请重新打开。");
    QMetaObject::invokeMethod(this, [this, result = std::move(result), revision,
                                     path, member, size, modified,
                                     fromPreview]() mutable {
      if (revision != revision_)
        return;
      busy_ = false;
      error_ = result.error;
      if (member.isEmpty() && error_.isEmpty()) {
        index_ = std::move(result.index);
        updateRows();
        listed_ = true;
      }
      QPointer<ArchiveBrowser> self(this);
      emit changed();
      if (!self || revision != revision_)
        return;
      if (fromPreview && !error_.isEmpty()) {
        emit showContents();
        if (!self || revision != revision_)
          return;
      }
      if (!member.isEmpty() && error_.isEmpty()) {
        const auto physical = result.directory->filePath(member);
        cache_.insert(physical, {path, member, size, modified, result.bytes,
                                 std::move(result.directory), index_});
        emit ready(physical);
      }
    });
  });
}
