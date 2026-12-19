#pragma once
#include "video_session.hpp"
#include <QJsonArray>
#include <QTemporaryDir>
#include <memory>

// A paused, independent player samples source frames without moving the inspected video.
class VideoContactSheet {
public:
  VideoContactSheet(const QString &source, QList<double> times, int columns);
  ~VideoContactSheet();
  VideoContactSheet(const VideoContactSheet &) = delete;
  VideoContactSheet &operator=(const VideoContactSheet &) = delete;
  std::optional<QByteArray> poll();
  QJsonArray frames() const { return frames_; }
  QSize size() const;

private:
  struct TileJob;
  struct EncodeJob;
  void seekNext();
  void cancelJobs();
  std::shared_ptr<QTemporaryDir> staging_;
  QList<double> times_;
  int columns_;
  QJsonArray frames_;
  QList<QImage> tiles_;
  QString captured_;
  QString screenshotError_;
  double settled_ = 0;
  enum class Phase { Opening, Seeking, Capturing, Scaling, Encoding } phase_ = Phase::Opening;
  std::shared_ptr<TileJob> thumbnail_;
  std::shared_ptr<EncodeJob> png_;
  VideoSession sampler_;
};
