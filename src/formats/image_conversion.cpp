#include "formaview/image_conversion.hpp"
#include "formaview/image_path.hpp"
#include <cmath>
#include <QByteArray>
#include <QColorSpace>
#include <algorithm>
#include <cstring>
#include <cwctype>
#include <fstream>

namespace formaview::imaging {
namespace {
[[noreturn]] void invalid(const char *message) {
  throw skeletal::Failure(ErrorCode::InvalidArgument, message);
}
bool has_alpha(const ImageSubresource &s) {
  return std::any_of(s.channels.begin(), s.channels.end(),
                     [](const auto &c) { return c.name == "A"; });
}
std::vector<std::byte> profile(const ImageData &data, std::size_t entry) {
  const auto &props = data.source.properties;
  for (const auto &key :
       {"entry." + std::to_string(entry) + ".icc_base64",
        "page." + std::to_string(entry) + ".icc_hex", std::string("icc_hex")}) {
    const auto it = props.find(key);
    if (it == props.end())
      continue;
    const auto encoded = QByteArray::fromStdString(it->second);
    const auto raw = key.ends_with("base64") ? QByteArray::fromBase64(encoded)
                                             : QByteArray::fromHex(encoded);
    std::vector<std::byte> out(static_cast<std::size_t>(raw.size()));
    if (!out.empty())
      std::memcpy(out.data(), raw.constData(), out.size());
    return out;
  }
  return {};
}
} // namespace
ImageDocument::ImageDocument(
    std::variant<ImageFile, RasterFile, ExtendedRasterFile> file)
    : file_(std::move(file)) {}
ImageDocument ImageDocument::open(const std::filesystem::path &source,
                                  Limits limits, std::stop_token stop, bool inventory_only) {
  if (stop.stop_requested())
    throw skeletal::Failure(ErrorCode::Cancelled, "Image open cancelled");
  const auto path = nativeImagePath(source);
  std::ifstream in(path, std::ios::binary);
  if (!in)
    throw skeletal::Failure(ErrorCode::Io, "Cannot open image");
  std::array<char, 12> magic{};
  in.read(magic.data(), magic.size());
  const auto n = in.gcount();
  const auto is = [&](const char *bytes, std::size_t size) {
    return n >= static_cast<std::streamsize>(size) &&
           std::memcmp(magic.data(), bytes, size) == 0;
  };
  auto extension = path.extension().wstring();
  std::transform(
      extension.begin(), extension.end(), extension.begin(),
      [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
  if (is("II\x2a\0", 4) || is("MM\0\x2a", 4) || is("II\x2b\0", 4) ||
      is("MM\0\x2b", 4) ||
      (is("RIFF", 4) && n == 12 &&
       std::memcmp(magic.data() + 8, "WEBP", 4) == 0))
    return ImageDocument(ExtendedRasterFile::open(path, limits, stop));
  if (is("\x76\x2f\x31\x01", 4) || is("DDS ", 4) || is("#?RADIANCE", 10) ||
      is("#?RGBE", 6) ||
      (extension.size() == 4 && extension[0] == L'.' && extension[1] == L't' &&
       extension[2] == L'g' && extension[3] == L'a')) {
    // This reader keeps all surfaces and EXR parts in mapped mode. Raster
    // readers use their normal mode to enumerate every page or animation frame.
    if (inventory_only) limits.preview = true;
    return ImageDocument(ImageFile::open(path, limits, stop));
  }
  return ImageDocument(RasterFile::open(path, limits, stop));
}
const ImageData &ImageDocument::description() const {
  return std::visit(
      [](const auto &file) -> const ImageData & { return file.description(); },
      file_);
}
ImageSemantics ImageDocument::semantics(std::size_t entry) const {
  const auto &d = description();
  if (entry >= d.subresources.size())
    invalid("Image semantics subresource out of range");
  ImageSemantics result{d.alpha, d.meaning, d.colour_space, {}};
  const auto &props = d.source.properties;
  for (const auto &prefix : {"entry." + std::to_string(entry) + ".",
                             "page." + std::to_string(entry) + "."}) {
    if (const auto it = props.find(prefix + "alpha"); it != props.end()) {
      const auto &value = it->second;
      if (value == "straight" || value == "2")
        result.alpha = AlphaMode::Straight;
      else if (value == "premultiplied" || value == "3")
        result.alpha = AlphaMode::Premultiplied;
      else if (value == "absent" || value == "1")
        result.alpha = AlphaMode::Absent;
      else
        result.alpha = AlphaMode::Unknown;
    }
    if (const auto it = props.find(prefix + "colour_space"); it != props.end())
      result.colour_space = it->second;
  }
  const auto icc = profile(d, entry);
  if (!icc.empty())
    result.icc_profile_sha256 = skeletal::sha256(icc);
  return result;
}
ImageSubresource ImageDocument::decode(std::size_t entry,
                                       std::stop_token stop) const {
  return std::visit([&](const auto &file) { return file.decode(entry, stop); },
                    file_);
}
std::size_t ImageDocument::resident_bytes() const {
  return std::visit([](const auto &file) { return file.resident_bytes(); },
                    file_);
}
bool ImageDocument::cache_preview_input(std::size_t maximum, std::stop_token stop) {
  if (auto *raster = std::get_if<RasterFile>(&file_))
    return raster->cache_preview_input(maximum,stop);
  if (auto *extended = std::get_if<ExtendedRasterFile>(&file_))
    return extended->cache_animation_input(maximum, stop);
  // Other adapters retain mapped storage or native codec views. Reopen those
  // inputs per request instead of holding an asset locked between requests.
  return false;
}
ImageSubresource ImageDocument::decode_preview(std::size_t entry,
                                               const PreviewRequest &r,
                                               std::stop_token stop) const {
  return std::visit(
      [&](const auto &file) { return file.decode_preview(entry, r, stop); },
      file_);
}
std::vector<std::byte> encode_frame_png(const ImageDocument &document,
    std::size_t entry, Limits limits, std::stop_token stop) {
  const auto image = document.decode(entry, stop);
  RasterEncodeOptions options;
  options.alpha = document.semantics(entry).alpha;
  options.icc_profile = profile(document.description(), entry);
  options.compression = 6;
  return encode_raster(image, options, limits, stop);
}

std::vector<std::byte> encode_texture_crop(const ImageDocument &document,
    std::size_t entry, ImageWindow rect, ImageTarget target, Limits limits,
    std::stop_token stop) {
  const auto &description = document.description();
  if (entry >= description.subresources.size())
    invalid("Crop subresource out of range");
  const auto full = description.subresources[entry].data_window;
  if (rect.x < 0 || rect.y < 0 || !rect.width || !rect.height ||
      rect.width > full.width || rect.height > full.height ||
      static_cast<std::uint64_t>(rect.x) > full.width - rect.width ||
      static_cast<std::uint64_t>(rect.y) > full.height - rect.height)
    invalid("Crop rectangle outside source pixels");
  auto image = document.decode(entry, stop);
  const auto count = full.width * full.height;
  for (auto &channel : image.channels) {
    auto &samples = channel.samples;
    if (samples.element_count != count || samples.bytes.empty() ||
        samples.bytes.size() % count != 0)
      invalid("Invalid source channel layout for crop");
    const auto stride = samples.bytes.size() / count;
    const auto rowBytes = rect.width * stride;
    for (std::uint64_t row = 0; row < rect.height; ++row) {
      if (stop.stop_requested())
        throw skeletal::Failure(ErrorCode::Cancelled, "Crop export cancelled");
      const auto offset = ((rect.y + row) * full.width + rect.x) * stride;
      std::memmove(samples.bytes.data() + row * rowBytes,
                   samples.bytes.data() + offset, rowBytes);
    }
    samples.element_count = rect.width * rect.height;
    samples.bytes.resize(samples.element_count * stride);
  }
  image.data_window = image.display_window = {0, 0, rect.width, rect.height};
  image.encoded_blocks.clear();
  image.block_encoding.reset();
  if (target == ImageTarget::Exr)
    return encode_professional(image, {}, limits, stop);
  const auto semantics = document.semantics(entry);
  const auto alpha = semantics.alpha;
  if (target == ImageTarget::Dds) {
    ProfessionalEncodeOptions options;
    options.target = ProfessionalTarget::Dds;
    options.alpha = alpha;
    options.srgb = semantics.colour_space == "sRGB";
    return encode_professional(image, options, limits, stop);
  }
  if (target == ImageTarget::Tiff) {
    ExtendedEncodeOptions options;
    options.alpha = alpha;
    options.icc_profile = profile(description, entry);
    return encode_extended(image, options, limits, stop);
  }
  if (target != ImageTarget::Png)
    invalid("Unsupported crop output format");
  RasterEncodeOptions options;
  options.alpha = alpha;
  options.icc_profile = profile(description, entry);
  return encode_raster(image, options, limits, stop);
}
std::string_view image_target_name(ImageTarget target) {
  switch (target) {
  case ImageTarget::Png:
    return "png";
  case ImageTarget::Jpeg:
    return "jpeg";
  case ImageTarget::Bmp:
    return "bmp";
  case ImageTarget::Tga:
    return "tga";
  case ImageTarget::Tiff:
    return "tiff";
  case ImageTarget::Webp:
    return "webp";
  case ImageTarget::Dds:
    return "dds";
  case ImageTarget::Hdr:
    return "hdr";
  case ImageTarget::Exr:
    return "exr";
  }
  invalid("Unknown image target");
}
ImageConversionProduct
prepare_image_conversion(const ImageDocument &document,
                         const ImageConversionOptions &options, Limits limits,
                         std::stop_token stop) {
  (void)image_target_name(options.target);
  const auto &description = document.description();
  auto source = document.decode(options.subresource, stop);
  auto transform_options = options.transform;
  const auto declaredAlpha = document.semantics(options.subresource).alpha;
  if (declaredAlpha != AlphaMode::Unknown && declaredAlpha != transform_options.source_alpha)
    invalid("Source alpha declaration conflicts with container alpha");
  // Standard A is an actual channel. Layered EXR alpha is explicitly selected
  // by name in the same transform options; never guessed from a suffix.
  if (has_alpha(source) && transform_options.alpha_channel.empty())
    invalid("Source A requires an explicit alpha policy/channel");
  auto transformed = transform(source, transform_options, limits, stop);
  ImageConversionProduct result;
  result.input_sha256 = description.source.identity.sha256;
  result.subresource = options.subresource;
  result.transform = std::move(transformed.report);
  const auto loss = [&](std::string code, std::string detail) {
    result.losses.push_back({std::move(code), std::move(detail)});
  };
  if (description.subresources.size() > 1)
    loss("selected_subresource", "Only the explicitly selected "
                                 "entry/part/mip/face/layer/slice is written");
  if (description.subresources.size() > 1 && description.source.properties.contains("loop_count"))
    loss("animation_timing", "The still output omits frame delays and looping");
  for (const auto &name : result.transform.omitted_channels)
    loss("omitted_channel", "Source channel omitted: " + name);
  if (result.transform.alpha_removed)
    loss("alpha_removed", "Source alpha removed/composited by explicit policy");
  if (result.transform.clipped)
    loss("clipped_samples", std::to_string(result.transform.clipped));
  if (result.transform.precision_changed)
    loss("precision_changed",
         std::to_string(result.transform.precision_changed));
  if (result.transform.non_finite_replaced)
    loss("non_finite_replaced",
         std::to_string(result.transform.non_finite_replaced));
  if (result.transform.colour_transformed)
    loss("colour_transform",
         "Explicit exposure/transfer/compositing applied to colour samples");
  auto &image = transformed.image;
  const auto divisor = options.scale_divisor;
  if (divisor != 1 && divisor != 2 && divisor != 4 && divisor != 8)
    invalid("Unsupported output scale divisor");
  if (divisor > 1) {
    const auto scaled = [divisor](std::uint64_t n) {
      return std::max<std::uint64_t>(1, (n + divisor / 2) / divisor);
    };
    const auto w = image.data_window.width, h = image.data_window.height;
    const auto ow = scaled(w), oh = scaled(h);
    // Sample all channels at the same pixel centre, preserving exact numeric
    // values and RGB under transparent texels. Shrinking permits in-place writes.
    for (auto &ch : image.channels) {
      auto &buffer = ch.samples;
      const auto stride = buffer.bytes.size() / (w * h);
      for (std::uint64_t y = 0; y < oh; ++y) {
        if (stop.stop_requested()) throw skeletal::Failure(ErrorCode::Cancelled, "Resize cancelled");
        const auto sy = (2 * y + 1) * h / (2 * oh);
        for (std::uint64_t x = 0; x < ow; ++x) {
          const auto sx = (2 * x + 1) * w / (2 * ow);
          std::memmove(buffer.bytes.data() + (y * ow + x) * stride,
                       buffer.bytes.data() + (sy * w + sx) * stride, stride);
        }
      }
      buffer.element_count = ow * oh;
      buffer.bytes.resize(buffer.element_count * stride);
    }
    for (auto *window : {&image.data_window, &image.display_window}) {
      window->x = static_cast<std::int64_t>(std::floor(double(window->x) / divisor));
      window->y = static_cast<std::int64_t>(std::floor(double(window->y) / divisor));
      window->width = scaled(window->width);
      window->height = scaled(window->height);
    }
    image.encoded_blocks.clear();
    image.block_encoding.reset();
    if (ow != w || oh != h) loss("resolution_reduced", std::to_string(w) + " × " +
        std::to_string(h) + " → " + std::to_string(ow) + " × " + std::to_string(oh));
  }
  result.width = image.data_window.width;
  result.height = image.data_window.height;
  // Channel names carry meaning; EXR enumeration is often alphabetical (ABGR).
  // Put conventional named channels into encoder order without dropping or
  // inventing channels. Unsupported channel sets still fail the encoder checks.
  if (options.target != ImageTarget::Exr) {
    const auto rank = [](const std::string &name) {
      const std::array<std::string_view, 5> order{"Y", "R", "G", "B", "A"};
      return std::find(order.begin(), order.end(), name) - order.begin();
    };
    if (std::all_of(
            image.channels.begin(), image.channels.end(),
            [&](const auto &channel) { return rank(channel.name) < 5; }))
      std::stable_sort(image.channels.begin(), image.channels.end(),
                       [&](const auto &left, const auto &right) {
                         return rank(left.name) < rank(right.name);
                       });
  }
  const auto &d = image.data_window;
  const auto &v = image.display_window;
  if (options.window == WindowPolicy::SelectedDataWindow) {
    if (d.x || d.y || v.x || v.y || v.width != d.width || v.height != d.height)
      loss("window_metadata", "Data-window pixels retained; original "
                              "placement/display window discarded");
    image.data_window = image.display_window = {0, 0, d.width, d.height};
  }
  auto icc = profile(description, options.subresource);
  if (!icc.empty()) {
    const bool supported = options.target == ImageTarget::Png ||
                           options.target == ImageTarget::Jpeg ||
                           options.target == ImageTarget::Tiff ||
                           options.target == ImageTarget::Webp;
    if (options.metadata == MetadataPolicy::Drop || !supported) {
      loss("icc_profile", "Source ICC profile is not copied");
      icc.clear();
    } else if (result.transform.colour_transformed) {
      const auto bytes = QByteArray::fromRawData(reinterpret_cast<const char *>(icc.data()),
                                                 static_cast<qsizetype>(icc.size()));
      if (transform_options.transfer != Transfer::SrgbToSrgb ||
          QColorSpace::fromIccProfile(bytes) != QColorSpace(QColorSpace::SRgb))
        invalid("A transformed colour encoding needs an explicit new profile or "
                "metadata-drop policy");
    }
  }
  // Source metadata is described separately from pixels. Report keys which
  // this encoder does not retain rather than calling all metadata preserved.
  for (const auto &[key, value] : description.source.properties) {
    if (key.find("chromaticities") != std::string::npos ||
        key.find("white_luminance") != std::string::npos ||
        (key.ends_with("orientation") && value != "1" &&
         !value.starts_with("stored pixel order")))
      loss("metadata_field", "Not copied: " + key + "=" + value);
  }
  const auto alpha =
      has_alpha(image) ? transform_options.source_alpha : AlphaMode::Absent;
  if (description.source.identity.adapter == "OpenEXR" &&
      !image.part_name.empty() && options.target != ImageTarget::Exr)
    loss("part_name", "Container part/entry name is not retained");
  if (options.target == ImageTarget::Dds && !options.dds_format &&
      image.channels.size() == 3 &&
      image.channels[0].samples.scalar != ScalarType::Float32)
    loss("padding_channel", "DXGI storage adds an opaque padding component; it "
                            "is not a source alpha channel");
  if (options.target == ImageTarget::Png ||
      options.target == ImageTarget::Jpeg ||
      options.target == ImageTarget::Bmp) {
    if (options.target == ImageTarget::Jpeg) {
      if (!options.allow_lossy)
        invalid("JPEG requires explicit lossy consent");
      loss("lossy_codec", "JPEG recompression");
    }
    RasterEncodeOptions o;
    o.target = options.target == ImageTarget::Png    ? RasterTarget::Png
               : options.target == ImageTarget::Jpeg ? RasterTarget::Jpeg
                                                     : RasterTarget::Bmp;
    o.quality = options.quality;
    o.compression = options.png_compression;
    o.alpha = alpha;
    o.icc_profile = std::move(icc);
    result.encoded = encode_raster(image, o, limits, stop);
  } else if (options.target == ImageTarget::Tiff ||
             options.target == ImageTarget::Webp) {
    ExtendedEncodeOptions o;
    o.target = options.target == ImageTarget::Tiff ? ExtendedRasterTarget::Tiff
                                                   : ExtendedRasterTarget::Webp;
    o.compression = options.tiff_compression;
    o.alpha = alpha;
    o.webp_lossless = options.webp_lossless;
    o.quality = static_cast<float>(options.quality);
    o.allow_lossy = options.allow_lossy;
    o.icc_profile = std::move(icc);
    if (o.target == ExtendedRasterTarget::Webp && !o.webp_lossless)
      loss("lossy_codec", "WebP recompression");
    result.encoded = encode_extended(image, o, limits, stop);
  } else {
    ProfessionalEncodeOptions o;
    o.target = options.target == ImageTarget::Exr   ? ProfessionalTarget::Exr
               : options.target == ImageTarget::Hdr ? ProfessionalTarget::Hdr
               : options.target == ImageTarget::Tga ? ProfessionalTarget::Tga
                                                    : ProfessionalTarget::Dds;
    o.allow_lossy = options.allow_lossy;
    o.alpha = alpha;
    o.dds_format = options.dds_format;
    o.srgb = transform_options.transfer == Transfer::LinearToSrgb || transform_options.transfer == Transfer::SrgbToSrgb ||
             (transform_options.transfer == Transfer::Preserve &&
              document.semantics(options.subresource).colour_space == "sRGB");
    o.exr_tiled = options.exr_tiled;
    if (o.srgb && !professional_preserves_srgb(image, o))
      loss("transfer_tag", "The output cannot retain the sRGB transfer tag; encoded sample values are retained");
    if (o.target == ProfessionalTarget::Hdr)
      loss("lossy_codec", "RGBE shared-exponent quantization");
    if (o.target == ProfessionalTarget::Dds &&
        ((o.dds_format >= 70 && o.dds_format <= 84) ||
         (o.dds_format >= 94 && o.dds_format <= 99)))
      loss("lossy_codec", "BC block compression; BC1 alpha is binary");
    result.encoded = encode_professional(image, o, limits, stop);
  }
  return result;
}
} // namespace formaview::imaging
