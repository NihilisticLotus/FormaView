#pragma once
#include "formaview/image_preview.hpp"
#include <QByteArray>
#include <QImage>
#include <QtJpeg/jpeglib.h>
#include <algorithm>
#include <climits>
#include <csetjmp>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <vector>

namespace formaview::imaging {
#ifdef _MSC_VER
#pragma warning(push)
// jmp_buf requires 16-byte alignment on x64 MSVC, so padding JpegPreviewState
// is expected.
#pragma warning(disable : 4324)
#endif
struct JpegPreviewState {
  jpeg_decompress_struct codec{};
  jpeg_error_mgr error{};
  jmp_buf jump{};
  char errorMessage[JMSG_LENGTH_MAX]{};
  bool created{};
  bool unsupportedCmyk{};
  bool incompleteScanline{};
  bool cancelled{};
  std::stop_token stop;
  std::vector<unsigned char> row;
  QImage output;
  uchar *dstBits{};
  qsizetype dstStride{};
  std::size_t components{};

  explicit JpegPreviewState(std::stop_token token) : stop(token) {
    codec.err = jpeg_std_error(&error);
    codec.client_data = this;
    error.error_exit = [](j_common_ptr c) {
      auto *self = static_cast<JpegPreviewState *>(c->client_data);
      c->err->format_message(c, self->errorMessage);
      longjmp(self->jump, 1);
    };
  }
  ~JpegPreviewState() {
    if (created)
      jpeg_destroy_decompress(&codec);
  }
  JpegPreviewState(const JpegPreviewState &) = delete;
  JpegPreviewState &operator=(const JpegPreviewState &) = delete;
};
#ifdef _MSC_VER
#pragma warning(pop)
#endif

#ifdef _MSC_VER
#pragma warning(push)
// Explicitly non-inlined libjpeg setjmp boundaries below contain only trivially
// destructible locals; non-trivial C++ objects live in JpegPreviewState above.
#pragma warning(disable : 4611)
#define FORMAVIEW_SETJMP_NOINLINE __declspec(noinline)
#elif defined(__GNUC__) || defined(__clang__)
#define FORMAVIEW_SETJMP_NOINLINE __attribute__((noinline))
#else
#define FORMAVIEW_SETJMP_NOINLINE
#endif
FORMAVIEW_SETJMP_NOINLINE inline bool
jpeg_start_preview_c(JpegPreviewState *state, const unsigned char *data,
                     unsigned long size, const PreviewRequest *r) {
  if (setjmp(state->jump))
    return false;
  state->created = true;
  jpeg_create_decompress(&state->codec);
  auto &c = state->codec;
  jpeg_mem_src(&c, data, size);
  jpeg_read_header(&c, TRUE);
  if (c.jpeg_color_space == JCS_CMYK || c.jpeg_color_space == JCS_YCCK) {
    state->unsupportedCmyk = true;
    return false;
  }
  if (!r->width || !r->height || !r->output_width || !r->output_height) {
    std::memcpy(state->errorMessage, "Invalid JPEG preview dimensions", 32);
    return false;
  }
  c.out_color_space =
      c.jpeg_color_space == JCS_GRAYSCALE ? JCS_GRAYSCALE : JCS_RGB;
  // Pick a DCT scale which supplies at least the requested resolution.
  c.scale_num = static_cast<unsigned int>(std::clamp<std::uint64_t>(
      std::max((r->output_width * 8 + r->width - 1) / r->width,
               (r->output_height * 8 + r->height - 1) / r->height),
      1, 8));
  c.scale_denom = 8;
  jpeg_start_decompress(&c);
  if (!c.output_width || !c.output_height || c.output_components <= 0) {
    std::memcpy(state->errorMessage, "Invalid JPEG output dimensions", 31);
    return false;
  }
  state->components = static_cast<std::size_t>(c.output_components);
  return true;
}
FORMAVIEW_SETJMP_NOINLINE inline bool
jpeg_read_preview_c(JpegPreviewState *state, const PreviewRequest *r) {
  if (setjmp(state->jump))
    return false;
  auto &c = state->codec;
  const auto components = state->components;
  auto *rowData = state->row.data();
  auto *dstBits = state->dstBits;
  const auto dstStride = state->dstStride;
  for (std::uint64_t y = 0; y < r->output_height; ++y) {
    if (state->stop.stop_requested()) {
      state->cancelled = true;
      jpeg_abort_decompress(&c);
      return false;
    }
    const auto sy = std::min<std::uint64_t>(r->sy(y) * c.scale_num / 8,
                                            c.output_height - 1);
    while (c.output_scanline <= sy) {
      if (state->stop.stop_requested()) {
        state->cancelled = true;
        jpeg_abort_decompress(&c);
        return false;
      }
      auto *line = rowData;
      if (jpeg_read_scanlines(&c, &line, 1) != 1) {
        state->incompleteScanline = true;
        jpeg_abort_decompress(&c);
        return false;
      }
    }
    auto *out = dstBits + static_cast<qsizetype>(y) * dstStride;
    for (std::uint64_t x = 0; x < r->output_width; ++x) {
      const auto sx = std::min<std::uint64_t>(r->sx(x) * c.scale_num / 8,
                                              c.output_width - 1);
      std::memcpy(out + x * components, rowData + sx * components, components);
    }
  }
  // The ROI can end before the last scanline. No need to decode the tail.
  jpeg_abort_decompress(&c);
  return true;
}
#undef FORMAVIEW_SETJMP_NOINLINE
#ifdef _MSC_VER
#pragma warning(pop)
#endif

// Do not ask QImageReader to allocate a clipped rectangle before resizing it.
// Decode scaled scanlines and retain only the requested output samples. The
// decoder still owns its codec working set (notably progressive coefficients).
inline QImage preview_jpeg(const QByteArray &bytes, const PreviewRequest &r,
                           std::stop_token stop) {
  preview_cancel(stop);
  if (static_cast<std::uint64_t>(bytes.size()) > ULONG_MAX)
    throw skeletal::Failure(ErrorCode::ResourceLimit,
                            "JPEG input exceeds codec address range");
  JpegPreviewState state(stop);
  if (!jpeg_start_preview_c(
          &state, reinterpret_cast<const unsigned char *>(bytes.constData()),
          static_cast<unsigned long>(bytes.size()), &r)) {
    if (state.unsupportedCmyk)
      throw skeletal::Failure(ErrorCode::Unsupported,
                              "CMYK JPEG preview is unsupported");
    throw skeletal::Failure(ErrorCode::InvalidArgument,
                            std::string("JPEG: ") + state.errorMessage);
  }
  state.output = QImage(static_cast<int>(r.output_width),
                        static_cast<int>(r.output_height),
                        state.components == 1 ? QImage::Format_Grayscale8
                                              : QImage::Format_RGB888);
  if (state.output.isNull())
    throw std::bad_alloc();
  state.row.resize(static_cast<std::size_t>(state.codec.output_width) *
                   state.components);
  state.dstBits = state.output.bits();
  state.dstStride = state.output.bytesPerLine();
  if (!jpeg_read_preview_c(&state, &r)) {
    if (state.cancelled || stop.stop_requested())
      throw skeletal::Failure(ErrorCode::Cancelled, "Image preview cancelled");
    if (state.incompleteScanline)
      throw skeletal::Failure(ErrorCode::InvalidArgument,
                              "Incomplete JPEG scanline");
    throw skeletal::Failure(ErrorCode::InvalidArgument,
                            std::string("JPEG: ") + state.errorMessage);
  }
  return std::move(state.output);
}
} // namespace formaview::imaging
