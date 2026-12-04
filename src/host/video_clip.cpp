#include "video_clip.hpp"
#include "video_precise_clip.hpp"
#include <QFileInfo>
#include <QSaveFile>
#include <QScopeGuard>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <vector>
extern "C" {
#include <libavformat/avformat.h>
#include <libavutil/error.h>
}

namespace {
QString ffError(QString action, int code) {
  char message[AV_ERROR_MAX_STRING_SIZE]{};
  av_strerror(code, message, sizeof(message));
  return action + QStringLiteral(" · ") + QString::fromUtf8(message);
}

int writeBytes(void *opaque, const uint8_t *bytes, int size) {
  auto &file = *static_cast<QSaveFile *>(opaque);
  return file.write(reinterpret_cast<const char *>(bytes), size) == size ? size : AVERROR(EIO);
}

int64_t seekBytes(void *opaque, int64_t offset, int whence) {
  auto &file = *static_cast<QSaveFile *>(opaque);
  switch (whence & ~AVSEEK_FORCE) {
  case AVSEEK_SIZE: return file.size();
  case SEEK_CUR: offset += file.pos(); break;
  case SEEK_END: offset += file.size(); break;
  case SEEK_SET: break;
  default: return AVERROR(EINVAL);
  }
  return file.seek(offset) ? offset : AVERROR(EIO);
}
}

VideoClipResult writeVideoClip(const QString &source, const QString &path, double first, double last, bool precise) {
  const QFileInfo inputFile(source), outputFile(path);
  if (!inputFile.isFile() || !std::isfinite(first) || !std::isfinite(last) ||
      first < 0 || last <= first || last > INT64_MAX / (2.0 * AV_TIME_BASE))
    return {QStringLiteral("请选择有效的视频和 A–B 时间范围")};
  std::error_code ec;
  if (outputFile.exists() && std::filesystem::equivalent(inputFile.filesystemFilePath(),
                                                         outputFile.filesystemFilePath(), ec))
    return {QStringLiteral("请选择源视频以外的输出文件")};
  const auto suffix = outputFile.suffix().toLower();
  if (suffix != "mp4" && suffix != "mkv")
    return {QStringLiteral("请选择 MP4 或 MKV 输出文件")};

  if (precise && suffix != "mkv") return {QStringLiteral("精确裁剪请选择 MKV 文件")};

  AVFormatContext *input = nullptr;
  int rc = avformat_open_input(&input, inputFile.absoluteFilePath().toUtf8().constData(), nullptr, nullptr);
  if (rc < 0) return {ffError(QStringLiteral("打开源视频失败"), rc)};
  const auto closeInput = qScopeGuard([&] { avformat_close_input(&input); });
  rc = avformat_find_stream_info(input, nullptr);
  if (rc < 0) return {ffError(QStringLiteral("读取轨道失败"), rc)};
  const int video = av_find_best_stream(input, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
  if (video < 0 || (input->streams[video]->disposition & AV_DISPOSITION_ATTACHED_PIC))
    return {QStringLiteral("未找到视频轨道")};
  const AVRational us{1, AV_TIME_BASE};
  const auto origin = input->start_time == AV_NOPTS_VALUE ? 0 : input->start_time;
  const auto a = origin + std::llround(first * AV_TIME_BASE);
  const auto b = origin + std::llround(last * AV_TIME_BASE);
  const auto videoBase = input->streams[video]->time_base;
  if (!precise && first > 0) {
    const auto target = av_rescale_q_rnd(a, us, videoBase, AV_ROUND_DOWN);
    rc = av_seek_frame(input, video, target, AVSEEK_FLAG_BACKWARD);
    if (rc < 0) return {ffError(QStringLiteral("定位起始关键帧失败"), rc)};
  }

  AVFormatContext *output = nullptr;
  rc = avformat_alloc_output_context2(&output, nullptr, suffix == "mp4" ? "mp4" : "matroska", nullptr);
  if (rc < 0 || !output) return {QStringLiteral("无法创建输出容器")};
  const auto closeOutput = qScopeGuard([&] { avformat_free_context(output); });
  QSaveFile file(path);
  file.setDirectWriteFallback(false);
  if (!file.open(QIODevice::WriteOnly)) return {file.errorString()};
  constexpr int bufferSize = 65536;
  auto *buffer = static_cast<unsigned char *>(av_malloc(bufferSize));
  if (!buffer) return {QStringLiteral("输出缓冲区内存不足")};
  output->pb = avio_alloc_context(buffer, bufferSize, 1, &file, nullptr, writeBytes, seekBytes);
  if (!output->pb) {
    av_free(buffer);
    return {QStringLiteral("创建输出缓冲区失败")};
  }
  output->flags |= AVFMT_FLAG_CUSTOM_IO;
  const auto closeIo = qScopeGuard([&] {
    av_freep(&output->pb->buffer);
    avio_context_free(&output->pb);
  });
  if (precise) {
    auto result = encodePreciseClip(input, output, video, origin, a, b);
    if (!result.error.isEmpty()) return result;
    avio_flush(output->pb);
    if (output->pb->error < 0) return {ffError(QStringLiteral("写入片段失败"), output->pb->error)};
    if (!file.commit()) return {file.errorString()};
    return result;
  }

  std::vector<int> mapping(input->nb_streams, -1);
  for (unsigned i = 0; i < input->nb_streams; ++i) {
    auto *src = input->streams[i];
    auto type = src->codecpar->codec_type;
    if (int(i) != video && type != AVMEDIA_TYPE_AUDIO && type != AVMEDIA_TYPE_SUBTITLE &&
        type != AVMEDIA_TYPE_ATTACHMENT) continue;
    auto *dst = avformat_new_stream(output, nullptr);
    if (!dst) return {QStringLiteral("创建输出轨道失败")};
    rc = avcodec_parameters_copy(dst->codecpar, src->codecpar);
    if (rc < 0) return {ffError(QStringLiteral("复制轨道参数失败"), rc)};
    dst->codecpar->codec_tag = 0;
    dst->time_base = src->time_base;
    dst->avg_frame_rate = src->avg_frame_rate;
    dst->sample_aspect_ratio = src->sample_aspect_ratio;
    dst->disposition = src->disposition;
    av_dict_copy(&dst->metadata, src->metadata, 0);
    mapping[i] = dst->index;
  }
  av_dict_copy(&output->metadata, input->metadata, 0);
  const bool editList = suffix == "mp4";
  if (editList) output->avoid_negative_ts = AVFMT_AVOID_NEG_TS_DISABLED;
  AVDictionary *options = nullptr;
  if (editList) av_dict_set(&options, "use_editlist", "1", 0);
  rc = avformat_write_header(output, &options);
  av_dict_free(&options);
  if (rc < 0) return {ffError(QStringLiteral("无法将源轨道写入此容器，请尝试另一种格式"), rc)};

  AVPacket *packet = av_packet_alloc();
  if (!packet) return {QStringLiteral("数据包内存不足")};
  const auto freePacket = qScopeGuard([&] { av_packet_free(&packet); });
  int64_t start = AV_NOPTS_VALUE, displayStart = AV_NOPTS_VALUE, videoEnd = AV_NOPTS_VALUE;
  int64_t firstDisplayed = INT64_MAX;
  std::vector<bool> finished(input->nb_streams, false);
  // Subtitle and attachment streams can be sparse for hours. The continuous A/V
  // tracks delimit the demux interval; copy interleaved cues until they finish.
  int remaining = 1;
  for (unsigned i = 0; i < input->nb_streams; ++i)
    if (input->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) ++remaining;
  const AVRational fps = av_guess_frame_rate(input, input->streams[video], nullptr);
  while ((rc = av_read_frame(input, packet)) >= 0) {
    const auto unref = qScopeGuard([&] { av_packet_unref(packet); });
    const int index = packet->stream_index;
    if (mapping[index] < 0 || finished[index]) continue;
    const auto base = input->streams[index]->time_base;
    const auto pts = packet->pts != AV_NOPTS_VALUE ? packet->pts : packet->dts;
    if (pts == AV_NOPTS_VALUE) continue;
    const auto time = av_rescale_q(pts, base, us);
    if (start == AV_NOPTS_VALUE) {
      if (index != video || !(packet->flags & AV_PKT_FLAG_KEY)) continue;
      if (time >= b) break;
      start = time;
      // In MP4 the edit list hides the required keyframe preroll on the playback timeline.
      // Matroska starts presentation at the independent picture itself.
      displayStart = editList ? std::max(a, start) : start;
    }
    // Stop this decode chain at the first excluded reference. Writing later B frames
    // without that reference would leave a corrupt GOP at the end of the clip.
    if (time >= b) {
      finished[index] = true;
      if ((index == video || input->streams[index]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO)
          && --remaining == 0) break;
      continue;
    }
    if (index == video && time < start) continue;
    if (index != video && time + av_rescale_q(packet->duration, base, us) <= displayStart) continue;
    const auto endTick = av_rescale_q_rnd(b, us, base, AV_ROUND_UP);
    if (index == video && packet->duration <= 0 && fps.num > 0 && fps.den > 0)
      packet->duration = av_rescale_q(1, av_inv_q(fps), base);
    if (packet->duration > 0) packet->duration = std::min(packet->duration, endTick - pts);
    if (index == video) {
      if (time >= displayStart) firstDisplayed = std::min(firstDisplayed, time);
      videoEnd = std::max(videoEnd, av_rescale_q(pts + packet->duration, base, us));
    }
    const auto shift = av_rescale_q(displayStart, us, base);
    if (packet->pts != AV_NOPTS_VALUE) packet->pts -= shift;
    if (packet->dts != AV_NOPTS_VALUE) packet->dts -= shift;
    packet->stream_index = mapping[index];
    packet->pos = -1;
    av_packet_rescale_ts(packet, base, output->streams[mapping[index]]->time_base);
    const auto written = av_interleaved_write_frame(output, packet);
    if (written < 0) return {ffError(QStringLiteral("写入片段失败"), written)};
  }
  if (rc < 0 && rc != AVERROR_EOF) return {ffError(QStringLiteral("读取片段失败"), rc)};
  if (firstDisplayed == INT64_MAX || videoEnd <= a)
    return {QStringLiteral("所选范围内没有可独立导出的画面，请向后调整 B 点")};
  rc = av_write_trailer(output);
  avio_flush(output->pb);
  if (rc < 0 || output->pb->error < 0)
    return {ffError(QStringLiteral("完成片段写入失败"), rc < 0 ? rc : output->pb->error)};
  if (!file.commit()) return {file.errorString()};
  return {{}, (firstDisplayed - origin) / double(AV_TIME_BASE), (videoEnd - origin) / double(AV_TIME_BASE)};
}
