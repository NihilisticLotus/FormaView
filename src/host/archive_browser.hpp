#pragma once
#include <QHash>
#include <QObject>
#include <QSet>
#include <QStringList>
#include <QTemporaryDir>
#include <QThreadPool>
#include <memory>
#include <stop_token>

struct ArchiveDirectory;

class ArchiveBrowser final : public QObject {
  Q_OBJECT
  Q_PROPERTY(QString path READ path NOTIFY changed)
  Q_PROPERTY(QStringList members READ members NOTIFY changed)
  Q_PROPERTY(QStringList rows READ rows NOTIFY rowsChanged)
  Q_PROPERTY(bool busy READ busy NOTIFY changed)
  Q_PROPERTY(QString error READ error NOTIFY changed)
public:
  ArchiveBrowser();
  ~ArchiveBrowser() override;
  static bool supports(const QString &path);
  QString path() const { return path_; }
  QStringList members() const;
  QStringList rows() const { return rows_; }
  Q_INVOKABLE void filter(const QString &text);
  Q_INVOKABLE void toggleFolder(const QString &folder);
  Q_INVOKABLE bool expanded(const QString &folder) const;
  Q_INVOKABLE QString thumbnailUrl(const QString &member) const;
  Q_INVOKABLE QString adjacent(const QString &file, int direction) const;
  Q_INVOKABLE void previewAdjacent(const QString &file, int direction);
  static std::shared_ptr<QTemporaryDir>
  thumbnailInput(const QString &archive, const QString &member, qint64 budget,
                 std::stop_token stop, bool *partial = nullptr);
  bool busy() const { return busy_; }
  QString error() const { return error_; }
  void open(const QString &path);
  Q_INVOKABLE void preview(const QString &member);
  Q_INVOKABLE void cancel();
  void dismiss();
  Q_INVOKABLE QString sourceFor(const QString &localFile) const;
  bool containsPreviewFile(const QString &localFile) const;
  QString resourceRoot(const QString &localFile) const;
  Q_INVOKABLE void release(const QString &localFile);
signals:
  void changed();
  void rowsChanged();
  void showContents();
  void hideContents();
  void ready(const QString &localFile);

private:
  struct Cached {
    QString archive, member;
    qint64 size{}, modified{}, extracted{};
    std::shared_ptr<QTemporaryDir> directory;
    std::shared_ptr<const ArchiveDirectory> index;
  };
  void read(const QString &member, bool fromPreview = false);
  void updateRows();
  QString path_, error_;
  QStringList rows_;
  QString filter_;
  QSet<QString> expanded_;
  std::shared_ptr<const ArchiveDirectory> index_;
  qint64 size_{}, modified_{};
  bool busy_{}, listed_{};
  quint64 revision_{};
  std::stop_source stop_;
  QThreadPool pool_;
  QHash<QString, Cached> cache_;
};
