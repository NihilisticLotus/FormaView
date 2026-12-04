#include "video_precise_clip.hpp"
#include <QScopeGuard>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <vector>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
#include <libswresample/swresample.h>
}

namespace {
constexpr AVRational us{1, AV_TIME_BASE};

void check(int result, const char *operation) {
  if (result >= 0) return;
  char message[AV_ERROR_MAX_STRING_SIZE]{};
  av_strerror(result, message, sizeof(message));
  throw QString::fromUtf8(operation) + QStringLiteral(" · ") + QString::fromUtf8(message);
}

template<class T, void (*release)(T **)>
struct Deleter { void operator()(T *p) const { release(&p); } };
template<class T, void (*release)(T **)>
using Owned = std::unique_ptr<T, Deleter<T, release>>;
using Codec = Owned<AVCodecContext, avcodec_free_context>;
using Frame = Owned<AVFrame, av_frame_free>;
using Packet = Owned<AVPacket, av_packet_free>;

template<class T> T *allocated(T *p) {
  if (!p) throw QStringLiteral("精确裁剪内存不足");
  return p;
}

Codec decoder(AVStream *s) {
  const auto *codec = avcodec_find_decoder(s->codecpar->codec_id);
  if (!codec) throw QStringLiteral("缺少源轨道的解码器");
  Codec ctx(allocated(avcodec_alloc_context3(codec)));
  check(avcodec_parameters_to_context(ctx.get(), s->codecpar), "读取源编码参数失败");
  ctx->pkt_timebase = s->time_base;
  ctx->thread_count = 4;
  check(avcodec_open2(ctx.get(), codec, nullptr), "打开解码器失败");
  return ctx;
}

template<class Callback>
bool decode(AVCodecContext *codec, AVPacket *packet, AVFrame *frame, Callback handle) {
  check(avcodec_send_packet(codec, packet), "提交解码数据失败");
  int rc;
  while ((rc = avcodec_receive_frame(codec, frame)) >= 0) {
    const bool keepReading = handle(frame);
    av_frame_unref(frame);
    if (!keepReading) return false;
  }
  if (rc != AVERROR(EAGAIN) && rc != AVERROR_EOF) check(rc, "解码源片段失败");
  return true;
}

int64_t timestamp(AVFrame *f, AVRational base) {
  if (f->best_effort_timestamp == AV_NOPTS_VALUE) throw QStringLiteral("源帧缺少时间戳");
  return av_rescale_q(f->best_effort_timestamp, base, us);
}

struct Boundary {
  Frame picture;
  int64_t time = 0, end = 0, keyPosition = -1;
};

// Decode in presentation order, including decoder drain at EOF. The next PTS
// gives the displayed frame's duration even for a variable-frame-rate source.
Boundary boundary(AVFormatContext *in, int video, AVCodecContext *codec, int64_t target) {
  auto *s = in->streams[video];
  const int64_t tick = av_rescale_q_rnd(target, us, s->time_base, AV_ROUND_DOWN);
  check(av_seek_frame(in, video, tick, AVSEEK_FLAG_BACKWARD), "定位标记附近的关键帧失败");
  avcodec_flush_buffers(codec);
  Packet pkt(allocated(av_packet_alloc()));
  Frame frame(allocated(av_frame_alloc()));
  Boundary result;
  auto inspect = [&](AVFrame *f) {
    const auto t = timestamp(f, s->time_base);
    if (result.picture && t > target) {
      result.end = t;
      return false;
    }
    result.picture.reset(allocated(av_frame_clone(f)));
    result.time = t;
    result.end = t + av_rescale_q(f->duration, s->time_base, us);
    return true;
  };
  int rc;
  while ((rc = av_read_frame(in, pkt.get())) >= 0) {
    if (pkt->stream_index == video) {
      if (result.keyPosition < 0 && (pkt->flags & AV_PKT_FLAG_KEY)) result.keyPosition = pkt->pos;
      if (!decode(codec, pkt.get(), frame.get(), inspect)) break;
    }
    av_packet_unref(pkt.get());
  }
  if (rc == AVERROR_EOF) decode(codec, nullptr, frame.get(), inspect);
  else check(rc, "读取标记附近的视频失败");
  if (!result.picture) throw QStringLiteral("标记位置没有可解码的画面");
  if (result.end <= result.time) {
    const auto rate = av_guess_frame_rate(in, s, result.picture.get());
    if (rate.num <= 0 || rate.den <= 0) throw QStringLiteral("无法确定末帧时长");
    result.end = result.time + av_rescale_q(1, av_inv_q(rate), us);
  }
  return result;
}

AVStream *newTrack(AVFormatContext *out, AVStream *src) {
  auto *dst = allocated(avformat_new_stream(out, nullptr));
  dst->disposition = src->disposition;
  check(av_dict_copy(&dst->metadata, src->metadata, 0), "复制轨道标签失败");
  av_dict_set(&dst->metadata, "DURATION", nullptr, 0);
  return dst;
}

void copyDisplayData(AVCodecParameters *dst, AVPacketSideDataType type,
                     const uint8_t *bytes, size_t size) {
  auto *sd = allocated(av_packet_side_data_new(&dst->coded_side_data, &dst->nb_coded_side_data, type, size, 0));
  std::memcpy(sd->data, bytes, size);
}

Codec videoEncoder(AVStream *src, AVStream *dst, AVFrame *f, AVRational rate, bool mp4) {
  const auto *enc = mp4 ? avcodec_find_encoder_by_name("libaom-av1") : avcodec_find_encoder(AV_CODEC_ID_FFV1);
  if (!enc) throw QStringLiteral("当前视频组件缺少所选格式的视频编码器");
  Codec c(allocated(avcodec_alloc_context3(enc)));
  c->width = f->width;
  c->height = f->height;
  c->pix_fmt = static_cast<AVPixelFormat>(f->format);
  c->sample_aspect_ratio = f->sample_aspect_ratio;
  c->color_range = f->color_range;
  c->colorspace = f->colorspace;
  c->color_primaries = f->color_primaries;
  c->color_trc = f->color_trc;
  c->chroma_sample_location = f->chroma_location;
  c->time_base = us;
  c->framerate = rate;
  c->thread_count = 4;
  c->flags |= AV_CODEC_FLAG_GLOBAL_HEADER | AV_CODEC_FLAG_FRAME_DURATION;
  if (mp4) {
    c->bit_rate = 0;
    check(av_opt_set_int(c->priv_data, "crf", 30, 0), "设置 AV1 质量失败");
    check(av_opt_set_int(c->priv_data, "cpu-used", 8, 0), "设置 AV1 编码速度失败");
    check(av_opt_set_int(c->priv_data, "lag-in-frames", 0, 0), "设置 AV1 编码延迟失败");
    check(av_opt_set_int(c->priv_data, "row-mt", 1, 0), "设置 AV1 并行编码失败");
  }
  check(avcodec_open2(c.get(), enc, nullptr), "无法以源像素格式打开视频编码器");
  check(avcodec_parameters_from_context(dst->codecpar, c.get()), "复制视频编码参数失败");
  dst->avg_frame_rate = rate;
  dst->time_base = us;
  dst->sample_aspect_ratio = c->sample_aspect_ratio;
  for (auto type : {AV_PKT_DATA_MASTERING_DISPLAY_METADATA, AV_PKT_DATA_CONTENT_LIGHT_LEVEL, AV_PKT_DATA_DISPLAYMATRIX}) {
    if (auto *sd = av_packet_side_data_get(src->codecpar->coded_side_data, src->codecpar->nb_coded_side_data, type))
      copyDisplayData(dst->codecpar, type, sd->data, sd->size);
    else {
      auto ft = type == AV_PKT_DATA_MASTERING_DISPLAY_METADATA ? AV_FRAME_DATA_MASTERING_DISPLAY_METADATA :
                type == AV_PKT_DATA_CONTENT_LIGHT_LEVEL ? AV_FRAME_DATA_CONTENT_LIGHT_LEVEL : AV_FRAME_DATA_DISPLAYMATRIX;
      if (auto *side = av_frame_get_side_data(f, ft)) copyDisplayData(dst->codecpar, type, side->data, side->size);
    }
  }
  return c;
}

void writePacket(AVFormatContext *out, AVStream *dst, AVPacket *pkt, AVRational base) {
  av_packet_rescale_ts(pkt, base, dst->time_base);
  pkt->stream_index = dst->index;
  pkt->pos = -1;
  check(av_interleaved_write_frame(out, pkt), "写入精确片段失败");
}

void encodeFrame(AVCodecContext *codec, AVFrame *frame, AVFormatContext *output, AVStream *dst, AVPacket *packet) {
  check(avcodec_send_frame(codec, frame), "提交片段编码数据失败");
  int rc;
  while ((rc = avcodec_receive_packet(codec, packet)) >= 0)
    writePacket(output, dst, packet, codec->time_base);
  if (rc != AVERROR_EOF && rc != AVERROR(EAGAIN)) check(rc, "编码片段失败");
}

// Decode text through FFmpeg so ASS styling, Unicode and line breaks use the
// same conversion as an MP4 timed-text transcode. Cue timing comes from the
// shared clip clock, independently of the text packet format.
struct TimedText {
  Codec reader, writer;

  TimedText(AVStream *src, AVStream *dst) : reader(decoder(src)) {
    const auto *enc = avcodec_find_encoder(AV_CODEC_ID_MOV_TEXT);
    if (!enc) throw QStringLiteral("缺少 MP4 文本字幕编码器");
    writer.reset(allocated(avcodec_alloc_context3(enc)));
    if (reader->subtitle_header_size > 0) {
      writer->subtitle_header = static_cast<uint8_t *>(allocated(av_mallocz(
          size_t(reader->subtitle_header_size) + AV_INPUT_BUFFER_PADDING_SIZE)));
      writer->subtitle_header_size = reader->subtitle_header_size;
      std::memcpy(writer->subtitle_header, reader->subtitle_header, reader->subtitle_header_size);
    }
    writer->time_base = us;
    writer->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    check(avcodec_open2(writer.get(), enc, nullptr), "打开 MP4 字幕编码器失败");
    check(avcodec_parameters_from_context(dst->codecpar, writer.get()), "复制字幕参数失败");
    dst->time_base = us;
  }

  bool convert(AVPacket *pkt) {
    AVSubtitle sub{};
    const auto cleanup = qScopeGuard([&] { avsubtitle_free(&sub); });
    int got = 0;
    check(avcodec_decode_subtitle2(reader.get(), &sub, &got, pkt), "解码字幕失败");
    if (!got || !sub.num_rects) return false;
    // The tx3g text field has a 16-bit length; leave room for styling boxes.
    std::vector<uint8_t> bytes(128 * 1024);
    const int size = avcodec_encode_subtitle(writer.get(), bytes.data(), int(bytes.size()), &sub);
    check(size, "编码 MP4 字幕失败");
    if (!size) return false;
    av_packet_unref(pkt);
    check(av_new_packet(pkt, size), "分配 MP4 字幕包失败");
    std::memcpy(pkt->data, bytes.data(), size);
    return true;
  }
};

struct AudioTrack {
  Codec codec, encoder;
  Frame block{allocated(av_frame_alloc())};
  Packet encoded{allocated(av_packet_alloc())};
  int filled = 0;
  int64_t blockStart = 0;
  Owned<SwrContext, swr_free> convert;
  AVStream *dst;
  int64_t nextSample = AV_NOPTS_VALUE;
  bool finished = false;

  AudioTrack(AVStream *src, AVFormatContext *out, bool mp4) : codec(decoder(src)), dst(newTrack(out, src)) {
    const auto *enc = avcodec_find_encoder(mp4 ? AV_CODEC_ID_AAC : AV_CODEC_ID_WAVPACK);
    if (!enc) throw QStringLiteral("当前视频组件缺少所选格式的音频编码器");
    encoder.reset(allocated(avcodec_alloc_context3(enc)));
    if (mp4) encoder->bit_rate = 64000LL * codec->ch_layout.nb_channels;
    encoder->sample_fmt = AV_SAMPLE_FMT_FLTP;
    encoder->sample_rate = codec->sample_rate;
    if (codec->sample_rate <= 0 || codec->ch_layout.nb_channels <= 0) throw QStringLiteral("源音轨缺少采样参数");
    check(av_channel_layout_copy(&encoder->ch_layout, &codec->ch_layout), "复制声道布局失败");
    encoder->time_base = AVRational{1, codec->sample_rate};
    encoder->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    check(avcodec_open2(encoder.get(), enc, nullptr), "打开音轨编码器失败");
    check(avcodec_parameters_from_context(dst->codecpar, encoder.get()), "复制音频编码参数失败");
    dst->time_base = encoder->time_base;
    block->format = encoder->sample_fmt;
    block->sample_rate = encoder->sample_rate;
    block->nb_samples = encoder->frame_size;
    check(av_channel_layout_copy(&block->ch_layout, &encoder->ch_layout), "复制音轨声道布局失败");
    check(av_frame_get_buffer(block.get(), 0), "分配音频采样缓冲失败");
  }

  void emitBlock(AVFormatContext *out) {
    block->nb_samples = filled;
    block->pts = blockStart;
    encodeFrame(encoder.get(), block.get(), out, dst, encoded.get());
    block->nb_samples = encoder->frame_size;
    check(av_frame_make_writable(block.get()), "准备下一音频块失败");
    filled = 0;
  }

  void finish(AVFormatContext *out) {
    if (filled) emitBlock(out);
    encodeFrame(encoder.get(), nullptr, out, dst, encoded.get());
  }

  bool write(AVFrame *f, AVFormatContext *out, AVRational base, int64_t first, int64_t end) {
    auto *p = dst->codecpar;
    if (f->sample_rate != p->sample_rate || av_channel_layout_compare(&f->ch_layout, &p->ch_layout))
      throw QStringLiteral("片段内音频采样率或声道布局发生变化");
    const AVRational samples{1, p->sample_rate};
    int64_t t = av_rescale_q(timestamp(f, base), us, samples);
    // Millisecond container timestamps are rounded; contiguous decoded blocks share a sample clock.
    if (nextSample != AV_NOPTS_VALUE && std::abs(t - nextSample) <= std::max<int64_t>(1, av_rescale_q(1, base, samples)))
      t = nextSample;
    nextSample = t + f->nb_samples;
    const auto begin = av_rescale_q_rnd(first, us, samples, AV_ROUND_UP);
    const auto stop = av_rescale_q_rnd(end, us, samples, AV_ROUND_UP);
    if (t >= stop) return false;
    int offset = int(std::clamp<int64_t>(begin - t, 0, f->nb_samples));
    int count = int(std::min<int64_t>(nextSample, stop) - t) - offset;
    if (count <= 0) return true;
    if (!convert) {
      SwrContext *raw = nullptr;
      const int rc = swr_alloc_set_opts2(&raw, &p->ch_layout, AV_SAMPLE_FMT_FLTP, p->sample_rate,
                                         &f->ch_layout, static_cast<AVSampleFormat>(f->format), f->sample_rate, 0, nullptr);
      convert.reset(raw);
      check(rc, "创建音频转换器失败");
      check(swr_init(raw), "初始化音频转换器失败");
    }
    const int channels = p->ch_layout.nb_channels;
    const auto fmt = static_cast<AVSampleFormat>(f->format);
    const bool planar = av_sample_fmt_is_planar(fmt);
    const int stride = av_get_bytes_per_sample(fmt) * (planar ? 1 : channels);
    std::vector<const uint8_t *> inputPlanes(planar ? channels : 1);
    std::vector<uint8_t *> outputPlanes(channels);
    while (count > 0) {
      const int64_t time = t + offset - begin;
      if (!filled) blockStart = time;
      const auto gap = time - (blockStart + filled);
      if (gap < 0) throw QStringLiteral("源音轨存在重叠的采样时间戳");
      if (gap > 0) {
        const int pad = int(std::min<int64_t>(gap, encoder->frame_size - filled));
        check(av_samples_set_silence(block->extended_data, filled, pad, channels, AV_SAMPLE_FMT_FLTP),
              "填充音轨时间间隔失败");
        filled += pad;
      } else {
        const int n = std::min(count, encoder->frame_size - filled);
        for (size_t i = 0; i < inputPlanes.size(); ++i) inputPlanes[i] = f->extended_data[i] + offset * stride;
        for (int i = 0; i < channels; ++i) outputPlanes[i] = block->extended_data[i] + filled * sizeof(float);
        const int got = swr_convert(convert.get(), outputPlanes.data(), n, inputPlanes.data(), n);
        check(got, "转换声道采样失败");
        if (got != n) throw QStringLiteral("音轨采样数异常");
        filled += n;
        offset += n;
        count -= n;
      }
      if (filled == encoder->frame_size) emitBlock(out);
    }
    return nextSample < stop;
  }
};

} // namespace

VideoClipResult encodePreciseClip(AVFormatContext *input, AVFormatContext *output, int video,
                                  int64_t origin, int64_t first, int64_t last) {
  try {
    // Probe on a separate reader. Keep the original demux cursor at the start so
    // a subtitle whose cue began before the seek keyframe can still span A.
    AVFormatContext *raw = nullptr;
    check(avformat_open_input(&raw, input->url, nullptr, nullptr), "打开边界检查读取器失败");
    Owned<AVFormatContext, avformat_close_input> probe(raw);
    check(avformat_find_stream_info(raw, nullptr), "读取源视频信息失败");
    if (unsigned(video) >= raw->nb_streams) throw QStringLiteral("源视频轨道已变化");
    auto probeCodec = decoder(raw->streams[video]);
    const auto a = boundary(raw, video, probeCodec.get(), first);
    const auto b = boundary(raw, video, probeCodec.get(), last);
    if (first >= a.end || last < a.time || b.end <= a.time)
      throw QStringLiteral("标记范围未包含视频画面");
    probeCodec.reset();
    probe.reset();

    const auto start = a.time, end = b.end;
    auto *srcVideo = input->streams[video];
    const auto rate = av_guess_frame_rate(input, srcVideo, a.picture.get());
    auto *dstVideo = newTrack(output, srcVideo);
    const bool mp4 = std::strcmp(output->oformat->name, "mp4") == 0;
    auto encoder = videoEncoder(srcVideo, dstVideo, a.picture.get(), rate, mp4);
    auto reader = decoder(srcVideo);
    std::vector<std::unique_ptr<AudioTrack>> audio(input->nb_streams);
    std::vector<AVStream *> subtitles(input->nb_streams);
    std::vector<std::unique_ptr<TimedText>> timedText(input->nb_streams);
    int activeAudio = 0;
    for (unsigned i = 0; i < input->nb_streams; ++i) {
      auto *s = input->streams[i];
      const auto type = s->codecpar->codec_type;
      if (type == AVMEDIA_TYPE_AUDIO) {
        audio[i] = std::make_unique<AudioTrack>(s, output, mp4);
        ++activeAudio;
      } else if (mp4 && type == AVMEDIA_TYPE_SUBTITLE) {
        const auto *desc = avcodec_descriptor_get(s->codecpar->codec_id);
        if (!desc || !(desc->props & AV_CODEC_PROP_TEXT_SUB))
          throw QStringLiteral("MP4 无法保留此图形字幕，请选择 MKV");
        auto *d = newTrack(output, s);
        timedText[i] = std::make_unique<TimedText>(s, d);
        subtitles[i] = d;
      } else if (!mp4 && (type == AVMEDIA_TYPE_SUBTITLE || type == AVMEDIA_TYPE_ATTACHMENT)) {
        auto *d = newTrack(output, s);
        check(avcodec_parameters_copy(d->codecpar, s->codecpar), "复制字幕或附件失败");
        d->codecpar->codec_tag = 0;
        d->time_base = s->time_base;
        if (type == AVMEDIA_TYPE_SUBTITLE) subtitles[i] = d;
      }
    }
    if (mp4) {
      // MP4 edit-list lengths (including AAC priming) use the movie clock.
      check(av_opt_set_int(output->priv_data, "movie_timescale", AV_TIME_BASE, 0), "设置 MP4 时间精度失败");
    }
    check(avformat_write_header(output, nullptr), "源轨道无法写入所选容器");
    Packet encoded(allocated(av_packet_alloc())), pkt(allocated(av_packet_alloc()));
    Frame frame(allocated(av_frame_alloc()));
    int64_t written = AV_NOPTS_VALUE;
    bool videoDone = false, decoding = a.keyPosition < 0;
    auto picture = [&](AVFrame *f) {
      const auto t = timestamp(f, srcVideo->time_base);
      if (t < start) return true;
      if (t > b.time) return false;
      if (written == AV_NOPTS_VALUE && t != start) throw QStringLiteral("源视频的起始帧已变化");
      if (f->width != encoder->width || f->height != encoder->height || f->format != encoder->pix_fmt)
        throw QStringLiteral("片段中途切换了视频分辨率或像素格式");
      f->pts = t - start;
      f->duration = t == b.time ? end - t : av_rescale_q(f->duration, srcVideo->time_base, us);
      f->pict_type = AV_PICTURE_TYPE_NONE;
      encodeFrame(encoder.get(), f, output, dstVideo, encoded.get());
      written = t;
      return t < b.time;
    };
    auto sound = [&](unsigned i, AVPacket *p) {
      auto &track = *audio[i];
      if (!track.finished && !decode(track.codec.get(), p, frame.get(), [&](AVFrame *f) {
            return track.write(f, output, input->streams[i]->time_base, start, end);
          })) {
        track.finished = true;
        --activeAudio;
      }
    };
    // Read until the demux clock passes the final picture, even when the decoder
    // produced it from an early reference packet and there are no audio tracks.
    bool pastEnd = false;
    int rc;
    while ((rc = av_read_frame(input, pkt.get())) >= 0) {
      const int i = pkt->stream_index;
      auto base = input->streams[i]->time_base;
      if (i == video) {
        if (pkt->dts != AV_NOPTS_VALUE && av_rescale_q(pkt->dts, base, us) >= end) pastEnd = true;
        if (pkt->pos == a.keyPosition) decoding = true;
        if (decoding && !videoDone) videoDone = !decode(reader.get(), pkt.get(), frame.get(), picture);
      } else if (audio[i]) {
        sound(i, pkt.get());
      } else if (auto *dst = subtitles[i]) {
        const auto t = pkt->pts;
        if (t == AV_NOPTS_VALUE) throw QStringLiteral("字幕轨道缺少时间戳");
        const auto from = av_rescale_q(t, base, us);
        if (from < end) {
          if (pkt->duration <= 0) throw QStringLiteral("字幕轨道缺少可裁剪的显示时长");
          const auto until = std::min(end, av_rescale_q(t + pkt->duration, base, us));
          const auto clipped = std::max(start, from);
          if (until > clipped) {
            if (timedText[i] && !timedText[i]->convert(pkt.get())) {
              av_packet_unref(pkt.get());
              continue;
            }
            pkt->pts = pkt->dts = clipped - start;
            pkt->duration = until - clipped;
            writePacket(output, dst, pkt.get(), us);
          }
        }
      }
      av_packet_unref(pkt.get());
      if (videoDone && !activeAudio && pastEnd) break;
    }
    if (rc == AVERROR_EOF) {
      if (!videoDone) decode(reader.get(), nullptr, frame.get(), picture);
      for (unsigned i = 0; i < input->nb_streams; ++i)
        if (audio[i] && !audio[i]->finished) sound(i, nullptr);
    } else check(rc, "读取精确片段失败");
    if (written != b.time) throw QStringLiteral("未解码到标记的末帧");
    encodeFrame(encoder.get(), nullptr, output, dstVideo, encoded.get());
    for (auto &track : audio) if (track) track->finish(output);
    check(av_write_trailer(output), "完成精确片段失败");
    return {{}, (start - origin) / double(AV_TIME_BASE), (end - origin) / double(AV_TIME_BASE)};
  } catch (const QString &error) {
    return {error};
  }
}
