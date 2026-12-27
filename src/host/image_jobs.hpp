#pragma once
#include "formaview/image_batch.hpp"
#include "formaview/image_groups.hpp"
#include "formaview/image_endpoint.hpp"
#include "formaview/scheduler.hpp"
#include <QObject>
#include <QLockFile>
#include <QElapsedTimer>
#include <QTimer>
#include <QVariantMap>

class ImageJobs final : public QObject {
  Q_OBJECT
  Q_PROPERTY(bool busy READ busy NOTIFY changed)
  Q_PROPERTY(QVariantMap preparation READ preparation NOTIFY changed)
  Q_PROPERTY(QVariantMap capabilities READ capabilities CONSTANT)
  Q_PROPERTY(bool configured READ configured NOTIFY changed)
  Q_PROPERTY(QString error READ error NOTIFY changed)
  Q_PROPERTY(QVariantMap plan READ plan NOTIFY changed)
  Q_PROPERTY(QVariantMap job READ job NOTIFY changed)
  Q_PROPERTY(QVariantList jobs READ jobs NOTIFY changed)
  Q_PROPERTY(QVariantMap scope READ scope NOTIFY changed)
  Q_PROPERTY(bool mcpEnabled READ mcpEnabled NOTIFY changed)
  Q_PROPERTY(bool mcpStarting READ mcpStarting NOTIFY changed)
  Q_PROPERTY(QString mcpDefaultRoot READ mcpDefaultRoot CONSTANT)
  Q_PROPERTY(QString mcpCommand READ mcpCommand CONSTANT)
  Q_PROPERTY(QString endpoint READ endpoint NOTIFY changed)
  Q_PROPERTY(QVariantMap lastClient READ lastClient NOTIFY changed)
  Q_PROPERTY(QVariantList inputInfo READ inputInfo NOTIFY changed)
  Q_PROPERTY(QVariantList modelSources READ modelSources NOTIFY changed)
  Q_PROPERTY(QVariantMap discovery READ discovery NOTIFY changed)
  Q_PROPERTY(int discoveryOffset READ discoveryOffset NOTIFY changed)
  Q_PROPERTY(QStringList sourcePaths READ sourcePaths NOTIFY sourcesChanged)
  Q_PROPERTY(QStringList sourceRoots READ sourceRoots NOTIFY sourcesChanged)
  Q_PROPERTY(bool importing READ importing NOTIFY sourcesChanged)
  Q_PROPERTY(QVariantMap importResult READ importResult NOTIFY sourcesChanged)
  Q_PROPERTY(QStringList localInputRoots READ localInputRoots CONSTANT)
public:
  explicit ImageJobs(QObject *parent = nullptr);
  ~ImageJobs() override;
  bool busy() const { return busy_; }
  QVariantMap preparation() const { return preparationStatus_; }
  QVariantMap capabilities() const {
    return formaview::imaging::image_capabilities().toVariantMap();
  }
  bool configured() const { return !!service_; }
  QString error() const { return error_; }
  Q_INVOKABLE void dismissError();
  QVariantMap plan() const { return plan_; }
  QVariantMap job() const { return job_; }
  QVariantList jobs() const { return jobs_; }
  QVariantMap scope() const { return scope_; }
  bool mcpEnabled() const { return !!endpoint_; }
  QString endpoint() const { return endpointName_; }
  QVariantMap lastClient() const { return lastClient_; }
  QVariantList inputInfo() const { return inputInfo_; }
  QVariantList modelSources() const { return modelSources_; }
  Q_INVOKABLE void inspectModelInputs(const QStringList &inputs, const QVariantMap &scope, const QString &paired);
  QVariantMap discovery() const { return discovery_; }
  int discoveryOffset() const { return discoveryOffset_; }
  QStringList sourcePaths() const { return sourcePaths_; }
  QStringList sourceRoots() const { return sourceRoots_; }
  bool importing() const { return importing_; }
  QVariantMap importResult() const { return importResult_; }
  QStringList localInputRoots() const;
  Q_INVOKABLE void setSourceInputs(const QStringList &);
  Q_INVOKABLE void addSourceFiles(const QStringList &);
  Q_INVOKABLE void addSourceFolder(const QString &, bool recursive);
  Q_INVOKABLE void removeSource(const QString &);
  Q_INVOKABLE void clearSources();
  Q_INVOKABLE void cancelImport();
  Q_INVOKABLE void configureScope(const QVariantMap &scope);
  Q_INVOKABLE void discover(const QString &directory, bool recursive);
  Q_INVOKABLE void discoveryPage(int offset);
  bool mcpStarting() const { return mcpStarting_; }
  QString mcpDefaultRoot() const;
  QString mcpCommand() const;
  Q_INVOKABLE void startDesktopMcp(const QString &input, const QString &output, bool overwrite);
  Q_INVOKABLE QString desktopMcpConfiguration() const;
  Q_INVOKABLE void setMcpEnabled(bool);
  Q_INVOKABLE QString mcpConfiguration(const QString &python,
                                       const QString &adapter);
  Q_INVOKABLE void
  preflight(const QStringList &inputs, const QVariantMap &scope,
            const QVariantMap &options, const QString &nameTemplate,
            const QString &conflict, const QVariantList &itemOverrides = {},
            const QVariantMap &metadata = {});
  Q_INVOKABLE void submit(bool acknowledge);
  Q_INVOKABLE void startExport(const QStringList &inputs, const QVariantMap &scope,
            const QVariantMap &options, const QString &nameTemplate,
            const QString &conflict, const QVariantMap &metadata = {});
  Q_INVOKABLE void cancel(const QString &kind, const QString &id);
  Q_INVOKABLE void retry(const QString &id);
  Q_INVOKABLE void pauseJob(const QString &id, bool pause);
  Q_INVOKABLE void removeJob(const QString &id);
  Q_INVOKABLE void selectJob(const QString &id);
  Q_INVOKABLE QVariantMap jobSnapshot(const QString &id) const;
  Q_INVOKABLE void invalidatePlan();
  Q_INVOKABLE QVariantMap nameExamples(const QStringList &inputs,
                                      const QString &nameTemplate,
                                      const QString &target,
                                      const QVariantList &itemOverrides,
                                      const QString &sourceRoot = {}) const;
  Q_INVOKABLE void cancelPreparation();
  Q_INVOKABLE bool activeJobs() const;
signals:
  void directExportFinished(const QString &jobId);
  void submissionFinished(const QString &planId, const QString &jobId);
  void changed();
  void sourcesChanged();
  void endpointEnabled(formaview::imaging::ImageEndpoint *endpoint);

private:
  void prepare(const QStringList &, const QVariantMap &, const QVariantMap &,
               const QString &, const QString &, const QVariantList &, const QVariantMap &, bool);
  friend class DesktopTests; // Deterministic scheduler pressure/close regressions.
  friend class ExportFlowTests; // QCoreApplication-only orchestration regressions.
  void dispatch(QJsonObject);
  void poll();
  formaview::Scheduler control_;
  std::shared_ptr<formaview::imaging::ImageBatchService> service_;
  std::shared_ptr<formaview::imaging::ImageTaskGroups> groups_;
  QTimer timer_;
  QVariantMap scope_, plan_, job_;
  QVariantMap archivedJobs_;
  const QString stateRoot_;
  QString historyPath_;
  void saveHistory();
  void pollHistory();
  std::optional<formaview::TaskHandle> historyTask_;
  quint64 historyRevision_{}, historySubmittedRevision_{}, historyPersistedRevision_{};
  bool historyDirty_{};
  QJsonObject polledPlan_, polledJob_;
  QVariantList jobs_;
  QVariantList inputInfo_;
  QVariantList modelSources_;
  QString error_, planId_, jobId_, idempotency_;
  bool busy_{};
  quint64 revision_{};
  quint64 jobSelectionRevision_{};
  std::optional<formaview::TaskHandle> preparation_;
  struct PreparationState;
  std::shared_ptr<PreparationState> preparationState_;
  QVariantMap preparationStatus_;
  QElapsedTimer preparationClock_;
  void finishPreparation();
  std::unique_ptr<formaview::imaging::ImageEndpoint> endpoint_;
  std::vector<std::unique_ptr<formaview::imaging::ImageEndpoint>>
      retiredEndpoints_;
  void finishDesktopMcpStart();
  void releaseDesktopMcp();
  bool mcpStarting_{};
  std::unique_ptr<QLockFile> desktopLinkLock_;
  QString endpointName_;
  QVariantMap lastClient_;
  QVariantMap discovery_;
  QString discoveryId_;
  int discoveryOffset_{};
  QStringList sourcePaths_, sourceRoots_;
  QVariantMap importResult_;
  bool importing_{};
  quint64 importRevision_{};
  std::optional<formaview::TaskHandle> importTask_;
  void importSources(QStringList, QString, bool);
};
