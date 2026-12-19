#pragma once
#include <QImage>
#include <QQuickItem>
#include <QQuickWindow>
#include <QPointer>
#include <QTimer>
#include <QSet>
#include <QVariantMap>
#include <memory>
#include <optional>

class VideoStatistics;
struct VideoEngine;
struct VideoReviewFrame;
class VideoSession : public QQuickItem {
  Q_OBJECT
  Q_PROPERTY(QString source READ source WRITE setSource NOTIFY sourceChanged)
  Q_PROPERTY(bool repeatCurrent READ repeatCurrent NOTIFY repeatCurrentChanged)
  Q_PROPERTY(QVariantMap status READ status NOTIFY statusChanged)
  Q_PROPERTY(QVariantList chapters READ chapters NOTIFY chaptersChanged)
  Q_PROPERTY(QVariantList tracks READ tracks NOTIFY tracksChanged)
  Q_PROPERTY(QVariantMap playbackInfo READ playbackInfo NOTIFY playbackInfoChanged)
  Q_PROPERTY(bool clipExportAvailable READ clipExportAvailable CONSTANT)
  Q_PROPERTY(bool clipExporting READ clipExporting NOTIFY clipExportingChanged)
  Q_PROPERTY(QString error READ error NOTIFY errorChanged)
  Q_PROPERTY(bool playbackKeysEnabled MEMBER playbackKeysEnabled_)
  Q_PROPERTY(QVariantMap playbackBindings MEMBER playbackBindings_)
public:
  explicit VideoSession(QQuickItem *parent = nullptr);
  ~VideoSession() override;
  QString source() const { return source_; }
  bool repeatCurrent() const { return repeatCurrent_; }
  QVariantMap status() const { return status_; }
  QVariantList chapters() const { return status_.value("chapter-list").toList(); }
  Q_INVOKABLE int chapterAt(double seconds) const;
  Q_INVOKABLE void seekChapter(int index, bool relative = false);
  QVariantList tracks() const { return status_.value("track-list").toList(); }
  QVariantMap playbackInfo() const { return playbackInfo_; }
  Q_INVOKABLE void samplePlaybackInfo();
  Q_INVOKABLE void clearPlaybackInfo();
  QString error() const { return error_; }
  void enableBackgroundPlayback(QSize captureViewport = {}) {
    background_ = true;
    captureViewport_ = captureViewport;
  }
  bool seekPending() const { return pendingSeekTarget_.has_value(); }
  std::optional<double> settledSeekPosition() const { return settledSeekPosition_; }
  quint64 navigationRevision() const { return navigationRevision_; }
  double indexedStepTarget() const { return requestedStep_; }
  bool optionPending(const QString &name) const { return pendingPlaybackOptions_.contains(name); }
  bool clipExportAvailable() const;
  bool clipExporting() const { return clipExporting_; }
  Q_INVOKABLE QUrl suggestedClipFile(bool precise = false, bool compact = false) const;
  Q_INVOKABLE void exportClip(const QUrl &destination, double first, double last, bool precise = false);
  void setSource(const QString &path);
  Q_INVOKABLE QByteArray windowPlacement(QQuickWindow *window) const;
  Q_INVOKABLE bool restoreWindowPlacement(QQuickWindow *window,
                                          const QByteArray &saved) const;
  Q_INVOKABLE QQuickWindow *prepareHdrWindow();
  Q_INVOKABLE void leaveHdr();
  Q_INVOKABLE void togglePause();
  Q_INVOKABLE void toggleSubtitles();
  Q_INVOKABLE void seek(double seconds, bool relative);
  Q_INVOKABLE void step(bool forward);
  Q_INVOKABLE void setOption(const QString &name, const QVariant &value);
  Q_INVOKABLE void addSubtitle(const QUrl &url);
  Q_INVOKABLE void screenshot(const QUrl &directory, bool subtitles);
  Q_INVOKABLE void loop(double first, double last);
  Q_INVOKABLE void clearLoop();
signals:
  void shortcutPressed(const QString &action);
  void sourceChanged();
  void repeatCurrentChanged();
  void statusChanged();
  void playbackFinished();
  void loopRangeChanged(double first, double last);
  void tracksChanged();
  void chaptersChanged();
  void playbackInfoChanged();
  void errorChanged();
  void clipExportingChanged();
  void clipExportFinished(const QString &path, double start, double end, const QString &error);
  void screenshotSaved(const QString &path);
  void screenshotFailed(const QString &path, const QString &reason);

protected:
  bool eventFilter(QObject *watched, QEvent *event) override;
  QSGNode *updatePaintNode(QSGNode *, UpdatePaintNodeData *) override;

private:
  void releaseSession();
  void openSession(const QString &path, bool switchingWindow, bool hdr);
  void clearReview();
  void prepareReviewFrames();
  void alignReview();
  void reviewReady();
  void loadVideo(bool queueError = false);
  bool playbackKeysEnabled_ = false;
  QVariantMap playbackBindings_;
  QPointer<QQuickWindow> shortcutWindow_;
  bool clipExporting_ = false;
  bool background_ = false;
  QSize captureViewport_;
  bool repeatCurrent_ = false;
  std::unique_ptr<QWindow> backgroundTarget_;
  QTimer alignmentTimer_;
  QTimer prefetchTimer_;
  bool prefetchDeferred_ = false;
  quint64 videoEpoch_=0;
  quint64 sessionEpoch_ = 0;
  bool pollingEvents_ = false;
  quint64 navigationRevision_ = 0;
  std::optional<double> settledSeekPosition_;
  qint64 reviewTick_ = -1, alignTick_ = -1;
  std::shared_ptr<const VideoReviewFrame> reviewFrame_;
  bool resumeAfterAlign_ = false;
  bool alignAck_=false, alignPainted_=false;
  quint64 alignRequest_=0;
  bool customOutput_ = false;
  QSet<QString> outputAdjustments_;
  double requestedStep_ = -1;
  bool pausedNavigation_ = false;
  std::optional<double> pendingSeekTarget_;
  quint64 pendingSeekRequest_ = 0;
  quint64 positionQuery_ = 0;
  QList<QPair<QUrl, bool>> pendingShots_;
  void events();
  void fail(const QString &message);
  bool command(const QList<QByteArray> &arguments, quint64 id = 0);
  void requestExactSeek(double seconds);
  std::shared_ptr<VideoEngine> engine_;
  QString source_, error_;
  QPointer<QQuickWindow> hdrWindow_;
  QVariantMap status_;
  std::unique_ptr<VideoStatistics> statistics_;
  QVariantMap playbackInfo_, pendingInfo_;
  quint64 infoRequest_ = 0;
  int infoReplies_ = 0;
  QMap<QString, quint64> pendingPlaybackOptions_;
  QMap<quint64, QString> screenshots_;
  quint64 serial_ = 0;
  QTimer timer_;
};
