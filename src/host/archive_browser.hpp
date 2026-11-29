#pragma once
#include <QHash>
#include <QObject>
#include <QStringList>
#include <QTemporaryDir>
#include <QThreadPool>
#include <memory>
#include <stop_token>

class ArchiveBrowser final : public QObject {
  Q_OBJECT
  Q_PROPERTY(QString path READ path NOTIFY changed)
  Q_PROPERTY(QStringList members READ members NOTIFY changed)
  Q_PROPERTY(bool busy READ busy NOTIFY changed)
  Q_PROPERTY(QString error READ error NOTIFY changed)
public:
  ArchiveBrowser();
  ~ArchiveBrowser() override;
  static bool supports(const QString &path);
  QString path() const { return path_; }
  QStringList members() const { return members_; }
  bool busy() const { return busy_; }
  QString error() const { return error_; }
  void open(const QString &path);
  Q_INVOKABLE void preview(const QString &member);
  Q_INVOKABLE void cancel();
  void dismiss();
  Q_INVOKABLE QString sourceFor(const QString &localFile) const;
  QString resourceRoot(const QString &localFile) const;
  Q_INVOKABLE void release(const QString &localFile);
signals:
  void changed();
  void showContents();
  void hideContents();
  void ready(const QString &localFile);

private:
  struct Cached {
    QString archive, member;
    qint64 size{}, modified{}, extracted{};
    std::shared_ptr<QTemporaryDir> directory;
  };
  void read(const QString &member);
  QString path_, error_;
  QStringList members_;
  qint64 size_{}, modified_{};
  bool busy_{}, listed_{};
  quint64 revision_{};
  std::stop_source stop_;
  QThreadPool pool_;
  QHash<QString, Cached> cache_;
};
