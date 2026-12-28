#pragma once
#include <chrono>
#include "formaview/image_requests.hpp"
#include <QJsonArray>
#include <map>
#include <memory>

namespace formaview::imaging {
inline constexpr qsizetype max_endpoint_plan_items = 4096;
void validate_export_item(const QJsonObject &item);
QString export_destination_conflict(const QJsonArray &requests, qsizetype index,
                                    std::map<QString, qsizetype> &first_by_output);
// Expand one filename in output order. Clip and channel labels are asset metadata.
QString export_filename(const QString &input, qsizetype index, const QString &extension,
                        const QString &pattern, const QString &clip = {}, const QString &channel = {});
// Summarize one complete in-memory job snapshot, before item pagination.
QJsonObject export_job_progress(const QJsonObject &job);
QJsonObject export_plan_summary(const QJsonObject &plan);
QJsonObject export_plan_outputs(QJsonObject plan, const QJsonObject &query);
// Process-wide admission for allocating image work. Cached GUI publication and
// lightweight job queries do not acquire it. Never acquire it on the GUI thread
// or recursively around ImageBatchService::request().
class ImageAdmission final {
public:
  explicit ImageAdmission(bool foreground, std::stop_token = {});
  ~ImageAdmission();
  ImageAdmission(const ImageAdmission &) = delete;
  ImageAdmission &operator=(const ImageAdmission &) = delete;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};
struct ImageBatchLimits {
  // Zero retains durable history without imposing a lifetime batch count.
  // Embedders may still opt into an explicit retained-record limit. Active
  // work, each journal record and image allocations remain separately bounded.
  std::size_t records{0}, items{64}, queue{16};
  Limits image{512ULL * 1024 * 1024, 512ULL * 1024 * 1024, 16384, 65536, 256};
};
// GUI task groups hold these inputs for the whole group and reserve names
// across child batches. This is an internal context, never a client option.
struct ImageBatchContext {
  std::vector<InputSnapshot> protected_inputs;
  std::vector<std::filesystem::path> reserved_outputs;
  // Parent has verified its complete persisted graph and holds all positive
  // leases plus frozen negative dependencies through this child's lifetime.
  bool guarded_inventory{};
};
// One owner per journal directory. Mutations may flush journal data and belong
// on a control worker; get_plan/get_job/list_jobs/cancel only inspect memory.
// Disconnecting a client does not own or cancel a batch.
class ImageBatchService final {
public:
  ImageBatchService(AccessScope, std::filesystem::path journal,
                    ImageBatchLimits = {}, ImageBatchContext = {});
  ~ImageBatchService();
  ImageBatchService(const ImageBatchService &) = delete;
  ImageBatchService &operator=(const ImageBatchService &) = delete;
  [[nodiscard]] QJsonObject request(const QJsonObject &, std::stop_token = {});
  // Internal in-process snapshot; transport clients use paged list_jobs.
  [[nodiscard]] QJsonArray job_summaries() const;
  [[nodiscard]] bool has_submission_key(const QString &key) const;
  [[nodiscard]] bool has_active_work() const;
  // In-process group orchestration: wake on completion, not on a fixed
  // polling tick. Bound waits so pause/cancel and progress remain responsive.
  void wait_for_terminal(const QString &id, std::chrono::milliseconds timeout) const;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};
} // namespace formaview::imaging
