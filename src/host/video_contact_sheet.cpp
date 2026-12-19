#include "video_contact_sheet.hpp"
#include <QBuffer>
#include <QFile>
#include <QImageReader>
#include <QJsonObject>
#include <QPainter>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <exception>
#include <mutex>
#include <stdexcept>
#include <stop_token>
#include <thread>
#include <utility>

namespace {
constexpr int tileWidth = 320, tileHeight = 180, captionHeight = 28;

QString timeLabel(double seconds) {
  const auto ms = std::max<qint64>(0, std::isfinite(seconds) ? qRound64(seconds * 1000) : 0);
  const auto pad = QLatin1Char('0');
  return QStringLiteral("%1:%2:%3.%4").arg(ms / 3600000).arg(ms / 60000 % 60, 2, 10, pad)
      .arg(ms / 1000 % 60, 2, 10, pad).arg(ms % 1000, 3, 10, pad);
}

QImage loadTile(std::stop_token stop, const std::shared_ptr<QTemporaryDir> &staging, const QString &path) {
  (void)staging;
  if (stop.stop_requested()) throw std::runtime_error("Contact sheet tile load cancelled");
  QImageReader reader(path, "png");
  const auto dimensions = reader.size();
  if (dimensions.isEmpty()) throw std::runtime_error("Cannot read captured frame dimensions");
  if (stop.stop_requested()) throw std::runtime_error("Contact sheet tile load cancelled");
  reader.setScaledSize(dimensions.scaled(tileWidth, tileHeight, Qt::KeepAspectRatio));
  auto image = reader.read();
  if (image.isNull()) throw std::runtime_error("Cannot decode captured frame");
  return image;
}

QByteArray encodeSheet(std::stop_token stop, QSize size, int columns, const QList<QImage> &tiles,
                       const QJsonArray &frames) {
  if (stop.stop_requested()) throw std::runtime_error("Contact sheet encoding cancelled");
  QImage sheet(size, QImage::Format_RGB32);
  if (sheet.isNull()) throw std::runtime_error("Cannot allocate contact sheet");
  sheet.fill(QColor("#20242a"));
  QPainter painter(&sheet);
  QFont font(QStringLiteral("Consolas"));
  font.setPixelSize(16);
  painter.setFont(font);
  painter.setPen(Qt::white);
  for (qsizetype i = 0; i < tiles.size(); ++i) {
    if (stop.stop_requested()) throw std::runtime_error("Contact sheet encoding cancelled");
    const int x = int(i % columns) * tileWidth;
    const int y = int(i / columns) * (tileHeight + captionHeight);
    const auto &tile = tiles.at(i);
    painter.fillRect(x, y, tileWidth, tileHeight, Qt::black);
    painter.drawImage(x + (tileWidth - tile.width()) / 2, y + (tileHeight - tile.height()) / 2, tile);
    const auto time = frames.at(i).toObject().value("player_position").toDouble();
    painter.drawText(QRect(x, y + tileHeight, tileWidth, captionHeight), Qt::AlignCenter, timeLabel(time));
  }
  painter.end();
  if (stop.stop_requested()) throw std::runtime_error("Contact sheet encoding cancelled");
  QBuffer buffer;
  if (!buffer.open(QIODevice::WriteOnly) || !sheet.save(&buffer, "PNG"))
    throw std::runtime_error("Cannot encode contact sheet");
  return buffer.data();
}

template <typename T>
struct WorkerJob {
  struct State {
    std::mutex mutex;
    std::atomic<bool> done{false};
    std::stop_source stop;
    std::optional<T> value;
    std::exception_ptr error;
  };
  std::shared_ptr<State> state = std::make_shared<State>();
  std::thread thread;

  template <typename Fn>
  explicit WorkerJob(Fn &&fn) {
    thread = std::thread([s = state, work = std::forward<Fn>(fn)]() mutable {
      try {
        auto result = work(s->stop.get_token());
        const std::lock_guard lock(s->mutex);
        s->value.emplace(std::move(result));
      } catch (...) {
        const std::lock_guard lock(s->mutex);
        s->error = std::current_exception();
      }
      s->done.store(true, std::memory_order_release);
    });
  }
  ~WorkerJob() { cancel(); }
  WorkerJob(const WorkerJob &) = delete;
  WorkerJob &operator=(const WorkerJob &) = delete;

  std::optional<T> takeIfReady() {
    if (!state->done.load(std::memory_order_acquire))
      return std::nullopt;
    if (thread.joinable())
      thread.join();
    std::optional<T> result;
    std::exception_ptr error;
    {
      const std::lock_guard lock(state->mutex);
      error = std::exchange(state->error, nullptr);
      result = std::exchange(state->value, std::nullopt);
    }
    if (error)
      std::rethrow_exception(error);
    return result;
  }

  void cancel() {
    state->stop.request_stop();
    if (!thread.joinable())
      return;
    if (state->done.load(std::memory_order_acquire))
      thread.join();
    else
      thread.detach();
  }
};
} // namespace

struct VideoContactSheet::TileJob : WorkerJob<QImage> {
  using WorkerJob<QImage>::WorkerJob;
};

struct VideoContactSheet::EncodeJob : WorkerJob<QByteArray> {
  using WorkerJob<QByteArray>::WorkerJob;
};

VideoContactSheet::VideoContactSheet(const QString &source, QList<double> times, int columns)
    : staging_(std::make_shared<QTemporaryDir>()), times_(std::move(times)), columns_(columns) {
  if (times_.isEmpty()) throw std::invalid_argument("Contact sheet requires at least one sample time");
  if (columns_ < 1 || columns_ > 4) throw std::invalid_argument("Contact sheet columns must be between 1 and 4");
  if (!staging_->isValid()) throw std::runtime_error("Cannot create contact sheet staging directory");
  QObject::connect(&sampler_, &VideoSession::screenshotSaved, &sampler_,
                   [this](const QString &path) { captured_ = path; });
  QObject::connect(&sampler_, &VideoSession::screenshotFailed, &sampler_,
                   [this](const QString &, const QString &reason) {
                     screenshotError_ = reason.isEmpty() ? QStringLiteral("Cannot capture contact sheet frame") : reason;
                   });
  sampler_.enableBackgroundPlayback({tileWidth, tileHeight});
  sampler_.setSource(source);
}

VideoContactSheet::~VideoContactSheet() { cancelJobs(); }

void VideoContactSheet::cancelJobs() {
  if (thumbnail_) {
    thumbnail_->cancel();
    thumbnail_.reset();
  }
  if (png_) {
    png_->cancel();
    png_.reset();
  }
}

QSize VideoContactSheet::size() const {
  const int rows = (int(times_.size()) + columns_ - 1) / columns_;
  return {columns_ * tileWidth, rows * (tileHeight + captionHeight)};
}

void VideoContactSheet::seekNext() {
  sampler_.seek(times_.at(frames_.size()), false);
  if (!sampler_.seekPending()) throw std::runtime_error("Could not start contact sheet seek");
  phase_ = Phase::Seeking;
}

std::optional<QByteArray> VideoContactSheet::poll() {
  if (!sampler_.error().isEmpty()) throw std::runtime_error(sampler_.error().toStdString());
  if (!screenshotError_.isEmpty()) throw std::runtime_error(screenshotError_.toStdString());
  switch (phase_) {
  case Phase::Opening: {
    const auto state = sampler_.status();
    if (state.value("frame-ready").toBool() && state.value("pause").toBool() && state.value("duration").toDouble() > 0 &&
        state.contains("time-pos") && !state.value("video-params").toMap().isEmpty())
      seekNext();
    break;
  }
  case Phase::Seeking:
    if (sampler_.seekPending()) break;
    if (!sampler_.settledSeekPosition()) throw std::runtime_error("Player did not confirm contact sheet seek");
    settled_ = *sampler_.settledSeekPosition();
    sampler_.screenshot(QUrl::fromLocalFile(staging_->path()), false);
    phase_ = Phase::Capturing;
    break;
  case Phase::Capturing:
    if (captured_.isEmpty()) break;
    thumbnail_ = std::make_shared<TileJob>(
        [staging = staging_, path = captured_](std::stop_token stop) { return loadTile(stop, staging, path); });
    phase_ = Phase::Scaling;
    break;
  case Phase::Scaling: {
    auto tile = thumbnail_->takeIfReady();
    if (!tile) break;
    thumbnail_.reset();
    tiles_.append(std::move(*tile));
    if (!QFile::remove(captured_)) throw std::runtime_error("Cannot release captured frame");
    captured_.clear();
    frames_.append(QJsonObject{{"requested_seconds", times_.at(frames_.size())}, {"player_position", settled_}});
    if (frames_.size() < times_.size()) {
      seekNext();
    } else {
      png_ = std::make_shared<EncodeJob>(
          [sheetSize = size(), columns = columns_, tiles = std::move(tiles_), frames = frames_](std::stop_token stop) {
            return encodeSheet(stop, sheetSize, columns, tiles, frames);
          });
      phase_ = Phase::Encoding;
    }
    break;
  }
  case Phase::Encoding: {
    auto bytes = png_->takeIfReady();
    if (!bytes) break;
    png_.reset();
    return bytes;
  }
  }
  return std::nullopt;
}
