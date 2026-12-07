#include "formaview/file_access.hpp"
#include "formaview/image_conversion.hpp"
#include "formaview/image_requests.hpp"
#include <QCoreApplication>
#include <QColorSpace>
#include <QtEndian>
#include <QJsonArray>
#include <QFile>
#include <QTemporaryDir>
#include <fstream>
#include <iostream>

using namespace formaview;
using namespace formaview::imaging;
namespace {
void require(bool ok, const char *message) {
  if (!ok)
    throw std::runtime_error(message);
}
void write(const std::filesystem::path &path,
           const std::vector<std::byte> &bytes) {
  std::ofstream file(path, std::ios::binary);
  file.write(reinterpret_cast<const char *>(bytes.data()),
             static_cast<std::streamsize>(bytes.size()));
  require(static_cast<bool>(file), "Output failed");
}
template <class F> void rejects(F f) {
  try {
    f();
  } catch (const skeletal::Failure &) {
    return;
  }
  throw std::runtime_error("Expected structured rejection");
}
bool loss(const ImageConversionProduct &p, const std::string &code) {
  return std::any_of(p.losses.begin(), p.losses.end(),
                     [&](const auto &l) { return l.code == code; });
}
void profile_layouts(const ImageSubresource &rgba, const std::filesystem::path &root) {
  const auto raw = [](const QColorSpace &space) {
    require(space.isValid(), "Invalid generated colour profile");
    const auto bytes = space.iccProfile();
    require(bytes.size() >= 128, "Missing generated ICC header");
    return std::vector<std::byte>(reinterpret_cast<const std::byte *>(bytes.constData()),
                                 reinterpret_cast<const std::byte *>(bytes.constData()) + bytes.size());
  };
  const auto rgbProfile = raw(QColorSpace(QColorSpace::SRgb));
  const auto grayProfile = raw(QColorSpace(QPointF(0.3127, 0.3290), QColorSpace::TransferFunction::Gamma, 2.2f));
  write(root / "rgb.icc", rgbProfile); write(root / "gray.icc", grayProfile);
  auto rgb = rgba; rgb.channels.pop_back();
  auto gray = rgb; gray.channels.resize(1); gray.channels[0].name = "Y";
  auto grayAlpha = gray; grayAlpha.channels.push_back(rgba.channels.back());
  const auto mismatch = [](const auto &encode) {
    try { encode(); }
    catch (const skeletal::Failure &e) {
      require(e.error.code == ErrorCode::Unsupported &&
                  std::string(e.what()).find("ICC colour model") != std::string::npos,
              "Wrong ICC model mismatch diagnostic");
      return;
    }
    throw std::runtime_error("Encoder accepted an ICC profile for the wrong output colour model");
  };
  const auto check = [&](const ImageSubresource &image, bool isGray, bool hasAlpha) {
    for (const auto target : {ImageTarget::Png, ImageTarget::Jpeg, ImageTarget::Tiff, ImageTarget::Webp}) {
      if ((hasAlpha && target == ImageTarget::Jpeg) || (isGray && target == ImageTarget::Webp)) continue;
      const auto encode = [&](const std::vector<std::byte> &profile) {
        if (target == ImageTarget::Tiff || target == ImageTarget::Webp) {
          ExtendedEncodeOptions o;
          o.target = target == ImageTarget::Tiff ? ExtendedRasterTarget::Tiff : ExtendedRasterTarget::Webp;
          o.alpha = hasAlpha ? AlphaMode::Straight : AlphaMode::Absent;
          o.icc_profile = profile;
          return encode_extended(image, o);
        }
        RasterEncodeOptions o;
        o.target = target == ImageTarget::Png ? RasterTarget::Png : RasterTarget::Jpeg;
        o.alpha = hasAlpha ? AlphaMode::Straight : AlphaMode::Absent;
        o.icc_profile = profile;
        return encode_raster(image, o);
      };
      mismatch([&] { write(root / "mismatched-profile.bin", encode(isGray ? rgbProfile : grayProfile)); });
      const auto &matching = isGray ? grayProfile : rgbProfile;
      const auto path = root / ("matching-" + std::to_string(static_cast<int>(target)) +
                                (isGray ? "-gray" : "-rgb") + (hasAlpha ? "-alpha.bin" : ".bin"));
      write(path, encode(matching));
      const auto doc = ImageDocument::open(path);
      require(doc.semantics(0).icc_profile_sha256 == skeletal::sha256(matching),
              "Matching ICC profile bytes changed");
    }
  };
  check(rgb, false, false); check(rgba, false, true);
  check(gray, true, false); check(grayAlpha, true, true);
  auto largeProfile = rgbProfile;
  largeProfile.resize(150000, std::byte{0}); // Unused ICC padding preserves the transfer tags.
  qToBigEndian<std::uint32_t>(static_cast<std::uint32_t>(largeProfile.size()), largeProfile.data());
  RasterEncodeOptions segmented; segmented.target = RasterTarget::Jpeg; segmented.icc_profile = largeProfile;
  write(root / "large-profile.jpg", encode_raster(rgb, segmented));
  require(ImageDocument::open(root / "large-profile.jpg").semantics(0).icc_profile_sha256 == skeletal::sha256(largeProfile),
          "Multi-segment JPEG ICC bytes changed");
  Limits smallBudget; smallBudget.input_bytes = 10000;
  bool budgetRejected = false;
  try { (void)encode_raster(rgb, segmented, smallBudget); }
  catch (const skeletal::Failure &e) { budgetRejected = e.error.code == ErrorCode::ResourceLimit; }
  require(budgetRejected, "JPEG ICC segments exceeded the output budget");
  const auto path = root / "rgb-profile.png";
  RasterEncodeOptions tagged; tagged.icc_profile = rgbProfile;
  write(path, encode_raster(rgb, tagged));
  const auto doc = ImageDocument::open(path);
  ImageConversionOptions brightened;
  brightened.transform.channels = {{"R","R"},{"G","G"},{"B","B"}};
  brightened.transform.meaning = ImageMeaning::Colour;
  brightened.transform.source_alpha = AlphaMode::Absent;
  brightened.transform.output_scalar = ScalarType::UInt8;
  brightened.transform.quantization = Quantization::ClampRound;
  brightened.transform.exposure = 0.5;
  brightened.transform.transfer = Transfer::SrgbToSrgb;
  write(root / "srgb-brightened.png", prepare_image_conversion(doc, brightened).encoded);
  require(ImageDocument::open(root / "srgb-brightened.png").semantics(0).icc_profile_sha256 ==
          doc.semantics(0).icc_profile_sha256, "sRGB round trip lost the RGB profile");
  brightened.transform.transfer = Transfer::SrgbToLinear;
  rejects([&] { (void)prepare_image_conversion(doc, brightened); });
  for (const auto target : {ImageTarget::Png, ImageTarget::Jpeg, ImageTarget::Tiff}) {
    ImageConversionOptions options; options.target = target; options.allow_lossy = true;
    options.transform.source_alpha = AlphaMode::Absent;
    options.transform.channels = {{"R", "Y"}};
    mismatch([&] { (void)prepare_image_conversion(doc, options); });
    options.metadata = MetadataPolicy::Drop;
    const auto dropped = prepare_image_conversion(doc, options);
    require(loss(dropped, "icc_profile"), "Explicit ICC drop must report loss");
    write(root / "dropped-profile.bin", dropped.encoded);
    const auto decoded = ImageDocument::open(root / "dropped-profile.bin");
    require(decoded.semantics(0).icc_profile_sha256.empty(), "Dropped ICC was retained");
    require(decoded.decode(0).channels.front().samples.bytes == rgb.channels.front().samples.bytes,
            "Metadata drop changed gray channel samples");
  }
  const auto cmykPath = qEnvironmentVariable("FORMAVIEW_TEST_CMYK_PROFILE");
  if (!cmykPath.isEmpty()) {
    QFile file(cmykPath); require(file.open(QIODevice::ReadOnly), "Cannot read CMYK ICC fixture");
    const auto bytes = file.readAll();
    require(bytes.size() >= 128 && bytes.mid(16, 4) == "CMYK", "Fixture is not a CMYK profile");
    const std::vector<std::byte> profile(reinterpret_cast<const std::byte *>(bytes.constData()),
                                      reinterpret_cast<const std::byte *>(bytes.constData()) + bytes.size());
    for (const auto target : {ExtendedRasterTarget::Tiff, ExtendedRasterTarget::Webp}) {
      ExtendedEncodeOptions o; o.target = target; o.icc_profile = profile;
      mismatch([&] { (void)encode_extended(rgb, o); });
    }
    std::cout << "PASS external CMYK ICC rejected for RGB TIFF/WebP\n";
  } else std::cout << "SKIP external CMYK ICC: FORMAVIEW_TEST_CMYK_PROFILE is unset\n";
  std::cout << "PASS RGB/gray ICC output models, exact profile bytes and explicit metadata drop\n";
}
void source_alpha_contract(const ImageSubresource &rgba, const std::filesystem::path &root) {
  bool passed = true;
  for (const bool tiff : {false, true}) {
    const auto path = root / (tiff ? "declared-premultiplied.tiff" : "declared-premultiplied.dds");
    if (tiff) {
      ExtendedEncodeOptions encoded; encoded.target = ExtendedRasterTarget::Tiff;
      encoded.alpha = AlphaMode::Premultiplied; write(path, encode_extended(rgba, encoded));
    } else {
      ProfessionalEncodeOptions encoded; encoded.target = ProfessionalTarget::Dds;
      encoded.alpha = AlphaMode::Premultiplied; write(path, encode_professional(rgba, encoded));
    }
    const auto document = ImageDocument::open(path);
    require(document.semantics(0).alpha == AlphaMode::Premultiplied, "Premultiplied container fixture");
    ImageConversionOptions options; options.target = ImageTarget::Dds;
    for (const auto *name : {"R", "G", "B", "A"}) options.transform.channels.push_back({name, name});
    options.transform.alpha_channel = "A";
    for (const auto declared : {AlphaMode::Straight, AlphaMode::Unknown}) {
      options.transform.source_alpha = declared;
      bool rejected = false;
      try { (void)prepare_image_conversion(document, options); }
      catch (const skeletal::Failure &error) {
        rejected = error.error.code == ErrorCode::InvalidArgument &&
                   std::string(error.what()).find("container alpha") != std::string::npos;
      }
      std::cout << "Source alpha container=" << (tiff ? "TIFF" : "DDS")
                << " declaration=" << static_cast<int>(declared) << " rejected=" << rejected << '\n';
      passed &= rejected;
    }
    options.transform.source_alpha = AlphaMode::Premultiplied;
    const auto product = prepare_image_conversion(document, options);
    const auto output = root / (tiff ? "alpha-tiff-result.dds" : "alpha-dds-result.dds");
    write(output, product.encoded);
    require(ImageDocument::open(output).semantics(0).alpha == AlphaMode::Premultiplied,
            "Matching declaration must preserve container alpha");
  }
  require(passed, "Conflicting source_alpha was accepted");
}
void dds_transfer_contract(const ImageSubresource &rgba, const std::filesystem::path &root) {
  bool passed = true;
  for (const auto format : {29U, 99U}) { // RGBA8_SRGB and BC7_SRGB.
    ProfessionalEncodeOptions encoded;
    encoded.target = ProfessionalTarget::Dds; encoded.dds_format = format;
    encoded.alpha = AlphaMode::Straight; encoded.allow_lossy = true;
    const auto sourcePath = root / ("srgb-" + std::to_string(format) + ".dds");
    write(sourcePath, encode_professional(rgba, encoded));
    const auto source = ImageDocument::open(sourcePath);
    require(source.semantics(0).colour_space == "sRGB", "sRGB fixture tag missing");
    ImageConversionOptions options;
    options.target = ImageTarget::Dds;
    for (const auto *name : {"R", "G", "B", "A"}) options.transform.channels.push_back({name, name});
    options.transform.alpha_channel = "A"; options.transform.source_alpha = AlphaMode::Straight;
    auto product = prepare_image_conversion(source, options);
    const auto outputPath = root / ("srgb-auto-" + std::to_string(format) + ".dds");
    write(outputPath, product.encoded);
    const auto output = ImageDocument::open(outputPath);
    const bool representable = source.decode(0).channels[0].samples.scalar == ScalarType::UInt8;
    const bool valid = representable ? output.semantics(0).colour_space == "sRGB" && !loss(product, "transfer_tag")
                                     : loss(product, "transfer_tag");
    std::cout << "DDS sRGB source=" << format << " default preserves or reports=" << valid << '\n';
    passed &= valid;
    options.transform.output_scalar = ScalarType::UInt8;
    options.transform.quantization = Quantization::ClampRound;
    options.dds_format = 28; // Explicit non-sRGB RGBA8.
    passed &= loss(prepare_image_conversion(source, options), "transfer_tag");
    options.dds_format = 29;
    passed &= !loss(prepare_image_conversion(source, options), "transfer_tag");
    options.dds_format = 0;
    for (const auto target : {ImageTarget::Tga, ImageTarget::Exr, ImageTarget::Hdr}) {
      options.target = target;
      options.transform.output_scalar = target == ImageTarget::Tga ? ScalarType::UInt8 : ScalarType::Float32;
      if (target == ImageTarget::Hdr) {
        options.transform.channels.pop_back(); options.transform.alpha_action = AlphaAction::Drop;
        options.allow_lossy = true;
      }
      passed &= loss(prepare_image_conversion(source, options), "transfer_tag");
    }
  }
  require(passed, "sRGB transfer tag silently lost");
}
void dds_alpha_contract(const ImageSubresource &rgba, const std::filesystem::path &root) {
  // Alpha presence follows the format and declaration, never its pixel values.
  for (const auto mode : {AlphaMode::Absent, AlphaMode::Straight,
                         AlphaMode::Premultiplied, AlphaMode::Unknown}) {
    for (const auto sample : {0U, 127U, 255U}) {
      auto input = rgba;
      std::fill(input.channels[3].samples.bytes.begin(), input.channels[3].samples.bytes.end(), std::byte(sample));
      ProfessionalEncodeOptions encoded;
      encoded.target = ProfessionalTarget::Dds; encoded.alpha = mode;
      if (mode == AlphaMode::Absent) {
        rejects([&] { (void)encode_professional(input, encoded); });
        input.channels.pop_back();
      }
      const auto name = "dds-alpha-" + std::to_string(static_cast<int>(mode)) + '-' + std::to_string(sample);
      write(root / (name + ".dds"), encode_professional(input, encoded));
      const auto doc = ImageDocument::open(root / (name + ".dds"));
      require(doc.description().alpha == mode, "DDS alpha declaration changed");
      const auto decoded = doc.decode(0);
      require(decoded.channels.size() == (mode == AlphaMode::Absent ? 3 : 4),
              "DDS opaque padding was exposed as a real alpha channel");
      ImageConversionOptions options;
      options.target = ImageTarget::Tga;
      options.transform.source_alpha = mode;
      for (const auto &channel : decoded.channels) options.transform.channels.push_back({channel.name, channel.name});
      if (mode != AlphaMode::Absent) options.transform.alpha_channel = "A";
      auto result = prepare_image_conversion(doc, options);
      write(root / (name + ".tga"), result.encoded);
      const auto roundtrip = ImageDocument::open(root / (name + ".tga")).decode(0);
      require(roundtrip.channels.size() == decoded.channels.size(), "DDS/TGA alpha presence changed");
      for (std::size_t c = 0; c < roundtrip.channels.size(); ++c)
        require(roundtrip.channels[c].samples.bytes == input.channels[c].samples.bytes,
                "DDS/TGA hidden RGB or alpha values changed");
    }
  }
  // Native RGB uses RGBA storage in UInt8 DDS, but the fourth component is padding.
  auto rgb = rgba; rgb.channels.pop_back();
  ProfessionalEncodeOptions encoded; encoded.target = ProfessionalTarget::Dds;
  auto bytes = encode_professional(rgb, encoded);
  write(root / "dds-rgb-padding.dds", bytes);
  require(ImageDocument::open(root / "dds-rgb-padding.dds").decode(0).channels.size() == 3,
          "RGB DDS round trip fabricated alpha");
  auto broken = bytes;
  broken[151] = std::byte{};
  write(root / "dds-opaque-contradiction.dds", broken);
  rejects([&] { (void)ImageDocument::open(root / "dds-opaque-contradiction.dds").decode(0); });
  // An X8 format has no alpha even when its metadata says unknown (legacy DDS).
  qToLittleEndian<quint32>(88, reinterpret_cast<uchar *>(bytes.data()) + 128); // B8G8R8X8_UNORM
  qToLittleEndian<quint32>(0, reinterpret_cast<uchar *>(bytes.data()) + 144);
  write(root / "dds-bgrx-unknown.dds", bytes);
  const auto bgrx = ImageDocument::open(root / "dds-bgrx-unknown.dds");
  require(bgrx.description().alpha == AlphaMode::Absent, "X8 DDS must not claim alpha");
  const auto decoded = bgrx.decode(0);
  require(decoded.channels.size() == 3 && decoded.channels[0].name == "B" &&
          decoded.channels[0].samples.bytes == rgb.channels[0].samples.bytes,
          "BGRX source channel order/stride changed");
  std::cout << "PASS DDS opaque/straight/premultiplied/unknown alpha, zero/partial/opaque values, RGB padding and BGRX\n";
}
void png_uncompressed_default(const std::filesystem::path &root) {
  // Inspect the actual IDAT DEFLATE blocks: a UI/default-value assertion alone
  // would miss compression-level remapping in the Qt PNG handler.
  const auto stored = [](const std::vector<std::byte> &bytes) {
    QByteArray idat;
    for (std::size_t at = 8; at + 12 <= bytes.size();) {
      const auto length = qFromBigEndian<quint32>(bytes.data() + at);
      require(length <= bytes.size() - at - 12, "Truncated PNG chunk");
      if (std::memcmp(bytes.data() + at + 4, "IDAT", 4) == 0)
        idat.append(reinterpret_cast<const char *>(bytes.data() + at + 8), length);
      at += length + 12;
    }
    require(idat.size() >= 11, "Missing PNG stream");
    qsizetype at = 2; // Skip the zlib header. Stored blocks end on byte boundaries.
    bool final = false;
    do {
      require(at + 5 <= idat.size() - 4, "Truncated stored block");
      const auto header = static_cast<unsigned char>(idat[at++]);
      require((header & 6) == 0, "Default PNG used compressed DEFLATE blocks");
      final = (header & 1) != 0;
      const auto size = qFromLittleEndian<quint16>(idat.constData() + at);
      const auto inverse = qFromLittleEndian<quint16>(idat.constData() + at + 2);
      require((size ^ inverse) == 0xffff, "Invalid stored-block length");
      at += 4 + size;
    } while (!final);
    require(at == idat.size() - 4, "Unexpected PNG stream trailer");
  };
  for (const bool wide : {false, true})
    for (const int channels : {1, 2, 3, 4}) {
      ImageSubresource source;
      constexpr std::size_t width = 257, height = 131, pixels = width * height;
      source.data_window = source.display_window = {0, 0, width, height};
      for (int c = 0; c < channels; ++c) {
        Buffer b;
        b.scalar = wide ? ScalarType::UInt16 : ScalarType::UInt8;
        b.element_count = pixels;
        b.bytes.resize(pixels * (wide ? 2 : 1));
        for (std::size_t i = 0; i < pixels; ++i) {
          const auto value = static_cast<std::uint16_t>((i + c * 71) % 256 * (wide ? 257 : 1));
          if (wide) std::memcpy(b.bytes.data() + i * 2, &value, 2);
          else b.bytes[i] = static_cast<std::byte>(value);
        }
        const auto name = channels <= 2 ? std::array{"Y", "A"}[c]
                                       : std::array{"R", "G", "B", "A"}[c];
        source.channels.push_back({name, std::move(b), SampleEncoding::UNorm});
      }
      RasterEncodeOptions direct;
      direct.alpha = channels == 2 || channels == 4 ? AlphaMode::Straight : AlphaMode::Absent;
      const auto path = root / ("stored-" + std::to_string(wide ? 16 : 8) + "-" + std::to_string(channels) + ".png");
      const auto bytes = encode_raster(source, direct);
      stored(bytes);
      write(path, bytes);
      const auto doc = ImageDocument::open(path);
      const auto decoded = doc.decode(0);
      require(decoded.channels.size() == source.channels.size(), "PNG channel count changed");
      for (std::size_t c = 0; c < source.channels.size(); ++c)
        require(decoded.channels[c].samples.scalar == source.channels[c].samples.scalar &&
                decoded.channels[c].samples.bytes == source.channels[c].samples.bytes,
                "PNG default changed pixel/alpha samples or bit depth");
      // Exercise omitted protocol options, not only direct encoder defaults.
      QJsonArray mapping;
      for (const auto &c : source.channels)
        mapping.append(QJsonObject{{"source", QString::fromStdString(c.name)},
                                   {"destination", QString::fromStdString(c.name)}});
      auto options = parse_image_options({{"target", "png"}, {"channels", mapping}});
      options.transform.source_alpha = direct.alpha;
      if (direct.alpha == AlphaMode::Straight) options.transform.alpha_channel = "A";
      stored(prepare_image_conversion(doc, options).encoded);
      auto defaults = ImageConversionOptions{};
      defaults.transform = options.transform;
      stored(prepare_image_conversion(doc, defaults).encoded);
      // A JPEG quality selection remains in the editor when switching to PNG.
      // It must not change the selected PNG compression level.
      for (const int quality : {1, 100}) {
        auto switched = options;
        switched.quality = quality;
        stored(prepare_image_conversion(doc, switched).encoded);
      }
      direct.compression = 9;
      const auto compressed = encode_raster(source, direct);
      require(compressed.size() < bytes.size(), "Explicit PNG compression stopped working");
    }
  std::cout << "PASS PNG stored blocks, 8/16-bit Y/YA/RGB/RGBA exact samples and protocol defaults\n";
}
void webp_frame_export(const std::filesystem::path &root) {
  const auto animation = ImageDocument::open(std::filesystem::path(__FILE__).parent_path() /
                                            "fixtures" / "preview-animation.webp");
  ImageConversionOptions still;
  still.subresource = 2;
  still.transform.channels = {{"R","R"}, {"G","G"}, {"B","B"}, {"A","A"}};
  still.transform.alpha_channel = "A";
  still.transform.source_alpha = AlphaMode::Straight;
  const auto frame = prepare_image_conversion(animation, still);
  require(loss(frame, "selected_subresource") && loss(frame, "animation_timing"),
          "WebP still export omitted the animation loss warnings");
  const auto png = root / "webp-selected-frame.png";
  write(png, frame.encoded);
  const auto decodedFrame = ImageDocument::open(png).decode(0);
  const auto &frameAlpha = decodedFrame.channels.at(3).samples.bytes;
  require(frameAlpha.at(0) == std::byte{0} && frameAlpha.at(17 * 32 + 20) == std::byte{128},
          "WebP still export did not write the selected composed frame");
}
void run(const std::filesystem::path &root) {
  webp_frame_export(root);
  png_uncompressed_default(root);
  const auto capabilities = execute_image_request(
      {{"version", 1}, {"operation", "capabilities"}}, {});
  require(capabilities["read_formats"].toArray().size() == 11,
          "Required image handlers are unavailable");
  require(capabilities["write_targets"].toArray().size() == 9,
          "Required image encoders are unavailable");
  ImageSubresource source;
  source.data_window = source.display_window = {0, 0, 8, 8};
  for (std::size_t c = 0; c < 4; ++c) {
    Buffer b;
    b.scalar = ScalarType::UInt8;
    b.element_count = 64;
    b.bytes.resize(64, static_cast<std::byte>(32 + c * 64));
    source.channels.push_back({std::array{"R", "G", "B", "A"}[c], std::move(b),
                               SampleEncoding::UNorm});
  }
  RasterEncodeOptions png;
  source_alpha_contract(source, root);
  dds_transfer_contract(source, root);
  dds_alpha_contract(source, root);
  png.alpha = AlphaMode::Straight;
  write(root / "source.png", encode_raster(source, png));
  {
    // Request validation precedes decoding: an invalid page must be rejected
    // as such, before the selected (here nonexistent) subresource is decoded.
    const AccessScope scope{{root}, {root}, false, "inspect-page"};
    const auto path = QString::fromStdWString((root / "source.png").wstring());
    std::string message = "accepted";
    try {
      (void)execute_image_request({{"version", 1}, {"operation", "inspect"}, {"input", path},
                                   {"subresource", 99}, {"limit", 0}}, scope);
    } catch (const skeletal::Failure &error) { message = error.what(); }
    require(message == "Invalid subresource page",
            ("Inspect page validated after decode: " + message).c_str());
  }
  profile_layouts(source, root);
  const auto iccPath = qEnvironmentVariable("FORMAVIEW_TEST_ICC_PROFILE");
  if (!iccPath.isEmpty()) {
    QFile profile(iccPath);
    require(profile.open(QIODevice::ReadOnly), "Cannot read external ICC profile");
    const auto bytes = profile.readAll();
    require(!bytes.isEmpty() && bytes.size() <= 1024 * 1024, "Invalid ICC fixture size");
    auto rgb = source;
    rgb.channels.pop_back();
    for (const auto target : {RasterTarget::Png, RasterTarget::Jpeg}) {
      RasterEncodeOptions encoded;
      encoded.target = target;
      encoded.icc_profile.assign(reinterpret_cast<const std::byte *>(bytes.constData()),
          reinterpret_cast<const std::byte *>(bytes.constData()) + bytes.size());
      const auto path = root / (target == RasterTarget::Png ? "icc.png" : "icc.jpg");
      write(path, encode_raster(rgb, encoded));
      const auto loaded = RasterFile::open(path);
      const auto &properties = loaded.description().source.properties;
      const auto found = properties.find("entry.0.icc_base64");
      require(found != properties.end() &&
          QByteArray::fromBase64(QByteArray::fromStdString(found->second)) == bytes,
          "ICC bytes changed across raster encoding and metadata extraction");
    }
    std::cout << "PASS external ICC exact bytes across PNG and JPEG\n";
  } else {
    std::cout << "SKIP external ICC: FORMAVIEW_TEST_ICC_PROFILE is unset\n";
  }
#ifdef _WIN32
  AccessScope scope;
  scope.input_roots = {root};
  scope.output_roots = {root};
  auto lease = InputLease::open(scope, root / "source.png", 1024 * 1024);
#endif
  auto doc = ImageDocument::open(root / "source.png");
  require(doc.resident_bytes() > 0, "Missing source storage");
  ImageConversionOptions options;
  options.transform.channels = {{"R", "R"}, {"G", "G"}, {"B", "B"}, {"A", "A"}};
  rejects([&] { (void)prepare_image_conversion(doc, options); });
  options.transform.alpha_channel = "A";
  options.transform.source_alpha = AlphaMode::Straight;
  {
    auto pixels = source;
    for (std::size_t i = 0; i < 64; ++i) {
      pixels.channels[0].samples.bytes[i] = static_cast<std::byte>(i);
      pixels.channels[3].samples.bytes[i] = i % 8 < 4 ? std::byte{0} : std::byte{255};
    }
    const auto path = root / "transparent-edge.png";
    write(path, encode_raster(pixels, png));
    const auto original = ImageDocument::open(path);
    const auto digest = original.description().source.identity.sha256;
    auto small = options;
    small.scale_divisor = 2;
    const auto product = prepare_image_conversion(original, small);
    require(loss(product, "resolution_reduced"), "Missing resolution loss");
    const auto output = root / "scaled-edge.png";
    write(output, product.encoded);
    const auto actual = ImageDocument::open(output).decode(0);
    require(actual.data_window.width == 4 && actual.data_window.height == 4 &&
            actual.channels.size() == 4, "Scaled PNG layout");
    for (std::size_t y = 0; y < 4; ++y)
      for (std::size_t x = 0; x < 4; ++x)
        for (std::size_t c = 0; c < 4; ++c)
          require(actual.channels[c].samples.bytes[y * 4 + x] ==
                  pixels.channels[c].samples.bytes[(2 * y + 1) * 8 + 2 * x + 1], "Scaled edge sample");
    require(ImageDocument::open(path).description().source.identity.sha256 == digest, "Resize changed source");
  }
  {
    auto unknown = options;
    unknown.target = ImageTarget::Tga;
    unknown.transform.source_alpha = AlphaMode::Unknown;
    rejects([&] { (void)prepare_image_conversion(doc, unknown); });
    ProfessionalEncodeOptions untyped;
    untyped.target = ProfessionalTarget::Tga;
    untyped.alpha = AlphaMode::Unknown;
    write(root / "unknown-alpha.tga", encode_professional(doc.decode(0), untyped));
    const auto tga = ImageDocument::open(root / "unknown-alpha.tga");
    require(tga.description().alpha == AlphaMode::Unknown, "Unknown alpha must not become straight");
    const auto encoded = prepare_image_conversion(tga, unknown);
    auto zero = encoded.encoded;
    for (std::size_t p = 18 + 3; p < 18 + 8 * 8 * 4; p += 4) zero[p] = std::byte{0};
    write(root / "zero-alpha.tga", zero);
    const auto zeroDoc = ImageDocument::open(root / "zero-alpha.tga");
    const auto zeroImage = zeroDoc.decode(0);
    require(zeroImage.channels.size() == 4 &&
                std::all_of(zeroImage.channels.back().samples.bytes.begin(), zeroImage.channels.back().samples.bytes.end(),
                            [](auto v) { return v == std::byte{0}; }),
            "All-zero source alpha must remain a real zero channel");
    (void)prepare_image_conversion(zeroDoc, unknown);
    const auto original = doc.decode(0), roundtrip = tga.decode(0);
    require(roundtrip.channels.size() == original.channels.size(), "Unknown alpha channel retained");
    for (std::size_t c = 0; c < original.channels.size(); ++c)
      require(roundtrip.channels[c].name == original.channels[c].name &&
                  roundtrip.channels[c].samples.bytes == original.channels[c].samples.bytes,
              "Unknown alpha raw conversion changes channel samples");
    auto drop = unknown;
    drop.transform.alpha_action = AlphaAction::Drop;
    drop.transform.channels.pop_back();
    require(loss(prepare_image_conversion(tga, drop), "alpha_removed"), "Unknown alpha drop must report loss");
    auto composite = drop; composite.transform.alpha_action = AlphaAction::Composite;
    rejects([&] { (void)prepare_image_conversion(tga, composite); });
    auto colour = unknown; colour.transform.meaning = ImageMeaning::Colour;
    colour.transform.transfer = Transfer::LinearToSrgb;
    rejects([&] { (void)prepare_image_conversion(tga, colour); });
    auto pngUnknown = unknown; pngUnknown.target = ImageTarget::Png;
    rejects([&] { (void)prepare_image_conversion(tga, pngUnknown); });
    for (const auto mode : {AlphaMode::Straight, AlphaMode::Premultiplied}) {
      auto tagged = unknown; tagged.transform.source_alpha = mode;
      const auto bytes = prepare_image_conversion(tga, tagged).encoded;
      write(root / "tagged-alpha.tga", bytes);
      require(ImageDocument::open(root / "tagged-alpha.tga").description().alpha == mode, "Explicit alpha type retained");
    }
    std::cout << "PASS unknown alpha raw TGA, drop, typed tags and operation/PNG restrictions\n";
  }
  auto reordered = options;
  std::reverse(reordered.transform.channels.begin(),
               reordered.transform.channels.end());
  require(prepare_image_conversion(doc, reordered).encoded ==
              prepare_image_conversion(doc, options).encoded,
          "Named channel enumeration order changed raster output");
  // Skip-policy outputs must start absent, including on repeated CTest runs.
  QTemporaryDir roundTrip(QString::fromStdWString((root / "roundtrip-XXXXXX").wstring()));
  require(roundTrip.isValid(), "Cannot create conversion test output directory");
  for (const auto target :
       {ImageTarget::Png, ImageTarget::Jpeg, ImageTarget::Bmp, ImageTarget::Tga,
        ImageTarget::Tiff, ImageTarget::Webp, ImageTarget::Dds,
        ImageTarget::Hdr, ImageTarget::Exr}) {
    auto o = options;
    o.target = target;
    if (target == ImageTarget::Jpeg || target == ImageTarget::Bmp ||
        target == ImageTarget::Hdr) {
      o.transform.alpha_action = AlphaAction::Drop;
      o.transform.channels.pop_back();
    }
    if (target == ImageTarget::Jpeg || target == ImageTarget::Hdr) {
      rejects([&] { (void)prepare_image_conversion(doc, o); });
      o.allow_lossy = true;
    }
    if (target == ImageTarget::Exr || target == ImageTarget::Hdr) {
      o.transform.output_scalar = ScalarType::Float32;
      o.transform.quantization = Quantization::ClampRound;
    }
    auto result = prepare_image_conversion(doc, o);
    require(result.input_sha256 == doc.description().source.identity.sha256,
            "Content identity changed");
    require(!result.encoded.empty(), "Empty output");
    if (target == ImageTarget::Jpeg || target == ImageTarget::Hdr)
      require(loss(result, "lossy_codec"), "Unreported codec loss");
    if (o.transform.alpha_action == AlphaAction::Drop)
      require(loss(result, "alpha_removed"), "Unreported alpha loss");
    const auto path =
        std::filesystem::path(roundTrip.path().toStdWString()) /
        ("converted." + std::string(image_target_name(target)));
#ifdef _WIN32
    require(result.input_sha256 == lease.snapshot().content_sha256,
            "Held snapshot differs from decoded bytes");
    OutputTransaction output(scope, path, lease.snapshot(),
                             ConflictPolicy::Skip);
    output.write(result.encoded);
    require(!output.commit().skipped, "Unexpected output conflict");
#else
    write(path, result.encoded);
#endif
    auto reopened = ImageDocument::open(path);
    auto decoded = reopened.decode(0);
    require(decoded.data_window.width == 8 && decoded.data_window.height == 8,
            "Output dimensions changed");
    for (const auto &c : decoded.channels) {
      const auto it =
          std::find_if(source.channels.begin(), source.channels.end(),
                       [&](const auto &s) { return c.name == s.name; });
      require(it != source.channels.end(), "Unexpected output channel");
      const auto error =
          std::abs(interpreted_value(c, 0) - interpreted_value(*it, 0));
      require(error < (target == ImageTarget::Jpeg  ? .02
                       : target == ImageTarget::Hdr ? .008
                                                    : 1e-6),
              "Output numeric mismatch");
    }
  }
  auto wrong = options;
  wrong.target = static_cast<ImageTarget>(999);
  rejects([&] { (void)prepare_image_conversion(doc, wrong); });
  wrong = options;
  wrong.subresource = 1;
  rejects([&] { (void)prepare_image_conversion(doc, wrong); });
  std::stop_source stop;
  stop.request_stop();
  rejects([&] {
    (void)prepare_image_conversion(doc, options, {}, stop.get_token());
  });
  const auto source_hash = doc.description().source.identity.sha256;
  require(ImageDocument::open(root / "source.png")
                  .description()
                  .source.identity.sha256 == source_hash,
          "Conversion changed source");
}
} // namespace
int main(int argc, char **argv) {
  QCoreApplication app(argc, argv);
  try {
    const auto args = app.arguments();
    if (args.size() != 2)
      throw std::runtime_error("EXTERNAL_DIRECTORY required");
    const std::filesystem::path root(args[1].toStdWString());
    std::filesystem::create_directories(root);
    run(root);
    std::cout << "PASS shared image conversion across nine targets, identity, "
                 "losses and cancellation\n";
    return 0;
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
