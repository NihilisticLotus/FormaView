#include "image_view.hpp"
#include "image_preview_geometry.hpp"
#include <QCoreApplication>
#include <QFile>
#include <QQuickWindow>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <rhi/qrhi.h>

namespace {
QShader shader(const char *path) {
  QFile f(QString::fromLatin1(path));
  if (!f.open(QIODevice::ReadOnly))
    return {};
  return QShader::fromSerialized(f.readAll());
}
class ImageRenderer final : public QQuickRhiItemRenderer {
public:
  void synchronize(QQuickRhiItem *item) override {
    auto *v = static_cast<ImageView *>(item);
    view_ = v;
    pixels_ = v->session() ? v->session()->pixels() : nullptr;
    overview_ = v->session() ? v->session()->overview() : nullptr;
    if (!overview_)
      overview_ = pixels_;
    display_ = v->session() ? v->session()->display() : QVariantMap{};
    rectangle_ = v->imageRect();
    size_ = v->size();
  }
  void initialize(QRhiCommandBuffer *) override {
    if (owner_ != rhi()) {
      release();
      owner_ = rhi();
    }
  }
  void render(QRhiCommandBuffer *cb) override {
    if (!rhi() || rhi()->isDeviceLost())
      return;
    if (!pixels_) {
      release();
      cb->beginPass(renderTarget(), QColor(34, 35, 38), {1, 0});
      cb->endPass();
      return;
    }
    auto *updates = rhi()->nextResourceUpdateBatch();
    const int maxTex = rhi()->resourceLimit(QRhi::TextureSizeMax);
    const auto validUpload = [&](const std::shared_ptr<const ImagePixels> &img) {
      if (!img || maxTex <= 0)
        return false;
      const auto w = img->source.data_window.width;
      const auto h = img->source.data_window.height;
      if (w == 0 || h == 0 || w > static_cast<std::uint64_t>(maxTex) ||
          h > static_cast<std::uint64_t>(maxTex))
        return false;
      const std::uint64_t bpp = img->byteUpload() ? 4ULL : 16ULL;
      if (w > std::numeric_limits<quint32>::max() / bpp / h)
        return false;
      return img->uploadData() != nullptr &&
             img->uploadBytes() == static_cast<std::size_t>(w * h * bpp);
    };
    if (!validUpload(pixels_) || !validUpload(overview_)) {
      updates->release();
      failed(cb, "gpu_texture_limits_or_upload_invalid");
      return;
    }
    if (auto *rt = renderTarget()) {
      const int sc = rt->sampleCount();
      auto *rp = rt->renderPassDescriptor();
      if (lastRenderPass_ != rp || lastSampleCount_ != sc) {
        if (lastRenderPass_ != nullptr || lastSampleCount_ != 0)
          pipeline_.reset();
        lastRenderPass_ = rp;
        lastSampleCount_ = sc;
      }
    }
    const QSize dimensions(
        static_cast<int>(pixels_->source.data_window.width),
        static_cast<int>(pixels_->source.data_window.height));
    const auto format =
        pixels_->byteUpload() ? QRhiTexture::RGBA8 : QRhiTexture::RGBA32F;
    const QSize baseDimensions(int(overview_->source.data_window.width),
                               int(overview_->source.data_window.height));
    const auto baseFormat = overview_->byteUpload() ? QRhiTexture::RGBA8 : QRhiTexture::RGBA32F;
    bool resourcesChanged = false;
    if (!uniform_) {
      uniform_.reset(rhi()->newBuffer(QRhiBuffer::Dynamic,
                                      QRhiBuffer::UniformBuffer, 144));
      sampler_.reset(rhi()->newSampler(
          QRhiSampler::Nearest, QRhiSampler::Nearest, QRhiSampler::None,
          QRhiSampler::Repeat, QRhiSampler::Repeat));
      if (!uniform_->create() || !sampler_->create()) {
        updates->release();
        failed(cb, "gpu_resource_allocation_failed");
        return;
      }
      bindings_.reset(rhi()->newShaderResourceBindings());
      resourcesChanged = true;
    }
    // Region dimensions change during navigation. Resize only that texture;
    // keep the overview, uniform buffer, sampler and compatible pipeline.
    const auto resizeTexture = [&](std::unique_ptr<QRhiTexture> &texture,
                                   QRhiTexture::Format f, QSize size,
                                   std::shared_ptr<const ImagePixels> &uploaded) {
      if (texture && texture->pixelSize() == size && texture->format() == f)
        return true;
      if (!texture)
        texture.reset(rhi()->newTexture(f, size));
      else {
        texture->setPixelSize(size);
        texture->setFormat(f);
      }
      uploaded.reset();
      resourcesChanged = true;
      return texture->create();
    };
    if (!resizeTexture(texture_, format, dimensions, uploaded_) ||
        !resizeTexture(baseTexture_, baseFormat, baseDimensions, baseUploaded_)) {
      updates->release();
      failed(cb, "gpu_resource_allocation_failed");
      return;
    }
    if (resourcesChanged) {
      bindings_->setBindings({QRhiShaderResourceBinding::uniformBuffer(
                                  0,
                                  QRhiShaderResourceBinding::VertexStage |
                                      QRhiShaderResourceBinding::FragmentStage,
                                  uniform_.get()),
                              QRhiShaderResourceBinding::sampledTexture(
                                  1, QRhiShaderResourceBinding::FragmentStage,
                                  texture_.get(), sampler_.get()),
                              QRhiShaderResourceBinding::sampledTexture(
                                  2, QRhiShaderResourceBinding::FragmentStage,
                                  baseTexture_.get(), sampler_.get())});
      if (!bindings_->create()) {
        updates->release();
        failed(cb, "gpu_shader_binding_failed");
        return;
      }
    }
    if (uploaded_ != pixels_) {
      updates->uploadTexture(
          texture_.get(),
          QRhiTextureUploadDescription({QRhiTextureUploadEntry(
              0, 0,
              QRhiTextureSubresourceUploadDescription(
                  pixels_->uploadData(),
                  static_cast<quint32>(pixels_->uploadBytes())))}));
      uploaded_ = pixels_;
    }
    if (baseUploaded_ != overview_) {
      updates->uploadTexture(baseTexture_.get(),
          QRhiTextureUploadDescription({QRhiTextureUploadEntry(0, 0,
              QRhiTextureSubresourceUploadDescription(overview_->uploadData(),
                  static_cast<quint32>(overview_->uploadBytes())))}));
      baseUploaded_ = overview_;
    }
    if (!pipeline_) {
      pipeline_.reset(rhi()->newGraphicsPipeline());
      pipeline_->setShaderStages(
          {{QRhiShaderStage::Vertex, shader(":/shaders/image.vert.qsb")},
           {QRhiShaderStage::Fragment, shader(":/shaders/image.frag.qsb")}});
      pipeline_->setShaderResourceBindings(bindings_.get());
      pipeline_->setRenderPassDescriptor(
          renderTarget()->renderPassDescriptor());
      pipeline_->setSampleCount(renderTarget()->sampleCount());
      if (!pipeline_->create()) {
        updates->release();
        failed(cb, "gpu_pipeline_creation_failed");
        return;
      }
    }
    std::array<float, 36> data{};
    const auto matrix = rhi()->clipSpaceCorrMatrix();
    std::memcpy(data.data(), matrix.constData(), 64);
    data[16] = static_cast<float>(rectangle_.x());
    data[17] = static_cast<float>(rectangle_.y());
    data[18] = static_cast<float>(rectangle_.width());
    data[19] = static_cast<float>(rectangle_.height());
    data[20] = static_cast<float>(size_.width());
    data[21] = static_cast<float>(size_.height());
    data[22] = display_["tiled"].toBool() ? 1.F : 0.F;
    data[23] = static_cast<float>(display_["channel"].toInt());
    data[24] = static_cast<float>(display_["exposure"].toDouble());
    data[25] = display_["colour"].toBool() ? 1.F : 0.F;
    data[26] = display_["srgb"].toBool() ? 1.F : 0.F;
    data[27] = static_cast<float>(display_["alpha"].toInt());
    data[28] =
        display_["composite"].toBool() && pixels_->mapping[3] >= 0 ? 1.F : 0.F;
    data[29] = static_cast<float>(display_["background"].toInt());
    data[30] = rectangle_.width() * renderTarget()->pixelSize().width() /
                       std::max(1., size_.width()) > baseDimensions.width()
                   ? 1.F : 0.F;
    data[34] = data[35] = 1.F;
    if (!pixels_->previewFull.isEmpty() && !pixels_->previewRegion.isEmpty()) {
      const auto &r = pixels_->previewRegion;
      data[32] = float(r.x()) / pixels_->previewFull.width();
      data[33] = float(r.y()) / pixels_->previewFull.height();
      data[34] = float(r.width()) / pixels_->previewFull.width();
      data[35] = float(r.height()) / pixels_->previewFull.height();
    }
    updates->updateDynamicBuffer(uniform_.get(), 0, 144, data.data());
    cb->beginPass(renderTarget(), QColor(34, 35, 38), {1, 0}, updates);
    cb->setGraphicsPipeline(pipeline_.get());
    cb->setViewport({0, 0,
                     static_cast<float>(renderTarget()->pixelSize().width()),
                     static_cast<float>(renderTarget()->pixelSize().height())});
    cb->setShaderResources();
    cb->draw(3);
    cb->endPass();
    report({});
  }

private:
  void release() {
    pipeline_.reset();
    bindings_.reset();
    texture_.reset();
    baseTexture_.reset();
    sampler_.reset();
    uniform_.reset();
    uploaded_.reset();
    baseUploaded_.reset();
    lastRenderPass_ = nullptr;
    lastSampleCount_ = 0;
  }
  void report(const QString &message) {
    if (status_ == message && reportedPixels_.lock() == pixels_)
      return;
    status_ = message;
    reportedPixels_ = pixels_;
    if (auto *application = QCoreApplication::instance())
      QMetaObject::invokeMethod(
          application,
          [view = view_, pixels = pixels_, message] {
            if (view)
              view->reportRenderError(message, pixels);
          },
          Qt::QueuedConnection);
  }
  void failed(QRhiCommandBuffer *cb, const QString &message) {
    release();
    cb->beginPass(renderTarget(), QColor(90, 30, 40), {1, 0});
    cb->endPass();
    report(message);
  }
  QPointer<ImageView> view_;
  QString status_;
  std::weak_ptr<const ImagePixels> reportedPixels_;
  QRhi *owner_{};
  std::shared_ptr<const ImagePixels> pixels_, uploaded_;
  std::shared_ptr<const ImagePixels> overview_, baseUploaded_;
  QVariantMap display_;
  QRectF rectangle_;
  QSizeF size_;
  std::unique_ptr<QRhiTexture> texture_;
  std::unique_ptr<QRhiTexture> baseTexture_;
  std::unique_ptr<QRhiBuffer> uniform_;
  std::unique_ptr<QRhiSampler> sampler_;
  std::unique_ptr<QRhiShaderResourceBindings> bindings_;
  std::unique_ptr<QRhiGraphicsPipeline> pipeline_;
  QRhiRenderPassDescriptor *lastRenderPass_{};
  int lastSampleCount_{};
};
} // namespace
ImageView::ImageView(QQuickItem *parent) : QQuickRhiItem(parent) {
  setAlphaBlending(false);
  previewTimer_.setSingleShot(true);
  previewTimer_.setInterval(100);
  connect(&previewTimer_, &QTimer::timeout, this, &ImageView::requestPreview);
  connect(this, &ImageView::viewChanged, this,
          [this] { previewTimer_.start(); });
}
void ImageView::requestPreview() {
  if (!previous_ || previous_->previewFull.isEmpty() || !session_ ||
      width() <= 0 || height() <= 0)
    return;
  if (session_->busy() || session_->refining()) {
    previewTimer_.start();
    return;
  }
  const auto r = imageRect();
  QRect region;
  if (session_->display().value("tiled").toBool())
    region = QRect(QPoint(), previous_->previewFull);
  else {
    const auto full = previous_->previewFull;
    const auto left =
        std::clamp(std::floor(-r.x() / zoom_), 0., double(full.width()));
    const auto top =
        std::clamp(std::floor(-r.y() / zoom_), 0., double(full.height()));
    const auto right = std::clamp(std::ceil((width() - r.x()) / zoom_) + 1, 0.,
                                  double(full.width()));
    const auto bottom = std::clamp(std::ceil((height() - r.y()) / zoom_) + 1,
                                   0., double(full.height()));
    if (right <= left || bottom <= top)
      return;
    region = QRect(int(left), int(top), int(right - left), int(bottom - top));
  }
  const auto dpr = window() ? window()->effectiveDevicePixelRatio() : 1.;
  auto target = QSize(int(width()*dpr),int(height()*dpr));
  // Spend spare preview pixels on a small surrounding border. Nearby pans
  // then move the existing GPU texture instead of starting another decode.
  const bool detail=region != QRect(QPoint(),previous_->previewFull);
  const auto physical=imagePreviewSize(previous_->source,region,target,detail);
  if (imagePreviewCovers(previous_->previewRegion,
                        QSize(int(previous_->source.data_window.width),int(previous_->source.data_window.height)),
                        region,physical))
    return;
  std::uint64_t bytesPerPixel=0;
  for (const auto &c:previous_->source.channels)
    bytesPerPixel+=formaview::imaging::preview_component(c.samples.scalar);
  const auto maxPixels=(detail ? 64ULL : 32ULL)*1024*1024/std::max<std::uint64_t>(bytesPerPixel,16);
  const auto factor=std::min({1.25,2048./physical.width(),2048./physical.height(),
      std::sqrt(double(maxPixels)/(double(physical.width())*physical.height()))});
  if (factor>1.02 && !session_->display().value("tiled").toBool()) {
    const auto extraX=int(region.width()*(factor-1)/2);
    const auto extraY=int(region.height()*(factor-1)/2);
    const auto padded=region.adjusted(-extraX,-extraY,extraX,extraY)
                          .intersected(QRect(QPoint(),previous_->previewFull));
    target=QSize(int(std::ceil(double(physical.width())*padded.width()/region.width())),
                 int(std::ceil(double(physical.height())*padded.height()/region.height())));
    region=padded;
  }
  session_->viewport(region,target);
}
void ImageView::setSession(ImageSession *s) {
  if (session_ == s)
    return;
  if (session_)
    disconnect(session_, nullptr, this, nullptr);
  session_ = s;
  if (s) {
    connect(s, &ImageSession::changed, this, &ImageView::refresh);
    connect(s, &ImageSession::displayChanged, this, &ImageView::refresh);
    connect(s, &QObject::destroyed, this, [this] {
      const QPointer<ImageView> self(this);
      // Qt emits QObject::destroyed before clearing QPointer guards; clear
      // session_ eagerly so slots invoked below never touch a dying session.
      session_.clear();
      previewTimer_.stop();
      previous_.reset();
      if (!renderError_.isEmpty()) {
        renderError_.clear();
        emit renderErrorChanged();
        if (!self)
          return;
      }
      emit sessionChanged();
      if (!self)
        return;
      update();
    });
  }
  const QPointer<ImageView> self(this);
  refresh();
  if (self)
    emit sessionChanged();
}
void ImageView::refresh() {
  const QPointer<ImageView> self(this);
  const auto next = session_ ? session_->pixels() : nullptr;
  const bool different = !next || !previous_ || next->path != previous_->path;
  const bool clearError = next != previous_ && !renderError_.isEmpty();
  previous_ = next;
  previewTimer_.start();
  if (different) {
    fit_ = true;
    actual_ = false;
  }
  if (clearError) {
    renderError_.clear();
    emit renderErrorChanged();
    if (!self)
      return;
  }
  if (fit_)
    fit();
  if (self)
    update();
}
void ImageView::fit() {
  fit_ = true;
  actual_ = false;
  pan_ = {};
  if (previous_) {
    const auto display =
        session_ && session_->display()["displayWindow"].toBool();
    const auto w = !previous_->previewFull.isEmpty()
                       ? (display ? previous_->previewDisplayWindow
                                  : previous_->logicalWindow())
                   : display ? previous_->source.display_window
                             : previous_->source.data_window;
    if (w.width > 0 && w.height > 0)
      zoom_ = std::max(.0001, std::min(width() / static_cast<double>(w.width),
                                       height() / static_cast<double>(w.height)) *
                                  .92);
  }
  update();
  emit viewChanged();
}
void ImageView::actual() {
  fit_ = false;
  actual_ = true;
  pan_ = {};
  zoom_ = 1. / (window() ? window()->effectiveDevicePixelRatio() : 1.);
  update();
  emit viewChanged();
}
void ImageView::alignWith(ImageView *other) {
  if (!other || other == this || !previous_)
    return;
  const QRectF source = other->imageRect();
  if (!std::isfinite(source.x()) || !std::isfinite(source.y()) ||
      !std::isfinite(source.width()) || !std::isfinite(source.height()) ||
      source.isEmpty())
    return;
  if (other->fitMode()) {
    fit();
    return;
  }
  const double otherZoom = other->zoom();
  if (!std::isfinite(otherZoom) || otherZoom <= 0)
    return;
  // Different image sizes share the same relative point at the viewport centre.
  const auto offset = other->boundingRect().center() - source.topLeft();
  const QPointF fraction(offset.x() / source.width(), offset.y() / source.height());
  const bool savedFit = fit_;
  const bool savedActual = actual_;
  const double savedZoom = zoom_;
  fit_ = false;
  actual_ = other->actual_;
  zoom_ = otherZoom;
  const auto target = imageRect();
  if (!std::isfinite(target.x()) || !std::isfinite(target.y()) ||
      !std::isfinite(target.width()) || !std::isfinite(target.height()) ||
      target.isEmpty()) {
    fit_ = savedFit;
    actual_ = savedActual;
    zoom_ = savedZoom;
    return;
  }
  const QPointF anchor(target.left() + fraction.x() * target.width(),
                       target.top() + fraction.y() * target.height());
  const QPointF nextPan = pan_ + boundingRect().center() - anchor;
  if (!std::isfinite(nextPan.x()) || !std::isfinite(nextPan.y())) {
    fit_ = savedFit;
    actual_ = savedActual;
    zoom_ = savedZoom;
    return;
  }
  pan_ = nextPan;
  update();
  emit viewChanged();
}
void ImageView::setZoom(double z) {
  if (!std::isfinite(z))
    return;
  fit_ = false;
  actual_ = false;
  zoom_ = std::clamp(z, .0001, 256.);
  update();
  emit viewChanged();
}
void ImageView::setPan(QPointF p) {
  if (!std::isfinite(p.x()) || !std::isfinite(p.y()))
    return;
  fit_ = false;
  pan_ = p;
  update();
  emit viewChanged();
}
void ImageView::zoomAt(double factor, double x, double y) {
  if (!std::isfinite(factor) || factor <= 0 ||
      !std::isfinite(x) || !std::isfinite(y))
    return;
  const QPointer<ImageView> self(this);
  const auto old = zoom_;
  setZoom(zoom_ * factor);
  if (!self)
    return;
  const QPointF centre(width() / 2, height() / 2), cursor(x, y);
  const QPointF nextPan = cursor - centre - (cursor - centre - pan_) * (zoom_ / old);
  if (std::isfinite(nextPan.x()) && std::isfinite(nextPan.y()))
    pan_ = nextPan;
  update();
  emit viewChanged();
}
QRectF ImageView::imageRect() const {
  if (!previous_)
    return {};
  const auto data = previous_->logicalWindow();
  const auto useDisplay =
      session_ && session_->display()["displayWindow"].toBool();
  const auto w = !previous_->previewFull.isEmpty()
                     ? (useDisplay ? previous_->previewDisplayWindow : data)
                 : useDisplay ? previous_->source.display_window
                              : data;
  const auto x = (static_cast<double>(data.x) - static_cast<double>(w.x) -
                  static_cast<double>(w.width) / 2) *
                 zoom_;
  const auto y = (static_cast<double>(data.y) - static_cast<double>(w.y) -
                  static_cast<double>(w.height) / 2) *
                 zoom_;
  return {width() / 2 + pan_.x() + x, height() / 2 + pan_.y() + y,
          static_cast<double>(data.width) * zoom_,
          static_cast<double>(data.height) * zoom_};
}
bool ImageView::pick(double x, double y) {
  // The sample and its lock share a session lifetime. Hover events from a
  // replacement pane or a window resize cannot overwrite a pinned sample.
  if (session_ && session_->sampleLocked())
    return false;
  return pickAt(x, y, false);
}
bool ImageView::pinAt(double x, double y) { return pickAt(x, y, true); }
bool ImageView::pickAt(double x, double y, bool pin) {
  if (!previous_ || !session_ || session_->busy() ||
      !session_->error().isEmpty() || !std::isfinite(x) || !std::isfinite(y) ||
      !std::isfinite(zoom_) || zoom_ <= 0 || x < 0 || y < 0 || x >= width() ||
      y >= height())
    return false;
  const auto r = imageRect();
  const auto w = previous_->logicalWindow();
  if (w.width == 0 || w.height == 0)
    return false;
  auto px = (x - r.x()) / zoom_, py = (y - r.y()) / zoom_;
  int tx = 0, ty = 0;
  if (session_->display()["tiled"].toBool()) {
    tx = static_cast<int>(std::floor(px / static_cast<double>(w.width)));
    ty = static_cast<int>(std::floor(py / static_cast<double>(w.height)));
    px -= tx * static_cast<double>(w.width);
    py -= ty * static_cast<double>(w.height);
  }
  // Leaving the image is not a new sample. Keep the last valid readout;
  // session loading/clearing still invalidates samples from the old image.
  if (px < 0 || py < 0 || px >= static_cast<double>(w.width) ||
      py >= static_cast<double>(w.height))
    return false;
  const QPointer<ImageView> self(this);
  const QPointer<ImageSession> session = session_;
  session->sample(std::floor(px) + static_cast<double>(w.x),
                  std::floor(py) + static_cast<double>(w.y), tx, ty);
  if (!self || !session)
    return false;
  if (pin) {
    session->setSamplePinned(true);
    if (!self || !session)
      return false;
  }
  return session->pixel().value("valid").toBool();
}
void ImageView::geometryChange(const QRectF &now, const QRectF &old) {
  QQuickRhiItem::geometryChange(now, old);
  if (fit_)
    fit();
}
QQuickRhiItemRenderer *ImageView::createRenderer() { return new ImageRenderer; }
double ImageView::pixelScale() const {
  return zoom_ * (window() ? window()->effectiveDevicePixelRatio() : 1.);
}
void ImageView::itemChange(ItemChange change, const ItemChangeData &data) {
  QQuickRhiItem::itemChange(change, data);
  if (change == ItemDevicePixelRatioHasChanged || change == ItemSceneChange) {
    if (actual_)
      zoom_ = 1. / (window() ? window()->effectiveDevicePixelRatio() : 1.);
    update();
    emit viewChanged();
  }
}
void ImageView::reportRenderError(
    const QString &message, const std::shared_ptr<const ImagePixels> &pixels) {
  if (pixels != previous_ || renderError_ == message)
    return;
  renderError_ = message;
  emit renderErrorChanged();
}
