#pragma once
#include "model_session.hpp"
#include <QPointer>
#include <atomic>
#include <QVector3D>
#include <QtQml/qqmlregistration.h>
struct RenderItemForeign {
  Q_GADGET
  QML_FOREIGN(formaview::render::Item)
  QML_ANONYMOUS
};

class ModelView : public formaview::render::Item {
  Q_OBJECT
  QML_ELEMENT
  Q_PROPERTY(QColor backdrop READ backdrop WRITE setBackdrop NOTIFY backdropChanged)
  Q_PROPERTY(
      ModelSession *session READ session WRITE setSession NOTIFY sessionChanged)
  Q_PROPERTY(int representation READ representation WRITE setRepresentation
                 NOTIFY representationChanged)
  Q_PROPERTY(
      bool showGrid READ gridVisible WRITE setGridVisible NOTIFY guidesChanged)
  Q_PROPERTY(
      bool showAxes READ axesVisible WRITE setAxesVisible NOTIFY guidesChanged)
  Q_PROPERTY(bool wireframe READ wireframeVisible WRITE setWireframe NOTIFY wireframeChanged)
  Q_PROPERTY(int shadingMode READ shading WRITE setShading NOTIFY shadingChanged)
public:
  QColor backdrop() const { return sceneBackground; }
  void setBackdrop(const QColor &value) {
    if (value == sceneBackground) return;
    sceneBackground = value;
    update();
    emit backdropChanged();
  }
  explicit ModelView(QQuickItem *parent = nullptr);
  ModelSession *session() const { return session_; }
  bool isPresented(const std::shared_ptr<const formaview::render::Frame> &pose) const {
    return pose && presented_->load() == pose;
  }
  int representation() const { return representation_; }
  bool gridVisible() const { return showGrid; }
  bool axesVisible() const { return showAxes; }
  bool wireframeVisible() const { return wireframe; }
  int shading() const { return shadingMode; }
  void setShading(int value) {
    if (value < 0 || value > 3 || value == shadingMode) return;
    shadingMode = value;
    update();
    emit shadingChanged();
  }
  void setWireframe(bool value) {
    if (wireframe == value)
      return;
    wireframe = value;
    update();
    emit wireframeChanged();
  }
  void setGridVisible(bool value) {
    if (showGrid != value) {
      showGrid = value;
      update();
      emit guidesChanged();
    }
  }
  void setAxesVisible(bool value) {
    if (showAxes != value) {
      showAxes = value;
      update();
      emit guidesChanged();
    }
  }
  void setRepresentation(int v) {
    if (v < -1 || v > 1 || v == representation_)
      return;
    representation_ = v;
    refresh();
    emit representationChanged();
  }
  void setSession(ModelSession *);
  Q_INVOKABLE void orbit(double dx, double dy);
  Q_INVOKABLE void panBy(double dx, double dy);
  Q_INVOKABLE void zoomBy(double factor);
  Q_INVOKABLE void fit(bool selected = false);
  Q_INVOKABLE void frameSourceCamera();
  Q_INVOKABLE void pickAt(double x, double y);
  Q_INVOKABLE QVariantMap cameraState() const {
    return {{"yaw", yaw_},
            {"pitch", pitch_},
            {"distance", distance_},
            {"x", target_.x()},
            {"y", target_.y()},
            {"z", target_.z()},
            {"automatic", automatic_},
            {"selected", fitSelected_}};
  }
  Q_INVOKABLE void restoreCamera(const QVariantMap &);
signals:
  void backdropChanged();
  void sessionChanged();
  void representationChanged();
  void guidesChanged();
  void wireframeChanged();
  void shadingChanged();
  void cameraChanged(QVariantMap state);

protected:
  void geometryChange(const QRectF &, const QRectF &) override;

private:
  void refresh();
  void camera();
  QPointer<ModelSession> session_;
  std::shared_ptr<std::atomic<std::shared_ptr<const formaview::render::Frame>>> presented_,submitted_;
  QMetaObject::Connection swapConnection_;
  void bindPresentedWindow(QQuickWindow *);
  QMatrix4x4 matrix_;
  QVector3D target_;
  // Orbit direction of the prototype home camera, relative to its target.
  static constexpr double homeYaw = 38.2, homePitch = 7.05, verticalFov = 38.;
  double yaw_{homeYaw}, pitch_{homePitch}, distance_{3.2};
  bool uvMode_{};
  bool automatic_{true}, fitSelected_{};
  int representation_{-1};
  std::uint64_t framingRevision_{};
  struct CameraState {
    QVector3D target;
    double yaw{homeYaw}, pitch{homePitch}, distance{3.2};
  };
  CameraState saved_[2];
};
