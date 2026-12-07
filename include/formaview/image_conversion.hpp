#pragma once
#include "formaview/extended_raster.hpp"
#include "formaview/pro_image_write.hpp"
#include "formaview/raster_image.hpp"
#include <variant>

namespace formaview::imaging {
struct ImageSemantics {
  AlphaMode alpha{AlphaMode::Unknown};
  ImageMeaning meaning{ImageMeaning::Unknown};
  std::optional<std::string> colour_space;
  std::string icc_profile_sha256;
};
class ImageDocument {
public:
  static ImageDocument open(const std::filesystem::path &, Limits = {},
                            std::stop_token = {}, bool inventory_only = false);
  [[nodiscard]] const ImageData &description() const;
  // Effective source tags for this resource; description() retains the
  // container summary. Shared by viewport, conversion preparation and MCP.
  [[nodiscard]] ImageSemantics semantics(std::size_t) const;
  [[nodiscard]] ImageSubresource decode(std::size_t,
                                        std::stop_token = {}) const;
  [[nodiscard]] std::size_t resident_bytes() const;
  bool cache_preview_input(std::size_t maximum_bytes, std::stop_token = {});
  [[nodiscard]] ImageSubresource decode_preview(std::size_t,
                                                const PreviewRequest &,
                                                std::stop_token = {}) const;

private:
  explicit ImageDocument(
      std::variant<ImageFile, RasterFile, ExtendedRasterFile>);
  std::variant<ImageFile, RasterFile, ExtendedRasterFile> file_;
};
enum class ImageTarget { Png, Jpeg, Bmp, Tga, Tiff, Webp, Dds, Hdr, Exr };
enum class WindowPolicy { Preserve, SelectedDataWindow };
enum class MetadataPolicy { PreserveSupported, Drop };
struct ImageConversionOptions {
  std::size_t subresource{};
  ImageTarget target{ImageTarget::Png};
  TransformOptions transform;
  WindowPolicy window{WindowPolicy::Preserve};
  MetadataPolicy metadata{MetadataPolicy::PreserveSupported};
  bool allow_lossy{};
  int quality{90}, png_compression{0};
  bool webp_lossless{true}, exr_tiled{};
  TiffCompression tiff_compression{TiffCompression::Deflate};
  std::uint32_t dds_format{};
  unsigned scale_divisor{1};
};
struct ConversionLoss {
  std::string code, detail;
};
struct ImageConversionProduct {
  std::string input_sha256;
  std::size_t subresource{};
  std::uint64_t width{}, height{};
  TransformReport transform;
  std::vector<ConversionLoss> losses;
  std::vector<std::byte> encoded;
};
// Shared worker operation for preflight and execution. The caller owns scope,
// snapshot validation, loss acknowledgement and atomic commit. This pure byte
// producer never writes to a destination, and never reads viewport settings.
[[nodiscard]] ImageConversionProduct
prepare_image_conversion(const ImageDocument &, const ImageConversionOptions &,
                         Limits = {}, std::stop_token = {});
[[nodiscard]] std::string_view image_target_name(ImageTarget);
// Export the complete source canvas without preview scaling or display transforms.
[[nodiscard]] std::vector<std::byte> encode_frame_png(
    const ImageDocument &, std::size_t entry, Limits = {}, std::stop_token = {});
// Single-image preview export. Coordinates are relative to the data window.
[[nodiscard]] std::vector<std::byte> encode_texture_crop(
    const ImageDocument &, std::size_t entry, ImageWindow rectangle,
    ImageTarget, Limits = {}, std::stop_token = {});
} // namespace formaview::imaging
