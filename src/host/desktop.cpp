#include "desktop.hpp"
#include "window_chrome.hpp"
#include <QQuickWindow>
#ifdef FORMAVIEW_MODEL_UI
#include "model_session.hpp"
#endif
#ifdef FORMAVIEW_IMAGE_UI
#include "image_jobs.hpp"
#include "image_session.hpp"
#endif
#include <QClipboard>
#include <QCollator>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDesktopServices>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QScopedValueRollback>
#include <QSettings>
#include <QStandardPaths>
#include <QUrl>
#include <algorithm>
#include <filesystem>
#include <iterator>
#ifdef Q_OS_WIN
#include "windows_file_path.hpp"
#include <shlobj.h>
#include <exdisp.h>
#include <shlguid.h>
#include <wrl/client.h>
#endif

namespace {
#ifdef Q_OS_WIN
// Explorer can populate a newly opened view after SHOpenFolderAndSelectItems
// has returned. Select in the ready view without reopening or activating it.
bool selectInExplorerView(PCIDLIST_ABSOLUTE parent, PCUITEMID_CHILD child) {
  using Microsoft::WRL::ComPtr;
  ComPtr<IShellWindows> windows;
  if (FAILED(CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_ALL,
                              IID_PPV_ARGS(&windows)))) return true;
  long count = 0;
  windows->get_Count(&count);
  for (long i = 0; i < count; ++i) {
    VARIANT index{};
    index.vt = VT_I4;
    index.lVal = i;
    ComPtr<IDispatch> dispatch;
    ComPtr<IServiceProvider> provider;
    ComPtr<IShellBrowser> browser;
    ComPtr<IShellView> view;
    ComPtr<IFolderView> folderView;
    ComPtr<IPersistFolder2> folder;
    PIDLIST_ABSOLUTE location = nullptr;
    if (FAILED(windows->Item(index, &dispatch)) || !dispatch || FAILED(dispatch.As(&provider)) ||
        FAILED(provider->QueryService(SID_STopLevelBrowser, IID_PPV_ARGS(&browser))) ||
        FAILED(browser->QueryActiveShellView(&view)) || FAILED(view.As(&folderView)) ||
        FAILED(folderView->GetFolder(IID_PPV_ARGS(&folder))) ||
        FAILED(folder->GetCurFolder(&location)) || !location) continue;
    const bool match = ILIsEqual(location, parent);
    CoTaskMemFree(location);
    if (!match) continue;
    int selected = 0, items = 0;
    if (SUCCEEDED(folderView->ItemCount(SVGIO_SELECTION, &selected)) && selected > 0)
      return true;
    if (SUCCEEDED(folderView->ItemCount(SVGIO_ALLVIEW, &items)) && items > 0)
      view->SelectItem(child, SVSI_SELECT | SVSI_FOCUSED | SVSI_ENSUREVISIBLE);
    break;
  }
  return false;
}
#endif
QString localPath(const QString &input) {
  if (input.trimmed().isEmpty())
    return {};
  const auto url = QUrl(input);
  const auto path = url.isLocalFile()
                        ? url.toLocalFile()
                        : QDir::fromNativeSeparators(input.trimmed());
  return QDir::cleanPath(QFileInfo(path).absoluteFilePath());
}
bool sameSourcePath(const QString &left, const QString &right) {
#ifdef Q_OS_WIN
  return left.compare(right, Qt::CaseInsensitive) == 0;
#else
  return left == right;
#endif
}
QString sourceFilePath(const QString &input) {
  const auto url = QUrl(input);
  const auto path = url.isLocalFile() ? url.toLocalFile() : QDir::fromNativeSeparators(input);
  if (path.startsWith(':') || !QDir::isAbsolutePath(path)) return {};
  return QDir::cleanPath(path);
}
// A suppressed sidebar entry can also be a child of a browsed folder. Keep a
// stable identifier for that entry without retaining its name in the history.
QString listedFolderId(const QString &path) {
  auto normalized = QDir::cleanPath(QDir::fromNativeSeparators(path));
#ifdef Q_OS_WIN
  normalized = normalized.toCaseFolded();
#endif
  return QString::fromLatin1(QCryptographicHash::hash(normalized.toUtf8(), QCryptographicHash::Sha256).toHex());
}
void replaceSelectedPath(QSet<QString> &selection, const QString &oldPath, const QString &newPath) {
  if (selection.removeIf([&](const QString &item) { return sameSourcePath(item, oldPath); })
      && !newPath.isEmpty())
    selection.insert(newPath);
}
formaview::TaskResult failure(formaview::ErrorCode code, const QString &text) {
  auto result = formaview::TaskResult{};
  result.error = formaview::Error{code, text.toStdString(), {}, true};
  return result;
}
QString kind(const QString &name) {
  const auto suffix = QFileInfo(name).suffix().toLower();
  if (QStringList{"png", "jpg", "jpeg", "jpe", "jfif", "bmp", "dib", "gif",
                  "tif", "tiff", "tga", "webp", "ico", "dds", "hdr", "rgbe",
                  "exr"}
          .contains(suffix))
    return "image";
  if (QStringList{"fbx", "obj", "gltf", "glb", "psk", "pskx"}.contains(suffix))
    return "model";
  if (QStringList{"mp4", "m4v", "mov", "mkv", "webm", "avi", "ts", "m2ts",
                  "mpg", "mpeg", "flv"}.contains(suffix))
    return "video";
  if (suffix == "psa")
    return "animation";
  // PMX/VRM convert to FBX but have no professional preview in this release.
  if (suffix == "pmx" || suffix == "vrm")
    return "convert";
  // Alembic geometry caches preview in the model workspace. They are not
  // batch conversion inputs; the preview exports its current frame only.
  if (suffix == "abc")
    return "cache";
  if (ArchiveBrowser::supports(name)) return "archive";
  return "other";
}
QString stateName(formaview::TaskState state) {
  using S = formaview::TaskState;
  switch (state) {
  case S::Queued:
    return "queued";
  case S::Running:
    return "running";
  case S::Cancelling:
    return "cancelling";
  case S::Succeeded:
    return "succeeded";
  case S::PartiallySucceeded:
    return "partial";
  case S::Failed:
    return "failed";
  case S::Cancelled:
    return "cancelled";
  case S::StaleDiscarded:
    return "stale";
  case S::Interrupted:
    return "interrupted";
  }
  return "unknown";
}
} // namespace
QUrl Desktop::existingFolderUrl(const QString &path) const {
  auto candidate = localPath(path.trimmed().isEmpty() ? directory_ : path);
  while (!candidate.isEmpty()) {
    const QFileInfo info(candidate);
    if (info.isDir()) return QUrl::fromLocalFile(info.absoluteFilePath());
    const auto parent = info.absolutePath();
    if (parent == candidate) break;
    candidate = parent;
  }
  return QUrl::fromLocalFile(QDir::homePath());
}
int FileList::rowCount(const QModelIndex &parent) const {
  return parent.isValid() ? 0 : static_cast<int>(entries_.size());
}
const FileEntry *FileList::at(int row) const {
  return row >= 0 && row < rowCount() ? &entries_[static_cast<size_t>(row)]
                                      : nullptr;
}
QVariant FileList::data(const QModelIndex &index, int role) const {
  const auto *e = at(index.row());
  if (!e)
    return {};
  switch (role) {
  case Path:
    return e->path;
  case Name:
    return e->name;
  case Kind:
    return e->kind;
  case Bytes:
    return e->bytes;
  case Modified:
    return e->modified;
  case Directory:
    return e->directory;
  case Selected:
    return selected_.contains(e->path);
  default:
    return {};
  }
}
QHash<int, QByteArray> FileList::roleNames() const {
  return {{Path, "filePath"},         {Name, "fileName"},
          {Kind, "fileKind"},         {Bytes, "fileBytes"},
          {Modified, "fileModified"}, {Directory, "isDirectory"},
          {Selected, "selected"}};
}
void FileList::replace(std::vector<FileEntry> entries) {
  beginResetModel();
  entries_ = std::move(entries);
  endResetModel();
}
void FileList::append(std::vector<FileEntry> entries) {
  if (entries.empty())
    return;
  const auto first = rowCount();
  beginInsertRows({}, first, first + static_cast<int>(entries.size()) - 1);
  entries_.insert(entries_.end(), std::make_move_iterator(entries.begin()),
                  std::make_move_iterator(entries.end()));
  endInsertRows();
}
void FileList::removeAt(int row) {
  beginRemoveRows({}, row, row);
  selected_.remove(entries_[row].path);
  entries_.erase(entries_.begin() + row);
  if (anchor_ > row) --anchor_;
  anchor_ = std::clamp(anchor_, 0, std::max(0, rowCount() - 1));
  endRemoveRows();
}
void FileList::sourceChanged(const QString &oldPath, const QString &newPath) {
  replaceSelectedPath(selected_, oldPath, newPath);
  for (int row = 0; row < rowCount(); ++row) {
    auto &entry = entries_[static_cast<size_t>(row)];
    if (!sameSourcePath(entry.path, oldPath)) continue;
    if (newPath.isEmpty()) {
      removeAt(row);
    } else {
      entry.path = newPath;
      entry.name = QFileInfo(newPath).fileName();
      entry.kind = kind(newPath);
      emit dataChanged(index(row), index(row), {Path, Name, Kind, Selected});
    }
    break;
  }
}
int FileList::indexOf(const QString &path) const {
  const auto it = std::find_if(entries_.begin(), entries_.end(),
                               [&](const auto &e) { return sameSourcePath(e.path, path); });
  return it == entries_.end() ? -1 : static_cast<int>(it - entries_.begin());
}
QVariantMap FileList::details(const QString &path) const {
  const auto *entry = at(indexOf(path));
  if (!entry) return {};
  return {{"folder", entry->directory}, {"kind", entry->kind}, {"bytes", entry->bytes}};
}
void FileList::restoreSelection(const QSet<QString> &paths) {
  selected_ = paths;
  if (rowCount())
    emit dataChanged(index(0), index(rowCount() - 1), {Selected});
}
void FileList::select(int row, int modifiers) {
  const auto *entry = at(row);
  if (!entry)
    return;
  if (modifiers & Qt::ShiftModifier) {
    if (!(modifiers & Qt::ControlModifier))
      selected_.clear();
    for (auto i = std::max(0, std::min(anchor_, row));
         i <= std::max(anchor_, row) && i < rowCount(); ++i)
      selected_.insert(entries_[static_cast<size_t>(i)].path);
  } else if (modifiers & Qt::ControlModifier) {
    if (!selected_.remove(entry->path))
      selected_.insert(entry->path);
    anchor_ = row;
  } else {
    selected_ = {entry->path};
    anchor_ = row;
  }
  if (rowCount())
    emit dataChanged(index(0), index(rowCount() - 1), {Selected});
}
int Desktop::activeTasks() const {
  int count = active_;
#ifdef FORMAVIEW_IMAGE_UI
  if (imageJobs_) for (const auto &v : static_cast<ImageJobs *>(imageJobs_.get())->jobs()) {
    const auto state = v.toMap().value("state").toString();
    if (state == "queued" || state == "running") ++count;
  }
#endif
  return count;
}
void Desktop::styleToolWindow(QObject *window) {
  installWindowChrome(qobject_cast<QQuickWindow *>(window));
}
Desktop::Desktop(QObject *parent, std::function<QString()> desktopLocation)
    : QObject(parent), files_(this), videos_(this),
      desktopLocation_(std::move(desktopLocation)) {
  connect(&archives_, &ArchiveBrowser::ready, this, &Desktop::openPath);
  if (!desktopLocation_)
    desktopLocation_ = [] { return QStandardPaths::writableLocation(QStandardPaths::DesktopLocation); };
  recentWriter_.setMaxThreadCount(1);
#ifdef FORMAVIEW_MODEL_UI
  model_ = std::make_unique<ModelSession>();
#endif
#ifdef FORMAVIEW_IMAGE_UI
  image_ = std::make_unique<ImageSession>();
  imageJobs_ = std::make_unique<ImageJobs>();
  connect(static_cast<ImageJobs *>(imageJobs_.get()), &ImageJobs::changed, this, &Desktop::tasksChanged);
#endif
  auto settings = QSettings{};
  language_ = settings.value("language", "zh-CN").toString();
  preferences_ = settings.value("preferences").toMap();
  refreshExplorerPreferences();
  const auto savedView = preferences_.value("fileViewMode").toString();
  preferences_["fileViewMode"] = QStringList{"list", "thumbnails", "tiles"}.contains(savedView)
      ? savedView : preferences_.value("thumbnails").toBool() ? "thumbnails" : "list";
  preferences_["thumbnails"] = preferences_.value("fileViewMode").toString() == "thumbnails";
  if (preferences_.contains("restoreLayout") &&
      !preferences_.value("restoreLayout").toBool()) {
    preferences_.remove("fileWidth");
    preferences_["filesVisible"] =
        preferences_.value("defaultFilesVisible", true);
  }
  reloadLibrary();
  recent_ = settings.value("recent").toStringList().mid(0, 20);
  settings.beginGroup("library/hiddenFolders");
  const auto hidden = settings.childKeys();
  hiddenFolderIds_ = QSet<QString>(hidden.begin(), hidden.end());
  recent_.removeIf([this](const QString &path) { return hiddenFolderIds_.contains(listedFolderId(path)); });
  pollTimer_.setInterval(30);
  pollTimer_.setObjectName("desktopJobPoll");
  connect(&pollTimer_, &QTimer::timeout, this, &Desktop::poll);
  pollTimer_.start();
}
Desktop::~Desktop() {
  pollTimer_.stop();
  scheduler_.shutdown();
  recentWriter_.waitForDone();
}
void Desktop::setLanguage(const QString &value) {
  if (value != language_ &&
      QStringList{"en", "zh-CN", "zh-TW"}.contains(value)) {
    language_ = value;
    QSettings{}.setValue("language", value);
    emit languageChanged();
  }
}
void Desktop::refreshExplorerPreferences() {
  QSettings settings;
  settings.sync();
  bool changed = false;
  for (const auto *key : {"reuseImageWindow", "reuseModelWindow", "reuseVideoWindow"}) {
    const auto current = settings.value(QStringLiteral("explorer/") + key, true).toBool();
    if (preferences_.value(key) == current) continue;
    preferences_[key] = current;
    changed = true;
  }
  if (changed) emit preferencesChanged();
}
QString Desktop::reuseKeyForFile(const QString &path) {
  const auto type = kind(path);
  if (type == "image") return "reuseImageWindow";
  if (type == "video") return "reuseVideoWindow";
  if (type == "model" || type == "animation" || type == "cache") return "reuseModelWindow";
  return {};
}
void Desktop::preference(const QString &key, const QVariant &value) {
  if (key == "reuseImageWindow" || key == "reuseModelWindow" || key == "reuseVideoWindow") {
    QSettings{}.setValue("explorer/" + key, value.toBool());
    if (preferences_.value(key) != value.toBool()) {
      preferences_[key] = value.toBool();
      emit preferencesChanged();
    }
    return;
  }
  if (!QStringList{"fileWidth", "thumbnails", "fileViewMode", "filesVisible", "imageCanvasInfo", "mcpInputRoot",
                   "mcpOutputRoot", "mcpPython", "mcpAdapter", "density", "appearance", "defaultImageTarget", "defaultAxes", "defaultUnit", "reduceMotion",
                   "restoreLayout", "defaultFilesVisible", "inspectorMode"}
           .contains(key))
    return;
  if (key == "defaultAxes" && !QStringList{"source","maya","houdini","unreal","3ds-max","cinema4d","blender","unity"}.contains(value.toString())) return;
  if (key == "defaultUnit" && !QStringList{"source","cm","m","mm","in"}.contains(value.toString())) return;
  if (key == "defaultImageTarget" && !QStringList{"png", "jpeg", "bmp", "tga", "tiff", "webp", "dds", "exr", "hdr"}.contains(value.toString())) return;
  if (key == "appearance" && !QStringList{"light", "dark"}.contains(value.toString())) return;
  if (key == "density" &&
      !QStringList{"standard", "compact"}.contains(value.toString()))
    return;
  if (key == "inspectorMode" &&
      !QStringList{"auto", "always", "hidden"}.contains(value.toString()))
    return;
  if (key == "fileViewMode" && !QStringList{"list", "thumbnails", "tiles"}.contains(value.toString()))
    return;
  auto updated = preferences_;
  if (key == "fileViewMode" || key == "thumbnails") {
    const auto mode = key == "fileViewMode" ? value.toString()
        : value.toBool() ? QStringLiteral("thumbnails") : QStringLiteral("list");
    updated["fileViewMode"] = mode;
    updated["thumbnails"] = mode == "thumbnails";
  } else updated[key] = value;
  if (preferences_ == updated) return;
  preferences_ = std::move(updated);
  QSettings settings;
  auto stored = settings.value("preferences").toMap();
  stored[key] = preferences_.value(key);
  if (key == "thumbnails" || key == "fileViewMode") {
    stored["fileViewMode"] = preferences_.value("fileViewMode");
    stored["thumbnails"] = preferences_.value("thumbnails");
  }
  settings.setValue("preferences", stored);
  emit preferencesChanged();
}
void Desktop::saveView(double position) { scroll_ = std::max(0.0, position); }
void Desktop::saveDirectory() {
  if (directory_.isEmpty())
    return;
  views_[directory_] = {
      query_,  files_.at(current_) ? files_.at(current_)->path : QString{},
      type_,   sort_,
      scroll_, files_.selection()};
  viewOrder_.removeAll(directory_);
  viewOrder_.append(directory_);
  while (viewOrder_.size() > 50)
    views_.remove(viewOrder_.takeFirst());
  auto bytes = quint64{};
  for (auto it = views_.cbegin(); it != views_.cend(); ++it)
    for (const auto &path : it->selection)
      bytes += static_cast<quint64>(path.size() * 2 + 64);
  while (bytes > 32ULL * 1024 * 1024 && !viewOrder_.isEmpty()) {
    const auto oldest = viewOrder_.takeFirst();
    for (const auto &path : views_[oldest].selection)
      bytes -= static_cast<quint64>(path.size() * 2 + 64);
    views_.remove(oldest);
  }
}
void Desktop::start(
    QString operation, QString path, quint64 revision,
    std::function<formaview::TaskResult(std::stop_token, Result &)> work,
    int historyTarget, QString resourceId) {
  // Replaced requests are cancelled before another bounded submission.
  for (const auto &job : jobs_)
    if (job.operation == operation && !job.consumed)
      job.handle.cancel();
  auto output = std::make_shared<Result>();
  output->path = path;
  output->resourceId = std::move(resourceId);
  output->assetRequestRevision = assetRevision_;
  auto request = formaview::TaskRequest{};
  request.priority = operation == "scan" || operation == "filter"
                         ? formaview::Priority::Background
                         : formaview::Priority::Foreground;
  request.resources = {1, operation == "filter" ? 0U : 1U, 32ULL * 1024 * 1024,
                       0};
  request.work = [output, work = std::move(work)](std::stop_token stop) {
    return work(stop, *output);
  };
  auto submitted = scheduler_.submit(std::move(request));
  if (!submitted.task) {
    if (operation == "folders") {
      folderMenu_["busy"] = false;
      folderMenu_["error"] = QString::fromStdString(submitted.error->message);
      emit folderMenuChanged();
      return;
    }
    error_ = QString::fromStdString(submitted.error->message);
    errorTarget_ = path;
    if (operation == "scan")
      scanning_ = false;
    if (operation == "filter")
      filtering_ = false;
    if (operation == "resource")
      for (auto &value : resourceIssues_) {
        auto issue = value.toMap();
        if (issue["id"] == output->resourceId) {
          issue["state"] = "missing";
          issue["detail"] = error_;
          value = issue;
        }
      }
    emit changed();
    return;
  }
  jobs_.push_back({std::move(*submitted.task), std::move(output),
                   std::move(operation), std::move(path), revision, false,
                   historyTarget});
  poll();
}
QVariantMap Desktop::libraryFileGroups(const QString &collection, const QString &search) const {
  QMap<QString, QStringList> groups;
  auto append = [&](const QString &path, QString category) {
    if (category == "animation" || category == "cache" || category == "convert")
      category = "model";
    groups[category].append(path);
  };
  if (collection == "directory") {
    for (int row = 0; row < files_.rowCount(); ++row) {
      const auto *entry = files_.at(row);
      if (entry->directory && !hiddenFolderIds_.isEmpty() && hiddenFolderIds_.contains(listedFolderId(entry->path)))
        continue;
      append(entry->path, entry->directory ? QStringLiteral("folder") : entry->kind);
    }
  } else {
    const auto &paths = collection == "added" ? addedAssets_ : favoriteAssets_;
    for (const auto &path : paths) {
      if (QFileInfo(path).fileName().contains(search, Qt::CaseInsensitive))
        append(path, kind(path));
    }
  }
  QVariantMap result;
  for (auto it = groups.cbegin(); it != groups.cend(); ++it)
    result.insert(it.key(), it.value());
  return result;
}

void Desktop::removeListedFolders(const QStringList &paths) {
  QSet<QString> removed;
  for (const auto &input : paths) {
    const auto path = sourceFilePath(input);
    if (!path.isEmpty()) removed.insert(listedFolderId(path));
  }
  if (removed.isEmpty()) return;
  if (!pendingFolderVisit_.isEmpty() && removed.contains(listedFolderId(pendingFolderVisit_)))
    pendingFolderVisit_.clear();
  updateFolderHistory({}, removed);
  emit libraryChanged();
}

void Desktop::updateFolderHistory(const QString &visited, const QSet<QString> &removed) {
  const auto visitId = visited.isEmpty() ? QString{} : listedFolderId(visited);
  const auto updateRecent = [visited, visitId, removed](QStringList &recent) {
    recent.removeIf([&](const QString &path) {
      const auto id = listedFolderId(path);
      return id == visitId || removed.contains(id);
    });
    if (!visited.isEmpty()) recent.prepend(visited);
    recent = recent.mid(0, 20);
  };
  const auto previousRecent = recent_;
  updateRecent(recent_);
  hiddenFolderIds_.unite(removed);
  hiddenFolderIds_.remove(visitId);
  if (recent_ != previousRecent) emit recentChanged();
  // Flush outside the GUI thread in order. Apply only this window's edits to
  // the shared history, so visiting another folder cannot undo a removal.
  recentWriter_.start([updateRecent, visitId, removed] {
    QSettings settings;
    auto recent = settings.value("recent").toStringList();
    updateRecent(recent);
    settings.setValue("recent", recent);
    settings.beginGroup("library/hiddenFolders");
    for (const auto &id : removed) settings.setValue(id, true);
    if (!visitId.isEmpty()) settings.remove(visitId);
  });
}

void Desktop::reloadLibrary() {
  QSettings settings;
  const auto added = settings.value("library/added").toStringList();
  const auto favorites = settings.value("library/favorites").toStringList();
  if (addedAssets_ == added && favoriteAssets_ == favorites) return;
  addedAssets_ = added;
  favoriteAssets_ = favorites;
  emit libraryChanged();
}

void Desktop::addLibraryFiles(const QList<QUrl> &urls) {
  reloadLibrary();
  auto paths = addedAssets_;
  for (const auto &url : urls) {
    if (!url.isLocalFile()) continue;
    const auto path = localPath(url.toLocalFile());
    if (QFileInfo(path).isFile() && !paths.contains(path, Qt::CaseInsensitive))
      paths.append(path);
  }
  if (paths == addedAssets_) return;
  QSettings{}.setValue("library/added", paths);
  reloadLibrary();
}

void Desktop::removeLibraryFile(const QString &input) {
  reloadLibrary();
  auto paths = addedAssets_;
  const auto path = localPath(input);
  if (!paths.removeIf([&](const QString &entry) { return !entry.compare(path, Qt::CaseInsensitive); })) return;
  QSettings{}.setValue("library/added", paths);
  reloadLibrary();
}

QString Desktop::fileActionText(const char *en, const char *simplified, const char *traditional) const {
  return QString::fromUtf8(language_ == "en" ? en : language_ == "zh-TW" ? traditional : simplified);
}

bool Desktop::canManageSourceFile(const QString &input) const {
  const auto path = sourceFilePath(input);
  if (path.isEmpty()) return false;
  const QFileInfo info(path);
  const auto category = kind(info.fileName());
  if (category != "image" && category != "video" && category != "model" &&
      category != "animation" && category != "cache" && category != "convert")
    return false;
  return info.isFile() && !archives_.containsPreviewFile(info.absoluteFilePath());
}

QString Desktop::trashSourceFile(const QString &input) {
  if (!canManageSourceFile(input))
    return fileActionText("Select an existing source file.", "请选择现有的源文件。", "請選擇現有的來源檔案。");
  return moveSourceFile(sourceFilePath(input), {});
}

QString Desktop::renameSourceFile(const QString &input, const QString &newName) {
  if (!canManageSourceFile(input))
    return fileActionText("Select an existing source file.", "请选择现有的源文件。", "請選擇現有的來源檔案。");
  static const QRegularExpression invalidName(
      QStringLiteral(R"rx([<>:"/\\|?*\x00-\x1f]|[. ]$|^(?:CON|PRN|AUX|NUL|CONIN\$|CONOUT\$|(?:COM|LPT)[0-9¹²³]) *(?:\.|$))rx"),
      QRegularExpression::CaseInsensitiveOption);
  if (newName.isEmpty() || newName.size() > 255 || invalidName.match(newName).hasMatch())
    return fileActionText("Enter a valid file name.", "请输入有效的文件名。", "請輸入有效的檔名。");
  const auto path = sourceFilePath(input);
  const auto target = QFileInfo(path).dir().filePath(newName);
  if (target == path) return {};
  if (!sameSourcePath(target, path) && QFileInfo::exists(target))
    return fileActionText("A file or folder with that name already exists.", "已存在同名文件或文件夹。", "已存在同名檔案或資料夾。");
  return moveSourceFile(path, target);
}

QString Desktop::moveSourceFile(const QString &path, const QString &target) {
#ifdef FORMAVIEW_MODEL_UI
  // Ogawa keeps an input lease while streaming samples from the archive.
  const bool releaseCache = asset_.value("kind") == "cache" &&
                            sameSourcePath(asset_.value("path").toString(), path);
  auto *model = static_cast<ModelSession *>(model_.get());
  if (releaseCache) model->clear();
#endif
  QString error;
  if (target.isEmpty()) {
    QFile source(path);
    // The Qt Windows progress sink vetoes the delete if the Shell cannot recycle it.
    if (!source.moveToTrash())
      error = fileActionText("Could not move the file to the Recycle Bin. ", "无法将文件移至回收站。", "無法將檔案移至資源回收筒。") + source.errorString();
  } else {
#ifdef Q_OS_WIN
    // A single, non-overwriting same-directory move, also used for case-only changes.
    const auto from = extendedWindowsFilePath(path).toStdWString();
    const auto to = extendedWindowsFilePath(target).toStdWString();
    if (!MoveFileExW(from.c_str(), to.c_str(), 0)) {
      const auto code = GetLastError();
      if (code == ERROR_SHARING_VIOLATION || code == ERROR_LOCK_VIOLATION)
        error = fileActionText("The file is in use. Close the operation using it and try again.", "文件正在使用中，请结束占用后重试。", "檔案使用中，請結束占用後再試。");
      else
        error = fileActionText("Rename failed (Windows error %1).", "重命名失败（Windows 错误 %1）。", "重新命名失敗（Windows 錯誤 %1）。").arg(code);
    }
#else
    QFile source(path);
    if (!source.rename(target)) error = source.errorString();
#endif
  }
  if (!error.isEmpty()) {
#ifdef FORMAVIEW_MODEL_UI
    if (releaseCache) model->open(path);
#endif
    return error;
  }
  applySourceFileChange(path, target);
  return {};
}

void Desktop::applySourceFileChange(const QString &oldPath, const QString &newPath) {
  emit sourceFileChanged(oldPath, newPath);
  QSettings settings;
  for (const auto key : {"library/added", "library/favorites"}) {
    const auto stored = settings.value(key).toStringList();
    if (std::none_of(stored.cbegin(), stored.cend(),
        [&](const QString &path) { return sameSourcePath(path, oldPath); })) continue;
    QStringList updated;
    bool destinationAdded = false;
    for (const auto &item : stored) {
      const auto path = sameSourcePath(item, oldPath) ? newPath : item;
      if (path.isEmpty()) continue;
      if (sameSourcePath(path, newPath)) {
        if (destinationAdded) continue;
        destinationAdded = true;
      }
      updated.append(path);
    }
    if (updated != stored) settings.setValue(key, updated);
  }
  reloadLibrary();

  const auto directory = QFileInfo(oldPath).absolutePath();
  for (auto &view : views_) {
    if (sameSourcePath(view.current, oldPath)) view.current = newPath;
    replaceSelectedPath(view.selection, oldPath, newPath);
  }
  const auto currentFile = files_.at(current_) ? files_.at(current_)->path : QString{};
  files_.sourceChanged(oldPath, newPath);
  current_ = files_.indexOf(sameSourcePath(currentFile, oldPath) ? newPath : currentFile);

  const int playlistRow = videos_.indexOf(oldPath);
  videos_.sourceChanged(oldPath, kind(newPath) == "video" ? newPath : QString{});
  const bool currentAsset = sameSourcePath(asset_.value("path").toString(), oldPath);
  bool targetPending = false, otherPending = false;
  QString rescan;
  int scanHistory = -1;
  for (const auto &job : jobs_) {
    if (job.consumed) continue;
    if (job.operation == "inspect" && job.revision == assetRevision_) {
      targetPending = sameSourcePath(job.path, oldPath);
      otherPending = !targetPending;
    } else if (job.operation == "scan" && job.revision == directoryRevision_ &&
               sameSourcePath(job.path, directory)) {
      rescan = job.path;
      scanHistory = job.historyTarget;
    }
  }
  bool refilter = false;
  if (sameSourcePath(directory_, directory) && source_) {
    auto updated = std::make_shared<std::vector<FileEntry>>(*source_);
    const auto it = std::find_if(updated->begin(), updated->end(),
        [&](const FileEntry &entry) { return sameSourcePath(entry.path, oldPath); });
    if (it != updated->end()) {
      if (newPath.isEmpty()) updated->erase(it);
      else {
        it->path = newPath;
        it->name = QFileInfo(newPath).fileName();
        it->kind = kind(newPath);
      }
      source_ = std::move(updated);
      ++filterRevision_;
      if (!manualVideoPlaylist_ && asset_.value("kind") == "video")
        refreshVideoPlaylist();
      refilter = rescan.isEmpty();
    }
  }
  if (sameSourcePath(errorTarget_, oldPath)) {
    errorTarget_.clear();
    error_.clear();
  }
  if (currentAsset) clearDisplayedAsset();
  if (targetPending || (currentAsset && !otherPending)) {
    QString next = newPath;
    if (next.isEmpty() && currentAsset && playlistRow >= 0 && videos_.rowCount())
      next = videos_.at(std::min(playlistRow, videos_.rowCount() - 1))->path;
    if (!next.isEmpty()) openPath(next);
    else if (currentAsset) {
      requested_.clear();
      ++assetRevision_;
      refreshVideoPlaylist();
    } else {
      ++assetRevision_;
      requested_ = asset_.value("path").toString();
    }
  }
  if (!rescan.isEmpty()) {
    const auto requested = requested_;
    scan(rescan, scanHistory, sameSourcePath(rescan, pendingFolderVisit_));
    if (targetPending || currentAsset || otherPending) requested_ = requested;
  } else if (refilter) filter(query_, type_, sort_);
  emit changed();
}

void Desktop::toggleFavorite(const QString &input) {
  reloadLibrary();
  auto paths = favoriteAssets_;
  const auto path = localPath(input);
  if (!paths.removeIf([&](const QString &entry) { return !entry.compare(path, Qt::CaseInsensitive); })) {
    if (!QFileInfo(path).isFile()) return;
    paths.append(path);
  }
  QSettings{}.setValue("library/favorites", paths);
  reloadLibrary();
}

void Desktop::navigate(const QString &path) { scan(localPath(path)); }
void Desktop::navigateDesktop() {
  const auto path = desktopLocation_();
  if (!path.trimmed().isEmpty()) {
    navigate(path);
    return;
  }
  // An unresolved Known Folder must never become the process working directory.
  closeFolderMenu();
  for (const auto &job : jobs_)
    if (!job.consumed && (job.operation == "scan" || job.operation == "filter"))
      job.handle.cancel();
  ++directoryRevision_;
  ++filterRevision_;
  scanning_ = filtering_ = false;
  error_ = "Desktop directory unavailable";
  errorTarget_ = "Desktop";
  emit changed();
}
QVariantList Desktop::drives() const {
  QVariantList result;
  for (const auto &drive : QDir::drives()) {
    const auto path = QDir::fromNativeSeparators(drive.absoluteFilePath());
    if (path.isEmpty())
      continue;
    result.append(QVariantMap{{"name", path}, {"path", path}});
  }
  return result;
}
QVariantList Desktop::breadcrumbs(const QString &input) const {
  // Pure lexical splitting: never stat a path on the GUI thread (UNC included).
  auto path = QDir::fromNativeSeparators(input);
  auto result = QVariantList{};
  if (path.isEmpty())
    return result;
  auto root = QString{};
  if (path.startsWith("//")) {
    const auto server = path.indexOf('/', 2);
    const auto share = server < 0 ? -1 : path.indexOf('/', server + 1);
    root = share < 0 ? path : path.left(share);
  } else if (path.size() >= 2 && path[1] == ':') {
    root = path.left(2) + '/';
  } else if (path.startsWith('/'))
    root = "/";
  if (root.isEmpty())
    return result;
  result.append(QVariantMap{{"name", root.endsWith(":/") ? root.left(2) : root},
                            {"path", root}});
  auto current = root;
  for (const auto &part :
       path.mid(root.size()).split('/', Qt::SkipEmptyParts)) {
    if (!current.endsWith('/'))
      current += '/';
    current += part;
    result.append(QVariantMap{{"name", part}, {"path", current}});
  }
  return result;
}
void Desktop::closeFolderMenu() {
  ++folderRevision_;
  for (const auto &job : jobs_)
    if (job.operation == "folders" && !job.consumed)
      job.handle.cancel();
  folderMenu_.clear();
  emit folderMenuChanged();
}
void Desktop::listFolders(const QString &input) {
  const auto path = localPath(input);
  if (path.isEmpty()) {
    closeFolderMenu();
    return;
  }
  folderMenu_ = {{"path", path},
                 {"busy", true},
                 {"error", ""},
                 {"entries", QVariantList{}}};
  emit folderMenuChanged();
  start("folders", path, ++folderRevision_,
        [path](std::stop_token stop, Result &out) {
          auto ec = std::error_code{};
          auto iterator = std::filesystem::directory_iterator(
              std::filesystem::path(path.toStdWString()), ec);
          if (ec) {
            out.error = QString::fromStdString(ec.message());
            return failure(formaview::ErrorCode::Io, out.error);
          }
          auto visited = 0;
          auto bytes = quint64{};
          for (; iterator != std::filesystem::directory_iterator{};
               iterator.increment(ec)) {
            if (stop.stop_requested())
              return failure(formaview::ErrorCode::Cancelled, "Cancelled");
            if (ec)
              break;
            if (++visited > 100000 || out.entries.size() >= 4096 ||
                bytes > 4ULL * 1024 * 1024) {
              out.error = "Folder list exceeds its metadata budget";
              return failure(formaview::ErrorCode::ResourceLimit, out.error);
            }
            if (!iterator->is_directory(ec)) {
              if (ec)
                break;
              continue;
            }
            const auto name =
                QString::fromStdWString(iterator->path().filename().wstring());
            const auto child = QDir::fromNativeSeparators(
                QString::fromStdWString(iterator->path().wstring()));
            bytes += static_cast<quint64>((child.size() + name.size()) * 2 +
                                          sizeof(FileEntry));
            out.entries.push_back({child, name, "folder", 0, 0, true});
          }
          if (ec) {
            out.error = QString::fromStdString(ec.message());
            return failure(formaview::ErrorCode::Io, out.error);
          }
          auto collator = QCollator{};
          collator.setNumericMode(true);
          collator.setCaseSensitivity(Qt::CaseInsensitive);
          std::sort(out.entries.begin(), out.entries.end(),
                    [&collator](const auto &a, const auto &b) {
                      const auto order = collator.compare(a.name, b.name);
                      return order ? order < 0 : a.path < b.path;
                    });
          return formaview::TaskResult{};
        });
}
void Desktop::scan(const QString &path, int historyTarget, bool recordVisit) {
  if (path.isEmpty())
    return;
  closeFolderMenu();
  saveDirectory();
  scanning_ = true;
  filtering_ = false;
  error_.clear();
  requested_ = path;
  pendingFolderVisit_ = recordVisit ? path : QString{};
  ++filterRevision_;
  const auto rev = ++directoryRevision_;
  emit changed();
  start(
      "scan", path, rev,
      [path](std::stop_token stop, Result &out) {
        auto ec = std::error_code{};
        const auto root = std::filesystem::path(path.toStdWString());
        if (!std::filesystem::is_directory(root, ec) || ec) {
          out.error = "Directory unavailable: " + path;
          return failure(formaview::ErrorCode::Io, out.error);
        }
        auto iterator = std::filesystem::directory_iterator(root, ec);
        if (ec) {
          out.error = QString::fromStdString(ec.message());
          return failure(formaview::ErrorCode::Io, out.error);
        }
        auto allocated = quint64{};
        for (; iterator != std::filesystem::directory_iterator{};
             iterator.increment(ec)) {
          if (stop.stop_requested())
            return failure(formaview::ErrorCode::Cancelled, "Cancelled");
          if (ec) {
            out.error = QString::fromStdString(ec.message());
            return failure(formaview::ErrorCode::Io, out.error);
          }
          if (out.entries.size() >= 100000) {
            out.error = "Directory exceeds 100000 entry budget";
            return failure(formaview::ErrorCode::ResourceLimit, out.error);
          }
          const auto info =
              QFileInfo(QString::fromStdWString(iterator->path().wstring()));
          allocated += sizeof(FileEntry) +
                       static_cast<quint64>((info.absoluteFilePath().size() +
                                             info.fileName().size() + 16) *
                                            2);
          if (allocated > 16ULL * 1024 * 1024) {
            out.error = "Directory metadata exceeds 16 MiB budget";
            return failure(formaview::ErrorCode::ResourceLimit, out.error);
          }
          out.entries.push_back(
              {QDir::fromNativeSeparators(info.absoluteFilePath()),
               info.fileName(), kind(info.fileName()), info.size(),
               info.lastModified().toMSecsSinceEpoch(), info.isDir()});
        }
        if (ec) {
          out.error = QString::fromStdString(ec.message());
          return failure(formaview::ErrorCode::Io, out.error);
        }
        return formaview::TaskResult{};
      },
      historyTarget);
}
void Desktop::history(int offset) {
  const auto at = historyAt_ + offset;
  if (at >= 0 && at < history_.size())
    scan(history_[at], at);
}
void Desktop::parentDirectory() {
  if (directory_.isEmpty())
    return;
  // Lexical navigation only. QDir::cdUp() checks existence synchronously.
  const auto path = std::filesystem::path(directory_.toStdWString());
  const auto parent = path.parent_path();
  const auto serverEnd = directory_.indexOf('/', 2);
  const auto uncRoot =
      directory_.startsWith("//") &&
      (serverEnd < 0 || directory_.indexOf('/', serverEnd + 1) < 0);
  if (!uncRoot && !parent.empty() && parent != path)
    navigate(QString::fromStdWString(parent.wstring()));
}
void Desktop::refresh() {
  if (!directory_.isEmpty())
    scan(directory_, historyAt_, false);
}
void Desktop::filter(const QString &text, int type, int order) {
  if (text != query_ || type != type_)
    scroll_ = 0;
  query_ = text.left(512);
  type_ = std::clamp(type, 0, 6);
  sort_ = std::clamp(order, 0, 3);
  emit changed();
  if (!source_)
    return;
  filtering_ = true;
  emit changed();
  const auto data = source_;
  const auto query = query_;
  const auto category = type_;
  const auto sort = sort_;
  const auto revision = ++filterRevision_;
  start("filter", directory_, revision,
        [data, query, category, sort](std::stop_token stop, Result &out) {
          const auto types =
              QStringList{"", "image", "model", "animation", "cache", "", "video"};
          for (const auto &entry : *data) {
            if (stop.stop_requested())
              return failure(formaview::ErrorCode::Cancelled, "Cancelled");
            // Default (0) lists folders plus previewable files only;
            // 5 is the explicit "every file" escape hatch.
            const bool accepted =
                entry.directory || category == 5 ||
                (category == 0 ? entry.kind != QStringLiteral("other")
                               : category == 2 ? entry.kind == types[2] || entry.kind == QStringLiteral("convert")
                                               : entry.kind == types[category]);
            if (entry.name.contains(query, Qt::CaseInsensitive) && accepted)
              out.entries.push_back(entry);
          }
          auto collator = QCollator(QLocale(QLocale::English));
          collator.setNumericMode(true);
          collator.setCaseSensitivity(Qt::CaseInsensitive);
          std::sort(out.entries.begin(), out.entries.end(),
                    [&](const auto &a, const auto &b) {
                      if (a.directory != b.directory)
                        return a.directory;
                      if (sort == 2 && a.modified != b.modified)
                        return a.modified > b.modified;
                      if (sort == 3 && a.bytes != b.bytes)
                        return a.bytes > b.bytes;
                      const auto c = collator.compare(a.name, b.name);
                      if (c)
                        return sort == 1 ? c > 0 : c < 0;
                      return a.path < b.path;
                    });
          if (stop.stop_requested())
            return failure(formaview::ErrorCode::Cancelled, "Cancelled");
          return formaview::TaskResult{};
        });
}
QStringList FileList::visibleSelection() const {
  QStringList result;
  for (const auto &entry : entries_) {
    if (result.size() == selected_.size()) break;
    if (selected_.contains(entry.path)) result.append(entry.path);
  }
  return result;
}
void Desktop::select(int row, int modifiers, bool preview) {
  const auto *entry = files_.at(row);
  if (!entry)
    return;
  current_ = row;
  files_.select(row, modifiers);
  emit changed();
  if (preview && !(modifiers & (Qt::ControlModifier | Qt::ShiftModifier)) &&
      !entry->directory && entry->kind != "archive")
    openPath(entry->path);
}
void Desktop::activate(int row) {
  const auto *entry = files_.at(row);
  if (!entry)
    return;
  if (entry->directory)
    navigate(entry->path);
  else
    openPath(entry->path);
}
void FileList::selectAll() {
  QSet<QString> paths;
  for (const auto &entry : entries_) paths.insert(entry.path);
  restoreSelection(paths);
}
void Desktop::selectAll() {
  files_.selectAll();
  emit changed();
}
QString Desktop::assetKind(const QString &path) { return kind(path); }
void Desktop::openPath(const QString &input) {
  for (auto &job : jobs_)
    if (job.operation == "resource" && !job.consumed)
      job.handle.cancel();
  for (auto &value : resourceIssues_) {
    auto issue = value.toMap();
    if (issue["state"] == "checking") {
      issue["state"] = "missing";
      value = issue;
    }
  }
  const auto path = localPath(input);
  requested_ = path;
  error_.clear();
  if (ArchiveBrowser::supports(path) && !QFileInfo(path).isDir()) {
    ++assetRevision_;
    archives_.open(path);
    emit changed();
    return;
  }
  archives_.dismiss();
  emit changed();
  const auto navigationRevision = directoryRevision_;
  start("inspect", path, ++assetRevision_,
        [path, navigationRevision](std::stop_token stop, Result &out) {
          out.navigationRevision = navigationRevision;
          if (stop.stop_requested())
            return failure(formaview::ErrorCode::Cancelled, "Cancelled");
          const auto info = QFileInfo(path);
          if (info.isDir()) {
            out.isDirectory = true;
            return formaview::TaskResult{};
          }
          auto file = QFile(path);
          if (!file.open(QIODevice::ReadOnly)) {
            out.error = file.errorString();
            return failure(formaview::ErrorCode::Io, out.error);
          }
          const auto header = file.read(4096);
          if (file.error() != QFileDevice::NoError) {
            out.error = file.errorString();
            return failure(formaview::ErrorCode::Io, out.error);
          }
          if (stop.stop_requested())
            return failure(formaview::ErrorCode::Cancelled, "Cancelled");
          out.asset = {{"path", path},
                       {"name", info.fileName()},
                       {"bytes", info.size()},
                       {"modified", info.lastModified().toString(Qt::ISODate)},
                       {"kind", kind(info.fileName())},
                       {"suffix", info.suffix().toUpper()},
                       {"headerBytes", header.size()}};
          return formaview::TaskResult{};
        });
}
QString Desktop::adjacentImage(int direction) const {
  if (busy() || asset_.value("kind") != "image" || asset_.contains("archive"))
    return {};
  const auto path = asset_.value("path").toString();
  const auto *current = files_.at(current_);
  const int anchor = current && current->path == path ? current_ : files_.indexOf(path);
  if (anchor < 0)
    return {};
  for (int row = anchor + direction; const auto *entry = files_.at(row); row += direction) {
    if (!entry->directory && entry->kind == "image")
      return entry->path;
  }
  return {};
}
void Desktop::adjacentVideo(int direction) {
  const int current = videos_.indexOf(asset_.value("path").toString());
  if (current < 0 || (direction != 1 && direction != -1))
    return;
  if (const auto *entry = videos_.at(current + direction))
    openPath(entry->path);
}
QString Desktop::nextVideoAfterPlayback(const QString &finishedPath, bool loopPlaylist) const {
  if (finishedPath != asset_.value("path").toString())
    return {};
  for (const auto &job : jobs_)
    if (job.operation == "inspect" && job.revision == assetRevision_ && !job.consumed)
      return {};
  const int current = videos_.indexOf(finishedPath);
  if (current < 0)
    return {};
  const int next = current + 1;
  const auto *entry = videos_.at(loopPlaylist && next == videos_.rowCount() ? 0 : next);
  return entry ? entry->path : QString{};
}
void Desktop::removePlaylistVideo(const QString &path) {
  const int row = videos_.indexOf(path);
  if (row < 0) return;
  manualVideoPlaylist_ = true;
  videos_.removeAt(row);
  const auto current = asset_.value("path").toString();
  if (!videos_.rowCount()) {
    clearAsset();
  } else if (path == current || (path == requested_ && videos_.indexOf(current) < 0)) {
    openPath(videos_.at(std::min(row, videos_.rowCount() - 1))->path);
  } else if (path == requested_) {
    ++assetRevision_;
    requested_ = current;
    emit changed();
  }
}
void Desktop::refreshVideoPlaylist(bool assetOpened) {
  const auto path = asset_.value("kind") == QStringLiteral("video")
                        ? asset_.value("path").toString()
                        : QString{};
  const auto folder = path.isEmpty() ? QString{} : QFileInfo(path).absolutePath();
  if (manualVideoPlaylist_ && !path.isEmpty() && (!assetOpened || videos_.indexOf(path) >= 0))
    return;
  if (manualVideoPlaylist_ || folder != videoDirectory_) {
    manualVideoPlaylist_ = false;
    videoDirectory_ = folder;
    videos_.restoreSelection({});
    videos_.replace({});
  }
  if (!archives_.sourceFor(path).isEmpty()) {
    if (videos_.indexOf(path) < 0) {
      const QFileInfo info(path);
      videos_.replace({{path,info.fileName(),"video",info.size(),info.lastModified().toMSecsSinceEpoch(),false}});
    }
    return;
  }
  if (folder.isEmpty() || directory_ != folder || !source_)
    return;

  std::vector<FileEntry> entries;
  for (const auto &entry : *source_)
    if (entry.kind == QStringLiteral("video"))
      entries.push_back(entry);
  QCollator collator{QLocale(QLocale::English)};
  collator.setNumericMode(true);
  collator.setCaseSensitivity(Qt::CaseInsensitive);
  std::sort(entries.begin(), entries.end(), [&](const auto &a, const auto &b) {
    const auto order = collator.compare(a.name, b.name);
    return order == 0 ? a.path < b.path : order < 0;
  });
  videos_.replace(std::move(entries));
}
void Desktop::openUrls(const QList<QUrl> &urls) {
  if (!urls.isEmpty() && urls.first().isLocalFile())
    openPath(urls.first().toLocalFile());
}
bool Desktop::appendVideoUrls(const QList<QUrl> &urls) {
  if (asset_.value("kind") != QStringLiteral("video"))
    return false;
  QSet<QString> known;
  for (int i = 0; i < videos_.rowCount(); ++i)
    known.insert(videos_.at(i)->path.toCaseFolded());
  const auto current = asset_.value("path").toString();
  const bool seedCurrent = !known.contains(current.toCaseFolded());
  known.insert(current.toCaseFolded());

  std::vector<FileEntry> added;
  const auto add = [&](const QFileInfo &info) {
    added.push_back({info.absoluteFilePath(), info.fileName(), QStringLiteral("video"),
                     info.size(), info.lastModified().toMSecsSinceEpoch(), false});
  };
  bool accepted = false;
  for (const auto &url : urls) {
    if (!url.isLocalFile())
      continue;
    const QFileInfo info(QDir::cleanPath(url.toLocalFile()));
    if (kind(info.fileName()) != QStringLiteral("video") || !info.isFile())
      continue;
    accepted = true;
    const auto key = info.absoluteFilePath().toCaseFolded();
    if (known.contains(key))
      continue;
    if (added.empty() && seedCurrent)
      add(QFileInfo(current));
    known.insert(key);
    add(info);
  }
  if (!added.empty()) {
    manualVideoPlaylist_ = true;
    videos_.append(std::move(added));
  }
  return accepted;
}
QStringList Desktop::selectedImages() const {
  QStringList result;
  for (const auto &path : files_.selection())
    if (kind(path) == "image")
      result.push_back(path);
  result.sort(Qt::CaseInsensitive);
  if (result.isEmpty() && asset_.value("kind") == "image")
    result.push_back(asset_.value("path").toString());
  return result;
}
QString Desktop::selectedComparisonImage() const {
  const auto &selection = files_.selection();
  const QString path = asset_.value("path").toString();
  if (asset_.value("kind") != "image" || selection.size() != 2 || !selection.contains(path))
    return {};
  for (const auto &selected : selection) {
    if (selected != path) {
      const auto *entry = files_.at(files_.indexOf(selected));
      if (entry && !entry->directory && entry->kind == "image")
        return selected;
    }
  }
  return {};
}
QStringList Desktop::selectedModels() const {
  QStringList result;
  for (const auto &path : files_.selection())
    if (const auto k = kind(path); k == "model" || k == "animation" || k == "convert") result.push_back(path);
  result.sort(Qt::CaseInsensitive);
  if (result.isEmpty() && (asset_.value("kind") == "model" || asset_.value("kind") == "animation" || asset_.value("kind") == "convert"))
    result.push_back(asset_.value("path").toString());
  return result;
}
void Desktop::cancel(const QString &id) {
  for (auto &job : jobs_)
    if (QString::fromStdString(job.handle.snapshot().id.value) == id)
      job.handle.cancel();
  poll();
}
void Desktop::retry(const QString &id) {
  for (const auto &job : jobs_)
    if (QString::fromStdString(job.handle.snapshot().id.value) == id &&
        job.consumed) {
      const auto operation = job.operation, path = job.path;
      const auto idCopy = job.result->resourceId;
      if (operation == "scan")
        navigate(path);
      else if (operation == "inspect")
        openPath(path);
      else if (operation == "resource")
        validateResource(idCopy, path);
      else
        filter(query_, type_, sort_);
      return;
    }
}
void Desktop::copy(const QString &text) {
  QGuiApplication::clipboard()->setText(text);
}
void Desktop::reveal(const QString &input) {
  const auto archive = archives_.sourceFor(input);
  const auto path = archive.isEmpty() ? input : archive;
  if (path.isEmpty()) return;
#ifdef Q_OS_WIN
  revealTimer_.stop();
  revealTimer_.disconnect(this);
  const auto native = QDir::toNativeSeparators(QFileInfo(path).absoluteFilePath()).toStdWString();
  using Pidl = std::shared_ptr<std::remove_pointer_t<LPITEMIDLIST>>;
  const Pidl item(ILCreateFromPathW(native.c_str()), ILFree);
  if (item && SUCCEEDED(SHOpenFolderAndSelectItems(item.get(), 0, nullptr, 0))) {
    const Pidl parent(ILCloneFull(item.get()), ILFree);
    if (parent && ILRemoveLastID(parent.get())) {
      connect(&revealTimer_, &QTimer::timeout, this, [this, item, parent, attempts = 0]() mutable {
        if (selectInExplorerView(parent.get(), ILFindLastID(item.get())) || ++attempts >= 8) {
          revealTimer_.stop();
          revealTimer_.disconnect(this);
        }
      });
      revealTimer_.start(400);
    }
    return;
  }
#endif
  QDesktopServices::openUrl(
      QUrl::fromLocalFile(QFileInfo(path).absolutePath()));
}
void Desktop::clearAsset() {
  archives_.dismiss();
  ++assetRevision_;
  for (auto &j : jobs_)
    if ((j.operation == "inspect" || j.operation == "resource") && !j.consumed)
      j.handle.cancel();
  clearDisplayedAsset();
  refreshVideoPlaylist();
  emit changed();
}
void Desktop::clearDisplayedAsset() {
#ifdef FORMAVIEW_MODEL_UI
  static_cast<ModelSession *>(model_.get())->clear();
#endif
#ifdef FORMAVIEW_IMAGE_UI
  static_cast<ImageSession *>(image_.get())->clear();
#endif
  asset_.clear();
  resourceIssues_.clear();
  ++sessionRevision_;
}
void Desktop::dismissError() {
  error_.clear();
  emit changed();
}
QString Desktop::report() const {
  return QString::fromUtf8(
      QJsonDocument(
          QJsonObject{
              {"requested", requested()},
              {"error", error_},
              {"current", QJsonObject::fromVariantMap(asset_)},
              {"resources", QJsonArray::fromVariantList(resourceIssues_)},
              {"tasks", QJsonArray::fromVariantList(taskRows_)}})
          .toJson());
}
bool Desktop::reportMissingResource(quint64 session, const QString &id,
                                    const QString &expected) {
  if (session != sessionRevision_ || asset_.isEmpty() || id.isEmpty() ||
      resourceIssues_.size() >= 256)
    return false;
  for (const auto &value : resourceIssues_)
    if (value.toMap()["id"] == id)
      return false;
  resourceIssues_.append(QVariantMap{{"id", id},
                                     {"expected", expected},
                                     {"candidate", ""},
                                     {"resolved", ""},
                                     {"state", "missing"},
                                     {"detail", ""}});
  emit changed();
  return true;
}
void Desktop::validateResource(const QString &id, const QString &candidate) {
  for (auto &value : resourceIssues_) {
    auto issue = value.toMap();
    if (issue["state"] == "checking") {
      issue["state"] = "missing";
      value = issue;
    }
  }
  auto found = false;
  for (auto &value : resourceIssues_) {
    auto issue = value.toMap();
    if (issue["id"] == id) {
      issue["state"] = "checking";
      issue["candidate"] = localPath(candidate);
      issue["detail"] = "";
      value = issue;
      found = true;
    }
  }
  if (!found)
    return;
  emit changed();
  const auto path = localPath(candidate);
  start(
      "resource", path, ++resourceRevision_,
      [path](std::stop_token stop, Result &out) {
        if (stop.stop_requested())
          return failure(formaview::ErrorCode::Cancelled, "Cancelled");
        const auto info = QFileInfo(path);
        auto file = QFile(path);
        if (!info.isFile() || !file.open(QIODevice::ReadOnly)) {
          out.error = "Candidate is not a readable file";
          return failure(formaview::ErrorCode::Io, out.error);
        }
        file.read(4096);
        if (file.error() != QFileDevice::NoError) {
          out.error = file.errorString();
          return failure(formaview::ErrorCode::Io, out.error);
        }
        if (stop.stop_requested())
          return failure(formaview::ErrorCode::Cancelled, "Cancelled");
        out.asset = {{"bytes", info.size()},
                     {"modified", info.lastModified().toMSecsSinceEpoch()}};
        return formaview::TaskResult{};
      },
      -1, id);
}
void Desktop::applyResource(const QString &id) {
  for (auto &value : resourceIssues_) {
    auto issue = value.toMap();
    if (issue["id"] == id && issue["state"] == "checked") {
      // This is a session path override, not a decoded-format or compatibility
      // assertion.
      issue["resolved"] = issue["candidate"];
      issue["state"] = "mapped";
      value = issue;
      emit changed();
      return;
    }
  }
}
void Desktop::publish(Job &job) {
  const auto state = job.handle.snapshot().state;
  if (job.operation == "folders") {
    if (job.revision != folderRevision_)
      return;
    auto entries = QVariantList{};
    if (state == formaview::TaskState::Succeeded)
      for (const auto &entry : job.result->entries)
        entries.append(QVariantMap{{"name", entry.name}, {"path", entry.path}});
    folderMenu_["busy"] = false;
    folderMenu_["entries"] = entries;
    folderMenu_["error"] = job.result->error;
    emit folderMenuChanged();
    return;
  }
  const auto matching =
      (job.operation == "scan"     ? job.revision == directoryRevision_
       : job.operation == "filter" ? job.revision == filterRevision_
       : job.operation == "resource"
           ? (job.revision == resourceRevision_ &&
              job.result->assetRequestRevision == assetRevision_)
           : job.revision == assetRevision_);
  if (!matching)
    return;
  if (job.operation == "resource") {
    for (auto &value : resourceIssues_) {
      auto issue = value.toMap();
      if (issue["id"] == job.result->resourceId) {
        issue["state"] =
            state == formaview::TaskState::Succeeded ? "checked" : "missing";
        issue["detail"] = job.result->error;
        value = issue;
      }
    }
    emit changed();
    return;
  }
  if (job.operation == "scan")
    scanning_ = false;
  if (job.operation == "filter")
    filtering_ = false;
  if (state != formaview::TaskState::Succeeded) {
    if (state == formaview::TaskState::Failed) {
      errorTarget_ = job.path;
      error_ = job.result->error.isEmpty()
                   ? QString::fromStdString(
                         job.handle.snapshot().result->error->message)
                   : job.result->error;
    }
    emit changed();
    return;
  }
  if (job.operation == "scan") {
    const auto sameDirectory = directory_ == job.path;
    directory_ = job.path;
    source_ = std::make_shared<const std::vector<FileEntry>>(
        std::move(job.result->entries));
    refreshVideoPlaylist();
    if (!pendingFolderVisit_.isEmpty()) {
      updateFolderHistory(directory_, {});
      pendingFolderVisit_.clear();
    }
    if (!sameDirectory) {
      const auto view = views_.value(directory_);
      query_ = view.query;
      type_ = view.type;
      sort_ = view.sort;
      scroll_ = view.scroll;
      files_.replace({});
      files_.restoreSelection(view.selection);
      current_ = -1;
    }
    if (job.historyTarget >= 0)
      historyAt_ = job.historyTarget;
    else {
      while (history_.size() > historyAt_ + 1)
        history_.removeLast();
      if (history_.isEmpty() || history_.last() != directory_)
        history_.append(directory_);
      if (history_.size() > 50)
        history_.removeFirst();
      historyAt_ = static_cast<int>(history_.size()) - 1;
    }
    // A newer navigation can supersede this scan before its filter is submitted.
    filtering_ = true;
    ++filterRevision_;
    const auto scanRevision = job.revision;
    QMetaObject::invokeMethod(
        this,
        [this, scanRevision] {
          if (scanRevision == directoryRevision_)
            filter(query_, type_, sort_);
        },
        Qt::QueuedConnection);
  } else if (job.operation == "filter") {
    const auto current = files_.at(current_) ? files_.at(current_)->path
                                             : views_.value(directory_).current;
    files_.replace(std::move(job.result->entries));
    current_ = files_.indexOf(current);
    emit viewRestored();
  } else if (job.result->isDirectory) {
    const auto path = job.path;
    const auto revision = assetRevision_;
    const auto navigation = directoryRevision_;
    QMetaObject::invokeMethod(
        this,
        [this, path, revision, navigation] {
          if (revision == assetRevision_ && navigation == directoryRevision_)
            navigate(path);
        },
        Qt::QueuedConnection);
  } else {
    asset_ = job.result->asset;
    if (manualVideoPlaylist_ || asset_.value("kind") != QStringLiteral("video") ||
        QFileInfo(job.path).absolutePath() != videoDirectory_)
      refreshVideoPlaylist(true);
#ifdef FORMAVIEW_MODEL_UI
    // M07: standalone animation sources (PSA, animation-only FBX) preview in
    // the model workspace as skeleton documents.
    if (asset_["kind"] == "model" || asset_["kind"] == "animation" ||
        asset_["kind"] == "cache")
      static_cast<ModelSession *>(model_.get())->openScoped(job.path, archives_.resourceRoot(job.path));
    else
      static_cast<ModelSession *>(model_.get())->clear();
#endif
#ifdef FORMAVIEW_IMAGE_UI
    if (asset_["kind"] == "image")
      static_cast<ImageSession *>(image_.get())->open(job.path);
    else
      static_cast<ImageSession *>(image_.get())->clear();
#endif
    resourceIssues_.clear();
    ++sessionRevision_;
    const auto parent =
        QDir::fromNativeSeparators(QFileInfo(job.path).absolutePath());
    if (parent == directory_) {
      const int row = files_.indexOf(job.path);
      if (row >= 0) {
        current_ = row;
        if (!files_.selection().contains(job.path))
          files_.select(row, 0);
      }
    }
    const auto archive = archives_.sourceFor(job.path);
    if (!archive.isEmpty()) asset_["archive"] = archive;
    if (archive.isEmpty() && parent != directory_ &&
        job.result->navigationRevision == directoryRevision_) {
      const auto path = job.path;
      const auto revision = assetRevision_;
      const auto nav = directoryRevision_;
      QMetaObject::invokeMethod(
          this,
          [this, parent, path, revision, nav] {
            if (revision != assetRevision_ || nav != directoryRevision_)
              return;
            views_[parent].current = path;
            views_[parent].selection = {path};
            navigate(parent);
          },
          Qt::QueuedConnection);
    }
  }
  emit changed();
}
void Desktop::poll() {
  if (polling_) return;
  QScopedValueRollback guard(polling_, true);
  auto rows = QVariantList{};
  auto active = 0;
  const auto count = jobs_.size();
  for (std::size_t i = 0; i < count; ++i) {
    const auto snap = jobs_[i].handle.snapshot();
    const auto terminal = formaview::is_terminal(snap.state);
    if (terminal && !jobs_[i].consumed) {
      jobs_[i].consumed = true;
      // Publication can synchronously open the next asset and grow jobs_.
      auto completed = jobs_[i];
      publish(completed);
      std::vector<FileEntry>{}.swap(completed.result->entries);
    }
    const auto &job = jobs_[i];
    if (job.operation == "folders")
      continue;
    if (!terminal)
      ++active;
    const auto detail =
        snap.result && snap.result->error
            ? QString::fromStdString(snap.result->error->message)
            : QString{};
    rows.prepend(QVariantMap{{"id", QString::fromStdString(snap.id.value)},
                             {"operation", job.operation},
                             {"path", job.path},
                             {"state", stateName(snap.state)},
                             {"terminal", terminal},
                             {"detail", detail},
                             {"cancelRequested", snap.cancellation_requested}});
  }
  // Folder menus use the scheduler but have no entry in the task history.
  std::erase_if(jobs_, [](const auto &job) { return job.consumed && job.operation == "folders"; });
  while (rows.size() > 64) {
    const auto it = std::find_if(jobs_.begin(), jobs_.end(),
                                 [](const auto &j) { return j.consumed; });
    if (it == jobs_.end())
      break;
    const auto id = QString::fromStdString(it->handle.snapshot().id.value);
    rows.removeIf([&](const QVariant &row) { return row.toMap().value("id") == id; });
    jobs_.erase(it);
  }
  if (rows != taskRows_ || active != active_) {
    taskRows_ = std::move(rows);
    active_ = active;
    emit tasksChanged();
  }
}
