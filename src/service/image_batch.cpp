#include "formaview/image_batch.hpp"
#ifdef FORMAVIEW_MODEL_EXPORT
#include "formaview/model_export.hpp"
#endif
#include "formaview/scheduler.hpp"
#include <QCryptographicHash>
#include <QDir>
#include <QDateTime>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLockFile>
#include <QRegularExpression>
#include <QSaveFile>
#include <QUuid>
#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <map>
#include <mutex>
#include <thread>
#include <set>
#include <utility>

namespace formaview::imaging {
namespace {
// A single shared admission gate bounds simultaneous image allocations across
// inspection and batch work. Foreground inspection wins the next image
// boundary; lightweight state/cancel operations never wait on this gate.
class ImageGate {
  std::mutex mutex;
  std::condition_variable_any changed;
  bool active{};
  std::size_t foreground_waiters{};

public:
  struct Lease {
    ImageGate *gate{};
    explicit Lease(ImageGate *value) : gate(value) {}
    Lease(const Lease &) = delete;
    Lease(Lease &&other) noexcept : gate(std::exchange(other.gate, nullptr)) {}
    ~Lease() {
      if (!gate)
        return;
      {
        const std::lock_guard lock(gate->mutex);
        gate->active = false;
      }
      gate->changed.notify_all();
    }
  };
  Lease acquire(bool foreground, std::stop_token stop) {
    std::unique_lock lock(mutex);
    if (foreground)
      ++foreground_waiters;
    bool cancelled = false;
    try {
      cancelled = !changed.wait(lock, stop, [&] {
        return !active && (foreground || !foreground_waiters);
      });
    } catch (...) {
      if (foreground && lock.owns_lock())
        --foreground_waiters;
      if (lock.owns_lock())
        lock.unlock();
      changed.notify_all();
      throw;
    }
    if (foreground)
      --foreground_waiters;
    if (cancelled) {
      lock.unlock();
      changed.notify_all();
      throw skeletal::Failure(ErrorCode::Cancelled,
                              "Image allocation admission cancelled");
    }
    active = true;
    return Lease(this);
  }
};
struct JournalFailure : std::runtime_error {
  using std::runtime_error::runtime_error;
};
[[noreturn]] void fail(ErrorCode code, const char *message) {
  throw skeletal::Failure(code, message);
}
QString id() { return QUuid::createUuid().toString(QUuid::WithoutBraces); }
QString hash(const QJsonObject &o) {
  return QCryptographicHash::hash(
             QJsonDocument(o).toJson(QJsonDocument::Compact),
             QCryptographicHash::Sha256)
      .toHex();
}
QString text(const QJsonObject &o, const char *key) {
  if (!o[key].isString() || o[key].toString().isEmpty() ||
      o[key].toString().size() > 32768)
    fail(ErrorCode::InvalidArgument, "Missing or invalid string field");
  return o[key].toString();
}
void fields(const QJsonObject &o, std::initializer_list<const char *> allowed) {
  for (auto it = o.begin(); it != o.end(); ++it)
    if (std::none_of(allowed.begin(), allowed.end(),
                     [&](auto key) { return it.key() == key; }))
      fail(ErrorCode::InvalidArgument, "Unknown batch request field");
}
bool active(const QString &state) {
  return state == "planning" || state == "queued" || state == "running" || state == "paused" || state == "pausing";
}
QJsonObject page(QJsonObject result, const QJsonObject &request) {
  const auto all = result.take("items").toArray();
  const auto offset = request.value("offset").toDouble(0);
  const auto limit = request.value("limit").toDouble(100);
  if ((request.contains("offset") && !request["offset"].isDouble()) ||
      (request.contains("limit") && !request["limit"].isDouble()) ||
      !std::isfinite(offset) || !std::isfinite(limit) || offset < 0 ||
      offset > all.size() || limit < 1 || limit > 100 ||
      std::floor(offset) != offset || std::floor(limit) != limit)
    fail(ErrorCode::InvalidArgument, "Invalid result page");
  QJsonArray items;
  const auto end = std::min(all.size(), static_cast<qsizetype>(offset + limit));
  for (auto n = static_cast<qsizetype>(offset); n < end; ++n)
    items.append(all[n]);
  result["items"] = items;
  result["total"] = static_cast<qint64>(all.size());
  result["next_offset"] = end < all.size()
                              ? QJsonValue(static_cast<qint64>(end))
                              : QJsonValue(QJsonValue::Null);
  return result;
}
SchedulerLimits scheduler_limits(const ImageBatchLimits &limits) {
  SchedulerLimits result;
  result.workers = 1;
  result.queue_capacity = limits.queue;
  result.foreground_queue_reserve = 0;
  result.foreground_worker_reserve = 0;
  result.capacity = {1, 1, 3ULL * 1024 * 1024 * 1024, 0};
  result.foreground_reserve = {0, 0, 0, 0};
  return result;
}
QJsonObject failed_item(const QJsonObject &request, qsizetype index,
                        const skeletal::Failure &error) {
  auto result = image_error_json(error);
  result["index"] = static_cast<qint64>(index);
  result["request"] = request;
  result["status"] =
      error.error.code == ErrorCode::Cancelled ? "cancelled" : "failed";
  return result;
}
} // namespace

QString export_destination_conflict(const QJsonArray &requests, qsizetype index,
                                    std::map<QString, qsizetype> &first_by_output) {
  const auto item = requests.at(index).toObject();
  if (item["conflict"] == "rename") return {};
  const auto output = item["output"].toString();
  auto key = output;
  key.replace('\\', '/');
  if (key.startsWith(QStringLiteral("//?/UNC/"), Qt::CaseInsensitive))
    key = QStringLiteral("//") + key.sliced(8);
  else if (key.startsWith(QStringLiteral("//?/")))
    key = key.sliced(4);
  key = QDir::cleanPath(key).toCaseFolded();
  const auto [first, inserted] = first_by_output.emplace(key, index);
  if (inserted) return {};
  const auto path_label = [](const QString &path) {
    if (path.size() <= 512) return path;
    qsizetype leftEnd = 255;
    if (leftEnd > 0 && path.at(leftEnd - 1).isHighSurrogate()) --leftEnd;
    qsizetype rightStart = path.size() - 256;
    if (rightStart < path.size() && path.at(rightStart).isLowSurrogate()) ++rightStart;
    return path.left(leftEnd) + QStringLiteral("…") + path.mid(rightStart);
  };
  return QStringLiteral("Duplicate output ") + path_label(output)
      + " for item " + QString::number(first->second + 1) + " (" +
      path_label(requests.at(first->second).toObject()["input"].toString()) + ") and item "
      + QString::number(index + 1) + " (" + path_label(item["input"].toString()) +
      "). Choose distinct destinations or use conflict='rename'.";
}

void validate_export_item(const QJsonObject &request) {
  fields(request, {"input", "output", "options", "conflict", "output_tree_root"});
  if (request.contains("output_tree_root"))
    (void)validated_local_path(text(request, "output_tree_root").toStdWString());
  (void)text(request, "input");
  (void)text(request, "output");
  if (request.contains("conflict") && !QStringList{"skip", "rename", "overwrite"}.contains(request["conflict"].toString()))
    fail(ErrorCode::InvalidArgument, "Unknown output conflict policy");
  if (!request["options"].isObject())
    fail(ErrorCode::InvalidArgument, "Image options required");
#ifdef FORMAVIEW_MODEL_EXPORT
  if (model_export::handles(request))
    model_export::validate_options(request["options"].toObject());
  else
#endif
    (void)parse_image_options(request["options"].toObject());
}

QString export_filename(const QString &input, qsizetype index, const QString &extension,
                        const QString &pattern, const QString &clip, const QString &channel) {
  static const QRegularExpression tokens(QStringLiteral(R"(\{[^{}]*\}|[{}])"));
  static const QRegularExpression invalid(QStringLiteral(R"re([/\\:*?"<>|\x00-\x1f])re"));
  static const QRegularExpression device(QStringLiteral(R"(^(CON|PRN|AUX|NUL|(?:COM|LPT)[0-9¹²³]) *(?:\.|$))"),
                                         QRegularExpression::CaseInsensitiveOption);
  QString result;
  qsizetype cursor = 0;
  auto matches = tokens.globalMatch(pattern);
  while (matches.hasNext()) {
    const auto match = matches.next();
    result += QStringView(pattern).sliced(cursor, match.capturedStart() - cursor);
    const auto token = match.capturedView();
    if (token == u"{name}") result += QFileInfo(input).completeBaseName();
    else if (token == u"{index}") result += QString::number(index + 1);
    else if (token == u"{ext}") result += extension;
    else if (token == u"{clip}" || token == u"{channel}") {
      if (token == u"{clip}" && clip.isEmpty())
        fail(ErrorCode::InvalidArgument, "{clip} needs one selected animation per output; use {name} or {index} for multiple stacks");
      if (token == u"{channel}" && channel.isEmpty())
        fail(ErrorCode::InvalidArgument, "{channel} needs one selected channel per output");
      QString label = token == u"{clip}" ? clip : channel;
      label.replace(invalid, "_").replace('{', '_').replace('}', '_');
      while (label.endsWith('.') || label.endsWith(' ')) label.chop(1);
      if (label.isEmpty()) label = token == u"{clip}" ? "clip" : "channel";
      if (device.match(label).hasMatch()) label.prepend('_');
      result += label;
    } else {
      fail(ErrorCode::InvalidArgument, "Output template must be a filename using {name}, {index}, {ext}, {clip} or {channel}");
    }
    if (result.size() > 255) fail(ErrorCode::InvalidArgument, "Output template must be a filename of at most 255 characters");
    cursor = match.capturedEnd();
  }
  result += QStringView(pattern).sliced(cursor);
  if (result.isEmpty() || result.size() > 255 || result.endsWith(' ') || result.endsWith('.') ||
      invalid.match(result).hasMatch() || device.match(result).hasMatch())
    fail(ErrorCode::InvalidArgument, "Output template must be a filename valid on Windows");
  return result;
}

QJsonObject export_job_progress(const QJsonObject &job) {
  const auto items = job.value("items").toArray();
  QJsonObject counts, result;
  for (const auto &entry : items) {
    const auto status = entry.toObject().value("status").toString();
    counts[status] = counts.value(status).toInteger() + 1;
  }
  for (const auto key : {"version", "id", "kind", "plan_id", "state", "grouped", "batch_count",
                         "name", "pause_requested", "cancellation_requested", "error"})
    if (job.contains(key)) result[key] = job.value(key);
  result["total"] = items.size();
  result["item_counts"] = counts;
  return result;
}

namespace {
QString planned_output_action(const QJsonObject &request, const QJsonObject &preflight) {
  if (preflight.isEmpty()) return {};
  const auto conflict = request.value("conflict").toString("skip");
  if (preflight.value("output_exists").toBool())
    return conflict == "overwrite" ? "overwrite" : "skip";
  if (conflict == "rename" &&
      QFileInfo(request.value("output").toString()).fileName() !=
      QFileInfo(preflight.value("output").toString()).fileName())
    return "rename";
  return "create";
}
} // namespace

QJsonObject export_plan_outputs(QJsonObject plan, const QJsonObject &query) {
  fields(query, {"version", "operation", "id", "offset", "limit", "output_action"});
  const auto filter = query.value("output_action").toString();
  if (query.contains("output_action") && !QStringList{"create", "skip", "overwrite", "rename"}.contains(filter))
    fail(ErrorCode::InvalidArgument, "Unknown planned output action");

  const auto entries = plan.take("items").toArray();
  QJsonArray matches;
  for (qsizetype i = 0; i < entries.size(); ++i) {
    if (!filter.isEmpty()) {
      const auto item = entries[i].toObject();
      if (planned_output_action(item.value("request").toObject(), item.value("preflight").toObject()) != filter) continue;
    }
    matches.append(i);
  }
  plan["items"] = matches;
  plan["plan_total"] = entries.size();
  auto result = page(plan, query);
  QJsonArray outputs;
  for (const auto index : result.value("items").toArray()) {
    const auto item = entries[index.toInteger()].toObject();
    const auto request = item.value("request").toObject();
    const auto preflight = item.value("preflight").toObject();
    const auto action = planned_output_action(request, preflight);
    outputs.append(QJsonObject{{"index", index}, {"status", item.value("status")},
                               {"input", request.value("input")}, {"requested_output", request.value("output")},
                               {"output", preflight.contains("output") ? preflight.value("output") : QJsonValue::Null},
                               {"action", action.isEmpty() ? QJsonValue::Null : QJsonValue(action)}});
  }
  result["items"] = outputs;
  return result;
}

QJsonObject export_plan_summary(const QJsonObject &plan) {
  auto result = export_job_progress(plan);
  if (plan.contains("approval_digest")) result["approval_digest"] = plan["approval_digest"];
  QJsonObject losses, outputs, errors;
  qsizetype withLoss = 0;
  const auto tally = [](QJsonObject &categories, const QString &key, qsizetype index) {
    auto category = categories.value(key).toObject();
    if (category.isEmpty()) category["first_index"] = index;
    category["count"] = category.value("count").toInteger() + 1;
    categories[key] = category;
  };
  const auto items = plan.value("items").toArray();
  for (qsizetype i = 0; i < items.size(); ++i) {
    const auto item = items[i].toObject();
    const auto error = item.value("error").toObject();
    if (!error.isEmpty()) tally(errors, error.value("code").toString(), i);
    const auto preflight = item.value("preflight").toObject();
    if (preflight.isEmpty()) continue;

    // A model can lose multiple chunks for the same reason. Count affected files.
    std::set<QString> codes;
    for (const auto &loss : preflight.value("losses").toArray())
      codes.insert(loss.toObject().value("code").toString());
    if (!codes.empty()) ++withLoss;
    for (const auto &code : codes) tally(losses, code, i);

    const auto request = item.value("request").toObject();
    tally(outputs, planned_output_action(request, preflight), i);
  }
  result["items_with_losses"] = withLoss;
  result["losses_by_code"] = losses;
  result["planned_outputs"] = outputs;
  result["errors_by_code"] = errors;
  return result;
}
struct ImageAdmission::Impl {
  ImageGate::Lease lease;
  static ImageGate &gate() {
    static ImageGate value;
    return value;
  }
  Impl(bool foreground, std::stop_token stop)
      : lease(gate().acquire(foreground, stop)) {}
};
ImageAdmission::ImageAdmission(bool foreground, std::stop_token stop)
    : impl_(std::make_unique<Impl>(foreground, stop)) {}
ImageAdmission::~ImageAdmission() = default;
struct ImageBatchService::Impl {
  struct Record {
    QJsonObject data;
    std::stop_source stop;
    bool pause_requested{}; // Guarded by state; applied between file commits.
  };
  AccessScope scope;
  QString directory;
  ImageBatchLimits limits;
  ImageBatchContext context;
  // Disk serialisation never holds the state mutex used by queries/cancel.
  std::mutex mutation, state;
  std::condition_variable completed;
  std::map<QString, std::shared_ptr<Record>> records;
  QJsonArray jobSummaries(bool plans = false) {
    QJsonArray items;
    const std::lock_guard lock(state);
    for (const auto &[key, record] : records) {
      const auto &data = record->data;
      if (data["kind"] != (plans ? "plan" : "job")) continue;
      QJsonObject row{{"id", key}, {"state", data["state"]},
                      {"plan_id", plans ? QJsonValue(key) : data["plan_id"]}};
      if (plans) {
        row["total"] = data["items"].toArray().size();
        row["created_at"] = data["created_at"];
      }
      items.append(row);
    }
    return items;
  }
  std::unique_ptr<QLockFile> owner;
  std::optional<PrivateDirectory> private_directory;
  QJsonArray preserved_journal_temporaries;
  // Many child journals are opened only to restore history. Do not start a
  // scheduler thread for each one unless new work is actually admitted.
  std::unique_ptr<Scheduler> scheduler;
  bool closing{};

  Impl(AccessScope s, std::filesystem::path dir, ImageBatchLimits l,
       ImageBatchContext c)
      : scope(std::move(s)), directory(QDir::cleanPath(QString::fromStdWString(dir.wstring()))),
        limits(l), context(std::move(c)) {
    if (!dir.is_absolute() || !limits.items ||
        limits.items > 64 || !limits.queue)
      fail(ErrorCode::InvalidArgument,
           "Invalid batch service limits or journal path");
    // Reject unsupported paths before QDir can probe a network location.
    (void)validated_local_path(dir);
    if (!QDir(directory).exists())
      fail(ErrorCode::Io, "Explicit journal directory must exist");
    // Require a dedicated directory before restricting its ACL. Do not alter
    // an arbitrary folder containing unrelated user data.
    const auto entries = QDir(directory).entryList(
        QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot);
    QStringList temporaries;
    static const QRegularExpression temporaryName(
        "^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}\\.json\\.[A-Za-z0-9]{6}$");
    for (const auto &entry : entries) {
      if (temporaryName.match(entry).hasMatch() &&
          QFileInfo(directory + '/' + entry).isFile() &&
          !QFileInfo(directory + '/' + entry).isSymLink()) {
        if (temporaries.size() >= 100)
          fail(ErrorCode::ResourceLimit, "Journal exceeds 100 preserved temporary records");
        temporaries.append(entry);
      } else if (entry != "service.lock" &&
          (entry.size() != 41 || !entry.endsWith(".json") ||
           QUuid(entry.left(36)).isNull()))
        fail(ErrorCode::InvalidArgument,
             "Journal directory contains unrelated entries");
    }
    private_directory.emplace(PrivateDirectory::open(dir));
    // QLockFile can create a long Windows path but fail to remove it on
    // unlock unless its native delete path also has the extended prefix.
    owner = std::make_unique<QLockFile>(QStringLiteral("\\\\?\\") +
        QDir::toNativeSeparators(QDir::cleanPath(directory + "/service.lock")));
    owner->setStaleLockTime(0);
    if (!owner->tryLock())
      fail(ErrorCode::Conflict, "Journal already has an owner");
    for (const auto &entry : temporaries) {
      AccessScope temporary_scope;
      temporary_scope.input_roots = {dir};
      const auto lease = InputLease::open(temporary_scope,
          dir / entry.toStdWString(), 2 * 1024 * 1024);
      // The rename never committed. Preserve bytes without parsing, adopting
      // or deleting them; only the committed .json can authorize recovery.
      preserved_journal_temporaries.append(QJsonObject{
          {"name",entry},
          {"sha256",QString::fromStdString(lease.snapshot().content_sha256)}});
    }
    const auto files =
        QDir(directory).entryList({"*.json"}, QDir::Files, QDir::Name);
    if (limits.records && static_cast<std::size_t>(files.size()) > limits.records)
      fail(ErrorCode::ResourceLimit, "Journal record limit exceeded");
    for (const auto &file : files) {
      AccessScope journal_scope;
      journal_scope.input_roots = {dir};
      auto journal_lease = std::make_optional(InputLease::open(
          journal_scope, dir / file.toStdWString(), 2 * 1024 * 1024));
      QFile input(directory + '/' + file);
      if (!input.open(QIODevice::ReadOnly) || input.size() > 2 * 1024 * 1024)
        fail(ErrorCode::Io, "Cannot read bounded journal record");
      QJsonParseError error{};
      const auto doc = QJsonDocument::fromJson(input.readAll(), &error);
      input.close(); // Windows must release the read handle before atomic
                     // replacement.
      journal_lease.reset();
      if (error.error != QJsonParseError::NoError || !doc.isObject())
        fail(ErrorCode::Io, "Corrupt journal record; refusing silent loss");
      auto data = doc.object();
      const auto record_id = text(data, "id");
      if (file != record_id + ".json" || QUuid(record_id).isNull() ||
          data["version"].toInt() != 1 ||
          (data["kind"] != "plan" && data["kind"] != "job" &&
           data["kind"] != "discovery") ||
          !data["items"].isArray() ||
          data["items"].toArray().size() >
              static_cast<qsizetype>(
                  data["kind"] == "discovery" ? 4096 : limits.items))
        fail(ErrorCode::Io, "Invalid journal record contract");
      if (active(data["state"].toString())) {
        data["state"] = "interrupted";
        data["recovery_note"] = "Service stopped before terminal journal "
                                "record. Committed item records are retained; "
                                "unfinished items are not automatically rerun.";
        auto items = data["items"].toArray();
        for (qsizetype i = 0; i < items.size(); ++i) {
          auto item = items[i].toObject();
          if (item["status"] == "pending" || item["status"] == "running") {
            item["status"] = "interrupted";
            item["outcome_uncertain"] = true;
            reconcile(item);
            items[i] = item;
          }
        }
        data["items"] = items;
        save(data);
      }
      auto record = std::make_shared<Record>();
      record->data = data;
      records.emplace(record_id, std::move(record));
    }
  }
  ~Impl() {
    std::vector<std::stop_source> stops;
    {
      const std::lock_guard lock(state);
      closing = true;
      stops.reserve(records.size());
      for (const auto &[key, record] : records) {
        (void)key;
        stops.push_back(record->stop);
      }
    }
    for (auto &stop : stops)
      stop.request_stop();
    if (scheduler) scheduler->shutdown();
    // Queued callbacks may not run during scheduler shutdown. Persist them as
    // interrupted, never as successful or implicitly resubmitted.
    try {
      const std::lock_guard write(mutation);
      for (const auto &[key, record] : records) {
        auto data = copy(record);
        if (active(data["state"].toString())) {
          data["state"] = "interrupted";
          data["recovery_note"] = "Service stopped before terminal journal "
                                  "record. Committed item records are retained; "
                                  "unfinished items are not automatically rerun.";
          auto items = data["items"].toArray();
          for (qsizetype i = 0; i < items.size(); ++i) {
            auto item = items[i].toObject();
            if (item["status"] == "pending" || item["status"] == "running") {
              item["status"] = "interrupted";
              item["outcome_uncertain"] = true;
              reconcile(item);
              items[i] = item;
            }
          }
          data["items"] = items;
          publish(record, data);
        }
      }
    } catch (...) { /* Previous durable state is recovered on next startup. */
    }
  }
  QJsonObject copy(const std::shared_ptr<Record> &record) {
    const std::lock_guard lock(state);
    auto data = record->data;
    data["pause_requested"] = record->pause_requested;
    return data;
  }
  void reconcile(QJsonObject &item) {
    if (!item["commit_intent"].isObject())
      return;
    const auto intent = item["commit_intent"].toObject();
    OutputIntent owned;
    owned.temporary =
        std::filesystem::path(text(intent, "temporary").toStdWString());
    owned.file_identity = text(intent, "file_identity").toStdString();
    const auto target = intent["destination"].toString();
    if (!target.isEmpty()) {
      try {
        auto recovery_scope = scope;
        recovery_scope.input_roots = scope.output_roots;
        auto output = InputLease::open(
            recovery_scope, std::filesystem::path(target.toStdWString()),
            limits.image.decoded_bytes * 2);
        if (output.snapshot().file_identity == owned.file_identity &&
            output.snapshot().content_sha256 ==
                text(intent, "output_sha256").toStdString()) {
          auto result = intent["result"].toObject();
          result["status"] = "succeeded";
          result["committed_output"] = target;
          result["output_sha256"] = intent["output_sha256"];
          item["result"] = result;
          item["status"] = "succeeded";
          item["outcome_uncertain"] = false;
          item["recovered_commit"] = true;
        }
      } catch (const skeletal::Failure &error) {
        item["recovery_check"] = image_error_json(error)["error"];
      }
    }
    try {
      remove_owned_temporary(scope, owned);
    } catch (const skeletal::Failure &error) {
      item["temporary_cleanup_error"] = image_error_json(error)["error"];
    }
  }
  void save(const QJsonObject &data) {
    const auto bytes = QJsonDocument(data).toJson(QJsonDocument::Compact);
    if (bytes.size() > 2 * 1024 * 1024)
      throw JournalFailure("Journal record exceeds two MiB");
    QSaveFile file(directory + '/' + text(data, "id") + ".json");
    file.setDirectWriteFallback(false);
    if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size() ||
        !file.commit())
      throw JournalFailure("Atomic journal write failed");
  }
  void publish(const std::shared_ptr<Record> &record, const QJsonObject &data) {
    save(data);
    const std::lock_guard lock(state);
    record->data = data;
  }
  std::shared_ptr<Record> find(const QString &key, const char *kind) {
    const std::lock_guard lock(state);
    const auto it = records.find(key);
    if (it == records.end() || it->second->data["kind"] != kind)
      fail(ErrorCode::InvalidArgument, "Unknown plan or job");
    return it->second;
  }
  void update_item(const std::shared_ptr<Record> &record, qsizetype index,
                   const QJsonObject &item, bool checkpoint = true) {
    const std::lock_guard write(mutation);
    auto data = copy(record);
    auto items = data["items"].toArray();
    items[index] = item;
    data["items"] = items;
    if (checkpoint) {
      publish(record, data);
    } else {
      const std::lock_guard lock(state);
      record->data = std::move(data);
    }
  }
  void finish(const std::shared_ptr<Record> &record, const QString &status,
              QJsonObject error = {}) {
    const std::lock_guard write(mutation);
    auto data = copy(record);
    data["state"] = status;
    if (!error.isEmpty())
      data["error"] = error["error"];
    if (data["kind"] == "plan" && status == "ready") {
      data["approval_digest"] = hash(QJsonObject{
          {"id", data["id"]},
          {"items", data["items"]},
          {"policy_revision", QString::fromStdString(scope.policy_revision)},
          {"implementation", "M05-batch-v1"}});
    }
    publish(record, data);
    if (!active(status)) completed.notify_all();
  }
  void run(const std::shared_ptr<Record> &record, bool planning,
           std::stop_token scheduler_stop) {
    std::stop_callback cancelled(scheduler_stop,
                                 [&] { record->stop.request_stop(); });
    const auto stop = record->stop.get_token();
    try {
      if (!planning)
        finish(record, "running");
      const auto data = copy(record);
      const auto entries = data["items"].toArray();
      // Hold every readable batch input, including aliases, throughout all
      // commits. Failed opens still retain lexical path protection.
      std::vector<InputLease> leases;
      std::vector<std::optional<InputSnapshot>> entry_snapshots;
      auto protected_inputs = context.protected_inputs;
      const auto protectFallback = [&](InputSnapshot fallback) {
        try {
          fallback.resolved_path = validated_local_path(fallback.resolved_path);
          protected_inputs.push_back(std::move(fallback));
        } catch (const skeletal::Failure &) {
          // An unauthorized path cannot be opened by this service. Its own
          // item reports the error; valid unreadable paths remain protected.
        }
      };
      for (const auto &entry : entries) {
        const auto request = entry.toObject()["request"].toObject();
        InputSnapshot fallback;
        fallback.resolved_path =
            std::filesystem::path(text(request, "input").toStdWString());
        try {
          leases.push_back(InputLease::open(scope, fallback.resolved_path,
                                            limits.image.input_bytes, stop));
          entry_snapshots.emplace_back(leases.back().snapshot());
          protected_inputs.push_back(*entry_snapshots.back());
        } catch (const skeletal::Failure &) {
          entry_snapshots.emplace_back(std::nullopt);
          protectFallback(std::move(fallback));
        }
      }
#ifdef FORMAVIEW_MODEL_EXPORT
      // This bounded cache covers only the protection-path inspect pass.
      // Every item still runs its own preflight against its held snapshot.
      struct CachedInspection {
        InputSnapshot input;
        QJsonObject result;
      };
      std::map<QString, CachedInspection> inspections;
      qsizetype inspection_bytes = 0;
      for (qsizetype item_index = 0; item_index < entries.size();
           ++item_index) {
        const auto &entry = entries[item_index];
        const auto request = entry.toObject()["request"].toObject();
        const auto options = request["options"].toObject();
        if (options["target"] != "fbx")
          continue;
        auto auxiliaries = model_export::auxiliary_inputs(request);
        const auto suffix =
            QFileInfo(request["input"].toString()).suffix().toLower();
        if (!context.guarded_inventory && suffix != "psk" && suffix != "pskx" && suffix != "psa") {
          const auto snapshot =
              entry_snapshots[static_cast<std::size_t>(item_index)];
          const auto cache_key =
              QString::fromStdWString(
                  std::filesystem::path(text(request, "input").toStdWString())
                      .lexically_normal()
                      .wstring())
                  .replace('\\', '/')
                  .toCaseFolded();
          auto cached = inspections.find(cache_key);
          const bool snapshot_matches =
              snapshot && cached != inspections.end() &&
              cached->second.input.resolved_path == snapshot->resolved_path &&
              cached->second.input.file_identity == snapshot->file_identity &&
              cached->second.input.size_bytes == snapshot->size_bytes &&
              cached->second.input.modified_ticks == snapshot->modified_ticks &&
              cached->second.input.content_sha256 == snapshot->content_sha256;
          QJsonObject source;
          if (snapshot_matches) {
            source = cached->second.result;
          } else {
            const QJsonObject inspect{{"version", 1}, {"operation", "inspect"},
                                      {"input", request["input"]}, {"options", options}};
            try {
              const auto allocation = ImageAdmission(false, stop);
              source =
                  execute_image_request(inspect, scope, limits.image, stop);
              const auto inspected = source["input"].toObject();
              const bool inspected_snapshot_matches =
                  snapshot &&
                  inspected["sha256"].toString().toStdString() ==
                      snapshot->content_sha256 &&
                  inspected["file_identity"].toString().toStdString() ==
                      snapshot->file_identity &&
                  inspected["size"].toInteger() ==
                      static_cast<qint64>(snapshot->size_bytes) &&
                  inspected["modified_ticks"].toString().toLongLong() ==
                      snapshot->modified_ticks &&
                  QString::fromStdWString(snapshot->resolved_path.wstring())
                          .replace('\\', '/')
                          .compare(
                              inspected["path"].toString().replace('\\', '/'),
                              Qt::CaseInsensitive) == 0;
              if (inspected_snapshot_matches && inspections.size() < 16) {
                const auto bytes =
                    QJsonDocument(source).toJson(QJsonDocument::Compact).size();
                if (bytes <= 256 * 1024 &&
                    inspection_bytes <= 4 * 1024 * 1024 - bytes) {
                  inspections[cache_key] = {*snapshot, source};
                  inspection_bytes += bytes;
                }
              }
            } catch (const skeletal::Failure &) {
              // The per-item pass reports malformed/cancelled inputs. Keep the
              // base source protected without aborting unrelated batch items.
            }
          }
          for (const auto &value : source["sources"].toArray())
            auxiliaries.emplace_back(
                value.toObject()["path"].toString().toStdWString());
          for (const auto &value : source["referenced_sources"].toArray())
            auxiliaries.emplace_back(value.toString().toStdWString());
        }
        // Preserve approved dependency paths even if the source has become
        // unreadable since preflight. Later per-item validation reports it.
        if (!planning) {
          const auto preflight = entry.toObject()["preflight"].toObject();
          for (const auto &value : preflight["sources"].toArray())
            auxiliaries.emplace_back(value.toObject()["path"].toString().toStdWString());
          for (const auto &value : preflight["referenced_sources"].toArray())
            auxiliaries.emplace_back(value.toString().toStdWString());
        }
        std::sort(auxiliaries.begin(), auxiliaries.end());
        auxiliaries.erase(std::unique(auxiliaries.begin(), auxiliaries.end()), auxiliaries.end());
        for (const auto &auxiliary : auxiliaries) {
          InputSnapshot fallback;
          fallback.resolved_path = auxiliary;
          try {
            leases.push_back(InputLease::open(scope, fallback.resolved_path, limits.image.input_bytes, stop));
            protected_inputs.push_back(leases.back().snapshot());
          } catch (const skeletal::Failure &) {
            protectFallback(std::move(fallback));
          }
        }
      }
#endif
      qsizetype succeeded = 0, failed = 0, cancelled_count = 0;
      auto allocated_outputs = context.reserved_outputs;
      for (qsizetype index = 0; index < entries.size(); ++index) {
        if (!planning) {
          for (;;) {
            bool paused;
            { const std::lock_guard lock(state); paused = record->pause_requested; }
            if (!paused || stop.stop_requested()) break;
            if (copy(record)["state"] != "paused") finish(record, "paused");
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
          }
          if (copy(record)["state"] == "paused") finish(record, "running");
        }
        auto entry = entries[index].toObject();
        auto request = entry["request"].toObject();
        // A grouped static child has at most 16 read-only preflights. Report
        // progress live, checkpoint the reviewable plan once in finish().
        // A crash before that barrier requires a fresh preflight. A running
        // job is already durable with pending items; never defer a write
        // intent, committed outcome, cancellation or failure.
        const auto options = request["options"].toObject();
        const bool static_group = context.guarded_inventory && entries.size() > 1 &&
            options["target"] == "fbx" && options["static_mesh"] == true;
        try {
          if (stop.stop_requested())
            fail(ErrorCode::Cancelled, "Batch cancellation requested");
          request["version"] = 1;
          request["operation"] = planning ? "preflight" : "convert";
          if (!planning) {
            request["approval_digest"] =
                entry["preflight"].toObject()["approval_digest"];
            request["acknowledge_losses"] = data["acknowledge_losses"];
            entry["status"] = "running";
            update_item(record, index, entry, !static_group);
          }
          const auto allocation = ImageAdmission(false, stop);
          auto reserved_outputs = allocated_outputs;
          if (planning && request.value("conflict") == "rename") {
            // Reserve future requested names too: an earlier rename must not
            // consume a later skip/overwrite/rename item's destination.
            for (qsizetype other = 0; other < entries.size(); ++other) {
              if (other != index)
                reserved_outputs.emplace_back(
                    text(entries[other].toObject()["request"].toObject(),
                         "output")
                        .toStdWString());
            }
          }
          const auto approved_output =
              planning ? std::filesystem::path{}
                       : std::filesystem::path(
                             text(entry["preflight"].toObject(), "output")
                                 .toStdWString());
          auto result = execute_image_request(
              request, scope, limits.image, stop, protected_inputs,
              [&](const QJsonObject &intent) {
                entry["commit_intent"] = intent;
                update_item(record, index, entry);
              },
              reserved_outputs, approved_output);
          if (planning)
            allocated_outputs.emplace_back(
                text(result, "output").toStdWString());
          // A terminal result replaces the write-ahead intent in the same
          // atomic snapshot. Retaining both duplicates every clip report.
          entry.remove("commit_intent");
          entry[planning ? "preflight" : "result"] = result;
          entry["status"] = planning ? QJsonValue("ready") : result["status"];
          ++succeeded;
        } catch (const skeletal::Failure &error) {
          entry = failed_item(entry["request"].toObject(), index, error);
          if (error.error.code == ErrorCode::Cancelled)
            ++cancelled_count;
          else
            ++failed;
        } catch (const JournalFailure &) {
          throw;
        } catch (const std::exception &error) {
          entry =
              failed_item(entry["request"].toObject(), index,
                          skeletal::Failure(ErrorCode::Internal, error.what()));
          ++failed;
        }
        update_item(record, index, entry, !static_group || !planning || entry["status"] != "ready");
      }
      finish(record, cancelled_count ? "cancelled"
                     : failed   ? (succeeded ? "partially_succeeded" : "failed")
                     : planning ? "ready"
                                : "succeeded");
    } catch (const std::exception &error) {
      // In-memory status makes persistence failure visible. Never continue to
      // further output commits after a journal failure.
      const std::lock_guard lock(state);
      record->data["state"] = "interrupted";
      record->data["persistence_error"] = QString::fromUtf8(error.what());
      auto unfinished = record->data["items"].toArray();
      for (qsizetype i = 0; i < unfinished.size(); ++i) {
        auto item = unfinished[i].toObject();
        if (item["status"] == "pending" || item["status"] == "running") {
          item["status"] = "interrupted"; unfinished[i] = item;
        }
      }
      record->data["items"] = unfinished;
      completed.notify_all();
    }
  }
  std::shared_ptr<Record> enqueue(QJsonObject data, bool planning) {
    // Caller holds mutation so admission and idempotency are serialised.
    {
      const std::lock_guard lock(state);
      if (closing)
        fail(ErrorCode::ShuttingDown, "Service is stopping");
      if (limits.records && records.size() >= limits.records)
        fail(ErrorCode::ResourceLimit, "Retained record limit reached");
      if (!scheduler) scheduler = std::make_unique<Scheduler>(scheduler_limits(limits));
    }
    const auto stats = scheduler->stats();
    if (stats.queued >= limits.queue)
      fail(ErrorCode::QueueFull, "Batch queue is full");
    auto record = std::make_shared<Record>();
    record->data = data;
    save(data);
    {
      const std::lock_guard lock(state);
      records.emplace(text(data, "id"), record);
    }
    TaskRequest task;
    task.resources = {1, 1, 3ULL * 1024 * 1024 * 1024, 0};
    task.work = [this, record, planning](std::stop_token stop) {
      run(record, planning, stop);
      return TaskResult{};
    };
    const auto submitted = scheduler->submit(std::move(task));
    if (!submitted.task) {
      data["state"] = "failed";
      data["admission_error"] =
          QString::fromStdString(submitted.error->message);
      publish(record, data);
      fail(submitted.error->code, submitted.error->message.c_str());
    }
    return record;
  }
  QJsonObject plan(const QJsonArray &requests, std::stop_token stop) {
    if (stop.stop_requested()) fail(ErrorCode::Cancelled, "Plan request cancelled");
    if (requests.isEmpty() ||
        requests.size() > static_cast<qsizetype>(limits.items))
      fail(ErrorCode::InvalidArgument, "Batch needs one to 64 items");
    QJsonArray items;
    std::map<QString, qsizetype> first_by_output;
    for (qsizetype i = 0; i < requests.size(); ++i) {
      if (!requests[i].isObject())
        fail(ErrorCode::InvalidArgument, "Expected image request object");
      const auto request = requests[i].toObject();
      validate_export_item(request);
      const auto collision = export_destination_conflict(requests, i, first_by_output);
      if (!collision.isEmpty()) throw skeletal::Failure(ErrorCode::Conflict, collision.toStdString());
      items.append(QJsonObject{{"index", static_cast<qint64>(i)},
                               {"request", request},
                               {"status", "pending"}});
    }
    const std::lock_guard write(mutation);
    if (stop.stop_requested()) fail(ErrorCode::Cancelled, "Plan request cancelled before publication");
    const auto record = enqueue({{"version", 1},
                                 {"kind", "plan"},
                                 {"id", id()},
                                 {"state", "planning"},
                                 {"created_at", QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs)},
                                 {"items", items}},
                                true);
    const auto data = copy(record);
    return {{"version", 1}, {"plan_id", data["id"]}, {"state", data["state"]}};
  }
  QJsonObject dispatch(const QJsonObject &request, std::stop_token stop) {
    if (request["version"].toDouble() != 1)
      fail(ErrorCode::InvalidArgument, "Batch request version must be 1");
    if (QJsonDocument(request).toJson(QJsonDocument::Compact).size() >
        1024 * 1024)
      fail(ErrorCode::ResourceLimit, "Batch request exceeds one MiB");
    const auto operation = text(request, "operation");
    if (operation == "capabilities") {
      fields(request, {"version", "operation"});
      return image_capabilities();
    }
    if (operation == "format_export_names") {
      fields(request, {"version", "operation", "pattern", "extension", "items"});
      const auto pattern = text(request, "pattern");
      const auto extension = text(request, "extension");
      const auto items = request["items"].toArray();
      if (items.isEmpty() || items.size() > max_endpoint_plan_items)
        fail(ErrorCode::InvalidArgument, "Provide 1 to 4096 filename inputs");
      QJsonArray names;
      for (const auto &value : items) {
        const auto item = value.toObject();
        fields(item, {"input", "clip", "channel"});
        const auto name = export_filename(text(item, "input"), names.size(), extension, pattern,
                                          item.contains("clip") ? text(item, "clip") : QString{},
                                          item.contains("channel") ? text(item, "channel") : QString{});
        if (QFileInfo(name).suffix().compare(extension, Qt::CaseInsensitive) != 0)
          fail(ErrorCode::InvalidArgument, "Output filename must use the requested extension");
        names.append(name);
      }
      return QJsonObject{{"names", names}};
    }
    if (operation == "inspect" || operation == "pixel" || operation == "region") {
      const auto allocation = ImageAdmission(true, stop);
      return execute_image_request(request, scope, limits.image, stop);
    }
    if (operation == "discover") {
      fields(request, {"version", "operation", "directory", "recursive", "source_kind", "mesh_page"});
      if (request.contains("recursive") && !request["recursive"].isBool())
        fail(ErrorCode::InvalidArgument, "Recursive discovery must be boolean");
      const auto kind = request.contains("source_kind") ? text(request, "source_kind") : QStringLiteral("image");
      if (kind != "image" && kind != "model" && kind != "all")
        fail(ErrorCode::InvalidArgument, "Unknown export source kind");
      auto names = kind == "model" ? std::vector<std::wstring>{} : image_input_extensions();
      QJsonArray model_formats;
#ifdef FORMAVIEW_MODEL_EXPORT
      if (kind != "image") {
        const auto model = model_export::capabilities();
        model_formats = model["input_formats"].toArray();
        model_formats.append(model["abc_frame_export"].toObject()["input"].toString());
        for (const auto &format : model_formats)
          names.push_back(L"." + format.toString().toStdWString());
      }
#else
      if (kind == "model")
        fail(ErrorCode::Unsupported, "Model export is unavailable in this build");
#endif
      const bool paged = request.contains("mesh_page");
      const auto selection = request["mesh_page"].toObject();
      if (paged) {
        fields(selection, {"format", "offset", "limit", "membership_digest"});
        const auto format = text(selection, "format");
        if (kind != "model" || !model_formats.contains(format) || format == "psa" || format == "abc")
          fail(ErrorCode::InvalidArgument, "Select one supported static model format");
        names = {L"." + format.toStdWString()};
      }
      std::vector<std::wstring_view> extensions;
      for (const auto &name : names) extensions.push_back(name);
      const auto found = discover_files(
          scope,
          std::filesystem::path(text(request, "directory").toStdWString()),
          request["recursive"].toBool(), extensions, stop,
          paged ? DiscoveryMode::StaticMeshPage : DiscoveryMode::Snapshot);
      if (paged) {
        const auto total = static_cast<int>(found.files.size());
        const auto offset = selection["offset"].toInt(-1);
        const auto limit = selection["limit"].toInt(-1);
        if (offset < 0 || limit < 1 || limit > 512 || (offset && !selection.contains("membership_digest")))
          fail(ErrorCode::InvalidArgument, "Invalid static directory page or missing membership_digest");
        // Paths are already in deterministic native order. A changed member
        // list invalidates offsets. Content is separately pinned at preflight.
        QCryptographicHash digest(QCryptographicHash::Sha256);
        for (const auto &path : found.files) {
          if (stop.stop_requested()) fail(ErrorCode::Cancelled, "Directory page cancelled");
          digest.addData(QByteArrayView(reinterpret_cast<const char *>(path.c_str()),
              static_cast<qsizetype>((path.native().size() + 1) * sizeof(wchar_t))));
        }
        const auto membership = QString::fromLatin1(digest.result().toHex());
        if (selection.contains("membership_digest") && selection["membership_digest"] != membership)
          fail(ErrorCode::InputChanged, "Static directory membership changed; restart at offset 0");
        if (offset >= total)
          fail(ErrorCode::InvalidArgument, "No matching static models at this offset");
        const auto end = std::min(total, offset + limit);
        QJsonArray files;
        for (int i = offset; i < end; ++i)
          files.append(QString::fromStdWString(found.files[static_cast<std::size_t>(i)].wstring()));
        if (QJsonDocument(files).toJson(QJsonDocument::Compact).size() > 512 * 1024)
          fail(ErrorCode::ResourceLimit, "Static directory page too large; lower page_size");
        return {{"version", 1}, {"files", files}, {"membership_digest", membership}, {"total", total},
                {"offset", offset}, {"count", end - offset},
                {"next_offset", end < total ? QJsonValue(end) : QJsonValue(QJsonValue::Null)},
                {"rejected_paths", static_cast<qint64>(found.rejected_paths.size())},
                {"rejected_reparse_points", static_cast<qint64>(found.rejected_reparse_points.size())}};
      }
      QJsonArray items, rejected, rejectedPaths;
      for (const auto &path : found.files) {
        const auto input = QString::fromStdWString(path.wstring());
        QJsonObject entry{{"input", input}};
        if (request.contains("source_kind"))
          entry["source_kind"] = model_formats.contains(QFileInfo(input).suffix().toLower()) ? "model" : "image";
        items.append(entry);
      }
      for (const auto &path : found.rejected_reparse_points)
        rejected.append(QString::fromStdWString(path.wstring()));
      for (const auto &entry : found.rejected_paths) {
        auto rejection = image_error_json(skeletal::Failure(
            entry.error.code, entry.error.message))["error"].toObject();
        rejection["path"] = QString::fromStdWString(entry.path.wstring());
        rejectedPaths.append(rejection);
      }
      auto record = std::make_shared<Record>();
      record->data = {
          {"version", 1},
          {"kind", "discovery"},
          {"id", id()},
          {"state", "ready"},
          {"items", items},
          {"rejected_reparse_points", rejected},
          {"rejected_paths", rejectedPaths},
          {"visited_entries", static_cast<qint64>(found.visited_entries)},
          {"ignored_files", static_cast<qint64>(found.ignored_files)},
          {"directory", request["directory"]},
          {"recursive", request["recursive"].toBool()},
          {"membership_only", true}};
      const std::lock_guard write(mutation);
      {
        const std::lock_guard lock(state);
        if (limits.records && records.size() >= limits.records)
          fail(ErrorCode::ResourceLimit, "Retained record limit reached");
      }
      save(record->data);
      {
        const std::lock_guard lock(state);
        records.emplace(record->data["id"].toString(), record);
      }
      return {{"version", 1},
              {"discovery_id", record->data["id"]},
              {"total", static_cast<qint64>(items.size())}};
    }
    if (operation == "create_plan") {
      fields(request, {"version", "operation", "items"});
      if (!request["items"].isArray())
        fail(ErrorCode::InvalidArgument, "Items array required");
      return plan(request["items"].toArray(), stop);
    }
    if (operation == "get_plan" || operation == "get_plan_outputs" || operation == "get_plan_summary" || operation == "get_job" ||
        operation == "get_job_progress" || operation == "get_discovery") {
      const bool outputs = operation == "get_plan_outputs";
      const bool plan = operation == "get_plan" || operation == "get_plan_summary" || outputs;
      const bool summary = operation == "get_job_progress" || operation == "get_plan_summary";
      if (summary) fields(request, {"version", "operation", "id"});
      else if (!outputs) fields(request, {"version", "operation", "id", "offset", "limit"});
      const auto record =
          find(text(request, "id"), plan ? "plan"
                                    : operation == "get_job" || summary ? "job"
                                                             : "discovery");
      auto data = copy(record);
      data.remove("idempotency_key");
      data.remove("submission_digest");
      data["cancellation_requested"] = record->stop.stop_requested();
      if (summary) return plan ? export_plan_summary(data) : export_job_progress(data);
      if (outputs) return export_plan_outputs(data, request);
      return page(data, request);
    }
    if (operation == "list_jobs") {
      fields(request, {"version", "operation", "offset", "limit", "kind"});
      if (request.contains("kind") && request["kind"] != "job" && request["kind"] != "plan")
        fail(ErrorCode::InvalidArgument, "Expected job or plan");
      const auto items = jobSummaries(request["kind"] == "plan");
      return page({{"version", 1}, {"items", items},
                   {"preserved_journal_temporaries", preserved_journal_temporaries}}, request);
    }
    if (operation == "cancel") {
      fields(request, {"version", "operation", "id", "kind"});
      const auto kind = text(request, "kind");
      if (kind != "job" && kind != "plan")
        fail(ErrorCode::InvalidArgument, "Invalid cancellation kind");
      const auto record =
          find(text(request, "id"), kind == "job" ? "job" : "plan");
      const auto data = copy(record);
      const bool accepted =
          active(data["state"].toString()) && record->stop.request_stop();
      return {{"version", 1},
              {"accepted", accepted},
              {"state", data["state"]},
              {"cancellation_requested", record->stop.stop_requested()}};
    }
    if (operation == "pause" || operation == "resume") {
      fields(request, {"version", "operation", "id"});
      const auto record = find(text(request, "id"), "job");
      const std::lock_guard lock(state);
      if (!active(record->data["state"].toString()) || record->stop.stop_requested())
        fail(ErrorCode::Conflict, "Only active jobs can pause or resume");
      record->pause_requested = operation == "pause";
      return {{"accepted", true}};
    }
    if (operation == "retry_plan") {
      fields(request, {"version", "operation", "id", "kind"});
      const bool preflight = request["kind"] == "plan";
      if (!preflight && request.contains("kind") && request["kind"] != "job")
        fail(ErrorCode::InvalidArgument, "Expected job or plan");
      const auto data = copy(find(text(request, "id"), preflight ? "plan" : "job"));
      if (preflight && data["state"] != "interrupted")
        fail(ErrorCode::Conflict, "Only interrupted preflights can be restarted");
      if (active(data["state"].toString()))
        fail(ErrorCode::Conflict, "Cannot retry an active job");
      QJsonArray items;
      for (const auto &value : data["items"].toArray()) {
        const auto item = value.toObject();
        const auto status = item["status"].toString();
        if (preflight || (status != "succeeded" && status != "skipped"))
          items.append(item["request"]);
      }
      // A fresh plan requires fresh approval, including any uncertain outcome.
      return plan(items, stop);
    }
    if (operation == "submit") {
      fields(request, {"version", "operation", "plan_id", "approval_digest",
                       "idempotency_key", "acknowledge_losses"});
      const auto key = text(request, "idempotency_key");
      if (key.size() > 128)
        fail(ErrorCode::InvalidArgument,
             "Idempotency key exceeds 128 characters");
      if (request.contains("acknowledge_losses") &&
          !request["acknowledge_losses"].isBool())
        fail(ErrorCode::InvalidArgument, "Acknowledgement must be boolean");
      const auto fingerprint = hash(request);
      const std::lock_guard write(mutation);
      {
        const std::lock_guard lock(state);
        for (const auto &[record_id, record] : records)
          if (record->data["kind"] == "job" &&
              record->data["idempotency_key"] == key) {
            if (record->data["submission_digest"] != fingerprint)
              fail(ErrorCode::Conflict,
                   "Idempotency key was used with different parameters");
            return {{"version", 1},
                    {"job_id", record_id},
                    {"state", record->data["state"]},
                    {"reused", true}};
          }
      }
      const auto data = copy(find(text(request, "plan_id"), "plan"));
      if (data["state"] != "ready")
        fail(ErrorCode::Conflict, "Plan is not fully preflighted");
      if (data["approval_digest"] != text(request, "approval_digest"))
        fail(ErrorCode::InputChanged, "Plan digest mismatch");
      auto items = data["items"].toArray();
      for (qsizetype i = 0; i < items.size(); ++i) {
        auto item = items[i].toObject();
        if (!item["preflight"].toObject()["losses"].toArray().isEmpty() &&
            !request["acknowledge_losses"].toBool())
          fail(ErrorCode::InvalidArgument,
               "Plan losses require explicit acknowledgement");
        item["status"] = "pending";
        items[i] = item;
      }
      auto record = enqueue(
          {{"version", 1},
           {"kind", "job"},
           {"id", id()},
           {"plan_id", data["id"]},
           {"state", "queued"},
           {"items", items},
           {"idempotency_key", key},
           {"submission_digest", fingerprint},
           {"acknowledge_losses", request["acknowledge_losses"].toBool()}},
          false);
      const auto result = copy(record);
      return {{"version", 1},
              {"job_id", result["id"]},
              {"state", result["state"]},
              {"reused", false}};
    }
    fail(ErrorCode::InvalidArgument, "Unknown batch operation");
  }
};
ImageBatchService::ImageBatchService(AccessScope scope,
                                     std::filesystem::path journal,
                                     ImageBatchLimits limits,
                                     ImageBatchContext context)
    : impl_(std::make_unique<Impl>(std::move(scope), std::move(journal),
                                   limits, std::move(context))) {}
ImageBatchService::~ImageBatchService() = default;
void ImageBatchService::wait_for_terminal(const QString &id, std::chrono::milliseconds timeout) const {
  std::unique_lock lock(impl_->state);
  impl_->completed.wait_for(lock, timeout, [&] {
    const auto record = impl_->records.find(id);
    return record == impl_->records.end() || !active(record->second->data.value("state").toString());
  });
}
bool ImageBatchService::has_active_work() const {
  const std::lock_guard lock(impl_->state);
  if (!impl_->scheduler) return false;
  const auto stats = impl_->scheduler->stats();
  return stats.running != 0 || stats.queued != 0;
}
bool ImageBatchService::has_submission_key(const QString &key) const {
  const std::lock_guard lock(impl_->state);
  return std::any_of(impl_->records.begin(), impl_->records.end(), [&](const auto &entry) {
    const auto &data = entry.second->data;
    return data["kind"] == "job" && data["idempotency_key"] == key;
  });
}
QJsonArray ImageBatchService::job_summaries() const {
  return impl_->jobSummaries();
}
QJsonObject ImageBatchService::request(const QJsonObject &request,
                                       std::stop_token stop) {
  try {
    return impl_->dispatch(request, stop);
  } catch (const skeletal::Failure &error) {
    return image_error_json(error);
  } catch (const std::exception &error) {
    return image_error_json(
        skeletal::Failure(ErrorCode::Internal, error.what()));
  }
}
} // namespace formaview::imaging
