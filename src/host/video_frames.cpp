#include "video_frames.hpp"
#include "video_input.hpp"
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswscale/swscale.h>
}
#include <QSet>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <limits>
#include <windows.h>
namespace {
struct ThumbnailBudget {
  std::stop_token stop;
  std::chrono::steady_clock::time_point deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(2);

  bool expired() const {
    return stop.stop_requested() || std::chrono::steady_clock::now() >= deadline;
  }
  static int interrupt(void *opaque) {
    return static_cast<const ThumbnailBudget *>(opaque)->expired();
  }
};
struct FrameInterrupt {
  std::mutex *mutex = nullptr;
  const bool *stop = nullptr;
  const quint64 *generation = nullptr;
  quint64 processed = 0;

  static int interrupt(void *opaque) {
    const auto *ctx = static_cast<const FrameInterrupt *>(opaque);
    if (!ctx->mutex->try_lock())
      return 0;
    const bool abort = *ctx->stop || (ctx->generation && *ctx->generation != ctx->processed);
    ctx->mutex->unlock();
    return abort ? 1 : 0;
  }
};
struct Decoder {
  AVFormatContext *media = nullptr;
  AVCodecContext *codec = nullptr;
  AVPacket *pkt = av_packet_alloc();
  AVFrame *raw = av_frame_alloc();
  SwsContext *convert = nullptr;
  void close() {
    sws_freeContext(convert);
    convert = nullptr;
    avcodec_free_context(&codec);
    avformat_close_input(&media);
  }
  ~Decoder() {
    close();
    av_frame_free(&raw);
    av_packet_free(&pkt);
  }
  int open(const QString &file, ThumbnailBudget *budget = nullptr,
           FrameInterrupt *interrupt = nullptr) {
    if (!pkt || !raw)
      return -1;
    AVDictionary *options = nullptr;
    av_dict_set(&options, "protocol_whitelist", "fd", 0);
    av_dict_set(&options, "format_whitelist",
                "mov,matroska,avi,mpegts,mpeg,mpegvideo,flv", 0);
    if (budget || interrupt) {
      media = avformat_alloc_context();
      if (!media) {
        av_dict_free(&options);
        return -1;
      }
      if (budget) {
        media->interrupt_callback = {ThumbnailBudget::interrupt, budget};
        media->probesize = 512 * 1024;
        media->max_analyze_duration = AV_TIME_BASE / 2;
      } else {
        media->interrupt_callback = {FrameInterrupt::interrupt, interrupt};
      }
    }
    const int opened = openVideoDemuxer(&media, file, &options);
    av_dict_free(&options);
    if (opened < 0)
      return -1;
    int i = av_find_best_stream(media, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (budget && (i < 0 || media->streams[i]->codecpar->width <= 0)) {
      avformat_find_stream_info(media, nullptr);
      i = av_find_best_stream(media, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    }
    if (i < 0)
      return -1;
    auto *par = media->streams[i]->codecpar;
    const auto *impl = avcodec_find_decoder(par->codec_id);
    if (!impl)
      return -1;
    codec = avcodec_alloc_context3(impl);
    if (!codec || avcodec_parameters_to_context(codec, par) < 0)
      return -1;
    codec->thread_count = budget ? 1 : 10;
    codec->max_pixels = 8192LL * 4320;
    return avcodec_open2(codec, impl, nullptr) < 0 ? -1 : i;
  }
  QImage image(QSize bounds, QImage::Format format = QImage::Format_RGBA8888) {
    auto size =
        QSize(raw->width, raw->height).scaled(bounds, Qt::KeepAspectRatio);
    if (size.isEmpty())
      return {};
    const auto rgbFormat = format == QImage::Format_RGBA64 ? AV_PIX_FMT_RGBA64LE : AV_PIX_FMT_RGBA;
    convert = sws_getCachedContext(convert, raw->width, raw->height,
                                   static_cast<AVPixelFormat>(raw->format),
                                   size.width(), size.height(), rgbFormat,
                                   SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (!convert)
      return {};
    const int *matrix = sws_getCoefficients(SWS_CS_ITU709);
    sws_setColorspaceDetails(convert, matrix,
                             raw->color_range == AVCOL_RANGE_JPEG, matrix, 1, 0,
                             1 << 16, 1 << 16);
    QImage result(size, format);
    if (result.isNull())
      return {};
    uint8_t *planes[4] = {result.bits()};
    int stride[4] = {int(result.bytesPerLine())};
    if (sws_scale(convert, raw->data, raw->linesize, 0, raw->height, planes,
                  stride) != size.height())
      return {};
    return result;
  }
  QImage reviewImage(QSize bounds) {
    // Match native SDR playback: expand the video range and apply the YUV
    // matrix in high precision, then quantize without changing the transfer curve.
    return image(bounds, QImage::Format_RGBA64).convertToFormat(QImage::Format_RGBA8888);
  }
};
} // namespace

QImage videoThumbnail(const QString &file, QSize bounds, std::stop_token stop) {
  ThumbnailBudget budget{stop};
  Decoder decoder;
  const int stream = decoder.open(file, &budget);
  if (stream < 0)
    return {};
  // Stop at the first decoded picture. No full-file index or playback session
  // is needed, including for multi-gigabyte recordings.
  for (int n = 0; n < 512 && !budget.expired(); ++n) {
    if (decoder.media->pb && decoder.media->pb->bytes_read > 16 * 1024 * 1024)
      break;
    const int read = av_read_frame(decoder.media, decoder.pkt);
    if (read < 0 && read != AVERROR_EOF)
      break;
    if (read == AVERROR_EOF || decoder.pkt->stream_index == stream) {
      const int sent = avcodec_send_packet(
          decoder.codec, read == AVERROR_EOF ? nullptr : decoder.pkt);
      if (sent == 0 && avcodec_receive_frame(decoder.codec, decoder.raw) == 0)
        return decoder.image(bounds);
    }
    av_packet_unref(decoder.pkt);
    if (read == AVERROR_EOF)
      break;
  }
  return {};
}

struct VideoReviewFrame {
  VideoSignature signature{};
  QSize original,display;
  QImage rgb;
  QByteArray packed;
  qsizetype bytes() const {return rgb.sizeInBytes()+packed.size();}
  static std::shared_ptr<VideoReviewFrame> from(Decoder &d,QSize size) {
    auto out=std::make_shared<VideoReviewFrame>();const AVFrame *f=d.raw;
    // Other transfer curves, primaries and ranges stay on the native renderer.
    if (f->width <= 0 || f->height <= 0 || !f->data[0] || f->linesize[0] <= 0 ||
        f->colorspace != AVCOL_SPC_BT709 || f->color_primaries != AVCOL_PRI_BT709 ||
        f->color_trc != AVCOL_TRC_BT709 || f->color_range != AVCOL_RANGE_MPEG)
      return out;
    const bool tenBit = f->format == AV_PIX_FMT_YUV420P10LE;
    const bool eightBit = f->format == AV_PIX_FMT_YUV420P || f->format == AV_PIX_FMT_NV12;
    if (!tenBit && !eightBit)
      return out;
    if (f->linesize[0] < f->width * (tenBit ? 2 : 1))
      return out;
    for(int y=0;y<8;++y){
      const int row=static_cast<int>(qint64(y+2)*f->height/12);
      const auto *src=f->data[0]+std::ptrdiff_t(row)*f->linesize[0];
      for(int x=0;x<24;++x){
        const int col=static_cast<int>(qint64(x+1)*f->width/26);
        if(tenBit){
          quint16 sample{};
          std::memcpy(&sample,src+std::ptrdiff_t(col)*2,sizeof(sample));
          out->signature[24*y+x]=sample/4.f;
        }else{
          out->signature[24*y+x]=src[col];
        }
      }
    }
    out->display=size;out->original=QSize(f->width,f->height);
    if(qint64(size.width())*size.height()<3000000 || !tenBit || (f->width%8) || (f->height%2) ||
       !f->data[1] || !f->data[2] || f->linesize[1] < f->width || f->linesize[2] < f->width){
      out->rgb=d.reviewImage(size);return out;
    }
    // Four ten-bit samples occupy five bytes. Preserve all source bits and omit
    // decoder line padding to retain over 30 UHD frames within the raw budget.
    out->packed.resize(qsizetype(f->width)*f->height*15/8);
    auto *dst=reinterpret_cast<quint8*>(out->packed.data());
    for(int plane=0;plane<3;++plane){
      const int w=f->width>>(plane ? 1 : 0),h=f->height>>(plane ? 1 : 0);
      for(int y=0;y<h;++y){
        const auto *src=f->data[plane]+std::ptrdiff_t(y)*f->linesize[plane];
        for(int x=0;x<w;x+=4){
          quint16 s[4]{};
          std::memcpy(s,src+std::ptrdiff_t(x)*2,sizeof(s));
          dst[0]=quint8(s[0]);dst[1]=quint8(s[1]);dst[2]=quint8(s[2]);dst[3]=quint8(s[3]);
          dst[4]=quint8((s[0]>>8)|((s[1]>>8)<<2)|((s[2]>>8)<<4)|((s[3]>>8)<<6));dst+=5;
        }
      }
    }
    return out;
  }
  QImage image()const{
    if(!rgb.isNull()||packed.isEmpty())return rgb;
    Decoder d;if(!d.raw)return {};
    d.raw->format=AV_PIX_FMT_YUV420P10LE;d.raw->width=original.width();d.raw->height=original.height();d.raw->color_range=AVCOL_RANGE_MPEG;
    if(av_frame_get_buffer(d.raw,32)<0)return {};
    auto *src=reinterpret_cast<const quint8*>(packed.constData());
    for(int plane=0;plane<3;++plane){
      const int w=original.width()>>(plane ? 1 : 0),h=original.height()>>(plane ? 1 : 0);
      for(int y=0;y<h;++y){
        auto *row=reinterpret_cast<quint16*>(d.raw->data[plane]+y*d.raw->linesize[plane]);
        for(int x=0;x<w;x+=4){
          for(int i=0;i<4;++i)row[x+i]=src[i]|(((src[4]>>(2*i))&3)<<8);
          src+=5;
        }
      }
    }
    return d.reviewImage(display);
  }
};
void VideoFrames::track(double seconds){
  if(!std::isfinite(seconds))return;
  {std::lock_guard guard(mutex_);clock_=seconds;}
  wake_.notify_one();
}
VideoFrames::VideoFrames(std::shared_ptr<VideoIndex> index)
    : index_(std::move(index)), thread_([this] { run(); }) {}
VideoFrames::~VideoFrames() {
  {
    std::lock_guard guard(mutex_);
    stop_ = true;
  }
  wake_.notify_one();
  thread_.join();
}
void VideoFrames::cancel() {
  prepare(0, {}, {});
}
void VideoFrames::prepare(double t, QSize size, const VideoSeekPlan &plan) {
  std::lock_guard guard(mutex_);
  ++generation_;
  time_ = clock_ = std::isfinite(t) ? t : 0.0;
  size_ = size;
  plan_ = plan;
  wake_.notify_one();
}
std::shared_ptr<const VideoReviewFrame> VideoFrames::frame(qint64 tick) {
  std::lock_guard guard(mutex_);
  if (cacheGeneration_ != generation_)
    return nullptr;
  const auto it = frames_.find(tick);
  return it == frames_.end() ? nullptr : it->second;
}
QImage VideoFrames::image(const VideoReviewFrame &frame) { return frame.image(); }
qint64 VideoFrames::identify(const VideoSignature &input){
  // Correlate independent source luma samples against the retained GPU picture.
  // Flat/ambiguous scenes use the decoder's timestamped picture instead.
  std::lock_guard guard(mutex_);
  if(cacheGeneration_ != generation_ || frames_.size()<3)return -1;
  double sum=0,sq=0;for(float a:input){sum+=a;sq+=a*a;}
  const double n=double(input.size()),energy=sq-sum*sum/n;
  if(energy<n*36)return -1;
  double best=1,second=1;qint64 result=-1;
  for(const auto &[t,img]:frames_){
    double sy=0,sy2=0,sxy=0;
    for(size_t i=0;i<input.size();++i){double y=img->signature[i];sy+=y;sy2+=y*y;sxy+=input[i]*y;}
    double var=sy2-sy*sy/n;if(var<n*36)continue;
    double cost=1-(sxy-sum*sy/n)/std::sqrt(energy*var);
    if(cost<best){second=best;best=cost;result=t;}else if(cost<second)second=cost;
  }
  return best<.006 && second-best>qMax(.00035,best*.35)?result:-1;
}
void VideoFrames::run() {
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
  FrameInterrupt interruptCtx{&mutex_, &stop_, nullptr, 0};
  Decoder decoder;
  int stream = decoder.open(index_->file, nullptr, &interruptCtx);
  if (stream < 0)
    return;
  quint64 processed = 0;
  while (true) {
    std::unique_lock guard(mutex_);
    wake_.wait(guard, [&] { return stop_ || generation_ != processed; });
    if (stop_)
      return;
    processed = generation_;
    interruptCtx.processed = processed;
    interruptCtx.generation = &generation_;
    // Invalidate on the caller's thread, release the old UHD pictures here.
    decltype(frames_) retired;
    frames_.swap(retired);
    bytes_ = 0;
    cacheGeneration_ = processed;
    auto plan = plan_;
    auto size = size_;
    double seconds = time_;
    guard.unlock();
    retired.clear();
    if (!plan.valid() || plan.scale <= 0 || size.isEmpty() ||
        !std::isfinite(seconds) || seconds < 0.0 || seconds > 1e9)
      continue;
    const double scaled = seconds * double(plan.scale);
    if (!std::isfinite(scaled) || scaled < 0.0 ||
        scaled > double((std::numeric_limits<qint64>::max)() / 2))
      continue;
    QSet<qint64> omit(plan.omittedPts.cbegin(), plan.omittedPts.cend());
    const auto anchor = qRound64(scaled);
    const auto half = qint64(plan.scale) / 2;
    const auto start = qMax(plan.firstSafe, anchor > half ? anchor - half : 0);
    const auto end = anchor + qint64(plan.scale) * 2 / 3;
    if (av_seek_frame(decoder.media, stream, start, AVSEEK_FLAG_BACKWARD) < 0)
      continue;
    avcodec_flush_buffers(decoder.codec);
    bool done = false;
    bool interrupted = false;
    while (!done) {
      {
        std::lock_guard check(mutex_);
        if (stop_ || generation_ != processed)
          break;
      }
      av_packet_unref(decoder.pkt);
      const int readRc = av_read_frame(decoder.media, decoder.pkt);
      if (readRc == AVERROR_EXIT) {
        interrupted = true;
        break;
      }
      const bool eof = readRc < 0;
      if (!eof && (decoder.pkt->stream_index != stream ||
                   omit.contains(decoder.pkt->pts)))
        continue;
      bool skipPacket = false;
      for (int attempt = 0; attempt < 2; ++attempt) {
        const int sendRc = avcodec_send_packet(decoder.codec, eof ? nullptr : decoder.pkt);
        const bool needDrain = sendRc == AVERROR(EAGAIN);
        if (sendRc < 0 && !needDrain && sendRc != AVERROR_EOF) {
          if (eof) done = true;
          else skipPacket = true;
          break;
        }
        while (avcodec_receive_frame(decoder.codec, decoder.raw) >= 0) {
          auto tick = decoder.raw->best_effort_timestamp;
          if (tick > end) {
            done = true;
            break;
          }
          if (tick < start)
            continue;
          {
            std::unique_lock lock(mutex_);
            wake_.wait(lock,[&]{
              if(stop_||generation_!=processed||!std::isfinite(clock_))return true;
              const double limit=(clock_+.08)*double(plan.scale);
              if(!std::isfinite(limit)||limit>double((std::numeric_limits<qint64>::max)() / 2))return true;
              if(limit<double((std::numeric_limits<qint64>::min)() / 2))return false;
              return tick<=qRound64(limit);
            });
            if(stop_||generation_!=processed){done=true;break;}
          }
          auto image = VideoReviewFrame::from(decoder,size);
          std::lock_guard check(mutex_);
          if (stop_ || generation_ != processed) {
            done = true;
            break;
          }
          if (!image->bytes())
            continue;
          const auto cost = image->bytes();
          while (!frames_.empty() && bytes_ + cost > 384LL * 1024 * 1024) {
            bytes_ -= frames_.begin()->second->bytes();
            frames_.erase(frames_.begin());
          }
          if (!frames_.contains(tick)) {
            bytes_ += cost;
            frames_.emplace(tick, std::move(image));
          }
        }
        if (done || !needDrain)
          break;
      }
      if (skipPacket)
        continue;
      if (eof)
        break;
    }
    if (interrupted) {
      {
        std::lock_guard check(mutex_);
        if (stop_)
          return;
      }
      decoder.close();
      interruptCtx.generation = nullptr;
      stream = decoder.open(index_->file, nullptr, &interruptCtx);
      if (stream < 0)
        return;
    }
  }
}
