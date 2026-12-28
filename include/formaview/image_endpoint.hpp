#pragma once
#include "formaview/image_batch.hpp"
#include <QObject>
#include <functional>
#include <chrono>

namespace formaview::imaging {
class ImageTaskGroups;
// Explicitly enabled local transport over an existing shared job service.
// Stopping this endpoint disconnects clients; it does not own job cancellation.
class ImageEndpoint final : public QObject {
public:
  ImageEndpoint(std::shared_ptr<ImageBatchService>, const QString &name,
                QObject *parent = nullptr, std::shared_ptr<ImageTaskGroups> groups = {},
                std::chrono::milliseconds requestTimeout = std::chrono::seconds(280));
  ~ImageEndpoint() override;
  void stop();
  [[nodiscard]] bool idle() const;
  // Only used on the endpoint's owning thread by the on-demand worker.
  [[nodiscard]] bool inactive_for(std::chrono::milliseconds duration) const;
  std::function<void(const QJsonObject &)> observedClient;
  // Delivered on this object's thread after a state-changing request. Hosts
  // can resume observation after becoming idle, including metadata-free clients.
  std::function<void()> workChanged;
  using Reply = std::function<void(QJsonObject)>;
  std::function<void(const QJsonObject &, Reply)> desktopRequest;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};
} // namespace formaview::imaging
