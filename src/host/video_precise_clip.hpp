#pragma once
#include "video_clip.hpp"
#include <cstdint>
struct AVFormatContext;

VideoClipResult encodePreciseClip(AVFormatContext *input, AVFormatContext *output, int video,
                                  int64_t origin, int64_t first, int64_t last);
