#pragma once
#include "formaview/pro_image.hpp"
#include <QJsonObject>
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <stdexcept>

namespace formaview::imaging {
// Keep non-finite HDR samples visible to callers without contaminating the mean.
struct SampleStatistics {
  double minimum{}, maximum{}, mean{};
  qint64 finite{}, nan{}, positive_infinity{}, negative_infinity{};

  void add(double sample) {
    if (std::isnan(sample)) ++nan;
    else if (std::isinf(sample)) {
      if (sample > 0) ++positive_infinity;
      else ++negative_infinity;
    } else if (++finite == 1) {
      minimum = maximum = mean = sample;
    } else {
      minimum = std::min(minimum, sample);
      maximum = std::max(maximum, sample);
      if (sample != mean) {
        const double weight = 1.0 / static_cast<double>(finite);
        const double delta = sample - mean;
        mean = std::isfinite(delta) ? std::lerp(mean, sample, weight)
                                    : mean * (1.0 - weight) + sample * weight;
      }
    }
  }

  QJsonObject json() const {
    return {{"min", finite ? QJsonValue(minimum) : QJsonValue::Null},
            {"max", finite ? QJsonValue(maximum) : QJsonValue::Null},
            {"mean", finite ? QJsonValue(mean) : QJsonValue::Null},
            {"finite_count", finite}, {"nan_count", nan},
            {"positive_infinity_count", positive_infinity}, {"negative_infinity_count", negative_infinity}};
  }
};

inline QJsonObject channel_region_statistics(const ImageChannel &channel, std::size_t stride,
                                             std::size_t left, std::size_t top,
                                             std::size_t width, std::size_t height) {
  if (width > std::numeric_limits<std::size_t>::max() - left ||
      height > std::numeric_limits<std::size_t>::max() - top)
    throw std::out_of_range("Region statistics rectangle overflows size_t");
  const auto right = left + width;
  const auto bottom = top + height;
  if (right > stride)
    throw std::out_of_range("Region statistics rectangle exceeds row stride");
  if (width && height) {
    const auto lastRow = bottom - 1;
    if (stride && lastRow > std::numeric_limits<std::size_t>::max() / stride)
      throw std::out_of_range("Region statistics index overflows size_t");
    const auto lastIndex = lastRow * stride + (right - 1);
    if (static_cast<std::uint64_t>(lastIndex) >= channel.samples.element_count)
      throw std::out_of_range("Region statistics rectangle exceeds channel samples");
  }
  SampleStatistics raw, interpreted;
  for (std::size_t y = top; y < bottom; ++y) {
    for (std::size_t x = left; x < right; ++x) {
      const auto index = y * stride + x;
      raw.add(value(channel, index));
      interpreted.add(interpreted_value(channel, index));
    }
  }
  return {{"raw", raw.json()}, {"interpreted", interpreted.json()}};
}
} // namespace formaview::imaging
