#include "image_session.hpp"
#include "image_preview_geometry.hpp"
#include "formaview/file_access.hpp"
#include "formaview/image_batch.hpp"
#include "formaview/image_path.hpp"
#include "formaview/image_preview.hpp"
#include "formaview/image_region_statistics.hpp"
#include "formaview/gif_decoder.hpp"
#include <QBuffer>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QImageReader>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <algorithm>
#include <cmath>
#include <deque>
#include <set>
#ifdef Q_OS_WIN
#include "image_file_stamp.hpp"
#endif

namespace {
using namespace formaview;
using namespace formaview::imaging;
QString text(const std::string &s) { return QString::fromStdString(s); }
#ifdef Q_OS_WIN
// Hold a read-only lease through cache validation and decoding. File timestamps
// may remain unchanged until an existing writer closes its handle.
struct ImageReadLease {
  HANDLE handle{INVALID_HANDLE_VALUE};
  explicit ImageReadLease(const QString &path) {
    const auto native = nativeImagePath(path.toStdWString());
    handle = CreateFileW(native.c_str(), GENERIC_READ,
                         FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
      const auto error = GetLastError();
      throw skeletal::Failure(ErrorCode::Io, error == ERROR_SHARING_VIOLATION
          ? "Cannot open stable image input; it may be in use by a writer"
          : "Cannot open image input (Windows error " + std::to_string(error) + ")");
    }
  }
  ~ImageReadLease() { CloseHandle(handle); }
  ImageReadLease(const ImageReadLease &) = delete;
  ImageReadLease &operator=(const ImageReadLease &) = delete;
};
#endif
// Last-write time alone can be restored by an editor or asset pipeline. Include
// file identity and NTFS change time, queried off the GUI thread, in cache
// keys.
QString fileStamp(const QString &path, std::stop_token stop) {
#ifdef Q_OS_WIN
  return host::imageFileStamp(path, stop);
#else
  const QFileInfo file(path);
  return QString::number(file.size()) + ':' +
         QString::number(file.lastModified().toMSecsSinceEpoch());
#endif
}
QString scalarName(ScalarType s) {
  switch (s) {
  case ScalarType::UInt8:
    return "uint8";
  case ScalarType::UInt16:
    return "uint16";
  case ScalarType::UInt32:
    return "uint32";
  case ScalarType::Int16:
    return "int16";
  case ScalarType::Int32:
    return "int32";
  case ScalarType::Half:
    return "half";
  case ScalarType::Float32:
    return "float";
  case ScalarType::Float64:
    return "double";
  }
  return {};
}
// Clip the neighbourhood to this data window, including when displaying tiled copies.
QRect sampleRect(int x, int y, int width, int height, int size) {
  const auto r = size / 2;
  const int left = std::max(0, x - r), top = std::max(0, y - r);
  return {left, top, x - left + 1 + std::min(r, width - x - 1),
                     y - top + 1 + std::min(r, height - y - 1)};
}

QString number(double v) {
  if (std::isnan(v))
    return "NaN";
  if (std::isinf(v))
    return v < 0 ? "-Inf" : "+Inf";
  if (v == 0 && std::signbit(v))
    return "-0";
  return QString::number(v, 'g', 17);
}
QVariantMap window(const ImageWindow &w) {
  return {{"x", static_cast<qlonglong>(w.x)},
          {"y", static_cast<qlonglong>(w.y)},
          {"width", static_cast<qulonglong>(w.width)},
          {"height", static_cast<qulonglong>(w.height)}};
}
SchedulerLimits limits() {
  SchedulerLimits l;
  l.workers = 1;
  // At most 4 logical task slots exist (load, single-flight sample, export,
  // cleanup); 16 leaves headroom for cancelling-but-still-running handoffs.
  l.queue_capacity = 16;
  l.foreground_queue_reserve = 0;
  l.foreground_worker_reserve = 0;
  l.capacity = {1, 1, 1536ULL * 1024 * 1024, 0};
  l.foreground_reserve = {0, 0, 0, 0};
  return l;
}

constexpr int maxGifFrames = 10000;
// Full-resolution export retains its independent admission policy.
constexpr quint64 maxGifCanvasPixels = 16ULL * 1024 * 1024;
constexpr quint64 maxGifDecodedPixels = 4ULL * 1024 * 1024 * 1024;

std::shared_ptr<ImagePixels> gifPixels(formaview::imaging::GifDecoder &reader, int &next,
                                      const QString &path, int wanted,
                                      quint64 revision,
                                      std::stop_token stop) {
  const int count = reader.imageCount();
  if (count < 1 || count > maxGifFrames)
    throw skeletal::Failure(ErrorCode::ResourceLimit,
                            "GIF frame count is invalid or exceeds 10,000");
  const auto size = reader.size();
  if (!size.isValid())
    throw skeletal::Failure(
        ErrorCode::ResourceLimit,
        "GIF dimensions or total decoded animation exceed the safety budget");
  wanted = std::clamp(wanted, 0, count - 1);
  QImage image;
  int delay = 100;
  for (; next <= wanted; ++next) {
    if (stop.stop_requested())
      throw skeletal::Failure(ErrorCode::Cancelled, "GIF seek cancelled");
    image = reader.read(stop);
    delay = std::max(10, reader.nextImageDelay());
  }
  image = image.convertToFormat(QImage::Format_RGBA8888);
  auto p = std::make_shared<ImagePixels>();
  p->path = path;
  p->revision = revision;
  p->previewFull = size;
  p->previewWindow = {0, 0, quint64(size.width()), quint64(size.height())};
  p->previewDisplayWindow = p->previewWindow;
  p->previewRegion = reader.region();
  p->source.data_window = {0, 0, static_cast<std::uint64_t>(image.width()),
                           static_cast<std::uint64_t>(image.height())};
  p->source.display_window = p->source.data_window;
  const auto pixels = static_cast<std::size_t>(image.width()) * image.height();
  p->rgba.resize(pixels * 4);
  static constexpr std::array names{"R", "G", "B", "A"};
  for (int c = 0; c < 4; ++c) {
    Buffer samples;
    samples.scalar = ScalarType::UInt8;
    samples.element_count = pixels;
    samples.bytes.resize(pixels);
    for (int y = 0; y < image.height(); ++y) {
      if (stop.stop_requested())
        throw skeletal::Failure(ErrorCode::Cancelled, "GIF preparation cancelled");
      const auto *row = image.constScanLine(y);
      for (int x = 0; x < image.width(); ++x) {
        const auto i = static_cast<std::size_t>(y) * image.width() + x;
        const auto value = row[x * 4 + c];
        samples.bytes[i] = static_cast<std::byte>(value);
        p->rgba[i * 4 + c] = value / 255.F;
      }
    }
    p->source.channels.push_back(
        {names[static_cast<std::size_t>(c)], std::move(samples),
         SampleEncoding::UNorm});
    p->mapping[static_cast<std::size_t>(c)] = c;
    p->channels.push_back(QVariantMap{{"name", names[c]},
                                      {"type", "uint8"},
                                      {"encoding", "UNorm"}});
  }
  p->info = {{"format", "GIF"},
             {"alpha", 2},
             {"containerAlpha", 2},
             {"meaning", static_cast<int>(ImageMeaning::Colour)},
             {"colourSpace", "sRGB"},
             {"mapping", QVariantList{"R", "G", "B", "A"}},
             {"frame", wanted},
             {"frameCount", count},
             {"frameDelay", delay},
             {"loopCount", reader.loopCount()},
             {"boundedPreview", true},
             {"dataWindow", window(p->previewWindow)},
             {"displayWindow", window(p->previewWindow)}};
  p->subresources.push_back(QVariantMap{
      {"index", 0}, {"width", size.width()}, {"height", size.height()}});
  p->bytes = p->rgba.size() * sizeof(float) + pixels * 4;
  return p;
}
} // namespace
struct ImageSession::Pending {
  formaview::TaskHandle task;
  std::shared_ptr<std::shared_ptr<const ImagePixels>> result;
  QString path;
  quint64 generation{};
  int index{};
  bool preserveDisplay{};
  bool preserveSample{};
};
struct ImageSession::SampleRequest {
  quint64 generation{};
  quint64 sequence{};
  QString path;
  QString sourceStamp;
  int index{};
  QRect rect;
  formaview::ImageWindow logical;
  double x{}, y{};
  int tileX{}, tileY{};
  int size{1};
  bool sameTarget(const SampleRequest &other) const {
    return generation == other.generation && path == other.path &&
           sourceStamp == other.sourceStamp && index == other.index &&
           rect == other.rect && logical.x == other.logical.x &&
           logical.y == other.logical.y &&
           logical.width == other.logical.width &&
           logical.height == other.logical.height && x == other.x &&
           y == other.y && tileX == other.tileX && tileY == other.tileY &&
           size == other.size;
  }
};
struct ImageSession::PendingSample {
  formaview::TaskHandle task;
  std::shared_ptr<std::shared_ptr<const ImagePixels>> result;
  SampleRequest request;
};
struct ImageSession::Cache {
  QString documentKey;
  std::shared_ptr<formaview::imaging::ImageDocument> document;
  QString gifKey;
  std::unique_ptr<formaview::imaging::GifDecoder> gifReader;
  int gifNext{};
  struct Entry {
    QString key;
    std::shared_ptr<const ImagePixels> pixels;
  };
  std::deque<Entry> entries;
  static std::size_t budget() {
    // Demand-filled cache, not a reservation. Limit smaller-memory machines
    // to 1/16 of physical RAM and cap the normal desktop budget at 512 MiB.
#ifdef Q_OS_WIN
    MEMORYSTATUSEX memory{};
    memory.dwLength = sizeof(memory);
    if (GlobalMemoryStatusEx(&memory))
      return std::clamp<std::size_t>(memory.ullTotalPhys / 16,
                                    128ULL * 1024 * 1024,
                                    512ULL * 1024 * 1024);
#endif
    return 256ULL * 1024 * 1024;
  }
  // Only the image worker accesses this cache.
  void insert(QString key, std::shared_ptr<const ImagePixels> p) {
    entries.push_front({std::move(key), std::move(p)});
    std::size_t bytes = document ? document->resident_bytes() : 0;
    for (const auto &e : entries)
      bytes += e.pixels->bytes;
    while (entries.size() > 1 &&
           (entries.size() > 32 || bytes > budget())) {
      bytes -= entries.back().pixels->bytes;
      entries.pop_back();
    }
  }
};
ImageSession::ImageSession(QObject *parent)
    : QObject(parent), scheduler_(limits()), cache_(std::make_shared<Cache>()) {
  display_ = {{"channel", -1},   {"exposure", 0.},
              {"colour", false}, {"srgb", false},
              {"alpha", 0},      {"composite", false},
              {"tiled", false},  {"displayWindow", false},
              {"background", 0}};
  connect(&timer_, &QTimer::timeout, this, &ImageSession::poll);
  timer_.setInterval(8);
  playbackTimer_.setSingleShot(true);
  connect(&playbackTimer_, &QTimer::timeout, this, [this] {
    if (!playing_ || !animated() || busy_)
      return;
    if (frame_ + 1 >= frameCount_) {
      const bool repeat = loopOverride_
                              ? loop_
                              : sourceLoopCount_ < 0 ||
                                    playbackWraps_ < sourceLoopCount_;
      if (!repeat) {
        playing_ = false;
        emit animationChanged();
        return;
      }
      ++playbackWraps_;
      seekFrame(0);
    } else {
      seekFrame(frame_ + 1);
    }
  });
}
ImageSession::~ImageSession() {
  timer_.stop();
  playbackTimer_.stop();
  for (const auto &job : pending_)
    job->task.cancel();
  if (activeSample_)
    activeSample_->task.cancel();
  queuedSample_.reset();
  if (exportTask_)
    exportTask_->cancel();
  if (cleanup_)
    cleanup_->cancel();
  scheduler_.shutdown();
}
void ImageSession::open(const QString &path, int index) {
  previewRegion_ = {};
  previewTarget_ = QSize(2048, 2048);
  cancelExport();
  playing_ = false;
  playbackTimer_.stop();
  playbackWraps_ = 0;
  loopOverride_ = false;
  load(path, index, {}, false, true);
}
void ImageSession::viewport(QRect region, QSize target) {
  if (!pixels_ || pixels_->previewFull.isEmpty() || busy_ || (animated() && playing_))
    return;
  region = region.intersected(QRect(QPoint(), pixels_->previewFull));
  target = target.boundedTo(QSize(2048, 2048)).expandedTo(QSize(1, 1));
  if (region.isEmpty() ||
      (region == previewRegion_ && target == previewTarget_))
    return;
  if (imagePreviewCovers(pixels_->previewRegion,
                        QSize(int(pixels_->source.data_window.width), int(pixels_->source.data_window.height)),
                        region, imagePreviewSize(pixels_->source,region,target,
                            region != QRect(QPoint(),pixels_->previewFull))))
    return;
  previewRegion_ = region;
  previewTarget_ = target;
  QStringList mapping;
  for (const auto &v : pixels_->info.value("mapping").toList())
    mapping.append(v.toString());
  load(pixels_->path, animated() ? frame_ : selected_, mapping, true);
}
void ImageSession::selectSubresource(int index) {
  if (pixels_ && index >= 0 && index < pixels_->subresources.size()) {
    previewRegion_ = {};
    previewTarget_ = QSize(2048, 2048);
    load(pixels_->path, index, {});
  }
}
void ImageSession::resourcePage(int offset) {
  if (!pixels_ || offset < 0 || offset >= subresourceCount())
    return;
  resourceOffset_ = offset;
  emit changed();
}
void ImageSession::mapChannels(const QStringList &names) {
  if (pixels_ && names.size() == 4) {
    previewRegion_ = {};
    load(pixels_->path, animated() ? frame_ : selected_, names);
  }
}
void ImageSession::selectLayer(const QString &name) {
  if (!pixels_ || !pixels_->info.value("layers").toStringList().contains(name))
    return;
  QStringList names;
  for (const auto *component : {"R", "G", "B", "A"}) {
    const auto candidate =
        name.isEmpty() ? QString(component) : name + '.' + component;
    const auto found = std::find_if(
        pixels_->source.channels.begin(), pixels_->source.channels.end(),
        [&](const auto &c) { return text(c.name) == candidate; });
    names.append(found == pixels_->source.channels.end() ? QString{}
                                                         : candidate);
  }
  const auto luminance = name.isEmpty() ? QString("Y") : name + ".Y";
  if (std::all_of(names.begin(), names.begin() + 3,
                  [](const auto &n) { return n.isEmpty(); })) {
    const bool hasY = std::any_of(
        pixels_->source.channels.begin(), pixels_->source.channels.end(),
        [&](const auto &c) { return text(c.name) == luminance; });
    if (hasY) {
      names[0] = names[1] = names[2] = luminance;
      mapChannels(names);
      return;
    }
    for (const auto &c : pixels_->source.channels) {
      const auto channel = text(c.name);
      const auto layer = channel.contains('.')
                             ? channel.left(channel.lastIndexOf('.'))
                             : QString{};
      if (layer == name && channel != names[3]) {
        names[0] = channel;
        break;
      }
    }
  }
  mapChannels(names);
}
namespace {
QVariantMap resourceDimensions(const QVariantList &resources, int selected) {
  QVariantMap result;
  const auto current = resources[selected].toMap();
  QStringList parents;
  for (const auto *dimension : {"part", "mip", "array", "face", "slice"}) {
    QVariantList values;
    std::map<int, std::pair<int, QVariantMap>> choices;
    for (const auto &entry : resources) {
      const auto subresource = entry.toMap();
      bool match = true;
      for (const auto &parent : parents)
        match &= subresource.value(parent) == current.value(parent);
      if (!match)
        continue;
      const auto value = subresource.value(dimension).toInt();
      int score = 0, weight = 16;
      for (const auto *child : {"part", "mip", "array", "face", "slice"}) {
        if (subresource.value(child) == current.value(child))
          score += weight;
        weight /= 2;
      }
      const auto found = choices.find(value);
      if (found == choices.end() || score > found->second.first)
        choices[value] = {score, subresource};
    }
    QVariantMap indices;
    for (const auto &[value, choice] : choices) {
      values.append(
          QVariantMap{{"value", value}, {"name", choice.second.value("name")}});
      indices[QString::number(value)] = choice.second.value("index");
    }
    result[dimension] = values;
    result[QString(dimension) + "Indices"] = indices;
    parents.append(dimension);
  }
  result["current"] = current;
  return result;
}
} // namespace
QVariantMap ImageSession::dimensions() const {
  return pixels_ ? pixels_->info.value("dimensions").toMap() : QVariantMap{};
}
void ImageSession::selectDimension(const QString &name, int value) {
  if (!pixels_ ||
      !QStringList{"part", "mip", "array", "face", "slice"}.contains(name))
    return;
  const auto indices = dimensions().value(name + "Indices").toMap();
  if (indices.contains(QString::number(value)))
    selectSubresource(indices.value(QString::number(value)).toInt());
}
void ImageSession::load(const QString &path, int index, QStringList mapping,
                        bool preserveSample, bool notifyAnimation) {
  QPointer<ImageSession> self(this);
  if (!preserveSample) {
    ++contentGeneration_;
    ++sampleSequence_;
    cancelPendingSamples();
  }
  for (const auto &job : pending_)
    job->task.cancel();
  std::erase_if(pending_, [](const auto &job) {
    return job->task.snapshot().result.has_value();
  });
  const auto generation = ++generation_;
  requested_ = path;
  busy_ = true;
  refining_ = preserveSample;
  error_.clear();
  if (!preserveSample) {
    pixel_.clear();
    sampleLocked_ = false;
  }
  auto result = std::make_shared<std::shared_ptr<const ImagePixels>>();
  auto request = TaskRequest{};
  request.priority = Priority::Foreground;
  request.resources = {1, 1, 1024ULL * 1024 * 1024, 0};
  const auto cache = cache_;
  request.work = [cache, path, index, mapping, result, region = previewRegion_,
                  target = previewTarget_, generation,
                  baseStamp = overview_ ? overview_->info.value("sourceStamp").toString() : QString{}](std::stop_token stop) mutable {
    try {
      const auto file = QFileInfo(path);
      if (!file.exists() || !file.isFile())
        throw skeletal::Failure(ErrorCode::Io, "Image file is unavailable");
      const auto requestedRegion = region;
      if (QFileInfo(path).suffix().compare("gif", Qt::CaseInsensitive) == 0) {
        const auto admission = ImageAdmission(true, stop);
#ifdef Q_OS_WIN
        const ImageReadLease lease(path);
#endif
        const auto stamp = fileStamp(path, stop);
        // A replaced file needs a fresh overview, never old overview + new detail.
        if (!region.isEmpty() && stamp != baseStamp)
          region = {};
        cache->document.reset();
        cache->documentKey.clear();
        const auto key = path + '\n' + stamp +
                         QString("/%1,%2,%3,%4/%5,%6")
                             .arg(region.x())
                             .arg(region.y())
                             .arg(region.width())
                             .arg(region.height())
                             .arg(target.width())
                             .arg(target.height());
        if (!cache->gifReader || cache->gifKey != key ||
            index < cache->gifNext) {
          cache->gifReader = std::make_unique<formaview::imaging::GifDecoder>(
              path, stop, region, target);
          cache->gifKey = key;
          cache->gifNext = 0;
        }
        std::shared_ptr<ImagePixels> gifResult;
        try {
          gifResult = gifPixels(*cache->gifReader, cache->gifNext, path, index, generation, stop);
        } catch (...) {
          cache->gifReader.reset();
          throw;
        }
        if (fileStamp(path, stop) != stamp)
          throw skeletal::Failure(ErrorCode::Io,
                                  "Image changed while being decoded; reopen it");
        gifResult->info["sourceStamp"] = stamp;
        *result = std::move(gifResult);
        return TaskResult{};
      }
      const auto makeKey = [&](const QString &currentStamp, const QRect &currentRegion) {
        return path + '\n' + currentStamp + '\n' + QString::number(index) + '\n' +
               QString("%1,%2,%3,%4,%5,%6\n")
                   .arg(currentRegion.x())
                   .arg(currentRegion.y())
                   .arg(currentRegion.width())
                   .arg(currentRegion.height())
                   .arg(target.width())
                   .arg(target.height()) +
               QString::fromUtf8(QJsonDocument(QJsonArray::fromStringList(mapping))
                                     .toJson(QJsonDocument::Compact));
      };
      const auto findCached = [&](const QString &cacheKey) {
        for (auto it = cache->entries.begin(); it != cache->entries.end(); ++it)
          if (it->key == cacheKey) {
            *result = it->pixels;
            std::rotate(cache->entries.begin(), it, std::next(it));
            return true;
          }
        return false;
      };
#ifdef Q_OS_WIN
      std::optional<ImageReadLease> lease;
      lease.emplace(path);
#endif
      auto stamp = fileStamp(path, stop);
      // A replaced file needs a fresh overview, never old overview + new detail.
      if (!region.isEmpty() && stamp != baseStamp)
        region = {};
      auto key = makeKey(stamp, region);
      if (findCached(key))
        return TaskResult{};
#ifdef Q_OS_WIN
      // Release the read-only file lease before waiting on the process-wide gate
      // so external writers are never blocked behind a queued batch decode.
      lease.reset();
#endif
      // A validated cache hit uses no decoder and must not queue behind a batch encode.
      const auto admission = ImageAdmission(true, stop);
#ifdef Q_OS_WIN
      lease.emplace(path);
#endif
      const auto currentStamp = fileStamp(path, stop);
      if (currentStamp != stamp) {
        stamp = currentStamp;
        region = (!requestedRegion.isEmpty() && stamp != baseStamp) ? QRect{} : requestedRegion;
        key = makeKey(stamp, region);
        if (findCached(key))
          return TaskResult{};
      }
      cache->gifReader.reset();
      cache->gifKey.clear();
      const auto documentKey = path + '\n' + stamp;
      auto opened = cache->documentKey == documentKey ? cache->document : nullptr;
      if (!opened) {
        opened = std::make_shared<ImageDocument>(
          ImageDocument::open(std::filesystem::path(path.toStdWString()),
                              {512ULL * 1024 * 1024, 512ULL * 1024 * 1024,
                               INT_MAX, 65536, 256, true},
                              stop));
        cache->document.reset();
        cache->documentKey.clear();
        if (opened->resident_bytes() <= Cache::budget()/4 &&
            opened->cache_preview_input(Cache::budget()/4,stop)) {
          cache->document = opened;
          cache->documentKey = documentKey;
        }
      }
      const auto &document = *opened;
      if (index < 0 || static_cast<std::size_t>(index) >=
                           document.description().subresources.size())
        throw skeletal::Failure(ErrorCode::InvalidArgument,
                                "Subresource index out of range");
      auto p = std::make_shared<ImagePixels>();
      const auto &original =
          document.description().subresources[static_cast<std::size_t>(index)];
      const QSize full(static_cast<int>(original.data_window.width),
                       static_cast<int>(original.data_window.height));
      auto roi = region.isEmpty() ? QRect(QPoint(), full)
                                  : region.intersected(QRect(QPoint(), full));
      if (document.description().source.identity.adapter == "libwebp") {
        roi.setLeft(roi.left() & ~1);
        roi.setTop(roi.top() & ~1);
      }
      const auto physical = imagePreviewSize(original,roi,target,roi != QRect(QPoint(),full));
      p->source = document.decode_preview(
          static_cast<std::size_t>(index),
          {quint64(roi.x()), quint64(roi.y()), quint64(roi.width()),
           quint64(roi.height()), quint64(physical.width()),
           quint64(physical.height())},
          stop);
      p->previewFull = full;
      p->previewRegion = roi;
      p->previewWindow = original.data_window;
      p->previewDisplayWindow = original.display_window;
      p->path = path;
      p->revision = generation;
      const auto &d = document.description();
      QVariantMap metadata;
      for (const auto &[k, v] : d.source.properties)
        if (!k.ends_with("icc_hex") && !k.ends_with("icc_base64") && !k.ends_with(".playback_delay_ms"))
          metadata.insert(text(k), text(v));
      const auto semantics = document.semantics(index);
      p->info = {
          {"sha256", text(d.source.identity.sha256)},
          {"dataWindow", window(original.data_window)},
          {"displayWindow", window(original.display_window)},
          {"boundedPreview", true},
          {"sourceStamp", stamp},
          {"alpha", static_cast<int>(semantics.alpha)},
          {"containerAlpha", static_cast<int>(d.alpha)},
          {"meaning", static_cast<int>(semantics.meaning)},
          {"colourSpace",
           semantics.colour_space ? text(*semantics.colour_space) : QString{}},
          {"iccProfileSha256", text(semantics.icc_profile_sha256)},
          {"metadata", metadata},
          {"block", p->source.block_encoding ? text(*p->source.block_encoding)
                                             : QString{}},
          {"format", file.suffix().toUpper()}};
      QString identity;
      for (const auto &entry : cache->entries)
        if (entry.pixels->path == path &&
            entry.pixels->info.value("sourceStamp") == stamp) {
          identity = entry.pixels->info.value("sha256").toString();
          break;
        }
      if (identity.isEmpty()) {
        QFile input(path);
        if (!input.open(QIODevice::ReadOnly))
          throw std::runtime_error("Cannot hash preview source");
        QCryptographicHash hash(QCryptographicHash::Sha256);
        while (!input.atEnd()) {
          preview_cancel(stop);
          const auto chunk = input.read(1024 * 1024);
          if (chunk.isEmpty())
            throw std::runtime_error("Short preview identity read");
          hash.addData(chunk);
        }
        identity = QString::fromLatin1(hash.result().toHex());
      }
      p->info["sha256"] = identity;
      const bool animatedWebp = d.source.identity.adapter == "libwebp" && d.source.properties.contains("frame_count");
      if (animatedWebp) {
        p->info["frame"] = index;
        p->info["frameCount"] = static_cast<int>(d.subresources.size());
        p->info["frameDelay"] = text(d.source.properties.at(original.part_name + ".playback_delay_ms")).toInt();
        const int plays = metadata.value("loop_count").toInt();
        p->info["loopCount"] = plays ? plays - 1 : -1; // session counts repeats after the first play
      }
      bool mips = false, arrays = false, faces = false, slices = false;
      for (std::size_t i = 0; i < (animatedWebp ? 1U : d.subresources.size()); ++i) {
        const auto &s = d.subresources[i];
        mips |= s.mip != 0;
        arrays |= s.array_layer != 0;
        faces |= s.cube_face != 0;
        slices |= s.depth_slice != 0;
        p->subresources.push_back(QVariantMap{
            {"index", static_cast<int>(i)},
            {"part", s.part},
            {"name", text(s.part_name)},
            {"mip", s.mip},
            {"array", s.array_layer},
            {"face", s.cube_face},
            {"slice", s.depth_slice},
            {"width", static_cast<qulonglong>(s.data_window.width)},
            {"height", static_cast<qulonglong>(s.data_window.height)}});
      }
      p->info["hasMips"] = mips;
      p->info["hasArrays"] = arrays;
      p->info["hasFaces"] = faces;
      p->info["hasSlices"] = slices;
      p->info["dimensions"] = resourceDimensions(p->subresources, animatedWebp ? 0 : index);
      QStringList defaults{"R", "G", "B", "A"};
      QStringList layers;
      QStringList channelNames;
      for (const auto &c : p->source.channels) {
        const auto name = text(c.name);
        channelNames.append(name);
        const auto layer =
            name.contains('.') ? name.left(name.lastIndexOf('.')) : QString{};
        if (!layers.contains(layer))
          layers.append(layer);
      }
      p->info["layers"] = layers;
      bool luminance = false;
      for (const auto &c : p->source.channels)
        if (c.name == "Y")
          luminance = true;
      if (luminance)
        defaults = {"Y", "Y", "Y", "A"};
      else if (!(channelNames.contains("R") && channelNames.contains("G") &&
                 channelNames.contains("B")))
        for (const auto &layer : layers) {
          const auto prefix = layer.isEmpty() ? QString{} : layer + '.';
          if (channelNames.contains(prefix + "R") &&
              channelNames.contains(prefix + "G") &&
              channelNames.contains(prefix + "B")) {
            defaults = {prefix + "R", prefix + "G", prefix + "B", prefix + "A"};
            break;
          }
        }
      const auto names = mapping.isEmpty() ? defaults : mapping;
      for (std::size_t c = 0; c < p->source.channels.size(); ++c) {
        const auto &channel = p->source.channels[c];
        p->bytes += channel.samples.bytes.size();
        p->channels.push_back(QVariantMap{
            {"name", text(channel.name)},
            {"type", scalarName(channel.samples.scalar)},
            {"encoding", channel.encoding == SampleEncoding::UNorm ? "UNorm"
                         : channel.encoding == SampleEncoding::SNorm
                             ? "SNorm"
                             : "Numeric"}});
        for (int n = 0; n < 4; ++n)
          if (text(channel.name) == names[n])
            p->mapping[static_cast<std::size_t>(n)] = static_cast<int>(c);
      }
      // A non-RGB image starts with its first real channel, never a fabricated
      // RGB view.
      if (std::all_of(p->mapping.begin(), p->mapping.end(),
                      [](int v) { return v < 0; }) &&
          !p->source.channels.empty()) {
        if (!mapping.isEmpty())
          throw skeletal::Failure(ErrorCode::InvalidArgument,
                                  "Map at least one existing source channel");
        p->mapping[0] = 0;
      }
      QVariantList mapped;
      for (int c : p->mapping)
        mapped.push_back(
            c >= 0 ? text(p->source.channels[static_cast<std::size_t>(c)].name)
                   : QString{});
      p->info.insert("mapping", mapped);
      p->bytes += p->source.encoded_blocks.size();
      p->bytes += static_cast<std::size_t>(
          QJsonDocument(QJsonObject::fromVariantMap(p->info))
              .toJson(QJsonDocument::Compact)
              .size());
      // QVariant/string containers also retain decoded metadata and indices.
      p->bytes += static_cast<std::size_t>(p->subresources.size()) * 512 +
                  static_cast<std::size_t>(p->channels.size()) * 256;
      p->prepareUpload(stop);
      if (stop.stop_requested())
        throw skeletal::Failure(ErrorCode::Cancelled,
                                "Image preparation cancelled");
      if (fileStamp(path, stop) != stamp)
        throw skeletal::Failure(ErrorCode::Io,
                                "Image changed while being decoded; reopen it");
      cache->insert(key, p);
      *result = std::move(p);
      return TaskResult{};
    } catch (const skeletal::Failure &e) {
      TaskResult r;
      r.error = e.error;
      return r;
    } catch (const std::exception &e) {
      TaskResult r;
      r.error = Error{ErrorCode::Io, e.what(), {}, true};
      return r;
    }
  };
  auto submitted = scheduler_.submit(std::move(request));
  if (!submitted.task) {
    busy_ = false;
    refining_ = false;
    error_ = text(submitted.error->message);
  } else {
    auto job = std::make_unique<Pending>();
    job->task = *submitted.task;
    job->result = std::move(result);
    job->path = path;
    job->generation = generation;
    job->index = index;
    job->preserveDisplay =
        pixels_ && pixels_->path == path &&
        (pixels_->info.contains("frameCount") || selected_ == index);
    job->preserveSample = preserveSample;
    pending_.push_back(std::move(job));
    timer_.start();
  }
  if (notifyAnimation) {
    emit animationChanged();
    if (!self)
      return;
  }
  emit changed();
  if (!self)
    return;
  emit pixelChanged();
}
struct ImageSession::PollSignals {
  bool display{};
  bool animation{};
  bool changed{};
  bool pixel{};
  bool exported{};
};
void ImageSession::poll() {
  if (polling_)
    return;
  QPointer<ImageSession> self(this);
  PollSignals emitFlags;
  {
    struct PollGuard {
      bool &flag;
      explicit PollGuard(bool &f) : flag(f) { flag = true; }
      ~PollGuard() { flag = false; }
    } guard(polling_);
    emitFlags = pollOnce();
  }
  // Release polling_ before Phase 3 so slots that spin nested event loops
  // (e.g. open() + wait) can still receive completions via timer_.
  if (emitFlags.display) {
    emit displayChanged();
    if (!self)
      return;
  }
  if (emitFlags.animation) {
    emit animationChanged();
    if (!self)
      return;
  }
  if (emitFlags.changed) {
    emit changed();
    if (!self)
      return;
  }
  if (emitFlags.pixel) {
    emit pixelChanged();
    if (!self)
      return;
  }
  if (emitFlags.exported) {
    emit exportChanged();
    if (!self)
      return;
  }
  if (pending_.empty() && !exportTask_ && !activeSample_ && !queuedSample_)
    timer_.stop();
}
ImageSession::PollSignals ImageSession::pollOnce() {
  // Phase 1: extract finished tasks before touching session state or emitting
  // any signal so reentrant slots can safely mutate pending_/sample/export state.
  struct CompletedPending {
    std::unique_ptr<Pending> job;
    formaview::TaskSnapshot state;
  };
  std::vector<CompletedPending> completedPending;
  if (!pending_.empty()) {
    std::vector<std::unique_ptr<Pending>> remaining;
    remaining.reserve(pending_.size());
    for (auto &job : pending_) {
      auto state = job->task.snapshot();
      if (state.result)
        completedPending.push_back({std::move(job), std::move(state)});
      else
        remaining.push_back(std::move(job));
    }
    pending_ = std::move(remaining);
  }
  std::unique_ptr<PendingSample> completedSample;
  std::optional<formaview::TaskSnapshot> completedSampleState;
  if (activeSample_) {
    auto state = activeSample_->task.snapshot();
    if (state.result) {
      completedSample = std::move(activeSample_);
      completedSampleState = std::move(state);
    }
  }
  bool exportUpdated = false;
  bool exportFinished = false;
  int nextExportProgress = exportProgress_;
  QString nextExportError;
  if (exportTask_) {
    if (exportProgressShared_) {
      const int progress =
          exportProgressShared_->load(std::memory_order_relaxed);
      if (progress != exportProgress_) {
        nextExportProgress = progress;
        exportUpdated = true;
      }
    }
    const auto state = exportTask_->snapshot();
    if (state.result) {
      // The worker may finish after the earlier progress sample (including
      // while exportChanged consumers run). Its terminal snapshot synchronizes
      // completion; publish the final count before releasing the shared state.
      if (exportProgressShared_)
        nextExportProgress =
            exportProgressShared_->load(std::memory_order_relaxed);
      nextExportError = state.result->error ? text(state.result->error->message)
                                            : QString{};
      exportTask_.reset();
      exportProgressShared_.reset();
      exportFinished = true;
      exportUpdated = true;
    }
  }

  // Phase 2: validate extracted results against the current generation/path/
  // sourceStamp and commit state without emitting signals yet.
  PollSignals emitFlags;

  for (auto &completed : completedPending) {
    const auto &job = completed.job;
    const auto &state = completed.state;
    if (job->generation != generation_ || job->path != requested_)
      continue;
    busy_ = false;
    refining_ = false;
    if (state.result->error) {
      if (job->preserveSample) {
        previewRegion_ = {};
        previewTarget_ = QSize(2048, 2048);
        if (sampleLocked_) {
          sampleLocked_ = false;
          emitFlags.pixel = true;
        }
      }
      error_ = text(state.result->error->message);
      playing_ = false;
      playbackTimer_.stop();
      emitFlags.animation = true;
      emitFlags.changed = true;
    } else if (job->result && *job->result && (*job->result)->path == job->path) {
      const auto previousPixels = pixels_;
      const auto loaded = *job->result;
      if (job->preserveSample && previousPixels &&
          (previousPixels->path != loaded->path ||
           previousPixels->info.value("sourceStamp") !=
               loaded->info.value("sourceStamp"))) {
        ++contentGeneration_;
        ++sampleSequence_;
        cancelPendingSamples();
        previewRegion_ = {};
        previewTarget_ = QSize(2048, 2048);
        pixel_.clear();
        sampleLocked_ = false;
        emitFlags.pixel = true;
      }
      pixels_ = loaded;
      if ((pixels_->previewFull.isEmpty() ||
           pixels_->previewRegion == QRect(QPoint(), pixels_->previewFull)) &&
          (!job->preserveSample || !overview_ ||
           overview_->path != pixels_->path ||
           pixels_->info.value("sourceStamp") !=
               overview_->info.value("sourceStamp") ||
           pixels_->source.data_window.width >
               overview_->source.data_window.width))
        overview_ = pixels_;
      const bool hasFrames = pixels_->info.contains("frameCount");
      selected_ = hasFrames ? 0 : job->index;
      frame_ = hasFrames ? pixels_->info.value("frame").toInt() : 0;
      frameCount_ = hasFrames ? pixels_->info.value("frameCount").toInt() : 1;
      frameDelay_ = hasFrames ? pixels_->info.value("frameDelay").toInt() : 100;
      sourceLoopCount_ =
          hasFrames ? pixels_->info.value("loopCount").toInt() : 1;
      resourceOffset_ = (selected_ / 100) * 100;
      const auto &m = pixels_->mapping;
      const auto oldChannel = display_["channel"].toInt();
      const bool validChannel =
          oldChannel < 0 ? m[0] >= 0 && m[1] >= 0 && m[2] >= 0
                         : oldChannel < 4 &&
                               m[static_cast<std::size_t>(oldChannel)] >= 0;
      if (!job->preserveDisplay || !validChannel)
        display_["channel"] =
            m[0] >= 0 && m[1] >= 0 && m[2] >= 0
                ? -1
                : static_cast<int>(
                      std::find_if(m.begin(), m.end(),
                                   [](int v) { return v >= 0; }) -
                      m.begin());
      if (!job->preserveDisplay) {
        display_["alpha"] = pixels_->info["alpha"];
        display_["composite"] =
            m[3] >= 0 && pixels_->info["alpha"].toInt() >= 2;
        display_["colour"] = pixels_->info["meaning"].toInt() ==
                             static_cast<int>(ImageMeaning::Colour);
        display_["srgb"] = pixels_->info["colourSpace"].toString().contains(
            "linear", Qt::CaseInsensitive);
        display_["exposure"] = 0.;
      }
      if (!animated())
        playing_ = false;
      if (playing_ && animated())
        playbackTimer_.start(std::max(10, frameDelay_));
      else
        playbackTimer_.stop();
      emitFlags.display = true;
      emitFlags.animation = true;
      emitFlags.changed = true;
    } else {
      if (job->preserveSample) {
        previewRegion_ = {};
        previewTarget_ = QSize(2048, 2048);
        if (sampleLocked_) {
          sampleLocked_ = false;
          emitFlags.pixel = true;
        }
      }
      error_ = QStringLiteral("Image decoding returned no pixels");
      playing_ = false;
      playbackTimer_.stop();
      emitFlags.animation = true;
      emitFlags.changed = true;
    }
  }
  completedPending.clear();

  const auto sampleMatchesCurrent = [&](const SampleRequest &req) {
    return req.generation == contentGeneration_ &&
           req.sequence == sampleSequence_ && req.size == sampleSize_ &&
           pixels_ && !busy() && error_.isEmpty() && req.path == pixels_->path &&
           req.sourceStamp == pixels_->info.value("sourceStamp").toString() &&
           req.index == (animated() ? frame_ : selected_);
  };
  if (completedSample) {
    const auto &req = completedSample->request;
    if (!queuedSample_ && sampleMatchesCurrent(req)) {
      if (!completedSampleState->result->error && completedSample->result &&
          *completedSample->result) {
        applySample(req.x, req.y, req.tileX, req.tileY,
                    *completedSample->result);
        emitFlags.pixel = true;
      } else if (sampleLocked_) {
        sampleLocked_ = false;
        emitFlags.pixel = true;
      }
    }
    completedSample.reset();
    completedSampleState.reset();
  }
  if (!activeSample_ && queuedSample_) {
    const auto nextReq = *queuedSample_;
    queuedSample_.reset();
    if (sampleMatchesCurrent(nextReq)) {
      if (!submitSample(nextReq) && sampleLocked_) {
        sampleLocked_ = false;
        emitFlags.pixel = true;
      }
    }
  }

  if (exportUpdated) {
    exportProgress_ = nextExportProgress;
    if (exportFinished) {
      exporting_ = false;
      exportError_ = nextExportError;
    }
    emitFlags.exported = true;
  }

  return emitFlags;
}
void ImageSession::clear() {
  QPointer<ImageSession> self(this);
  ++contentGeneration_;
  ++sampleSequence_;
  cancelPendingSamples();
  cancelExport();
  ++generation_;
  for (const auto &job : pending_)
    job->task.cancel();
  std::erase_if(pending_, [](const auto &job) {
    return job->task.snapshot().result.has_value();
  });
  previewRegion_ = {};
  previewTarget_ = QSize(2048, 2048);
  pixels_.reset();
  overview_.reset();
  busy_ = false;
  refining_ = false;
  error_.clear();
  requested_.clear();
  pixel_.clear();
  sampleLocked_ = false;
  playing_ = false;
  playbackTimer_.stop();
  frame_ = 0;
  frameCount_ = 1;
  frameDelay_ = 100;
  sourceLoopCount_ = 1;
  playbackWraps_ = 0;
  loopOverride_ = false;
  // FIFO worker cleanup releases cached CPU storage without blocking the UI.
  TaskRequest r;
  r.priority = Priority::Foreground;
  const auto cache = cache_;
  r.work = [cache](std::stop_token) {
    cache->entries.clear();
    cache->document.reset();
    cache->documentKey.clear();
    cache->gifReader.reset();
    cache->gifKey.clear();
    return TaskResult{};
  };
  if (cleanup_)
    cleanup_->cancel();
  cleanup_ = scheduler_.submit(std::move(r)).task;
  if (pending_.empty() && !exportTask_ && !activeSample_ && !queuedSample_)
    timer_.stop();
  emit changed();
  if (!self)
    return;
  emit pixelChanged();
  if (!self)
    return;
  emit animationChanged();
}
void ImageSession::setting(const QString &name, const QVariant &v) {
  if (!display_.contains(name))
    return;
  if (name == "channel") {
    const int c = v.toInt();
    if (!pixels_ || c < -1 || c > 3)
      return;
    if (c == -1 && (pixels_->mapping[0] < 0 || pixels_->mapping[1] < 0 ||
                    pixels_->mapping[2] < 0))
      return;
    if (c >= 0 && pixels_->mapping[static_cast<std::size_t>(c)] < 0)
      return;
  } else if (name == "exposure") {
    if (!std::isfinite(v.toDouble()) || std::abs(v.toDouble()) > 32)
      return;
  } else if ((name == "alpha" || name == "background") &&
             (v.toInt() < 0 || v.toInt() > 3))
    return;
  if (display_[name] == v)
    return;
  QPointer<ImageSession> self(this);
  display_[name] = v;
  emit displayChanged();
  if (!self)
    return;
  if (pixel_.value("valid").toBool())
    sample(pixel_["x"].toDouble(), pixel_["y"].toDouble(),
           pixel_["tileX"].toInt(), pixel_["tileY"].toInt());
}
bool ImageSession::hasPendingSample() const {
  return (activeSample_ &&
          activeSample_->request.generation == contentGeneration_ &&
          activeSample_->request.sequence == sampleSequence_) ||
         (queuedSample_ && queuedSample_->generation == contentGeneration_ &&
          queuedSample_->sequence == sampleSequence_);
}
void ImageSession::cancelPendingSamples() {
  queuedSample_.reset();
  if (activeSample_) {
    activeSample_->task.cancel();
    if (activeSample_->task.snapshot().result)
      activeSample_.reset();
  }
}
bool ImageSession::submitSample(const SampleRequest &req) {
  auto result = std::make_shared<std::shared_ptr<const ImagePixels>>();
  TaskRequest taskRequest;
  taskRequest.priority = Priority::Foreground;
  const auto cache = cache_;
  taskRequest.work = [cache, path = req.path, index = req.index, rect = req.rect,
                      logical = req.logical, expected = req.sourceStamp,
                      result](std::stop_token stop) {
    TaskResult r;
    try {
      const auto admission = ImageAdmission(true, stop);
#ifdef Q_OS_WIN
      const ImageReadLease lease(path);
#endif
      if (fileStamp(path, stop) != expected)
        throw skeletal::Failure(ErrorCode::InputChanged,
                                "Image changed; reopen it before sampling");
      std::shared_ptr<ImagePixels> p;
      if (QFileInfo(path).suffix().compare("gif", Qt::CaseInsensitive) == 0) {
        formaview::imaging::GifDecoder reader(path, stop, rect, rect.size());
        int next = 0;
        p = gifPixels(reader, next, path, index, 0, stop);
      } else {
        const auto documentKey = path + '\n' + expected;
        auto opened = cache->documentKey == documentKey ? cache->document : nullptr;
        if (!opened) {
          opened = std::make_shared<ImageDocument>(
              ImageDocument::open(std::filesystem::path(path.toStdWString()),
                                  {512ULL * 1024 * 1024, 512ULL * 1024 * 1024,
                                   INT_MAX, 65536, 256, true},
                                  stop));
          if (opened->resident_bytes() <= Cache::budget() / 4 &&
              opened->cache_preview_input(Cache::budget() / 4, stop)) {
            cache->document = opened;
            cache->documentKey = documentKey;
          }
        }
        p = std::make_shared<ImagePixels>();
        p->source = opened->decode_preview(
            static_cast<std::size_t>(index),
            {quint64(rect.x()), quint64(rect.y()), quint64(rect.width()),
             quint64(rect.height()), quint64(rect.width()),
             quint64(rect.height())},
            stop);
      }
      p->source.data_window.x = logical.x + rect.x();
      p->source.data_window.y = logical.y + rect.y();
      if (fileStamp(path, stop) != expected)
        throw skeletal::Failure(ErrorCode::InputChanged,
                                "Image changed during sampling");
      *result = std::move(p);
    } catch (const skeletal::Failure &e) {
      r.error = e.error;
    } catch (const std::exception &e) {
      r.error = Error{ErrorCode::Io, e.what(), {}, true};
    }
    return r;
  };
  auto submitted = scheduler_.submit(std::move(taskRequest));
  if (!submitted.task)
    return false;
  activeSample_ = std::make_unique<PendingSample>(
      PendingSample{*submitted.task, std::move(result), req});
  timer_.start();
  return true;
}
void ImageSession::setSamplePinned(bool pinned) {
  pinned = pinned && !busy() &&
           (pixel_.value("valid").toBool() || hasPendingSample());
  if (sampleLocked_ == pinned)
    return;
  sampleLocked_ = pinned;
  emit pixelChanged();
}
void ImageSession::setSampleSize(int size) {
  if (size == sampleSize_ || (size != 1 && size != 3 && size != 5))
    return;
  QPointer<ImageSession> self(this);
  const auto gen = contentGeneration_;
  const auto seq = sampleSequence_;
  const bool hadPending = !busy() && hasPendingSample();
  double x = pixel_.value("x").toDouble();
  double y = pixel_.value("y").toDouble();
  int tileX = pixel_.value("tileX").toInt();
  int tileY = pixel_.value("tileY").toInt();
  const bool hadValid = pixel_.value("valid").toBool();
  if (queuedSample_ && queuedSample_->generation == contentGeneration_ &&
      queuedSample_->sequence == sampleSequence_) {
    x = queuedSample_->x;
    y = queuedSample_->y;
    tileX = queuedSample_->tileX;
    tileY = queuedSample_->tileY;
  } else if (activeSample_ &&
             activeSample_->request.generation == contentGeneration_ &&
             activeSample_->request.sequence == sampleSequence_) {
    x = activeSample_->request.x;
    y = activeSample_->request.y;
    tileX = activeSample_->request.tileX;
    tileY = activeSample_->request.tileY;
  }
  sampleSize_ = size;
  emit sampleSizeChanged();
  if (!self || contentGeneration_ != gen || sampleSequence_ != seq)
    return;
  if (hadValid || hadPending)
    sample(x, y, tileX, tileY);
}

void ImageSession::sample(double x, double y, int tileX, int tileY) {
  if (!pixels_ || busy() || !error_.isEmpty() || !std::isfinite(x) ||
      !std::isfinite(y)) {
    pixel_ = {{"valid", false},
              {"x", x},
              {"y", y},
              {"tileX", tileX},
              {"tileY", tileY}};
    ++sampleSequence_;
    cancelPendingSamples();
    sampleLocked_ = false;
    emit pixelChanged();
    return;
  }
  if (!pixels_->previewFull.isEmpty() &&
      (pixels_->previewRegion != QRect(QPoint(), pixels_->previewFull) ||
       pixels_->source.data_window.width !=
           quint64(pixels_->previewFull.width()) ||
       pixels_->source.data_window.height !=
           quint64(pixels_->previewFull.height()))) {
    const auto logical = pixels_->logicalWindow();
    const auto localX = x - logical.x, localY = y - logical.y;
    if (localX < 0 || localY < 0 || localX >= pixels_->previewFull.width() ||
        localY >= pixels_->previewFull.height()) {
      pixel_ = {{"valid", false},
                {"x", x},
                {"y", y},
                {"tileX", tileX},
                {"tileY", tileY}};
      ++sampleSequence_;
      cancelPendingSamples();
      sampleLocked_ = false;
      emit pixelChanged();
      return;
    }
    const auto rect = sampleRect(int(localX), int(localY),
                                 pixels_->previewFull.width(),
                                 pixels_->previewFull.height(), sampleSize_);
    SampleRequest req;
    req.generation = contentGeneration_;
    req.path = pixels_->path;
    req.sourceStamp = pixels_->info.value("sourceStamp").toString();
    req.index = animated() ? frame_ : selected_;
    req.rect = rect;
    req.logical = logical;
    req.x = x;
    req.y = y;
    req.tileX = tileX;
    req.tileY = tileY;
    req.size = sampleSize_;
    if (activeSample_ && !queuedSample_ &&
        activeSample_->request.sameTarget(req) &&
        activeSample_->request.sequence == sampleSequence_ &&
        !activeSample_->task.snapshot().cancellation_requested) {
      timer_.start();
      return;
    }
    pixel_ = {{"valid", false},
              {"x", x},
              {"y", y},
              {"tileX", tileX},
              {"tileY", tileY}};
    req.sequence = ++sampleSequence_;
    cancelPendingSamples();
    if (!activeSample_) {
      if (!submitSample(req))
        sampleLocked_ = false;
    } else {
      // Keep at most one active sample task in the scheduler; rapid pointer
      // movement coalesces onto the single latest queued request.
      queuedSample_ = std::make_unique<SampleRequest>(std::move(req));
      timer_.start();
    }
    emit pixelChanged();
    return;
  }
  ++sampleSequence_;
  cancelPendingSamples();
  applySample(x, y, tileX, tileY, pixels_);
  emit pixelChanged();
}
void ImageSession::applySample(
    double x, double y, int tileX, int tileY,
    const std::shared_ptr<const ImagePixels> &sourcePixels) {
  pixel_ = {
      {"valid", false}, {"x", x}, {"y", y}, {"tileX", tileX}, {"tileY", tileY}};
  if (!pixels_ || !sourcePixels) {
    sampleLocked_ = false;
    return;
  }
  const auto &s = sourcePixels->source;
  const auto logical =
      sourcePixels == pixels_ ? pixels_->logicalWindow() : s.data_window;
  const auto px = std::floor(x) - static_cast<double>(logical.x),
             py = std::floor(y) - static_cast<double>(logical.y);
  if (px < 0 || py < 0 || px >= s.data_window.width ||
      py >= s.data_window.height) {
    sampleLocked_ = false;
    return;
  }
  const auto i = static_cast<std::size_t>(py) * s.data_window.width +
                 static_cast<std::size_t>(px);
  QVariantList rows;
  for (const auto &c : s.channels)
    rows.push_back(
        QVariantMap{{"name", text(c.name)},
                    {"type", scalarName(c.samples.scalar)},
                    {"source", number(value(c, i))},
                    {"interpreted", number(interpreted_value(c, i))}});
  if (sampleSize_ > 1) {
    const auto rect = sampleRect(int(px), int(py), int(s.data_window.width),
                                 int(s.data_window.height), sampleSize_);
    QVariantList channels;
    for (const auto &channel : s.channels) {
      auto stats =
          channel_region_statistics(channel, s.data_window.width, rect.x(),
                                    rect.y(), rect.width(), rect.height())
              .toVariantMap();
      stats["name"] = text(channel.name);
      channels.append(stats);
    }
    pixel_["region"] = QVariantMap{{"x", qint64(logical.x + rect.x())},
                                   {"y", qint64(logical.y + rect.y())},
                                   {"width", rect.width()},
                                   {"height", rect.height()},
                                   {"requestedSize", sampleSize_},
                                   {"channels", channels}};
  }
  std::array<double, 4> v{0, 0, 0, 1};
  for (std::size_t c = 0; c < 4; ++c) {
    const int mapped = pixels_->mapping[c];
    if (mapped >= 0 && static_cast<std::size_t>(mapped) < s.channels.size())
      v[c] = interpreted_value(s.channels[static_cast<std::size_t>(mapped)], i);
  }
  const auto channel = display_["channel"].toInt();
  if (channel >= 0)
    v = {v[static_cast<std::size_t>(channel)],
         v[static_cast<std::size_t>(channel)],
         v[static_cast<std::size_t>(channel)], 1};
  else
    for (std::size_t c = 0; c < 3; ++c) {
      if (display_["alpha"].toInt() == 3 && v[3] != 0)
        v[c] /= v[3];
      if (display_["colour"].toBool()) {
        v[c] *= std::exp2(display_["exposure"].toDouble());
        if (display_["srgb"].toBool())
          v[c] = v[c] <= .0031308 ? 12.92 * v[c]
                                  : 1.055 * std::pow(v[c], 1. / 2.4) - .055;
      }
    }
  QVariantList derived;
  for (double n : v)
    derived.push_back(number(n));
  pixel_["valid"] = true;
  pixel_["source"] = rows;
  pixel_["display"] = derived;
}
QString ImageSession::pixelReport() const {
  auto report = pixel_;
  report["path"] = path();
  report["sha256"] = info().value("sha256");
  report["subresource"] = animated() ? frame_ : selected_;
  report["mapping"] = info().value("mapping");
  report["displayOptions"] = display_;
  return QString::fromUtf8(QJsonDocument(QJsonObject::fromVariantMap(report))
                               .toJson(QJsonDocument::Indented));
}

void ImageSession::seekFrame(int frame) {
  if (!animated() || path().isEmpty() || requested_ != path())
    return;
  // Every frame starts with its own complete canvas; paused frames may then
  // refine a region without mixing in an overview from another frame.
  previewRegion_ = {};
  previewTarget_ = QSize(2048, 2048);
  load(path(), std::clamp(frame, 0, frameCount_ - 1), pixels_->info.value("mapping").toStringList());
}

void ImageSession::stepFrame(int frames) {
  if (!animated() || frames == 0 || !pixels_)
    return;
  QPointer<ImageSession> self(this);
  const auto from =
      busy_ && !pending_.empty() && pending_.back()->generation == generation_
          ? pending_.back()->index
          : frame_;
  const int target = static_cast<int>(
      std::clamp<qint64>(qint64(from) + frames, 0, frameCount_ - 1));
  const auto gen = generation_;
  const auto contentGen = contentGeneration_;
  playing_ = false;
  playbackTimer_.stop();
  emit animationChanged();
  if (!self || generation_ != gen || contentGeneration_ != contentGen ||
      !animated() || !pixels_)
    return;
  seekFrame(target);
}

void ImageSession::togglePlay() {
  if (!animated())
    return;
  QPointer<ImageSession> self(this);
  playing_ = !playing_;
  if (playing_) {
    if (frame_ + 1 >= frameCount_) {
      playbackWraps_ = 0;
      seekFrame(0);
      if (!self)
        return;
    } else {
      playbackTimer_.start(std::max(10, frameDelay_));
    }
  } else {
    playbackTimer_.stop();
  }
  emit animationChanged();
}

void ImageSession::setLoop(bool loop) {
  if (loopOverride_ && loop_ == loop)
    return;
  loopOverride_ = true;
  loop_ = loop;
  playbackWraps_ = 0;
  emit animationChanged();
}

void ImageSession::exportFrames(const QString &directory,
                                const QString &prefix,
                                const QString &conflict) {
  if (!animated() || exporting_ ||
      !QStringList{"skip", "rename", "overwrite"}.contains(conflict))
    return;
  const auto cleanPrefix = prefix.trimmed();
  if (cleanPrefix.isEmpty() || cleanPrefix.contains('/') ||
      cleanPrefix.contains('\\') || cleanPrefix.contains(':') || directory.trimmed().isEmpty()) {
    exportError_ = "Enter a file-name prefix without path separators";
    emit exportChanged();
    return;
  }
  const auto source = path();
  const auto count = frameCount_;
  const auto isGif = info().value("format") == "GIF";
  const auto stamp = info().value("sourceStamp").toString();
  const auto output = QDir::cleanPath(directory);
  exportProgress_ = 0;
  exportError_.clear();
  exporting_ = true;
  exportProgressShared_ = std::make_shared<std::atomic_int>(0);
  const auto progress = exportProgressShared_;
  TaskRequest request;
  request.priority = Priority::Foreground;
  request.resources = {1, 1, 512ULL * 1024 * 1024, 0};
  request.work = [source, stamp, isGif, output, cleanPrefix, conflict, count,
                  progress](std::stop_token stop) {
    try {
      QDir folder(output);
      if (!folder.exists() && !QDir().mkpath(output))
        throw skeletal::Failure(ErrorCode::Io,
                                "Cannot create the animation frame output folder");
      AccessScope scope;
      scope.input_roots = {std::filesystem::path(QFileInfo(source).absolutePath().toStdWString())};
      scope.output_roots = {std::filesystem::path(folder.absolutePath().toStdWString())};
      scope.allow_overwrite = conflict == "overwrite";
      const ImageAdmission admission(true, stop);
      const auto sourcePath = std::filesystem::path(source.toStdWString());
      const auto input = InputIdentityLease::open(scope, sourcePath, stop);
      if (stamp != fileStamp(source, stop))
        throw skeletal::Failure(ErrorCode::Io, "Source animation changed; reopen it before exporting");
      const auto policy = conflict == "overwrite" ? ConflictPolicy::Overwrite
                          : conflict == "rename" ? ConflictPolicy::Rename
                                                   : ConflictPolicy::Skip;
      std::optional<formaview::imaging::GifDecoder> gif;
      std::optional<ImageDocument> webp;
      if (isGif) {
        gif.emplace(source, stop, QRect{}, QSize{}, false);
        const auto size = gif->size();
        if (!size.isValid() || gif->imageCount() != count || count > maxGifFrames ||
            size.width() > 16384 || size.height() > 16384 ||
            static_cast<quint64>(size.width()) * size.height() > maxGifCanvasPixels ||
            static_cast<quint64>(size.width()) * size.height() * count > maxGifDecodedPixels)
          throw skeletal::Failure(ErrorCode::ResourceLimit, "GIF exceeds the animation safety budget");
      } else {
        webp.emplace(ImageDocument::open(sourcePath, {}, stop));
        const auto &description = webp->description();
        if (description.source.identity.adapter != "libwebp" ||
            !description.source.properties.contains("frame_count") ||
            description.subresources.size() != static_cast<std::size_t>(count))
          throw skeletal::Failure(ErrorCode::InvalidArgument, "Expected an animated WebP");
      }
      const int digits =
          std::max(4, static_cast<int>(QString::number(count - 1).size()));
      for (int i = 0; i < count; ++i) {
        if (stop.stop_requested())
          throw skeletal::Failure(ErrorCode::Cancelled,
                                  "Animation frame export cancelled");
        const auto image = gif ? gif->read(stop) : QImage{};
        const QString destination = folder.filePath(
            cleanPrefix + QString::number(i).rightJustified(digits, '0') +
            ".png");
        const auto allocated = allocate_output(scope, std::filesystem::path(destination.toStdWString()),
                                                input.snapshot(), policy, {}, stop);
        if (allocated.exists && policy == ConflictPolicy::Skip) {
          progress->store(i + 1, std::memory_order_relaxed);
          continue;
        }
        OutputTransaction transaction(scope, allocated.path, input.snapshot(), policy);
        if (webp) {
          transaction.write(encode_frame_png(*webp, i, {}, stop), stop);
        } else {
          QByteArray encoded;
          QBuffer buffer(&encoded);
          if (!buffer.open(QIODevice::WriteOnly) || !image.save(&buffer, "PNG"))
            throw skeletal::Failure(ErrorCode::Io, "Cannot encode GIF frame PNG: " + destination.toStdString());
          transaction.write(std::as_bytes(std::span(encoded.constData(), encoded.size())), stop);
        }
        (void)transaction.commit(stop);
        progress->store(i + 1, std::memory_order_relaxed);
      }
      return TaskResult{};
    } catch (const skeletal::Failure &e) {
      TaskResult result;
      result.error = e.error;
      return result;
    } catch (const std::exception &e) {
      TaskResult result;
      result.error = Error{ErrorCode::Io, e.what(), {}, true};
      return result;
    }
  };
  auto submitted = scheduler_.submit(std::move(request));
  if (!submitted.task) {
    exporting_ = false;
    exportError_ = text(submitted.error->message);
    exportProgressShared_.reset();
    emit exportChanged();
    return;
  }
  exportTask_ = *submitted.task;
  timer_.start();
  emit exportChanged();
}

void ImageSession::exportCrop(const QString &destination, QRect rectangle) {
  if (exporting_)
    return;
  if (!pixels_ || busy() || !error_.isEmpty() || playing_ ||
      !rectangle.isValid() || !QRect(QPoint(), pixels_->previewFull).contains(rectangle)) {
    exportError_ = tr("Choose a rectangle within the current texture");
    emit exportChanged();
    return;
  }
  const auto source = path();
  const auto stamp = pixels_->info.value("sourceStamp").toString();
  const int entry = animated() ? frame_ : selected_;
  const auto extension = QFileInfo(destination).suffix().toLower();
  if (extension != "png" && extension != "tif" && extension != "tiff" &&
      extension != "exr" && extension != "dds") {
    exportError_ = tr("Choose a PNG, DDS, TIFF or EXR destination");
    emit exportChanged();
    return;
  }
  const auto target = extension == "png" ? ImageTarget::Png :
                      extension == "exr" ? ImageTarget::Exr :
                      extension == "dds" ? ImageTarget::Dds : ImageTarget::Tiff;
  TaskRequest request;
  request.priority = Priority::Foreground;
  request.resources = {1, 1, 512ULL * 1024 * 1024, 0};
  request.work = [source, stamp, destination, rectangle, entry, target](std::stop_token stop) {
    TaskResult result;
    try {
      const ImageAdmission admission(true, stop);
      AccessScope scope;
      const std::filesystem::path input(source.toStdWString()), output(destination.toStdWString());
      scope.input_roots = {input.parent_path()};
      scope.output_roots = {output.parent_path()};
      scope.allow_overwrite = true;
      const auto lease = InputIdentityLease::open(scope, input, stop);
      if (stamp != fileStamp(source, stop))
        throw skeletal::Failure(ErrorCode::Io, "Source image changed; reopen it before cropping");
      const auto allocated = allocate_output(scope, output, lease.snapshot(), ConflictPolicy::Overwrite, {}, stop);
      const auto doc = ImageDocument::open(input, {}, stop);
      const auto bytes = encode_texture_crop(doc, entry, {rectangle.x(), rectangle.y(),
          quint64(rectangle.width()), quint64(rectangle.height())}, target, {}, stop);
      OutputTransaction transaction(scope, allocated.path, lease.snapshot(), ConflictPolicy::Overwrite);
      transaction.write(bytes, stop);
      (void)transaction.commit(stop);
    } catch (const skeletal::Failure &e) {
      result.error = e.error;
    } catch (const std::exception &e) {
      result.error = Error{ErrorCode::Io, e.what(), {}, true};
    }
    return result;
  };
  const auto submitted = scheduler_.submit(std::move(request));
  exportError_.clear();
  if (submitted.task) {
    exportTask_ = *submitted.task;
    exporting_ = true;
    timer_.start();
  } else {
    exportError_ = text(submitted.error->message);
  }
  emit exportChanged();
}

void ImageSession::cancelExport() {
  if (exportTask_)
    exportTask_->cancel();
}
