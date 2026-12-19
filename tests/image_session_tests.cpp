// QCoreApplication only: CPU/session measurements are not GPU or UI paint
// timings.
#include "formaview/gif_decoder.hpp"
#include "formaview/image_batch.hpp"
#include "formaview/image_preview.hpp"
#include "image_session.hpp"
#include "image_file_stamp.hpp"
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFile>
#include <QImageReader>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>
#include <QtEndian>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <stdexcept>
#include <thread>
#include <windows.h>

#include <psapi.h>

using namespace formaview;
using namespace formaview::imaging;
namespace {
void require(bool ok, const char *message) {
  if (!ok)
    throw std::runtime_error(message);
}
double ms(const QElapsedTimer &timer) { return timer.nsecsElapsed() / 1e6; }
QByteArray digest(const void *data, qsizetype bytes) {
  return QCryptographicHash::hash(
             QByteArrayView(static_cast<const char *>(data), bytes),
             QCryptographicHash::Sha256)
      .toHex();
}
QJsonObject memory() {
  PROCESS_MEMORY_COUNTERS_EX m{};
  m.cb = sizeof(m);
  require(GetProcessMemoryInfo(GetCurrentProcess(),
                               reinterpret_cast<PROCESS_MEMORY_COUNTERS *>(&m),
                               sizeof(m)),
          "Read process memory");
  return {{"rss", static_cast<qint64>(m.WorkingSetSize)},
          {"private", static_cast<qint64>(m.PrivateUsage)}};
}
QByteArray normalizedHash(const ImagePixels &pixels) {
  if (!pixels.byteUpload())
    return digest(pixels.rgba.data(),
                  static_cast<qsizetype>(pixels.uploadBytes()));
  // Evidence only, outside measured preparation/readiness; same canonical
  // float representation as the baseline. Never retained by the session cache.
  std::vector<float> values(pixels.rgba8.size());
  for (std::size_t i = 0; i < values.size(); ++i)
    values[i] = static_cast<float>(
        std::to_integer<unsigned char>(pixels.rgba8[i]) / 255.);
  return digest(values.data(),
                static_cast<qsizetype>(values.size() * sizeof(float)));
}
void save(const QString &path, const QJsonObject &object) {
  QFile out(path);
  require(out.open(QIODevice::WriteOnly), "Write evidence");
  out.write(QJsonDocument(object).toJson());
}
template <class T>
ImageChannel channel(std::string name, ScalarType scalar,
                     SampleEncoding encoding, const std::vector<T> &values) {
  Buffer buffer;
  buffer.scalar = scalar;
  buffer.element_count = values.size();
  buffer.bytes.resize(values.size() * sizeof(T));
  std::memcpy(buffer.bytes.data(), values.data(), buffer.bytes.size());
  return {std::move(name), std::move(buffer), encoding};
}
ImagePixels fixture() {
  ImagePixels p;
  p.source.data_window = {0, 0, 256, 1};
  std::vector<unsigned char> values(256);
  for (int i = 0; i < 256; ++i)
    values[static_cast<std::size_t>(i)] = static_cast<unsigned char>(i);
  for (const auto *name : {"R", "G", "B", "A"}) {
    p.source.channels.push_back(
        channel(name, ScalarType::UInt8, SampleEncoding::UNorm, values));
    std::rotate(values.begin(), values.begin() + 43, values.end());
  }
  p.mapping = {0, 1, 2, 3};
  p.bytes = 1024;
  return p;
}
void checkValues(ImagePixels &p, bool byteUpload) {
  const auto original = p.source.channels;
  const auto sourceBytes = p.bytes;
  p.prepareUpload({});
  require(p.byteUpload() == byteUpload, "Unexpected upload representation");
  require(p.bytes == sourceBytes + p.uploadBytes(),
          "Preview memory accounting");
  require((p.byteUpload() ? p.rgba.empty() : p.rgba8.empty()),
          "One upload representation only");
  for (std::size_t c = 0; c < original.size(); ++c)
    require(p.source.channels[c].samples.bytes == original[c].samples.bytes,
            "Source must remain unchanged");
  for (std::size_t i = 0;
       i < p.source.data_window.width * p.source.data_window.height; ++i)
    for (std::size_t c = 0; c < 4; ++c) {
      const auto expected =
          p.mapping[c] >= 0
              ? static_cast<float>(interpreted_value(
                    original[static_cast<std::size_t>(p.mapping[c])], i))
          : c == 3 ? 1.F
                   : 0.F;
      const auto actual =
          p.byteUpload()
              ? static_cast<float>(
                    std::to_integer<unsigned char>(p.rgba8[i * 4 + c]) / 255.)
              : p.rgba[i * 4 + c];
      require((std::isnan(expected) && std::isnan(actual)) ||
                  (actual == expected &&
                   std::signbit(actual) == std::signbit(expected)),
              "Upload values differ from source");
    }
}
int previewMatrix(const QString &root, const QString &output) {
  QJsonArray cases;
  QDirIterator files(root, QDir::Files, QDirIterator::Subdirectories);
  while (files.hasNext()) {
    const auto path = files.next();
    const auto suffix = QFileInfo(path).suffix().toLower();
    if (!QStringList{"png", "jpg", "jpeg", "jpe", "jfif", "bmp", "dib", "ico",
                     "tga", "hdr", "rgbe", "tif", "tiff", "webp", "dds", "exr"}
             .contains(suffix))
      continue;
    QJsonObject result{{"file", path}};
    try {
      auto reference =
          ImageDocument::open(std::filesystem::path(path.toStdWString()));
      auto preview =
          ImageDocument::open(std::filesystem::path(path.toStdWString()),
                              {512ULL * 1024 * 1024, 512ULL * 1024 * 1024,
                               INT_MAX, 65536, 256, true});
      require(reference.description().subresources.size() ==
                  preview.description().subresources.size(),
              "Preview catalog size");
      int regions = 0;
      for (std::size_t entry = 0;
           entry < reference.description().subresources.size(); ++entry) {
        const auto aSemantics = reference.semantics(entry),
                   bSemantics = preview.semantics(entry);
        require(aSemantics.alpha == bSemantics.alpha &&
                    aSemantics.meaning == bSemantics.meaning &&
                    aSemantics.colour_space == bSemantics.colour_space &&
                    aSemantics.icc_profile_sha256 ==
                        bSemantics.icc_profile_sha256,
                "Preview source semantics");
        const auto full = reference.decode(entry);
        const auto w = full.data_window.width, h = full.data_window.height;
        const std::vector<PreviewRequest> requests{
            {0, 0, 1, 1, 1, 1},
            {w - 1, h - 1, 1, 1, 1, 1},
            {w / 3, h / 3, std::min<std::uint64_t>(w - w / 3, 17),
             std::min<std::uint64_t>(h - h / 3, 11),
             std::min<std::uint64_t>(w - w / 3, 17),
             std::min<std::uint64_t>(h - h / 3, 11)},
            {0, 0, w, h, std::min<std::uint64_t>(w, 9),
             std::min<std::uint64_t>(h, 7)}};
        for (const auto &request : requests) {
          const auto patch = preview.decode_preview(entry, request);
          require(patch.channels.size() == full.channels.size(),
                  "Preview channel count");
          require(patch.mip == full.mip && patch.part == full.part &&
                      patch.array_layer == full.array_layer &&
                      patch.cube_face == full.cube_face &&
                      patch.depth_slice == full.depth_slice,
                  "Preview resource identity");
          for (std::size_t c = 0; c < full.channels.size(); ++c) {
            const auto &a = full.channels[c], &b = patch.channels[c];
            require(a.name == b.name && a.encoding == b.encoding &&
                        a.samples.scalar == b.samples.scalar,
                    "Preview native channel schema");
            // JPEG/WebP use codec reconstruction filters for reduced
            // previews; exact comparisons apply to native-sized regions.
            if ((QStringList{"jpg", "jpeg", "jpe", "jfif", "webp"}.contains(
                    suffix)) &&
                (request.width != request.output_width ||
                 request.height != request.output_height))
              continue;
            const auto component = preview_component(a.samples.scalar);
            for (std::uint64_t y = 0; y < request.output_height; ++y)
              for (std::uint64_t x = 0; x < request.output_width; ++x)
                if (std::memcmp(a.samples.bytes.data() +
                                    (request.sy(y) * w + request.sx(x)) *
                                        component,
                                b.samples.bytes.data() +
                                    (y * request.output_width + x) * component,
                                component))
                  throw std::runtime_error(
                      "Sample mismatch entry=" + std::to_string(entry) +
                      " channel=" + a.name +
                      " x=" + std::to_string(request.sx(x)) +
                      " y=" + std::to_string(request.sy(y)));
          }
          ++regions;
        }
      }
      std::stop_source cancel;
      cancel.request_stop();
      bool cancelled = false;
      try {
        static_cast<void>(
            preview.decode_preview(0, {0, 0, 1, 1, 1, 1}, cancel.get_token()));
      } catch (const skeletal::Failure &e) {
        cancelled = e.error.code == ErrorCode::Cancelled;
      }
      require(cancelled, "Preview cancellation");
      result["regions"] = regions;
      result["passed"] = true;
    } catch (const std::exception &e) {
      // A malformed/unsupported full decode must also be rejected by
      // preview open/decode; never count it as a successful image case.
      bool referenceRejected = false, previewRejected = false;
      try {
        auto d =
            ImageDocument::open(std::filesystem::path(path.toStdWString()));
        for (std::size_t n = 0; n < d.description().subresources.size(); ++n)
          static_cast<void>(d.decode(n));
      } catch (...) {
        referenceRejected = true;
      }
      if (referenceRejected) {
        try {
          auto d =
              ImageDocument::open(std::filesystem::path(path.toStdWString()),
                                  {512ULL * 1024 * 1024, 512ULL * 1024 * 1024,
                                   INT_MAX, 65536, 256, true});
          static_cast<void>(d.decode_preview(0, {0, 0, 1, 1, 1, 1}));
        } catch (...) {
          previewRejected = true;
        }
      }
      result["passed"] = referenceRejected && previewRejected;
      result["expectedRejection"] = referenceRejected;
      result["error"] = e.what();
    }
    cases.append(result);
  }
  save(output, QJsonObject{{"cases", cases}});
  int failures = 0;
  for (const auto &c : cases)
    if (!c.toObject()["passed"].toBool()) {
      ++failures;
      std::cerr << c.toObject()["file"].toString().toStdString() << ": "
                << c.toObject()["error"].toString().toStdString() << '\n';
    }
  std::cout << cases.size() << " files, " << failures << " failures\n";
  return failures ? 1 : 0;
}
void expectFailure(ImagePixels &p, ErrorCode code, std::stop_token stop = {}) {
  try {
    p.prepareUpload(stop);
  } catch (const skeletal::Failure &e) {
    require(e.error.code == code, "Unexpected preparation error");
    return;
  }
  throw std::runtime_error("Expected preparation failure");
}
void writeTga(const QString &path, unsigned char red) {
  QByteArray header(18, '\0');
  header[2] = 2;
  header[12] = 0;
  header[13] = 15; // 3840
  header[14] = 112;
  header[15] = 8; // 2160
  header[16] = 32;
  header[17] = 40; // top origin, 8-bit alpha
  QByteArray pixels(3840 * 2160 * 4, '\0');
  for (qsizetype i = 0; i < pixels.size(); i += 4) {
    pixels[i] = 17;
    pixels[i + 1] = 33;
    pixels[i + 2] = static_cast<char>(red);
    pixels[i + 3] = 127;
  }
  QFile out(path);
  require(out.open(QIODevice::WriteOnly), "Write test TGA");
  require(out.write(header) == header.size() &&
              out.write(pixels) == pixels.size(),
          "Complete test TGA");
}
void waitFor(ImageSession &session) {
  QElapsedTimer timer;
  timer.start();
  while ((session.busy() || session.refining()) && timer.elapsed() < 60000) {
    QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
    QThread::msleep(1);
  }
  require(!session.busy() && !session.refining(), "Session timed out");
}
void checkAnimatedWebp() {
  const auto path = QFileInfo(QString::fromUtf8(__FILE__)).dir().filePath("fixtures/preview-animation.webp");
  ImageSession session;
  session.open(path);
  const auto checkFrame = [&](int frame, int delay, int cornerAlpha, int patchAlpha) {
    waitFor(session);
    require(session.error().isEmpty(), qPrintable(session.error()));
    require(session.animated() && session.frameCount() == 3 && session.frame() == frame &&
            session.frameDelay() == delay, "WebP timeline does not match the source");
    const auto pixels = session.pixels();
    require(pixels->previewFull == QSize(32, 24) && pixels->source.channels.size() == 4,
            "WebP canvas or transparency missing");
    const auto &alpha = pixels->source.channels[3].samples.bytes;
    require(std::to_integer<int>(alpha.at(0)) == cornerAlpha &&
            std::to_integer<int>(alpha.at(17 * 32 + 20)) == patchAlpha, "Incorrect composed WebP frame");
  };
  checkFrame(0, 80, 255, 0);
  session.stepFrame(1);
  checkFrame(1, 190, 255, 128);
  session.seekFrame(2);
  checkFrame(2, 310, 0, 128);
  session.stepFrame(-1);
  checkFrame(1, 190, 255, 128);
  const QStringList mapping{"B", "G", "R", "A"};
  session.mapChannels(mapping);
  waitFor(session);
  require(session.info().value("mapping").toStringList() == mapping, "WebP channel mapping was not applied");
  session.setLoop(false);
  session.togglePlay();
  QElapsedTimer elapsed;
  elapsed.start();
  while (session.playing() && elapsed.elapsed() < 5000) {
    QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
    QThread::msleep(1);
  }
  require(!session.playing(), "WebP playback did not stop after its final frame");
  checkFrame(2, 310, 0, 128);
  require(session.info().value("mapping").toStringList() == mapping, "Playback reset the WebP channel mapping");
  session.stepFrame(-1);
  session.stepFrame(-1);
  waitFor(session);
  checkFrame(0, 80, 255, 0);
  require(session.info().value("mapping").toStringList() == mapping, "Stepping reset the WebP channel mapping");

  // Independent SHA-256 of the complete straight RGBA canvases from Pillow.
  const std::array expectedFrames{
      "307e419441ee4e592d22ca7ee0f3c019ca5d5ccc6c938c8603a1929c5131a0ee",
      "bdc711b1a1d3e04ade8ca7d4e942858422cc2db4ff0490c0c89c27645fe497d0",
      "7975423c093b0046146c8e3f304bfebb06fd42513090607fbb67de2a698ca831"};
  QTemporaryDir output;
  require(output.isValid(), "Cannot create frame export directory");
  session.seekFrame(2);
  waitFor(session);
  session.exportFrames(output.path(), "frame-", "skip");
  elapsed.restart();
  while (session.exporting() && elapsed.elapsed() < 5000) {
    QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
    QThread::msleep(1);
  }
  require(session.exportError().isEmpty(), qPrintable(session.exportError()));
  require(!session.exporting() && session.exportProgress() == 3 && session.frame() == 2 &&
          QDir(output.path()).entryList(QDir::Files).size() == 3, "Incomplete WebP frame sequence");
  for (int i = 0; i < 3; ++i) {
    const QString filename = QStringLiteral("frame-%1.png").arg(i, 4, 10, QLatin1Char('0'));
    const auto image = QImageReader(output.filePath(filename), "PNG").read().convertToFormat(QImage::Format_RGBA8888);
    require(image.size() == QSize(32, 24) && digest(image.constBits(), image.sizeInBytes()) == expectedFrames[i],
            "Exported WebP frame order, colour or transparency differs from the source canvas");
  }

  Limits limits;
  limits.preview = true;
  auto document = ImageDocument::open(path.toStdWString(), limits);
  std::stop_source stop;
  stop.request_stop();
  bool cancelled = false;
  try {
    document.cache_preview_input(1024 * 1024, stop.get_token());
  } catch (const skeletal::Failure &error) {
    cancelled = error.error.code == ErrorCode::Cancelled;
  }
  require(cancelled, "A cancelled WebP cache request continued loading");
  require(document.cache_preview_input(1024 * 1024), "Retry after cancellation failed");
  for (const auto [index, cornerAlpha] : {std::pair{2, 0}, {0, 255}, {1, 255}}) {
    const auto frame = document.decode_preview(index, {1, 1, 1, 1, 1, 1});
    require(std::to_integer<int>(frame.channels[3].samples.bytes.at(0)) == cornerAlpha,
            "Seeking and sampling the WebP canvas returned the wrong frame");
  }
}
QJsonObject regression(const QString &directory) {
  checkAnimatedWebp();
  int cases = 0;
  for (const auto mapping : {std::array<int, 4>{0, 1, 2, 3},
                             {2, 0, 1, -1},
                             {0, 0, 0, 3},
                             {-1, 1, -1, 3}}) {
    auto p = fixture();
    p.mapping = mapping;
    checkValues(p, true);
    ++cases;
  }
  // Alpha association is metadata: do not unpremultiply or discard RGB where
  // A=0.
  for (auto alpha :
       {AlphaMode::Absent, AlphaMode::Straight, AlphaMode::Premultiplied}) {
    auto p = fixture();
    p.info["alpha"] = static_cast<int>(alpha);
    if (alpha == AlphaMode::Absent)
      p.mapping[3] = -1;
    checkValues(p, true);
    require(p.info["alpha"].toInt() == static_cast<int>(alpha),
            "Alpha metadata retained");
    ++cases;
  }
  for (auto scalar : {ScalarType::UInt16, ScalarType::UInt32, ScalarType::Int16,
                      ScalarType::Int32, ScalarType::Half, ScalarType::Float32,
                      ScalarType::Float64}) {
    auto p = fixture();
    p.mapping = {0, -1, -1, -1};
    p.source.channels.clear();
    if (scalar == ScalarType::UInt16)
      p.source.channels.push_back(
          channel("Y", scalar, SampleEncoding::UNorm,
                  std::vector<std::uint16_t>(256, 32769)));
    if (scalar == ScalarType::UInt32)
      p.source.channels.push_back(
          channel("Y", scalar, SampleEncoding::UNorm,
                  std::vector<std::uint32_t>(256, 2147483649U)));
    if (scalar == ScalarType::Int16)
      p.source.channels.push_back(
          channel("Y", scalar, SampleEncoding::SNorm,
                  std::vector<std::int16_t>(256, -32768)));
    if (scalar == ScalarType::Int32)
      p.source.channels.push_back(
          channel("Y", scalar, SampleEncoding::SNorm,
                  std::vector<std::int32_t>(
                      256, std::numeric_limits<std::int32_t>::min())));
    if (scalar == ScalarType::Half)
      p.source.channels.push_back(
          channel("Y", scalar, SampleEncoding::Numeric,
                  std::vector<std::uint16_t>(
                      256, 0x4200))); // binary16 3.0, outside UNorm
    if (scalar == ScalarType::Float32) {
      std::vector<float> v(256, 4.25F);
      v[0] = -0.F;
      v[1] = -3.F;
      v[2] = std::numeric_limits<float>::infinity();
      v[3] = std::numeric_limits<float>::quiet_NaN();
      p.source.channels.push_back(
          channel("Y", scalar, SampleEncoding::Numeric, v));
    }
    if (scalar == ScalarType::Float64)
      p.source.channels.push_back(channel("Y", scalar, SampleEncoding::Numeric,
                                          std::vector<double>(256, 1.125)));
    checkValues(p, false);
    ++cases;
  }
  {
    auto p = fixture();
    p.source.channels[0].encoding = SampleEncoding::Numeric;
    checkValues(p, false);
    ++cases;
  }
  {
    auto p = fixture();
    p.source.channels[0].encoding = SampleEncoding::SNorm;
    expectFailure(p, ErrorCode::InvalidArgument);
    ++cases;
  }
  for (int index : {-2, 4}) {
    auto p = fixture();
    p.mapping[0] = index;
    expectFailure(p, ErrorCode::InvalidArgument);
    ++cases;
  }
  {
    auto p = fixture();
    p.source.channels[0].samples.bytes.pop_back();
    expectFailure(p, ErrorCode::InvalidArgument);
    ++cases;
  }
  {
    auto p = fixture();
    p.source.channels[0].samples.element_count = 255;
    expectFailure(p, ErrorCode::InvalidArgument);
    ++cases;
  }
  {
    auto p = fixture();
    p.source.data_window.width = std::numeric_limits<std::uint64_t>::max();
    p.source.data_window.height = 2;
    expectFailure(p, ErrorCode::InvalidArgument);
    ++cases;
  }
  {
    auto p = fixture();
    p.source.data_window.width = 0;
    expectFailure(p, ErrorCode::InvalidArgument);
    ++cases;
  }
  {
    auto p = fixture();
    p.bytes = 512ULL * 1024 * 1024 - 1024;
    p.prepareUpload({});
    require(p.bytes == 512ULL * 1024 * 1024, "Exact byte budget boundary");
    ++cases;
  }
  {
    auto p = fixture();
    p.bytes = 512ULL * 1024 * 1024 - 1023;
    expectFailure(p, ErrorCode::ResourceLimit);
    ++cases;
  }
  {
    auto p = fixture();
    p.bytes = 512ULL * 1024 * 1024 + 1;
    expectFailure(p, ErrorCode::ResourceLimit);
    ++cases;
  }
  {
    auto p = fixture();
    std::stop_source stop;
    stop.request_stop();
    expectFailure(p, ErrorCode::Cancelled, stop.get_token());
    require(p.uploadBytes() == 0, "Cancel before allocation");
    ++cases;
  }
  {
    auto p = fixture();
    p.prepareUpload({});
    expectFailure(p, ErrorCode::InvalidArgument);
    ++cases;
  }
  require(QDir().mkpath(directory), "Fixture directory");
  QTemporaryDir temp(QDir(directory).filePath("session-XXXXXX"));
  require(temp.isValid(), "Isolated test fixture");
  {
    // Two RGB565 texels in a legacy DDS, stored green then red.
    QByteArray bytes(132, '\0');
    std::memcpy(bytes.data(), "DDS ", 4);
    const auto field = [&](int offset, quint32 value) {
      qToLittleEndian(value, bytes.data() + offset);
    };
    field(4, 124); field(8, 0x100f); field(12, 1); field(16, 2); field(20, 4);
    field(76, 32); field(80, 0x40); field(88, 16);
    field(92, 0xf800); field(96, 0x07e0); field(100, 0x001f);
    field(108, 0x1000); field(128, 0xf80007e0);
    const QString deep = temp.path() + '/' + QStringLiteral("texture-sources/").repeated(17) + QStringLiteral("材质");
    require(QDir().mkpath(deep), "Create a long Unicode material directory");
    QFile file(QDir(deep).filePath("packed.dds"));
    require(file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size(), "Write RGB565 fixture");
    file.close();
    ImageSession packed;
    packed.open(file.fileName());
    waitFor(packed);
    require(packed.error().isEmpty() && packed.pixels(), "RGB565 session opens");
    const auto &channels = packed.pixels()->source.channels;
    require(channels.size() == 3 && value(channels[1], 0) == 1 && value(channels[0], 1) == 1,
            "RGB565 preview keeps channel order and two-byte stride");
    ++cases;
  }
  const auto a = temp.filePath("A.tga"), b = temp.filePath("B.tga");
  writeTga(a, 99);
  writeTga(b, 201);
  {
    ImageSession switching;
    bool switched = false;
    QObject::connect(&switching, &ImageSession::changed, &switching, [&] {
      if (!switched && !switching.busy() && switching.path() == a) {
        switched = true;
        switching.open(b);
      }
    });
    switching.open(a);
    waitFor(switching);
    require(switched && switching.path() == b && switching.error().isEmpty(),
            "An immediate open from a completion signal must keep the new job");
    ++cases;
  }
  const auto noFileId = [](HANDLE, FILE_INFO_BY_HANDLE_CLASS, LPVOID, DWORD) -> BOOL {
    return FALSE;
  };
  const auto portableStamp = host::imageFileStamp(a, {}, noFileId);
  require(portableStamp.startsWith("sha256:") &&
              host::imageFileStamp(a, {}, noFileId) == portableStamp,
          "A provider without file IDs can read a stable image");
  ImageSession session;
  const auto open = [&](const QString &path) {
    session.open(path);
    waitFor(session);
    require(session.error().isEmpty() && session.path() == path,
            "Successful session open");
  };
  open(a);
  std::weak_ptr<const ImagePixels> first = session.pixels();
  const auto oldHash = session.info()["sha256"].toString();
  open(b);
  open(a);
  require(first.lock() == session.pixels(),
          "4K A/B/A must reuse cached source");
  ++cases;
  // The view uses sampleLocked() to ignore hover events, even before the
  // requested source rectangle of a reduced preview has arrived.
  const auto awaitSample = [&](auto completed) {
    QElapsedTimer timer;
    timer.start();
    while (!completed() && timer.elapsed() < 10000) {
      QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
      QThread::msleep(1);
    }
    require(completed(), "Timed out waiting for source sample");
  };
  session.sample(20, 30);
  session.setSamplePinned(true);
  require(session.sampleLocked() && !session.samplePinned(),
          "A click locks its coordinates before asynchronous decoding completes");
  session.setSampleSize(3);
  awaitSample([&] { return session.samplePinned(); });
  require(session.pixel()["x"].toInt() == 20 && session.pixel()["y"].toInt() == 30 &&
              session.pixel()["region"].toMap()["requestedSize"].toInt() == 3,
          "Resizing a pending locked sample preserves the clicked coordinates");
  session.sample(10, 12);
  session.setSamplePinned(true);
  session.setSamplePinned(false);
  require(!session.sampleLocked(), "Unlock immediately while a source read is pending");
  awaitSample([&] { return session.pixel()["valid"].toBool(); });
  require(!session.samplePinned(), "A late source read cannot reinstate a released lock");
  ++cases;
  session.mapChannels({"B", "R", "G", ""});
  waitFor(session);
  require(session.error().isEmpty() &&
              session.pixels()->mapping == std::array<int, 4>{2, 0, 1, -1},
          "Remapping is part of cache key");
  ++cases;
  const auto oldTime = QFileInfo(a).lastModified();
  writeTga(a, 73);
  session.sample(20, 30);
  session.setSamplePinned(true);
  require(session.sampleLocked(), "A source read is pending for the changed image");
  awaitSample([&] { return !session.sampleLocked(); });
  require(!session.pixel()["valid"].toBool(), "A failed source read releases the lock");
  ++cases;
  {
    QFile file(a);
    require(file.open(QIODevice::ReadWrite), "Open modified fixture");
    require(file.setFileTime(oldTime, QFileDevice::FileModificationTime),
            "Restore mtime for identity test");
  }
  open(a);
  require(session.info()["sha256"].toString() != oldHash,
          "Same-size same-mtime changes invalidate cache");
  require(host::imageFileStamp(a, {}, noFileId) != portableStamp,
          "A provider without file IDs detects a same-size same-mtime replacement");
  require(interpreted_value(session.pixels()->source.channels[0], 0) ==
              73 / 255.,
          "New source contents visible");
  ++cases;
  session.open(a);
  session.open(b);
  waitFor(session);
  require(session.error().isEmpty() && session.path() == b,
          "Latest generation wins");
  ++cases;
  session.open(temp.filePath("missing.tga"));
  waitFor(session);
  require(!session.error().isEmpty(), "Unavailable input error");
  ++cases;
  open(a);
  first = session.pixels();
  for (const auto &mapping :
       {QStringList{"R", "B", "G", "A"}, QStringList{"G", "B", "R", "A"},
        QStringList{"B", "G", "R", "A"}, QStringList{"R", "R", "R", "A"}}) {
    session.mapChannels(mapping);
    waitFor(session);
    require(session.error().isEmpty(), "Mapped preview completes");
  }
  // Exercise the 32-entry bound even when the byte budget can retain all of
  // these small previews. Empty components are valid channel mappings.
  const QStringList names{"R","G","B",""};
  for (int i=0;i<40;++i) {
      session.mapChannels({names[i/16],names[(i/4)%4],names[i%4],""});
      waitFor(session);
      require(session.error().isEmpty(), "Bounded mapped preview completes");
  }
  require(first.expired(),
          "LRU evicts old previews within the byte/32-entry cache limits");
  ++cases;
  std::weak_ptr<const ImagePixels> last = session.pixels();
  session.clear();
  require(!session.available() && !session.busy(), "Clear session");
  QElapsedTimer cleanup;
  cleanup.start();
  while (!last.expired() && cleanup.elapsed() < 5000) {
    QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
    QThread::msleep(1);
  }
  require(last.expired(), "Clear releases retained upload/source storage");
  ++cases;
  // Additional stability, reentrancy, cancellation, and lifecycle regressions.
  {
    const auto writeBytes = [](const QString &path, const void *data,
                               std::size_t size) {
      QFile out(path);
      require(out.open(QIODevice::WriteOnly), "Open stability fixture");
      require(out.write(static_cast<const char *>(data),
                        static_cast<qint64>(size)) ==
                  static_cast<qint64>(size),
              "Write stability fixture");
    };
    const auto makeTransparentPng = [&](const QString &path, int w, int h,
                                        int baseR, int baseG, int baseB,
                                        int baseA) {
      ImageSubresource src;
      src.data_window = src.display_window = {0, 0, static_cast<std::uint64_t>(w),
                                              static_cast<std::uint64_t>(h)};
      const std::size_t count = static_cast<std::size_t>(w) * h;
      const std::array<int, 4> bases{baseR, baseG, baseB, baseA};
      const std::array<const char *, 4> channelNames{"R", "G", "B", "A"};
      for (std::size_t c = 0; c < 4; ++c) {
        Buffer buf;
        buf.scalar = ScalarType::UInt8;
        buf.element_count = count;
        buf.bytes.resize(count);
        for (int y = 0; y < h; ++y)
          for (int x = 0; x < w; ++x) {
            const int v = c == 3 ? ((x + y) % 17 == 0 ? 0 : (bases[c] + (x & 31)) % 256)
                                 : (bases[c] + (x & 63) + ((y & 31) << 1)) % 256;
            buf.bytes[static_cast<std::size_t>(y) * w + x] =
                static_cast<std::byte>(v);
          }
        src.channels.push_back({channelNames[c], std::move(buf),
                                SampleEncoding::UNorm});
      }
      RasterEncodeOptions opt;
      opt.target = RasterTarget::Png;
      opt.alpha = AlphaMode::Straight;
      opt.compression = 1;
      const auto encoded = encode_raster(src, opt);
      writeBytes(path, encoded.data(), encoded.size());
    };
    const auto expectedPngChannel = [](int x, int y, int base, bool isAlpha) {
      return isAlpha ? ((x + y) % 17 == 0 ? 0 : (base + (x & 31)) % 256)
                     : (base + (x & 63) + ((y & 31) << 1)) % 256;
    };
    const auto makeJpeg = [&](const QString &path, int w, int h) {
      ImageSubresource src;
      src.data_window = src.display_window = {0, 0, static_cast<std::uint64_t>(w),
                                              static_cast<std::uint64_t>(h)};
      const std::size_t count = static_cast<std::size_t>(w) * h;
      const std::array<const char *, 3> channelNames{"R", "G", "B"};
      for (std::size_t c = 0; c < 3; ++c) {
        Buffer buf;
        buf.scalar = ScalarType::UInt8;
        buf.element_count = count;
        buf.bytes.resize(count);
        for (int y = 0; y < h; ++y)
          for (int x = 0; x < w; ++x)
            buf.bytes[static_cast<std::size_t>(y) * w + x] =
                static_cast<std::byte>((x * (c + 1) + y * 3 + c * 40) % 256);
        src.channels.push_back({channelNames[c], std::move(buf),
                                SampleEncoding::UNorm});
      }
      RasterEncodeOptions opt;
      opt.target = RasterTarget::Jpeg;
      opt.alpha = AlphaMode::Absent;
      opt.quality = 80;
      const auto encoded = encode_raster(src, opt);
      writeBytes(path, encoded.data(), encoded.size());
    };
    const auto makeTwoEntryIco = [&](const QString &path, const QString &png1,
                                     const QString &png2) {
      QFile f1(png1), f2(png2);
      require(f1.open(QIODevice::ReadOnly) && f2.open(QIODevice::ReadOnly),
              "Read ICO PNG payloads");
      const auto b1 = f1.readAll(), b2 = f2.readAll();
      QByteArray ico(6 + 32, '\0');
      qToLittleEndian<quint16>(0, ico.data() + 0);
      qToLittleEndian<quint16>(1, ico.data() + 2);
      qToLittleEndian<quint16>(2, ico.data() + 4);
      const auto putEntry = [&](int idx, quint8 dim, quint32 size,
                                quint32 offset) {
        char *e = ico.data() + 6 + idx * 16;
        e[0] = static_cast<char>(dim);
        e[1] = static_cast<char>(dim);
        qToLittleEndian<quint16>(1, e + 4);
        qToLittleEndian<quint16>(32, e + 6);
        qToLittleEndian<quint32>(size, e + 8);
        qToLittleEndian<quint32>(offset, e + 12);
      };
      putEntry(0, 16, static_cast<quint32>(b1.size()), 38);
      putEntry(1, 32, static_cast<quint32>(b2.size()),
               static_cast<quint32>(38 + b1.size()));
      ico.append(b1);
      ico.append(b2);
      writeBytes(path, ico.constData(), static_cast<std::size_t>(ico.size()));
    };
    const QString png1024A = temp.filePath("transparent-1024-a.png");
    const QString png1024B = temp.filePath("transparent-1024-b.png");
    const QString largePngA = temp.filePath("large-transparent-a.png");
    const QString largePngB = temp.filePath("large-transparent-b.png");
    const QString largeJpg = temp.filePath("large-sample.jpg");
    const QString smallPng16 = temp.filePath("ico16.png");
    const QString smallPng32 = temp.filePath("ico32.png");
    const QString multiIco = temp.filePath("multi.ico");
    const QString animGif = temp.filePath("anim-disposal.gif");
    const QString animWebp =
        QFileInfo(QString::fromUtf8(__FILE__))
            .dir()
            .filePath("fixtures/preview-animation.webp");
    makeTransparentPng(png1024A, 1024, 1024, 30, 80, 140, 120);
    makeTransparentPng(png1024B, 1024, 1024, 170, 40, 20, 180);
    makeTransparentPng(largePngA, 3072, 2304, 10, 60, 110, 90);
    makeTransparentPng(largePngB, 3072, 2304, 200, 10, 50, 210);
    makeJpeg(largeJpg, 2560, 1920);
    makeTransparentPng(smallPng16, 16, 16, 15, 25, 35, 200);
    makeTransparentPng(smallPng32, 32, 32, 115, 125, 135, 150);
    makeTwoEntryIco(multiIco, smallPng16, smallPng32);
    const auto gifBytes = QByteArray::fromBase64(QByteArrayLiteral(
        "R0lGODlhBAADAIEAAP8AAAAAAAAAAAAAACH/C05FVFNDQVBFMi4wAwECAAAh+QQEAwAAA"
        "CwAAAAABAADAAAICAABCBxIUGBAACH5BAUHAAAALAAAAAAEAAMAgQAAAAD/AAAAAAAAAA"
        "gLAAEIFBggwECBAQEAIfkECQsAAAAsAAAAAAMAAgCBAAAAAAD/AAAAAAAACAcAAwAYODA"
        "gADs="));
    writeBytes(animGif, gifBytes.constData(),
               static_cast<std::size_t>(gifBytes.size()));

    // 1. Repeated open of the same 1024x1024 transparent PNG and A/B/A cycles.
    {
      ImageSession pngSession;
      for (int i = 0; i < 30; ++i) {
        pngSession.open(png1024A);
        waitFor(pngSession);
        require(pngSession.error().isEmpty() && pngSession.path() == png1024A &&
                    pngSession.pixels()->previewFull == QSize(1024, 1024),
                "Repeated 1024x1024 PNG open failed");
      }
      const auto first1024 = pngSession.pixels();
      pngSession.open(png1024B);
      waitFor(pngSession);
      require(pngSession.path() == png1024B && pngSession.error().isEmpty(),
              "1024x1024 PNG switch to B");
      pngSession.open(png1024A);
      waitFor(pngSession);
      require(pngSession.path() == png1024A &&
                  pngSession.pixels() == first1024,
              "1024x1024 PNG A/B/A cache reuse");
      pngSession.clear();
      pngSession.open(png1024A);
      waitFor(pngSession);
      require(pngSession.path() == png1024A && pngSession.error().isEmpty(),
              "1024x1024 PNG reopen after clear");
      ++cases;
    }

    // 2. Reentrancy from changed, displayChanged, animationChanged, pixelChanged,
    //    including nested processEvents and synchronous destruction in a slot.
    {
      // Multi-hop open inside changed + nested processEvents.
      ImageSession s;
      int stage = 0;
      QObject::connect(&s, &ImageSession::changed, &s, [&] {
        if (s.busy())
          return;
        if (stage == 0 && s.path() == png1024A) {
          stage = 1;
          s.open(png1024B);
          QCoreApplication::processEvents(QEventLoop::AllEvents, 2);
        } else if (stage == 1 && s.path() == png1024B) {
          stage = 2;
          s.open(png1024A);
        }
      });
      s.open(png1024A);
      waitFor(s);
      require(stage == 2 && s.path() == png1024A && s.error().isEmpty(),
              "Multi-hop open inside changed signal");
      ++cases;
    }
    {
      // Switch inside displayChanged.
      ImageSession s;
      bool switched = false;
      QObject::connect(&s, &ImageSession::displayChanged, &s, [&] {
        if (!switched && s.path() == png1024A) {
          switched = true;
          s.open(png1024B);
        }
      });
      s.open(png1024A);
      waitFor(s);
      require(switched && s.path() == png1024B && s.error().isEmpty(),
              "Switch inside displayChanged signal");
      ++cases;
    }
    {
      // Switch inside animationChanged (animated GIF -> PNG).
      ImageSession s;
      bool switched = false;
      QObject::connect(&s, &ImageSession::animationChanged, &s, [&] {
        if (!switched && s.animated() && s.path() == animGif) {
          switched = true;
          s.open(png1024A);
        }
      });
      s.open(animGif);
      waitFor(s);
      require(switched && !s.animated() && s.path() == png1024A &&
                  s.error().isEmpty(),
              "Switch inside animationChanged signal");
      ++cases;
    }
    {
      // Reentrant viewport() and clear() from changed().
      ImageSession s;
      bool refined = false, cleared = false;
      QObject::connect(&s, &ImageSession::changed, &s, [&] {
        if (s.busy() || s.refining())
          return;
        if (!refined && s.path() == largePngA) {
          refined = true;
          s.viewport(QRect(100, 100, 512, 512), QSize(512, 512));
        } else if (refined && !cleared && s.available() &&
                   s.pixels()->previewRegion == QRect(100, 100, 512, 512)) {
          cleared = true;
          s.clear();
        }
      });
      s.open(largePngA);
      QElapsedTimer deadline;
      deadline.start();
      while (!cleared && deadline.elapsed() < 15000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        QThread::msleep(1);
      }
      require(refined && cleared && !s.available() && !s.busy(),
              "Reentrant viewport and clear inside changed signal");
      ++cases;
    }
    {
      // Reentrant sample() from async pixelChanged must not reuse stale patch.
      ImageSession s;
      s.open(largePngA);
      waitFor(s);
      bool chained = false;
      bool secondValid = false;
      QObject::connect(&s, &ImageSession::pixelChanged, &s, [&] {
        if (!s.pixel().value("valid").toBool())
          return;
        if (!chained && s.pixel().value("x").toInt() == 17) {
          chained = true;
          s.sample(2900, 2100);
        } else if (chained && s.pixel().value("x").toInt() == 2900) {
          secondValid = true;
        }
      });
      s.sample(17, 29);
      awaitSample([&] { return secondValid; });
      const auto srcRows = s.pixel().value("source").toList();
      require(chained && secondValid && srcRows.size() == 4 &&
                  srcRows[0].toMap().value("source").toInt() ==
                      expectedPngChannel(2900, 2100, 10, false) &&
                  srcRows[3].toMap().value("source").toInt() ==
                      expectedPngChannel(2900, 2100, 90, true),
              "Reentrant sample from pixelChanged must decode fresh target");
      ++cases;
    }
    {
      // Synchronous destruction of ImageSession inside changed() and pixelChanged().
      auto *victimA = new ImageSession();
      QPointer<ImageSession> guardA(victimA);
      QObject::connect(victimA, &ImageSession::changed, victimA, [&] {
        if (guardA && !guardA->busy() && guardA->available())
          delete guardA.data();
      });
      victimA->open(png1024A);
      QElapsedTimer deadline;
      deadline.start();
      while (guardA && deadline.elapsed() < 10000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        QThread::msleep(1);
      }
      require(!guardA, "ImageSession self-destruction inside changed()");

      auto *victimB = new ImageSession();
      QPointer<ImageSession> guardB(victimB);
      victimB->open(largePngA);
      waitFor(*victimB);
      QObject::connect(victimB, &ImageSession::pixelChanged, victimB, [&] {
        if (guardB && guardB->pixel().value("valid").toBool())
          delete guardB.data();
      });
      victimB->sample(400, 500);
      deadline.restart();
      while (guardB && deadline.elapsed() < 10000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        QThread::msleep(1);
      }
      require(!guardB, "ImageSession self-destruction inside pixelChanged()");
      ++cases;
    }

    // 3. Rapid consecutive sample() burst, mouse-sweep coalescing, and sample
    //    during open(), viewport(), clear().
    {
      ImageSession s;
      s.open(largePngA);
      waitFor(s);
      for (int i = 0; i < 150; ++i) {
        s.sample(10 + i * 17, 20 + i * 13);
        if (i % 25 == 0)
          s.setSampleSize((i / 25) % 3 == 0 ? 3 : (i / 25) % 3 == 1 ? 5 : 1);
        if (i % 10 == 0)
          QCoreApplication::processEvents(QEventLoop::AllEvents, 1);
      }
      s.setSampleSize(1);
      const int finalX = 2501, finalY = 1803;
      s.sample(finalX, finalY);
      awaitSample([&] {
        return s.pixel().value("valid").toBool() &&
               s.pixel().value("x").toInt() == finalX &&
               s.pixel().value("y").toInt() == finalY;
      });
      const auto rows = s.pixel().value("source").toList();
      require(rows.size() == 4 &&
                  rows[0].toMap().value("source").toInt() ==
                      expectedPngChannel(finalX, finalY, 10, false) &&
                  rows[3].toMap().value("source").toInt() ==
                      expectedPngChannel(finalX, finalY, 90, true),
              "Rapid mouse-sweep sampling converged to exact final pixel");

      // Nested event loop inside changed() waiting for a newly opened file
      // must still receive completions (verifies PollGuard does not span Phase 3).
      {
        ImageSession nested;
        bool nestedDone = false;
        int outerCount = 0;
        QObject::connect(&nested, &ImageSession::changed, &nested, [&] {
          if (nested.busy())
            return;
          if (outerCount == 0 && nested.path() == png1024A) {
            outerCount = 1;
            nested.open(png1024B);
            waitFor(nested);
            nestedDone = (nested.path() == png1024B && nested.error().isEmpty());
          }
        });
        nested.open(png1024A);
        waitFor(nested);
        require(outerCount == 1 && nestedDone && nested.path() == png1024B &&
                    nested.error().isEmpty(),
                "Nested event loop inside changed() must deliver B completion");
        ++cases;
      }
      // exportChanged() reentrancy: opening another file inside exportChanged()
      // when frame export finishes must leave session state consistent.
      {
        ImageSession exportSession;
        exportSession.open(animGif);
        waitFor(exportSession);
        bool switchedOnExport = false;
        QObject::connect(&exportSession, &ImageSession::exportChanged,
                         &exportSession, [&] {
          if (!switchedOnExport && !exportSession.exporting() &&
              exportSession.exportError().isEmpty()) {
            switchedOnExport = true;
            exportSession.open(png1024A);
          }
        });
        exportSession.exportFrames(temp.filePath("gif-reenter-export"), "e-",
                                   "overwrite");
        QElapsedTimer deadline;
        deadline.start();
        while ((!switchedOnExport || exportSession.busy() ||
                exportSession.path() != png1024A) &&
               deadline.elapsed() < 15000) {
          QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
          QThread::msleep(1);
        }
        require(switchedOnExport && !exportSession.exporting() &&
                    !exportSession.busy() && exportSession.path() == png1024A &&
                    exportSession.error().isEmpty(),
                "Reentrant open() inside exportChanged() settled cleanly");
        ++cases;
      }
      // Switch image while async sample is in flight (deterministically gated
      // with ImageAdmission so the stale A sample executes after open(B)).
      {
        auto gate = std::make_unique<ImageAdmission>(true);
        s.sample(120, 140);
        s.setSamplePinned(true);
        s.open(largePngB);
        gate.reset();
        waitFor(s);
        // Submit and await a later FIFO barrier sample on B so any prior sample
        // task queued ahead of it must already have been reaped by poll().
        s.sample(121, 141);
        awaitSample([&] {
          return s.pixel().value("valid").toBool() &&
                 s.pixel().value("x").toInt() == 121;
        });
        const auto rowsB = s.pixel().value("source").toList();
        require(s.path() == largePngB &&
                    rowsB[0].toMap().value("source").toInt() ==
                        expectedPngChannel(121, 141, 200, false),
                "In-flight sample from old image must not leak after open()");
      }

      // Duplicate identical in-flight sample() must not spam pixelChanged().
      {
        auto gate = std::make_unique<ImageAdmission>(true);
        s.sample(222, 333);
        int duplicateEmits = 0;
        const auto conn =
            QObject::connect(&s, &ImageSession::pixelChanged, &s,
                             [&] { ++duplicateEmits; });
        s.sample(222, 333);
        QObject::disconnect(conn);
        require(duplicateEmits == 0,
                "Duplicate identical in-flight sample must not emit pixelChanged");
        gate.reset();
        awaitSample([&] {
          return s.pixel().value("valid").toBool() &&
                 s.pixel().value("x").toInt() == 222;
        });
      }

      // viewport() while async sample is in flight (unchanged file preserves sample).
      s.sample(900, 700);
      s.setSamplePinned(true);
      s.viewport(QRect(700, 500, 512, 512), QSize(512, 512));
      waitFor(s);
      awaitSample([&] { return s.sampleLocked(); });
      require(s.pixel().value("x").toInt() == 900 &&
                  s.pixel().value("y").toInt() == 700 &&
                  s.pixel().value("source").toList()[0].toMap().value("source").toInt() ==
                      expectedPngChannel(900, 700, 200, false),
              "viewport() during sample preserves exact source sample");

      // viewport() while async sample is in flight when file on disk changes:
      // stale sample must be invalidated when new sourceStamp arrives.
      s.open(largePngA);
      waitFor(s);
      {
        auto gate = std::make_unique<ImageAdmission>(true);
        s.sample(300, 300);
        s.setSamplePinned(true);
        makeTransparentPng(largePngA, 3072, 2304, 150, 150, 150, 250);
        s.viewport(QRect(200, 200, 512, 512), QSize(512, 512));
        gate.reset();
        waitFor(s);
        // Drain one full event-loop cycle after FIFO viewport completion.
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        require(!s.sampleLocked() && !s.pixel().value("valid").toBool(),
                "Replaced file during viewport invalidates stale sample");
      }

      // clear() while async sample is in flight (gated deterministically).
      s.open(largePngB);
      waitFor(s);
      {
        auto gate = std::make_unique<ImageAdmission>(true);
        s.sample(800, 800);
        s.setSamplePinned(true);
        s.clear();
        gate.reset();
        // Wait until the cancelled sample is reaped and the session stays clear.
        QElapsedTimer drain;
        drain.start();
        while (drain.elapsed() < 2000) {
          QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
          if (drain.elapsed() >= 50)
            break;
          QThread::msleep(1);
        }
        require(!s.available() && !s.busy() && !s.sampleLocked() &&
                    !s.pixel().value("valid").toBool(),
                "clear() during sample discards late sample result");
      }
      ++cases;
    }

    // 4. Destroy ImageSession while background tasks are actively running
    //    (open, sample, viewport, exportFrames, clear).
    {
      for (int iter = 0; iter < 4; ++iter) {
        {
          ImageSession s;
          s.open(largePngB);
          QCoreApplication::processEvents(QEventLoop::AllEvents, 1);
        }
        {
          ImageSession s;
          s.open(largePngB);
          waitFor(s);
          s.sample(500 + iter * 50, 600 + iter * 40);
          s.viewport(QRect(400, 400, 600, 600), QSize(600, 600));
          QCoreApplication::processEvents(QEventLoop::AllEvents, 1);
        }
        {
          ImageSession s;
          s.open(animGif);
          waitFor(s);
          s.exportFrames(temp.filePath(QString("gif-cancel-%1").arg(iter)),
                         "f-", "overwrite");
          QCoreApplication::processEvents(QEventLoop::AllEvents, 1);
        }
        {
          ImageSession s;
          s.open(animWebp);
          waitFor(s);
          s.exportFrames(temp.filePath(QString("webp-cancel-%1").arg(iter)),
                         "w-", "overwrite");
          s.clear();
        }
      }
      ++cases;
    }

    // 5. Multi-format (large JPEG, multi-frame GIF, animated WebP, multi-entry
    //    ICO) rapid switching + sampling + safe libpng/libjpeg cancellation &
    //    error handling.
    {
      ImageSession s;
      s.open(largeJpg);
      waitFor(s);
      require(s.error().isEmpty() && s.pixels()->previewFull == QSize(2560, 1920),
              "Large JPEG open");
      s.sample(1200, 900);
      s.viewport(QRect(1000, 800, 512, 512), QSize(512, 512));
      waitFor(s);
      awaitSample([&] { return s.pixel().value("valid").toBool(); });

      s.open(multiIco);
      waitFor(s);
      require(s.error().isEmpty() && s.subresourceCount() == 2,
              "Multi-entry ICO subresources");
      s.selectSubresource(1);
      s.selectSubresource(0);
      s.selectSubresource(1);
      waitFor(s);
      require(s.error().isEmpty() && s.selected() == 1 &&
                  s.pixels()->previewFull == QSize(32, 32),
              "Rapid subresource switch settles on latest");

      // Animated GIF & WebP rapid frame seeking + sampling.
      for (const QString &anim : {animGif, animWebp}) {
        s.open(anim);
        waitFor(s);
        require(s.error().isEmpty() && s.animated() && s.frameCount() == 3,
                "Animated fixture loaded");
        for (int i = 0; i < 12; ++i) {
          s.seekFrame(i % 3);
          s.sample(i % 3, i % 2);
        }
        waitFor(s);
        require(s.error().isEmpty() && s.frame() == 2,
                "Rapid animation seek settled cleanly");
      }

      // Direct PNG & JPEG pre-cancelled and mid-decode cancellation paths
      // (verifies noinline setjmp/longjmp boundaries return Cancelled reliably).
      const Limits previewLimits{512ULL * 1024 * 1024, 512ULL * 1024 * 1024,
                                 INT_MAX, 65536, 256, true};
      for (const QString &file : {largePngB, largeJpg}) {
        auto doc = ImageDocument::open(
            std::filesystem::path(file.toStdWString()), previewLimits);
        // 1. Deterministic pre-cancelled token must always throw Cancelled.
        {
          std::stop_source preStop;
          preStop.request_stop();
          bool gotCancelled = false;
          try {
            static_cast<void>(
                doc.decode_preview(0, {0, 0, 2048, 1536, 1024, 768},
                                   preStop.get_token()));
          } catch (const skeletal::Failure &e) {
            gotCancelled = (e.error.code == ErrorCode::Cancelled);
          }
          require(gotCancelled,
                  "Pre-cancelled PNG/JPEG preview must deterministically report Cancelled");
        }
        // 2. Concurrent mid-decode cancellation must never crash and, if caught
        //    mid-stream, must report ErrorCode::Cancelled cleanly.
        std::stop_source stop;
        std::atomic<bool> started{false};
        std::thread canceller([&] {
          while (!started.load(std::memory_order_acquire))
            std::this_thread::yield();
          stop.request_stop();
        });
        try {
          started.store(true, std::memory_order_release);
          static_cast<void>(
              doc.decode_preview(0, {0, 0, 2048, 1536, 1024, 768},
                                 stop.get_token()));
        } catch (const skeletal::Failure &e) {
          require(e.error.code == ErrorCode::Cancelled,
                  "Mid-decode cancellation must report Cancelled");
        }
        canceller.join();
      }
      // Truncated PNG and JPEG must report structured InvalidArgument/Unsupported
      // cleanly through setjmp/longjmp without crashing or leaking libpng/libjpeg.
      const QString badPng = temp.filePath("truncated.png");
      const QString badJpg = temp.filePath("truncated.jpg");
      {
        QFile f(png1024A);
        require(f.open(QIODevice::ReadOnly), "Read PNG for truncation");
        const auto partial = f.read(128);
        writeBytes(badPng, partial.constData(),
                   static_cast<std::size_t>(partial.size()));
      }
      {
        QFile f(largeJpg);
        require(f.open(QIODevice::ReadOnly), "Read JPEG for truncation");
        const auto partial = f.read(256);
        writeBytes(badJpg, partial.constData(),
                   static_cast<std::size_t>(partial.size()));
      }
      for (const QString &corrupt : {badPng, badJpg}) {
        bool rejected = false;
        try {
          auto doc = ImageDocument::open(
              std::filesystem::path(corrupt.toStdWString()), previewLimits);
          static_cast<void>(doc.decode_preview(0, {0, 0, 1, 1, 1, 1}));
        } catch (const skeletal::Failure &) {
          rejected = true;
        }
        require(rejected, "Truncated PNG/JPEG must reject cleanly");
      }
      ++cases;
    }

    // 6. Lock-order regression: open() waiting on ImageAdmission must not hold
    //    ImageReadLease (FILE_SHARE_READ only) blocking external writes for
    //    either non-GIF PNG or GIF inputs.
    {
      const QString lockPng = temp.filePath("admission-lock-order.png");
      const QString lockGif = temp.filePath("admission-lock-order.gif");
      makeTransparentPng(lockPng, 1024, 1024, 42, 80, 140, 120);
      writeBytes(lockGif, gifBytes.constData(),
                 static_cast<std::size_t>(gifBytes.size()));

      const auto awaitExclusiveWrite = [](const QString &target) {
        const auto native = nativeImagePath(std::filesystem::path(target.toStdWString()));
        QElapsedTimer retry;
        retry.start();
        while (retry.elapsed() < 2000) {
          const HANDLE handle = CreateFileW(native.c_str(), GENERIC_WRITE, 0,
                                            nullptr, OPEN_EXISTING, 0, nullptr);
          if (handle != INVALID_HANDLE_VALUE) {
            CloseHandle(handle);
            return true;
          }
          const DWORD err = GetLastError();
          if (err != ERROR_SHARING_VIOLATION)
            return false;
          QCoreApplication::processEvents(QEventLoop::AllEvents, 2);
          std::this_thread::yield();
        }
        return false;
      };

      // Non-GIF PNG branch.
      {
        ImageSession gatedPng;
        auto writeGate = std::make_unique<ImageAdmission>(true);
        gatedPng.open(lockPng);
        // Let the worker enter load() and park on ImageAdmission before probing.
        QElapsedTimer settle;
        settle.start();
        while (settle.elapsed() < 100)
          QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        require(gatedPng.busy(), "PNG load must remain blocked while ImageAdmission is held");
        require(awaitExclusiveWrite(lockPng),
                "PNG load waiting on ImageAdmission must not block external writers");
        makeTransparentPng(lockPng, 1024, 1024, 212, 80, 140, 120);
        require(gatedPng.busy(), "PNG load must stay blocked until ImageAdmission releases");
        writeGate.reset();
        waitFor(gatedPng);
        require(gatedPng.error().isEmpty() && gatedPng.path() == lockPng &&
                    gatedPng.pixels() &&
                    std::to_integer<int>(
                        gatedPng.pixels()->source.channels[0].samples.bytes[0]) == 212,
                "PNG load must reopen and decode the updated file after admission");
      }

      // GIF branch.
      {
        ImageSession gatedGif;
        auto writeGate = std::make_unique<ImageAdmission>(true);
        gatedGif.open(lockGif);
        QElapsedTimer settle;
        settle.start();
        while (settle.elapsed() < 100)
          QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        require(gatedGif.busy(), "GIF load must remain blocked while ImageAdmission is held");
        require(awaitExclusiveWrite(lockGif),
                "GIF load waiting on ImageAdmission must not block external writers");
        writeBytes(lockGif, gifBytes.constData(),
                   static_cast<std::size_t>(gifBytes.size()));
        require(gatedGif.busy(), "GIF load must stay blocked until ImageAdmission releases");
        writeGate.reset();
        waitFor(gatedGif);
        require(gatedGif.error().isEmpty() && gatedGif.path() == lockGif &&
                    gatedGif.frameCount() == 3,
                "GIF load must complete cleanly after external write and admission release");
      }
      ++cases;
    }

    // 7. Reentrancy in setSampleSize() and stepFrame(), plus GifDecoder bounds.
    {
      ImageSession reenterSize;
      reenterSize.open(largePngA);
      waitFor(reenterSize);
      reenterSize.sample(100, 120);
      awaitSample([&] {
        return reenterSize.pixel().value("valid").toBool() &&
               reenterSize.pixel().value("x").toInt() == 100;
      });
      bool clearedInSlot = false;
      int pixelEmitsAfterClear = 0;
      const auto pixelConn = QObject::connect(
          &reenterSize, &ImageSession::pixelChanged, &reenterSize, [&] {
            if (clearedInSlot)
              ++pixelEmitsAfterClear;
          });
      const auto sizeConn = QObject::connect(
          &reenterSize, &ImageSession::sampleSizeChanged, &reenterSize, [&] {
            if (!clearedInSlot) {
              reenterSize.clear();
              clearedInSlot = true;
            }
          });
      reenterSize.setSampleSize(3);
      QObject::disconnect(sizeConn);
      QObject::disconnect(pixelConn);
      require(clearedInSlot && pixelEmitsAfterClear == 0 &&
                  !reenterSize.available() && !reenterSize.busy() &&
                  !reenterSize.sampleLocked() &&
                  !reenterSize.pixel().contains("x"),
              "setSampleSize() must not re-sample old coordinates after reentrant clear()");

      ImageSession reenterStep;
      reenterStep.open(animGif);
      waitFor(reenterStep);
      reenterStep.seekFrame(2);
      waitFor(reenterStep);
      require(reenterStep.frame() == 2 && reenterStep.error().isEmpty(),
              "GIF seek to frame 2 before stepFrame() reentrancy test");
      bool switchedInAnim = false;
      const auto animConn = QObject::connect(
          &reenterStep, &ImageSession::animationChanged, &reenterStep, [&] {
            if (!switchedInAnim) {
              switchedInAnim = true;
              reenterStep.open(animWebp);
            }
          });
      reenterStep.stepFrame(-1);
      QObject::disconnect(animConn);
      waitFor(reenterStep);
      require(switchedInAnim && reenterStep.path() == animWebp &&
                  reenterStep.error().isEmpty() && reenterStep.frame() == 0,
              "stepFrame() must not seek a newly opened file to the old target frame");

      require(!formaview::imaging::GifDecoder::canExportCanvas(QSize(0, 0)) &&
                  !formaview::imaging::GifDecoder::canExportCanvas(QSize(0, 1)) &&
                  !formaview::imaging::GifDecoder::canExportCanvas(QSize(1, 0)) &&
                  formaview::imaging::GifDecoder::canExportCanvas(QSize(1, 1)),
              "GifDecoder::canExportCanvas must reject zero dimensions");
      ++cases;
    }
  }
  return {{"passed", true},
          {"cases", cases},
          {"gui_paint_verified", false},
          {"gpu_upload_verified", false}};
}
QJsonObject benchmark(const QString &directory) {
  const auto files =
      QDir(directory).entryInfoList({"*.tga"}, QDir::Files, QDir::Name);
  require(files.size() >= 2, "At least two TGA samples required");
  QJsonArray stages, requests;
  // An isolated call chain measures decoding/preparation without inventing a
  // GPU timestamp. Session end-to-end measurements below use the actual host.
  for (const auto &file : files) {
    QElapsedTimer clock;
    clock.start();
    auto document = ImageDocument::open(
        std::filesystem::path(file.absoluteFilePath().toStdWString()),
        {512ULL * 1024 * 1024, 512ULL * 1024 * 1024, 16384, 65536, 256}, {});
    const double opened = ms(clock);
    clock.restart();
    ImagePixels pixels;
    pixels.source = document.decode(0, {});
    const double decoded = ms(clock);
    for (std::size_t c = 0; c < pixels.source.channels.size(); ++c) {
      pixels.bytes += pixels.source.channels[c].samples.bytes.size();
      for (int n = 0; n != 4; ++n)
        if (pixels.source.channels[c].name ==
            std::array<std::string, 4>{"R", "G", "B", "A"}[n])
          pixels.mapping[n] = static_cast<int>(c);
    }
    clock.restart();
    pixels.prepareUpload({});
    const double prepared = ms(clock);
    stages.append(QJsonObject{
        {"file", file.fileName()},
        {"document_open_ms", opened},
        {"decode_ms", decoded},
        {"prepare_upload_ms", prepared},
        {"upload_bytes", static_cast<qint64>(pixels.uploadBytes())},
        {"retained_bytes", static_cast<qint64>(pixels.bytes)},
        {"width", static_cast<qint64>(pixels.source.data_window.width)},
        {"height", static_cast<qint64>(pixels.source.data_window.height)}});
  }
  ImageSession session;
  QElapsedTimer clock, heartbeatClock;
  double busySignal = -1, maxGap = 0;
  QObject::connect(&session, &ImageSession::changed, &session, [&] {
    if (session.busy() && busySignal < 0)
      busySignal = ms(clock);
  });
  QTimer heartbeat;
  heartbeat.setInterval(1);
  QObject::connect(&heartbeat, &QTimer::timeout, &session, [&] {
    maxGap = std::max(maxGap, ms(heartbeatClock));
    heartbeatClock.restart();
  });
  std::map<QString, std::weak_ptr<const ImagePixels>> previous;
  const auto load = [&](int index, const QString &label) {
    const auto path = files[index].absoluteFilePath();
    busySignal = -1;
    maxGap = 0;
    clock.start();
    heartbeatClock.start();
    heartbeat.start();
    session.open(path);
    const auto callMs = ms(clock);
    while (session.busy() && clock.elapsed() < 60000) {
      QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
      QThread::msleep(1);
    }
    const auto ready = ms(clock);
    heartbeat.stop();
    require(!session.busy() && session.error().isEmpty() &&
                session.path() == path,
            "ImageSession open must complete successfully");
    const auto pixels = session.pixels();
    const bool hit = previous[path].lock() == pixels;
    previous[path] = pixels;
    const auto hash = normalizedHash(*pixels);
    requests.append(
        QJsonObject{{"label", label},
                    {"file", files[index].fileName()},
                    {"open_call_ms", callMs},
                    {"busy_signal_ms", busySignal},
                    {"ready_signal_ms", ready},
                    {"event_loop_max_gap_ms", maxGap},
                    {"cache_hit", hit},
                    {"source_sha256", pixels->info.value("sha256").toString()},
                    {"normalized_upload_sha256", QString::fromLatin1(hash)},
                    {"retained_bytes", static_cast<qint64>(pixels->bytes)},
                    {"memory", memory()}});
    std::cout << label.toStdString() << " ready_ms=" << ready << " hit=" << hit
              << std::endl;
  };
  load(0, "session-cold-A");
  load(0, "hot-A");
  load(1, "switch-B");
  load(0, "return-A");
  for (int n = 0; n != 3; ++n) {
    load(1, "repeat-B");
    load(0, "repeat-A");
  }
  for (int n = 0; n < files.size(); ++n)
    load(n, "directory-forward");
  for (int n = static_cast<int>(files.size()) - 1; n >= 0; --n)
    load(n, "directory-backward");
  session.clear();
  return {{"stages", stages},
          {"requests", requests},
          {"gui_paint_verified", false},
          {"gpu_upload_verified", false},
          {"cache_conditions",
           "CPU/session cold means a new session; OS cache is not cleared. "
           "Stage measurements precede session measurements."}};
}
} // namespace
int main(int argc, char **argv) {
  QCoreApplication app(argc, argv);
  try {
    if ((argc == 2 || argc == 3) && app.arguments()[1] == "--stability-stress") {
      QTemporaryDir dir;
      require(dir.isValid(), "Create stability stress temp dir");
      const auto makePng = [](const QString &path, int w, int h, int seed) {
        QImage img(w, h, QImage::Format_RGBA8888);
        for (int y = 0; y < h; ++y) {
          auto *row = img.scanLine(y);
          for (int x = 0; x < w; ++x) {
            row[x * 4 + 0] = static_cast<uchar>((x + seed) & 255);
            row[x * 4 + 1] = static_cast<uchar>((y + seed * 3) & 255);
            row[x * 4 + 2] = static_cast<uchar>(((x ^ y) + seed) & 255);
            row[x * 4 + 3] = static_cast<uchar>((x + y) % 19 == 0 ? 0 : 180);
          }
        }
        require(img.save(path, "PNG", 90), "Save stress PNG");
      };
      QString png1024A = argc == 3 ? app.arguments()[2] : QString{};
      if (png1024A.isEmpty() || !QFileInfo::exists(png1024A)) {
        png1024A = dir.filePath("stress-1024-a.png");
        makePng(png1024A, 1024, 1024, 11);
      }
      const QString png1024B = dir.filePath("stress-1024-b.png");
      const QString largePng = dir.filePath("stress-large-3072.png");
      const QString jpgFile = dir.filePath("stress-2560.jpg");
      const QString gifFile = dir.filePath("stress-anim.gif");
      const QString webpFile =
          QFileInfo(QString::fromUtf8(__FILE__))
              .dir()
              .filePath("fixtures/preview-animation.webp");
      makePng(png1024B, 1024, 1024, 77);
      {
        QImage base(png1024A);
        require(!base.isNull() &&
                    base.convertToFormat(QImage::Format_RGBA8888)
                        .scaled(3072, 3072)
                        .save(largePng, "PNG", 90),
                "Prepare large stress PNG");
        require(base.convertToFormat(QImage::Format_RGB888)
                    .scaled(2560, 1920)
                    .save(jpgFile, "JPEG", 80),
                "Prepare stress JPEG");
      }
      {
        QFile out(gifFile);
        const auto gifBytes = QByteArray::fromBase64(QByteArrayLiteral(
            "R0lGODlhBAADAIEAAP8AAAAAAAAAAAAAACH/C05FVFNDQVBFMi4wAwECAAAh+QQEA"
            "wAAACwAAAAABAADAAAICAABCBxIUGBAACH5BAUHAAAALAAAAAAEAAMAgQAAAAD/AA"
            "AAAAAAAAgLAAEIFBggwECBAQEAIfkECQsAAAAsAAAAAAMAAgCBAAAAAAD/AAAAAAA"
            "ACAcAAwAYODAgADs="));
        require(out.open(QIODevice::WriteOnly) &&
                    out.write(gifBytes) == gifBytes.size(),
                "Write stress GIF");
      }
      const std::array<QString, 5> files{png1024A, png1024B, largePng, gifFile,
                                         webpFile};
      int totalSwitches = 0;
      int totalSamples = 0;
      ImageSession session;
      bool reenterEnabled = false;
      int reenterCount = 0;
      QObject::connect(&session, &ImageSession::changed, &session, [&] {
        if (reenterEnabled && !session.busy() && reenterCount < 40) {
          ++reenterCount;
          session.open(files[static_cast<std::size_t>(reenterCount) %
                             files.size()]);
          ++totalSwitches;
        }
      });
      // Phase A: 1,500+ rapid file switches including repeated 1024x1024 opens,
      //          A/B/A, reentrant completion switches, and clear().
      reenterEnabled = true;
      for (int i = 0; i < 1500; ++i) {
        if (i % 5 == 0)
          session.open(png1024A);
        else
          session.open(files[static_cast<std::size_t>(i) % files.size()]);
        ++totalSwitches;
        if (i % 97 == 0)
          session.clear();
        if (i % 7 == 0)
          QCoreApplication::processEvents(QEventLoop::AllEvents, 1);
      }
      reenterEnabled = false;
      session.open(png1024A);
      ++totalSwitches;
      waitFor(session);
      require(session.error().isEmpty() && session.path() == png1024A,
              "Stress phase A settled on 1024x1024 PNG");

      // Phase B: 2,500+ rapid samples across 1024x1024 PNG, large 3072x3072 PNG,
      //          large JPEG, GIF, and animated WebP with interleaved open(),
      //          viewport(), setSampleSize(), and clear().
      for (int round = 0; round < 20; ++round) {
        session.open(png1024A);
        ++totalSwitches;
        waitFor(session);
        require(session.error().isEmpty(), "Stress 1024 PNG");
        for (int i = 0; i < 80; ++i) {
          session.sample((i * 13 + round) % 1024, (i * 17 + round) % 1024);
          ++totalSamples;
        }
        session.open(largePng);
        ++totalSwitches;
        waitFor(session);
        require(session.error().isEmpty(), "Stress large PNG");
        for (int i = 0; i < 80; ++i) {
          session.sample((i * 29 + round) % 3072, (i * 23 + round) % 3072);
          ++totalSamples;
          if (i == 20)
            session.viewport(QRect(100, 100, 640, 640), QSize(640, 640));
          if (i == 40)
            session.setSampleSize((round % 2) ? 3 : 5);
          if (i % 10 == 0)
            QCoreApplication::processEvents(QEventLoop::AllEvents, 1);
        }
        session.setSampleSize(1);
        session.open(round % 2 ? jpgFile : webpFile);
        ++totalSwitches;
        if (round % 3 == 0) {
          session.sample(10, 10);
          ++totalSamples;
          session.open(gifFile);
          ++totalSwitches;
        }
        if (round % 4 == 0) {
          session.clear();
          ++totalSwitches;
        }
        QCoreApplication::processEvents(QEventLoop::AllEvents, 2);
      }
      // Phase C: 1,500 more ultra-fast unwaited switches & samples + mid-flight
      //          session destructions.
      for (int i = 0; i < 1500; ++i) {
        session.open(files[static_cast<std::size_t>(i) % files.size()]);
        ++totalSwitches;
        session.sample(i % 1024, (i * 7) % 1024);
        ++totalSamples;
        if (i % 15 == 0)
          QCoreApplication::processEvents(QEventLoop::AllEvents, 1);
      }
      session.open(png1024A);
      ++totalSwitches;
      waitFor(session);
      require(session.error().isEmpty() && session.path() == png1024A,
              "Stress phase C settled cleanly");
      for (int i = 0; i < 16; ++i) {
        ImageSession transient;
        transient.open(i % 2 ? largePng : png1024A);
        if (i % 3 == 0)
          waitFor(transient);
        transient.sample(100 + i * 11, 200 + i * 13);
        ++totalSamples;
        if (i % 2 == 0)
          transient.viewport(QRect(50, 50, 400, 400), QSize(400, 400));
        QCoreApplication::processEvents(QEventLoop::AllEvents, 1);
      }
      std::cout << "Stability stress passed: switches=" << totalSwitches
                << " samples=" << totalSamples << std::endl;
      return 0;
    }
    if (argc == 3 && app.arguments()[1] == "--sample-stress") {
      QTemporaryDir dir;
      const QString original = app.arguments()[2];
      const QString large = dir.filePath("large.png");
      QImage image(original);
      require(dir.isValid() && !image.isNull() && image.scaled(3072,3072).save(large), "Prepare large test");
      ImageSession session;
      for (int round = 0; round < 12; ++round) {
        session.open(original);
        waitFor(session);
        require(session.error().isEmpty(), "Original load");
        for (int i = 0; i < 500; ++i)
          session.sample(i % image.width(), i % image.height());
        session.open(large);
        waitFor(session);
        require(session.error().isEmpty(), "Large load");
        for (int i = 0; i < 500; ++i) {
          session.sample(i, 2500 + i);
          QElapsedTimer elapsed;
          elapsed.start();
          do {
            QCoreApplication::processEvents();
          } while (elapsed.nsecsElapsed() < (i % 40 + 1) * 50000);
        }
        if (round % 2) {
          QElapsedTimer elapsed;
          elapsed.start();
          while (!session.pixel().value("valid").toBool() && elapsed.elapsed() < 5000) {
            QCoreApplication::processEvents();
            QThread::msleep(1);
          }
          require(session.pixel().value("valid").toBool() && session.pixel().value("x").toInt() == 499, "Latest sample");
        }
        session.clear();
        std::cout << "round " << round << std::endl;
      }
      return 0;
    }
    if (argc == 4 && app.arguments()[1] == "--gif-preview-samples") {
      QJsonArray frames;
      for (const auto &file :
           QDir(app.arguments()[2]).entryInfoList({"*.gif"}, QDir::Files)) {
        ImageSession session;
        session.open(file.absoluteFilePath());
        waitFor(session);
        require(session.error().isEmpty(), qPrintable(session.error()));
        const int count = session.frameCount();
        for (int frame = 0; frame < count; ++frame) {
          session.seekFrame(frame);
          waitFor(session);
          for (int view = 0; view < 2; ++view) {
            const auto before = session.pixels();
            const auto full = before->previewFull;
            if (view) {
              session.viewport(
                  QRect(full.width() / 3, full.height() / 3,
                        std::min(47, full.width() - full.width() / 3),
                        std::min(31, full.height() - full.height() / 3)),
                  QSize(47, 31));
              waitFor(session);
            }
            require(session.error().isEmpty(), qPrintable(session.error()));
            const auto p = session.pixels();
            require(session.overview() && session.overview()->info["frame"] == p->info["frame"],
                    "GIF overview must belong to the current frame");
            require(session.overview()->previewRegion == QRect(QPoint(),full), "GIF full overview");
            const auto w = p->source.data_window.width,
                       h = p->source.data_window.height;
            QByteArray rgba(qsizetype(w * h * 4), Qt::Uninitialized);
            for (std::uint64_t n = 0; n < w * h; ++n)
              for (std::size_t c = 0; c < 4; ++c)
                rgba[qsizetype(n * 4 + c)] =
                    char(std::to_integer<unsigned char>(
                        p->source.channels[c].samples.bytes[n]));
            const auto r = p->previewRegion;
            frames.append(QJsonObject{
                {"file", file.absoluteFilePath()},
                {"frame", frame},
                {"x", r.x()},
                {"y", r.y()},
                {"width", r.width()},
                {"height", r.height()},
                {"outputWidth", int(w)},
                {"outputHeight", int(h)},
                {"sha256",
                 QString::fromLatin1(digest(rgba.constData(), rgba.size()))},
                {"retainedBytes", qint64(p->bytes)},
                {"memory", memory()}});
          }
          // Reset the whole-canvas request before the next frame.
          session.viewport(QRect(QPoint(), session.pixels()->previewFull),
                           QSize(2048, 2048));
          waitFor(session);
        }
      }
      require(!frames.isEmpty(), "No GIF fixtures");
      save(app.arguments()[3], QJsonObject{{"frames", frames}});
      return 0;
    }
    if (argc == 3 && app.arguments()[1] == "--make-preview-fixtures") {
      const QDir root(app.arguments()[2]);
      require(!root.exists(), "Use a fresh preview fixture directory");
      require(QDir().mkpath(root.absolutePath()), "Cannot create fixtures");
      ImageSubresource source;
      source.data_window = source.display_window = {0, 0, 4096, 2304};
      for (int c = 0; c < 4; ++c) {
        Buffer b;
        b.scalar = ScalarType::UInt8;
        b.element_count = 4096ULL * 2304;
        b.bytes.resize(b.element_count);
        for (std::size_t y = 0; y < 2304; ++y)
          for (std::size_t x = 0; x < 4096; ++x)
            b.bytes[y * 4096 + x] =
                std::byte((x * (c + 1) + y * (c + 3) + c * 41) % 256);
        source.channels.push_back({std::array{"R", "G", "B", "A"}[c],
                                   std::move(b), SampleEncoding::UNorm});
      }
      const auto write = [&](const QString &name,
                             const std::vector<std::byte> &bytes) {
        QFile file(root.filePath(name));
        require(file.open(QIODevice::WriteOnly | QIODevice::NewOnly),
                "Cannot write fixture");
        require(file.write(reinterpret_cast<const char *>(bytes.data()),
                           qsizetype(bytes.size())) == qsizetype(bytes.size()),
                "Short fixture write");
      };
      RasterEncodeOptions raster;
      raster.target = RasterTarget::Png;
      raster.alpha = AlphaMode::Straight;
      write("large-rgba.png", encode_raster(source, raster));
      auto rgb8 = source;
      rgb8.channels.pop_back();
      raster.target = RasterTarget::Bmp;
      raster.alpha = AlphaMode::Absent;
      write("large-rgb.bmp", encode_raster(rgb8, raster));
      ExtendedEncodeOptions extended;
      extended.target = ExtendedRasterTarget::Tiff;
      extended.alpha = AlphaMode::Straight;
      write("large-rgba.tiff", encode_extended(source, extended));
      extended.target = ExtendedRasterTarget::Webp;
      write("large-rgba.webp", encode_extended(source, extended));
      ProfessionalEncodeOptions pro;
      pro.target = ProfessionalTarget::Dds;
      pro.alpha = AlphaMode::Straight;
      write("large-rgba.dds", encode_professional(source, pro));
      for (auto &c : source.channels) {
        std::vector<std::byte> wide(c.samples.bytes.size() * 2);
        for (std::size_t n = 0; n < c.samples.bytes.size(); ++n) {
          const std::uint16_t v = std::uint16_t(
              std::to_integer<unsigned char>(c.samples.bytes[n]) * 257U +
              (n % 3));
          std::memcpy(wide.data() + n * 2, &v, 2);
        }
        c.samples.scalar = ScalarType::UInt16;
        c.samples.bytes = std::move(wide);
      }
      raster.target = RasterTarget::Png;
      raster.alpha = AlphaMode::Straight;
      write("large-rgba16.png", encode_raster(source, raster));
      for (auto &c : source.channels) {
        std::vector<std::byte> numeric(c.samples.element_count * 4);
        for (std::size_t n = 0; n < c.samples.element_count; ++n) {
          std::uint16_t v;
          std::memcpy(&v, c.samples.bytes.data() + n * 2, 2);
          const float f = float(v) / 16384.F - 1.F;
          std::memcpy(numeric.data() + n * 4, &f, 4);
        }
        c.samples.scalar = ScalarType::Float32;
        c.samples.bytes = std::move(numeric);
        c.encoding = SampleEncoding::Numeric;
      }
      extended.target = ExtendedRasterTarget::Tiff;
      write("large-float.tiff", encode_extended(source, extended));
      source.data_window.x = -17;
      source.data_window.y = 23;
      source.display_window = {-31, -7, 4200, 2400};
      pro.target = ProfessionalTarget::Exr;
      write("large-scanline.exr", encode_professional(source, pro));
      pro.exr_tiled = true;
      write("large-tiled.exr", encode_professional(source, pro));
      source.data_window = source.display_window = {0, 0, 4096, 2304};
      source.channels.pop_back();
      // RGBE does not encode negative values.
      for (auto &c : source.channels)
        for (std::size_t n = 0; n < c.samples.element_count; ++n) {
          float f;
          std::memcpy(&f, c.samples.bytes.data() + n * 4, 4);
          f = std::max(f, 0.F);
          std::memcpy(c.samples.bytes.data() + n * 4, &f, 4);
        }
      pro.target = ProfessionalTarget::Hdr;
      pro.allow_lossy = true;
      write("large.hdr", encode_professional(source, pro));
      std::cout << "Created large preview fixtures\n";
      return 0;
    }
    if (argc == 4 && app.arguments()[1] == "--navigation-benchmark") {
      QJsonArray files;
      for (const auto &file : QDir(app.arguments()[2]).entryInfoList({"*.jpg","*.tga"},QDir::Files,QDir::Name)) {
        ImageSession session;
        QElapsedTimer elapsed;
        elapsed.start();
        session.open(file.absoluteFilePath());
        waitFor(session);
        require(session.error().isEmpty(), "Benchmark initial preview");
        const auto initial=ms(elapsed);
        std::vector<std::weak_ptr<const ImagePixels>> cold;
        QJsonArray passes;
        for (int pass=0;pass<2;++pass) {
          QJsonArray timings;
          int hits=0;
          for (int i=0;i<12;++i) {
            elapsed.restart();
            session.viewport(QRect(101+(i%4)*227,203+(i/4)*193,1101,901),QSize(1101,901));
            waitFor(session);
            require(session.error().isEmpty(), "Benchmark region preview");
            timings.append(ms(elapsed));
            if (!pass) cold.push_back(session.pixels());
            else if (cold[std::size_t(i)].lock()==session.pixels()) ++hits;
          }
          if (pass)
            require(hits==12,"All twelve previously visited regions must remain cached");
          passes.append(QJsonObject{{"region_ms",timings},{"hits",hits},{"memory",memory()}});
        }
        files.append(QJsonObject{{"file",file.fileName()},{"initial_ms",initial},{"passes",passes}});
      }
      require(files.size()==3,"Benchmark requires the three original image samples");
      save(app.arguments()[3],QJsonObject{{"files",files}});
      return 0;
    }
    if (argc == 4 && app.arguments()[1] == "--preview-navigation") {
      QImageReader::setAllocationLimit(32);
      auto document = ImageDocument::open(std::filesystem::path(app.arguments()[2].toStdWString()),
                                        {512ULL*1024*1024, 512ULL*1024*1024, INT_MAX, 65536, 256, true});
      const auto patch = document.decode_preview(0, {113, 227, 5001, 5001, 1536, 1536});
      require(patch.data_window.width == 1536, "Unaligned reduced JPEG region");
      ImageSession session;
      session.open(app.arguments()[2]);
      waitFor(session);
      require(session.error().isEmpty() && session.overview(), "Full overview available");
      QJsonArray steps;
      const auto full = session.pixels()->previewFull;
      for (int repeat = 0; repeat < 3; ++repeat)
        for (const auto region : {QRect(113,227,5001,5001), QRect(2331,1317,3301,2903),
                                  QRect(6001,6003,1001,1003), QRect(0,0,2001,1003),
                                  QRect(QPoint(),full)}) {
          const auto base = session.overview();
          session.viewport(region,QSize(1536,1536));
          require(!session.busy(), "Refinement must not block the viewer");
          require(session.overview() == base, "Keep overview while refining");
          if (repeat == 0 && region.x() == 113) {
            session.sample(full.width()/2,full.height()/2);
            session.setSamplePinned(true);
          }
          waitFor(session);
          QElapsedTimer sampleWait;
          sampleWait.start();
          while (!session.samplePinned() && sampleWait.elapsed()<10000) {
            QCoreApplication::processEvents(QEventLoop::AllEvents,5);
            QThread::msleep(1);
          }
          require(session.samplePinned(), "Exact pixel picking remains usable while refining");
          require(session.error().isEmpty(), "Navigation decode failed");
          require(session.pixels()->previewRegion == region, "Publish requested region");
          require(session.overview()->previewRegion == QRect(QPoint(),full), "Full overview coverage");
          require(session.overview()->info["sha256"] == session.pixels()->info["sha256"], "Overview identity");
          require(session.overview()->uploadBytes() <= 2048ULL*2048*4, "Bounded overview");
          require(session.pixels()->uploadBytes() <= 2048ULL*2048*4, "Bounded detail");
          steps.append(QJsonObject{{"x",region.x()},{"y",region.y()}, {"width",region.width()},
                                   {"height",region.height()},{"memory",memory()}});
        }
      save(app.arguments()[3], QJsonObject{{"unaligned_region", true}, {"navigation",steps}});
      return 0;
    }
    if (argc == 4 && app.arguments()[1] == "--exr-preview-benchmark") {
      QElapsedTimer clock;
      clock.start();
      const auto files = QDir(app.arguments()[2]).entryInfoList(
          {"*.exr"}, QDir::Files, QDir::Name);
      const auto enumerate = ms(clock);
      require(files.size() >= 6, "EXR benchmark requires at least six files");
      auto largest = files;
      std::stable_sort(largest.begin(), largest.end(),
                       [](const QFileInfo &a, const QFileInfo &b) {
                         return a.size() > b.size();
                       });
      QJsonArray results;
      for (const auto &file : {files[0], files[files.size() / 4],
                               files[files.size() / 2], files.back(),
                               largest[0], largest[1]}) {
        auto document = ImageDocument::open(
            std::filesystem::path(file.absoluteFilePath().toStdWString()),
            {512ULL * 1024 * 1024, 512ULL * 1024 * 1024, 16384, 65536, 256,
             true}, {});
        const auto full = document.description().subresources.front().data_window;
        require(full.width == 8192 && full.height == 2048, "Expected cloud EXR dimensions");
        ImageSession session;
        clock.restart();
        session.open(file.absoluteFilePath());
        waitFor(session);
        const auto sessionMs = ms(clock);
        require(session.error().isEmpty() && session.pixels(), "EXR preview session");
        const auto pixels = session.pixels();
        QJsonArray passes;
        for (const auto request : {PreviewRequest{0, 0, full.width, full.height, 2048, 512},
                                   PreviewRequest{0, 0, full.width, full.height, 160, 40},
                                   PreviewRequest{153, 127, 257, 123, 257, 123}}) {
          QJsonArray times;
          QString checksum;
          for (int attempt = 0; attempt != 3; ++attempt) {
            clock.restart();
            const auto image = document.decode_preview(0, request, {});
            times.append(ms(clock));
            const auto channels = [&] {
              QCryptographicHash hash(QCryptographicHash::Sha256);
              for (const auto &channel : image.channels) {
                const auto &buffer = channel.samples.bytes;
                hash.addData(QByteArrayView(reinterpret_cast<const char *>(buffer.data()),
                                            static_cast<qsizetype>(buffer.size())));
              }
              return QString::fromLatin1(hash.result().toHex());
            }();
            require(checksum.isEmpty() || checksum == channels, "Repeatable preview pixels");
            checksum = channels;
          }
          passes.append(QJsonObject{{"output_width", static_cast<int>(request.output_width)},
                                    {"decode_ms", times}, {"sha256", checksum}});
        }
        results.append(QJsonObject{{"file", file.fileName()},
                                   {"source_sha256", pixels->info.value("sha256").toString()},
                                   {"session_ready_ms", sessionMs},
                                   {"upload_sha256", QString::fromLatin1(normalizedHash(*pixels))},
                                   {"decode", passes}});
        std::cout << file.fileName().toStdString() << " ready_ms=" << sessionMs << std::endl;
      }
      save(app.arguments()[3], QJsonObject{{"directory_files", files.size()},
                                          {"directory_enumerate_ms", enumerate},
                                          {"samples", results}});
      return 0;
    }
    if (argc == 4 && app.arguments()[1] == "--preview-matrix")
      return previewMatrix(app.arguments()[2], app.arguments()[3]);
    if (argc == 4 && app.arguments()[1] == "--preview-samples") {
      QImageReader::setAllocationLimit(32);
      QJsonArray results;
      const QDir directory(app.arguments()[2]);
      for (const auto &file : directory.entryInfoList(QDir::Files, QDir::Name)) {
        if (!QStringList{"jpg","jpeg","tga","png","bmp","tif","tiff","webp","dds","exr","hdr","ico","gif"}.contains(file.suffix().toLower()))
          continue;
        ImageSession session;
        session.open(file.absoluteFilePath());
        waitFor(session);
        if (!session.error().isEmpty())
          throw std::runtime_error(session.error().toStdString());
        const auto pixels = session.pixels();
        require(bool(pixels), "Preview must produce pixels");
        require(pixels->uploadBytes() <= 2048ULL*2048*4, "Bounded preview texture");
        QJsonArray probes;
        QString regionHash;
        if (!pixels->previewFull.isEmpty()) {
          const auto full=pixels->previewFull;
          for (const auto point : {QPoint(0,0),QPoint(full.width()/2,full.height()/2),QPoint(full.width()-1,full.height()-1),QPoint(full.width()/3,full.height()/3),QPoint(full.width()*2/3,full.height()*2/3)}) {
            session.sample(point.x(),point.y());
            QElapsedTimer elapsed; elapsed.start();
            while(!session.pixel().value("valid").toBool() && elapsed.elapsed()<10000) {
              QCoreApplication::processEvents(QEventLoop::AllEvents,5); QThread::msleep(1);
            }
            require(session.pixel().value("valid").toBool(), "Exact asynchronous pixel sample");
            probes.append(QJsonObject::fromVariantMap(session.pixel()));
          }
          session.viewport(QRect(full.width()/2,full.height()/2,256,192),QSize(256,192));
          waitFor(session);
          require(session.error().isEmpty(), "Native-resolution visible region");
          require(session.pixels()->source.data_window.width<=256, "Region allocation is bounded");
          regionHash=QString::fromLatin1(digest(session.pixels()->uploadData(),qsizetype(session.pixels()->uploadBytes())));
        }
        results.append(QJsonObject{{"file", file.fileName()},
            {"sha256", pixels->info.value("sha256").toString()},
            {"upload_sha256", QString::fromLatin1(normalizedHash(*pixels))},
            {"probes",probes},
            {"region_rgba8_sha256",regionHash},
            {"memory",memory()},
            {"retained_bytes", static_cast<qint64>(pixels->bytes)}});
        session.clear();
      }
      require(results.size() > 0, "No preview samples");
      save(app.arguments()[3], QJsonObject{{"samples", results}});
      std::cout << "Passed preview samples" << std::endl;
      return 0;
    }
    require(argc == 4 && (app.arguments()[1] == "--benchmark" ||
                          app.arguments()[1] == "--regression"),
            "Usage: --benchmark INPUT_DIRECTORY OUTPUT_JSON or --regression "
            "FIXTURE_DIRECTORY OUTPUT_JSON");
    const auto result = app.arguments()[1] == "--benchmark"
                            ? benchmark(app.arguments()[2])
                            : regression(app.arguments()[2]);
    save(app.arguments()[3], result);
    std::cout << "Passed" << std::endl;
    return 0;
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
