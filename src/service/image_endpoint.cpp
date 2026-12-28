#include "formaview/image_endpoint.hpp"
#include "formaview/image_groups.hpp"
#include "formaview/scheduler.hpp"
#include <QJsonDocument>
#include <QJsonArray>
#include <cmath>
#include <QLocalServer>
#include <QElapsedTimer>
#include <QLocalSocket>
#include <QPointer>
#include <QRegularExpression>
#include <QTimer>
#include <algorithm>
#include <atomic>

namespace formaview::imaging {
namespace {
constexpr qsizetype responseBudget = 4 * 1024 * 1024;
QJsonObject responseLimit() {
  return image_error_json(skeletal::Failure(ErrorCode::ResourceLimit,
                                            "Endpoint response exceeds four MiB"));
}
SchedulerLimits limits() {
  SchedulerLimits l;
  l.workers = 1;
  l.queue_capacity = 16;
  l.foreground_queue_reserve = 0;
  l.foreground_worker_reserve = 0;
  l.capacity = {1, 1, 3ULL * 1024 * 1024 * 1024, 0};
  l.foreground_reserve = {0, 0, 0, 0};
  return l;
}
void respond(QLocalSocket *socket, const QJsonObject &response) {
  if (socket->state() != QLocalSocket::ConnectedState)
    return;
  auto bytes = QJsonDocument(response).toJson(QJsonDocument::Compact);
  if (bytes.size() > responseBudget)
    bytes = QJsonDocument(responseLimit()).toJson(QJsonDocument::Compact);
  socket->write(bytes + '\n');
  socket->disconnectFromServer();
}
} // namespace
struct ImageEndpoint::Impl {
  std::shared_ptr<ImageBatchService> service;
  std::shared_ptr<ImageTaskGroups> groups;
  QJsonObject dispatch(const QJsonObject &request, std::stop_token stop = {}) {
    auto result = dispatchFull(request, stop);
    if (!result.value("items").isArray() ||
        !result.contains("next_offset")) return result;
    const auto items = result["items"].toArray();
    if (QJsonDocument(result).toJson(QJsonDocument::Compact).size() <= responseBudget) return result;
    const auto offset = request.value("offset").toInteger();
    result["items"] = QJsonArray{};
    // Reserve enough digits for any continuation within this result set.
    result["next_offset"] = result["total"];
    auto used = QJsonDocument(result).toJson(QJsonDocument::Compact).size();
    QJsonArray page;
    for (const auto &item : items) {
      const auto bytes = QJsonDocument(QJsonArray{item}).toJson(QJsonDocument::Compact).size() - 2;
      const auto extra = bytes + (page.isEmpty() ? 0 : 1);
      if (extra > responseBudget - used) break;
      page.append(item); used += extra;
    }
    if (page.isEmpty()) return responseLimit();
    result["items"] = page;
    const auto end = offset + page.size();
    result["next_offset"] = end < result["total"].toInteger() ? QJsonValue(end) : QJsonValue(QJsonValue::Null);
    return result;
  }
  QJsonObject dispatchFull(const QJsonObject &request, std::stop_token stop) {
    if (stop.stop_requested())
      return image_error_json(skeletal::Failure(ErrorCode::Cancelled, "Endpoint request cancelled before dispatch"));
    const auto operation = request["operation"].toString();
    const auto id = request.value("plan_id").toString(request.value("id").toString());
    const bool grouped = groups && groups->contains(id);
    if (operation == "capabilities") {
      auto result = service->request(request, stop);
      if (!result.contains("error")) result["max_export_plan_items"] = groups ? max_endpoint_plan_items : 64;
      return result;
    }
    if (groups && operation == "create_plan" && request["items"].toArray().size() > 64) {
      auto plan = request;
      plan["operation"] = "create_export_plan";
      return groups->request(plan, stop);
    }
    if (groups && operation == "submit") {
      const auto key = request["idempotency_key"].toString();
      if (!key.isEmpty() && (groups->has_submission_key(key, id) || (grouped && service->has_submission_key(key))))
        return image_error_json(skeletal::Failure(ErrorCode::Conflict, "Idempotency key was used for another plan"));
    }
    if (!groups || (operation != "list_jobs" && !grouped)) return service->request(request, stop);
    if (grouped && !QStringList{"get_plan", "get_plan_outputs", "get_plan_summary", "get_job", "get_job_progress", "list_jobs", "cancel",
                                "submit", "retry_plan", "pause", "resume"}.contains(operation))
      return image_error_json(skeletal::Failure(ErrorCode::InvalidArgument,
                                                "Operation is not available through the grouped endpoint"));
    auto result = grouped ? groups->request(request, stop) : QJsonObject{};
    if (operation != "list_jobs" && operation != "get_job" && operation != "get_plan") return result;
    if (result.contains("error") && !result.contains("kind")) return result;
    const auto offset = request.value("offset").toDouble(0), limit = request.value("limit").toDouble(100);
    if ((request.contains("offset") && !request["offset"].isDouble()) ||
        (request.contains("limit") && !request["limit"].isDouble()) ||
        !std::isfinite(offset) || !std::isfinite(limit) || offset < 0 ||
        limit < 1 || limit > 100 || std::floor(offset) != offset || std::floor(limit) != limit)
      return image_error_json(skeletal::Failure(ErrorCode::InvalidArgument, "Invalid result page"));
    QJsonArray all;
    if (operation == "list_jobs") {
      const auto start = static_cast<qint64>(offset);
      auto page = request;
      page["offset"] = start;
      page["limit"] = static_cast<int>(limit);
      result = service->request(page, stop);
      if (result.contains("error")) {
        if (result["error"].toObject()["code"] != "invalid_argument")
          return result;
        page["offset"] = 0;
        page["limit"] = 1;
        result = service->request(page, stop);
        if (result.contains("error")) return result;
        result["items"] = QJsonArray{};
      }
      const auto groupedResult = groups->request(request, stop);
      if (groupedResult.contains("error")) return groupedResult;
      const auto groupItems = groupedResult["items"].toArray();
      const auto ordinaryCount = result["total"].toInteger();
      const auto total = ordinaryCount + groupItems.size();
      if (offset > total)
        return image_error_json(skeletal::Failure(ErrorCode::InvalidArgument, "Invalid result page"));
      if (start < ordinaryCount)
        for (const auto &row : result["items"].toArray()) all.append(row);
      for (auto i = std::max<qint64>(0, start - ordinaryCount);
           i < groupItems.size() && all.size() < limit; ++i)
        all.append(groupItems[i]);
      const auto end = start + all.size();
      result["items"] = all; result["total"] = total;
      result["next_offset"] = end < total ? QJsonValue(end) : QJsonValue(QJsonValue::Null);
      return result;
    } else all = result["items"].toArray();
    if (offset > all.size())
      return image_error_json(skeletal::Failure(ErrorCode::InvalidArgument, "Invalid result page"));
    QJsonArray page;
    const auto end = std::min(all.size(), static_cast<qsizetype>(offset + limit));
    for (auto n = static_cast<qsizetype>(offset); n < end; ++n) page.append(all[n]);
    result["items"] = page; result["total"] = static_cast<qint64>(all.size());
    result["next_offset"] = end < all.size() ? QJsonValue(static_cast<qint64>(end)) : QJsonValue(QJsonValue::Null);
    return result;
  }
  Scheduler control{limits()};
  Scheduler heavy{limits()};
  QLocalServer server;
  int requestTimeoutMs{};
  int clients{};
  QElapsedTimer lastConnection;
  std::vector<TaskHandle> requests;
  Impl(ImageEndpoint *owner, std::shared_ptr<ImageBatchService> s,
       const QString &name, std::shared_ptr<ImageTaskGroups> g, std::chrono::milliseconds requestTimeout)
      : service(std::move(s)), groups(std::move(g)) {
    if (requestTimeout.count() <= 0 || requestTimeout > std::chrono::seconds(280))
      throw skeletal::Failure(ErrorCode::InvalidArgument, "Endpoint request timeout must be within 280 seconds");
    requestTimeoutMs = static_cast<int>(requestTimeout.count());
    if (!QRegularExpression("^[A-Za-z0-9_-]{1,128}$").match(name).hasMatch())
      throw skeletal::Failure(ErrorCode::InvalidArgument,
                              "Invalid local endpoint name");
    lastConnection.start();
    server.setSocketOptions(QLocalServer::UserAccessOption);
    server.setMaxPendingConnections(16);
    if (!server.listen(name))
      throw skeletal::Failure(ErrorCode::Conflict,
                              "Cannot own local image endpoint");
    QObject::connect(
        &server, &QLocalServer::newConnection, owner, [this, owner] {
          while (server.hasPendingConnections()) {
            auto *socket = server.nextPendingConnection();
            if (clients >= 32) {
              socket->abort();
              socket->deleteLater();
              continue;
            }
            ++clients;
            lastConnection.restart();
            socket->setReadBufferSize(1024 * 1024 + 1);
            QObject::connect(socket, &QLocalSocket::disconnected, &server,
                             [this, socket] {
                               --clients;
                               lastConnection.restart();
                               socket->deleteLater();
                             });
            auto buffer = std::make_shared<QByteArray>();
            auto submitted = std::make_shared<bool>(false);
            QTimer::singleShot(10000, socket, [socket, submitted] {
              if (!*submitted)
                socket->abort();
            });
            QObject::connect(
                socket, &QLocalSocket::readyRead, owner,
                [this, owner, socket, buffer, submitted] {
                  if (*submitted) {
                    socket->abort();
                    return;
                  }
                  buffer->append(socket->readAll());
                  if (buffer->size() > 1024 * 1024) {
                    socket->abort();
                    return;
                  }
                  if (!buffer->contains('\n'))
                    return;
                  *submitted = true;
                  QJsonParseError error;
                  const auto document =
                      QJsonDocument::fromJson(*buffer, &error);
                  if (error.error != QJsonParseError::NoError ||
                      !document.isObject()) {
                    respond(socket, image_error_json(skeletal::Failure(
                                        ErrorCode::InvalidArgument,
                                        "Invalid bounded request JSON")));
                    return;
                  }
                  auto request = document.object();
                  const auto client = request.take("_mcp_client").toObject();
                  if (!client.isEmpty() && owner->observedClient &&
                      QJsonDocument(client)
                              .toJson(QJsonDocument::Compact)
                              .size() <= 2048)
                    owner->observedClient(client);
                  const auto operation = request["operation"].toString();
                  if (operation.startsWith("desktop.") && owner->desktopRequest) {
                    const QPointer<QLocalSocket> clientSocket(socket);
                    owner->desktopRequest(request, [clientSocket](QJsonObject result) {
                      if (clientSocket) respond(clientSocket, result);
                    });
                    return;
                  }
                  if (QStringList{"get_plan", "get_plan_outputs", "get_plan_summary", "get_job", "get_job_progress", "list_jobs",
                                  "get_discovery", "cancel", "pause", "resume"}
                          .contains(operation)) {
                    const auto result = dispatch(request);
                    if ((operation == "cancel" || operation == "pause" || operation == "resume") && owner->workChanged)
                      owner->workChanged();
                    respond(socket, result);
                    return;
                  }
                  QPointer<QLocalSocket> receiver(socket);
                  auto *deadline = new QTimer(&server);
                  deadline->setSingleShot(true);
                  const QPointer<QTimer> deadlineGuard(deadline);
                  const auto expires = std::chrono::steady_clock::now() + std::chrono::milliseconds(requestTimeoutMs);
                  const auto entered = std::make_shared<std::atomic<bool>>(false);
                  TaskRequest task;
                  task.resources = {1, 1, 3ULL * 1024 * 1024 * 1024, 0};
                  task.work = [this, owner, receiver,
                               request, expires, entered, deadlineGuard](std::stop_token stop) {
                    entered->store(true);
                    const auto result = std::chrono::steady_clock::now() >= expires
                        ? image_error_json(skeletal::Failure(ErrorCode::Cancelled, "Endpoint request deadline exceeded before dispatch"))
                        : dispatch(request, stop);
                    QMetaObject::invokeMethod(
                        owner,
                        [owner, receiver, result, deadlineGuard, operation = request.value("operation").toString()] {
                          if (deadlineGuard) { deadlineGuard->stop(); deadlineGuard->deleteLater(); }
                          if (QStringList{"create_plan", "submit", "retry_plan", "discover"}
                                  .contains(operation) && owner->workChanged)
                            owner->workChanged();
                          if (receiver)
                            respond(receiver, result);
                        },
                        Qt::QueuedConnection);
                    return TaskResult{};
                  };
                  const bool heavyRequest = (groups && operation == "create_plan" && request["items"].toArray().size() > 64) ||
                      operation == "inspect" || operation == "pixel" || operation == "region" || operation == "discover" ||
                      (operation == "retry_plan" && groups && groups->contains(request.value("id").toString()));
                  auto &lane = heavyRequest ? heavy : control;
                  const auto accepted = lane.submit(std::move(task));
                  if (!accepted.task) {
                    deadline->deleteLater();
                    respond(socket, image_error_json(skeletal::Failure(
                                        accepted.error->code,
                                        accepted.error->message)));
                  } else {
                    QObject::connect(deadline, &QTimer::timeout, &server,
                        [handle = *accepted.task, entered, receiver, deadline] {
                          handle.cancel();
                          // A cancelled queued callback never runs to send its reply.
                          if (!entered->load() && handle.snapshot().result && receiver)
                            respond(receiver, image_error_json(skeletal::Failure(
                                ErrorCode::Cancelled, "Endpoint request deadline exceeded while queued")));
                          deadline->deleteLater();
                        });
                    deadline->start(requestTimeoutMs);
                    std::erase_if(requests, [](const auto &r) {
                      return r.snapshot().result.has_value();
                    });
                    requests.push_back(*accepted.task);
                  }
                });
          }
        });
  }
  void stop() {
    server.close();
    for (auto *socket : server.findChildren<QLocalSocket *>()) {
      if (socket->disconnect(&server)) {
        if (clients > 0) --clients;
        socket->deleteLater();
      }
      socket->abort();
    }
    for (const auto &r : requests)
      r.cancel();
  }
  ~Impl() {
    stop();
    control.shutdown();
    heavy.shutdown();
  }
};
ImageEndpoint::ImageEndpoint(std::shared_ptr<ImageBatchService> service,
                             const QString &name, QObject *parent, std::shared_ptr<ImageTaskGroups> groups,
                             std::chrono::milliseconds requestTimeout)
    : QObject(parent),
      impl_(std::make_unique<Impl>(this, std::move(service), name, std::move(groups), requestTimeout)) {}
ImageEndpoint::~ImageEndpoint() = default;
void ImageEndpoint::stop() { desktopRequest = {}; impl_->stop(); }
bool ImageEndpoint::inactive_for(std::chrono::milliseconds duration) const {
  return !impl_->clients && !impl_->server.hasPendingConnections() &&
         impl_->lastConnection.elapsed() >= duration.count() && idle();
}
bool ImageEndpoint::idle() const {
  const auto s = impl_->control.stats();
  const auto h = impl_->heavy.stats();
  return !s.queued && !s.running && !h.queued && !h.running;
}
} // namespace formaview::imaging
