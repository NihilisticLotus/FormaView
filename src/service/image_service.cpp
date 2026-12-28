#include "formaview/image_endpoint.hpp"
#include "formaview/image_groups.hpp"
#include "formaview/file_access.hpp"
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QElapsedTimer>
#include <QLocalSocket>
#include <QLockFile>
#include <QRegularExpression>
#include <QSaveFile>
#include <QStandardPaths>
#include <QThread>
#include <QTimer>
#include <QUuid>
#include <optional>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <iostream>

namespace {
using namespace formaview;
void ready(const QString &endpoint) {
  std::cout << QJsonDocument(QJsonObject{{"version", 1}, {"endpoint", endpoint}, {"ready", true}})
                   .toJson(QJsonDocument::Compact).constData() << std::endl;
}

// The explicit --scope MCP transport shares only the export service, never
// a desktop player. A client can disappear immediately after receiving an ID.
// Keep the journal and endpoint scoped to the complete access policy, not
// the parent PID, a reusable client slot, or a caller-supplied revision.
struct ScopedWorker {
  std::unique_ptr<QLockFile> owner;
  std::optional<PrivateDirectory> protection;
  QString link;

  bool acquire(QJsonObject &policy, QString &journal, QString &endpoint) {
    auto root = qEnvironmentVariable("FORMAVIEW_IMAGE_STATE_ROOT");
    if (root.isEmpty()) root = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
    if (!QDir::isAbsolutePath(root))
      throw skeletal::Failure(ErrorCode::InvalidArgument, "Expected an absolute worker state directory");
    const auto key = QString::fromLatin1(QCryptographicHash::hash(
        QJsonDocument(policy).toJson(QJsonDocument::Compact), QCryptographicHash::Sha256).toHex());
    policy["policy_revision"] = key;
    (void)imaging::parse_image_scope(policy);
    const auto path = QDir::cleanPath(root + "/mcp-exports/" + key);
    (void)validated_local_path(std::filesystem::path(path.toStdWString()));
    if (!QDir().mkpath(path))
      throw skeletal::Failure(ErrorCode::Io, "Cannot create scoped export directory");
    journal = path + "/journal";
    link = path + "/worker.pipe";
    owner = std::make_unique<QLockFile>(QStringLiteral("\\\\?\\") +
        QDir::toNativeSeparators(path + "/worker.lock"));
    owner->setStaleLockTime(0);
    QElapsedTimer elapsed;
    elapsed.start();
    // Restoring a large journal may take longer than one interactive RPC.
    // Allow concurrent clients to join that owner, never start two writers.
    while (!owner->tryLock()) {
      if (owner->error() != QLockFile::LockFailedError || elapsed.elapsed() >= 115000)
        throw skeletal::Failure(ErrorCode::Conflict, "Cannot attach to scoped export service");
      // The published name is random; do not adopt a stale name after a
      // crash. An idle worker may be retiring while another client starts.
      QFile file(link);
      if (!QFileInfo(file).isSymLink() && file.open(QIODevice::ReadOnly)) {
        const auto name = QString::fromLatin1(file.read(80));
        file.close();
        if (name.startsWith("formaview-export-") && !QUuid(name.mid(QStringLiteral("formaview-export-").size())).isNull()) {
          QLocalSocket probe;
          probe.connectToServer(name);
          if (probe.waitForConnected(200)) {
            ready(name);
            return false;
          }
        }
      }
      QThread::msleep(40);
    }
    // If killed during publication, QSaveFile may leave an uncommitted
    // worker.pipe.XXXXXX. Preserve it without ever reading it as an endpoint.
    static const QRegularExpression temporary(QStringLiteral("^worker\\.pipe\\.[a-zA-Z0-9]{6}$"));
    const auto entries = QDir(path).entryInfoList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot);
    for (const auto &entry : entries) {
      const auto name = entry.fileName();
      if (entry.isSymLink() || entry.isJunction() ||
          !((entry.isDir() && (name == "journal" || name == "journal-groups")) ||
            (entry.isFile() && (name == "worker.lock" || name == "worker.pipe" ||
                                temporary.match(name).hasMatch()))))
        throw skeletal::Failure(ErrorCode::InvalidArgument, "Unexpected scoped export directory entry");
    }
    protection.emplace(PrivateDirectory::open(std::filesystem::path(path.toStdWString())));
    if (!QDir().mkpath(journal))
      throw skeletal::Failure(ErrorCode::Io, "Cannot create export journal");
    endpoint = "formaview-export-" + QUuid::createUuid().toString(QUuid::WithoutBraces);
    return true;
  }

  void publish(const QString &endpoint) const {
    QSaveFile file(link);
    file.setDirectWriteFallback(false);
    if (!file.open(QIODevice::WriteOnly) || file.write(endpoint.toLatin1()) != endpoint.size() || !file.commit())
      throw skeletal::Failure(ErrorCode::Io, "Cannot publish scoped export endpoint");
  }
};
} // namespace

int main(int argc, char **argv) {
  QCoreApplication app(argc, argv);
  using namespace formaview;
  try {
    const auto arguments = app.arguments();
    const bool scoped = arguments.size() == 3 && arguments[1] == "--mcp-worker";
    if (!scoped && (arguments.size() != 7 || arguments[1] != "--scope" ||
        arguments[3] != "--journal" || arguments[5] != "--endpoint"))
      throw skeletal::Failure(ErrorCode::InvalidArgument,
                              "Usage: formaview_image_service --scope JSON "
                              "--journal DIRECTORY --endpoint LOCAL_NAME");
    QFile file(arguments[2]);
    if ((scoped && !QFileInfo(file).isAbsolute()) || !file.open(QIODevice::ReadOnly) ||
        file.size() > (scoped ? 65536 : 1024 * 1024))
      throw skeletal::Failure(ErrorCode::Io, "Cannot read bounded scope");
    QJsonParseError error{};
    const auto config = QJsonDocument::fromJson(file.readAll(), &error);
    if (error.error != QJsonParseError::NoError || !config.isObject())
      throw skeletal::Failure(ErrorCode::InvalidArgument, "Invalid scope JSON");
    auto policy = config.object();
    QString journal = arguments.value(4), name = arguments.value(6);
    ScopedWorker worker;
    if (scoped) {
      app.setOrganizationName("FormaView");
      app.setApplicationName("FormaView");
      if (!worker.acquire(policy, journal, name)) return 0;
    }
    const auto scope = imaging::parse_image_scope(policy);
    auto service = std::make_shared<imaging::ImageBatchService>(
        scope, std::filesystem::path(journal.toStdWString()));
    const auto groupDir = QDir::cleanPath(journal) + "-groups";
    const auto groupPath = validated_local_path(std::filesystem::path(groupDir.toStdWString()));
    std::shared_ptr<imaging::ImageTaskGroups> groups;
    if (QDir(groupDir).exists() || QDir().mkpath(groupDir)) {
      groups = std::make_shared<imaging::ImageTaskGroups>(scope, groupPath);
    } else {
      // A provisioned journal may be writable while its parent is read-only.
      std::cerr << "Grouped export storage unavailable; single batches remain available\n";
    }
    imaging::ImageEndpoint endpoint(service, name, nullptr, groups);
    QTimer retirement;
    if (scoped) {
      worker.publish(name);
      QObject::connect(&retirement, &QTimer::timeout, &app, [&] {
        if (!service->has_active_work() && (!groups || !groups->has_active_work()) &&
            endpoint.inactive_for(std::chrono::seconds(15)))
          app.quit();
      });
      retirement.start(1000);
    }
    ready(name);
    return app.exec();
  } catch (const skeletal::Failure &error) {
    std::cerr << QJsonDocument(imaging::image_error_json(error))
                     .toJson(QJsonDocument::Compact)
                     .constData()
              << std::endl;
  } catch (const std::exception &error) {
    std::cerr << error.what() << std::endl;
  }
  return 1;
}