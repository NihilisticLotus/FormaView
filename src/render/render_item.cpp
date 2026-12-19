#include "formaview/render_item.hpp"
#include <QFile>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <limits>
#include <d3d11.h>
#include <dxgi1_4.h>
#include <list>
#include <QDebug>
#include <rhi/qrhi.h>
#include <rhi/qrhi_platform.h>
#include <wrl/client.h>

namespace formaview::render {
namespace {
using Clock = std::chrono::steady_clock;
// Params block: matrix, options (80 bytes, preview) + display, skinOptions, skinMode.
constexpr quint32 uniformBytes = renderer_uniform_bytes;
double elapsed(Clock::time_point t) {
  return std::chrono::duration<double, std::milli>(Clock::now() - t).count();
}
QShader shader(const char *name) {
  QFile file(QString::fromLatin1(name));
  if (!file.open(QIODevice::ReadOnly)) {
    if(QString::fromLatin1(name).contains("/skin"))return {};
    qFatal("Shader unavailable");
  }
  auto s = QShader::fromSerialized(file.readAll());
  if (!s.isValid() && !QString::fromLatin1(name).contains("/skin"))
    qFatal("Invalid shader");
  return s;
}
std::uint64_t gpu_usage(QRhi *rhi) {
  if (!rhi || rhi->backend() != QRhi::D3D11)
    return 0;
  const auto *handles =
      static_cast<const QRhiD3D11NativeHandles *>(rhi->nativeHandles());
  if (!handles || !handles->dev)
    return 0;
  Microsoft::WRL::ComPtr<IDXGIDevice> device;
  Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
  Microsoft::WRL::ComPtr<IDXGIAdapter3> adapter3;
  if (FAILED(static_cast<ID3D11Device *>(handles->dev)
                 ->QueryInterface(IID_PPV_ARGS(&device))) ||
      FAILED(device->GetAdapter(&adapter)) || FAILED(adapter.As(&adapter3)))
    return 0;
  DXGI_QUERY_VIDEO_MEMORY_INFO info{};
  if (FAILED(adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL,
                                            &info)))
    return 0;
  return info.CurrentUsage;
}
class Renderer final : public QQuickRhiItemRenderer {
public:
  ~Renderer() override {
    if (readbackState) {
      readbackState->alive = false;
      readbackState->callback = {};
      readbackState.reset();
    }
    residentCache.clear();
    floorPipeline.reset(); guidePipeline.reset();
    selectionPipeline.reset();
    guideVertices.reset();
    deformationBuffer.reset();
    retiredBuffers.clear();
    extraTextures.clear();
    pipeline.reset();
    blendedPipeline.reset();
    uvBackgroundPipeline.reset();
    guideBindings.reset();
    bindings.reset();
    texture.reset();
    sampler.reset();
    vertices.reset();
    uniform.reset();
    skinRanges.reset();
    morphRanges.reset();
    influenceTexture.reset();
    paletteTexture.reset();
    morphTexture.reset();
    skinSampler.reset();
    if (observe)
      observe({0, 0, 0, 0, owner && !owner->isDeviceLost() ? gpu_usage(owner) : 0, true});
  }
  void synchronize(QQuickRhiItem *item) override {
    const auto *source = static_cast<Item *>(item);
    payload = source->frame;
    data = payload && payload->streamGeometry ? payload->streamGeometry
        : payload && payload->geometry ? payload->geometry : payload;
    skinFailure = source->skinFailure;
    frameFailure = source->frameFailure;
    const auto &failureKey = payload && payload->streamGeometry ? payload : data;
    if (failedFrame.lock() != failureKey || (failureKey && failedRevision != failureKey->revision))
      frameFailed = false;
    frameSubmitted = source->frameSubmitted;
    viewMatrix = source->useViewMatrix
                     ? source->viewMatrix
                     : (payload ? payload->matrix : QMatrix4x4{});
    sceneBackground = source->sceneBackground;
    studioView = source->useViewMatrix && data && !data->uv && !source->skinProbe;
    showGrid = source->showGrid;
    showAxes = source->showAxes;
    requestedWireframe = source->wireframe;
    requestedShading = source->shadingMode;
    skinProbe=source->skinProbe;
    observe = source->observe;
    if (!requested && source->readback) {
      readback = source->readback;
      requested = true;
    }
  }
  void initialize(QRhiCommandBuffer *) override {
    if (owner != rhi()) {
      retiredBuffers.clear();
      deformationBuffer.reset(); deformationBytes=0; deformationFrame.reset();
      if (!readbackCompleted) {
        if (readbackState) {
          readbackState->alive = false;
          readbackState->callback = {};
          readbackState.reset();
        }
        readback_started = false;
        readbackPasses = 0;
      }
      residentCache.clear();
      floorPipeline.reset(); guidePipeline.reset();
      selectionPipeline.reset();
      guideVertices.reset();
      uploadedFrame.reset();
      activeBytes = 0;
      extraTextures.clear();
      pipeline.reset();
      blendedPipeline.reset();
      uvBackgroundPipeline.reset();
      guideBindings.reset();
    bindings.reset();
      texture.reset();
      sampler.reset();
      vertices.reset();
      uniform.reset();
      skinSource.reset(); skinRanges.reset(); morphRanges.reset(); influenceTexture.reset(); paletteTexture.reset(); morphTexture.reset(); skinSampler.reset();
      skinBytes=0; skinFailed=false; poseRevision=~std::uint64_t{}; guidePoseRevision=~std::uint64_t{};
      lastRenderPass = nullptr; lastSampleCount = 0;
      owner = rhi();
      revision = ~std::uint64_t{};
    }
    if (!uniform) {
      uniform.reset(
          rhi()->newBuffer(QRhiBuffer::Dynamic, QRhiBuffer::UniformBuffer, uniformBytes));
      if (!uniform->create()) {
        uniform.reset();
        rejectFrame(nullptr, nullptr, "Uniform allocation failed");
      }
    }
  }
  void render(QRhiCommandBuffer *cb) override {
    if (!rhi() || rhi()->isDeviceLost())
      return;
    if (!frameFailed && owner != rhi()) initialize(nullptr);
    if (frameFailed) {
      cb->beginPass(renderTarget(), sceneBackground, {1, 0}); cb->endPass();
      return;
    }
    if (auto *rt = renderTarget()) {
      const int sc = rt->sampleCount();
      auto *rp = rt->renderPassDescriptor();
      if (lastRenderPass != rp || lastSampleCount != sc) {
        if (lastRenderPass != nullptr || lastSampleCount != 0) {
          residentCache.clear();
          floorPipeline.reset(); guidePipeline.reset();
          selectionPipeline.reset();
          pipeline.reset();
          blendedPipeline.reset();
          uvBackgroundPipeline.reset();
        }
        lastRenderPass = rp;
        lastSampleCount = sc;
      }
    }
    // The previous frame has been submitted: buffers replaced during it can go now.
    retiredBuffers.clear();
    if (!data || data->vertices.empty()) {
      deformationBuffer.reset(); deformationBytes=0; deformationFrame.reset();
      residentCache.clear();
      floorPipeline.reset(); guidePipeline.reset();
      selectionPipeline.reset();
      guideVertices.reset();
      uploadedFrame.reset();
      activeBytes = 0;
      pipeline.reset();
      blendedPipeline.reset();
      uvBackgroundPipeline.reset();
      guideBindings.reset();
    bindings.reset();
      texture.reset();
      sampler.reset();
      vertices.reset();
      extraTextures.clear();
      skinSource.reset(); skinRanges.reset(); morphRanges.reset(); influenceTexture.reset(); paletteTexture.reset(); morphTexture.reset(); skinSampler.reset(); skinBytes=0;
      revision = ~std::uint64_t{};
      cb->beginPass(renderTarget(), sceneBackground, {1, 0});
      cb->endPass();
      if (observe)
        observe({0, 0, 0, uniform ? std::uint64_t{uniformBytes} : 0ULL, gpu_usage(rhi()), false});
      if (readback && !readbackCompleted) {
        readbackCompleted = true;
        readback({}, {});
      }
      return;
    }
    if (skinSource != data->skin) {
      residentCache.clear();
      pipeline.reset(); blendedPipeline.reset(); floorPipeline.reset(); guidePipeline.reset(); selectionPipeline.reset(); uvBackgroundPipeline.reset();
      guideBindings.reset();
    bindings.reset(); guideBindings.reset(); extraTextures.clear(); texture.reset(); vertices.reset(); guideVertices.reset();
      skinRanges.reset(); morphRanges.reset(); influenceTexture.reset(); paletteTexture.reset(); morphTexture.reset(); skinSampler.reset();
      skinSource=data->skin; uploadedFrame.reset(); activeBytes=0; revision=~std::uint64_t{};
      poseRevision=~std::uint64_t{}; guidePoseRevision=~std::uint64_t{}; skinFailed=false;
    }
    const auto start = Clock::now();
    std::uint64_t uploadedBytes = 0;
    bool residentHit = false;
    auto *updates = rhi()->nextResourceUpdateBatch();
    if (data->vertices.size() > vertex_upload_budget / sizeof(Vertex)) {
      rejectFrame(cb, updates, "Render upload budget/shape rejected"); return;
    }
    if (skinSource && !prepareSkin(updates, uploadedBytes)) {
      updates->release();
      cb->beginPass(renderTarget(), sceneBackground, {1,0}); cb->endPass();
      return;
    }
    if (uploadedFrame.lock() != data || data->revision != revision) {
      {
        std::erase_if(residentCache,
                      [](const auto &entry) { return entry.source.expired(); });
        const auto found = std::find_if(
            residentCache.begin(), residentCache.end(), [&](const auto &entry) {
              return entry.source.lock() == data &&
                     entry.revision == data->revision;
            });
        Resident restored;
        if (found != residentCache.end()) {
          restored = std::move(*found);
          residentCache.erase(found);
          residentHit = true;
        }
        saveActive();
        if (residentHit)
          restore(std::move(restored));
      }
    }
    const bool wire = requestedWireframe && !data->lines && !data->uv;
    const bool streaming = bool(payload->streamGeometry);
    if (lineMode != data->lines || wireMode != wire || pipelineProbe!=skinProbe ||
        streamMode != streaming) {
      if (streamMode != streaming) uploadedFrame.reset();
      floorPipeline.reset(); guidePipeline.reset();selectionPipeline.reset();pipelineProbe=skinProbe;
      pipeline.reset();
      blendedPipeline.reset();
      uvBackgroundPipeline.reset();
      lineMode = data->lines;
      wireMode = wire;
      streamMode = streaming;
      deformationFrame.reset();
      if (!streaming) { deformationBuffer.reset(); deformationBytes=0; }
    }
    if (uploadedFrame.lock() != data || data->revision != revision) {
      const auto bytes = data->vertices.size() * (streaming ? sizeof(StaticVertex) : sizeof(Vertex));
      uploadedBytes += bytes + data->rgba.size() * sizeof(float);
      if (data->vertices.size() > vertex_upload_budget / sizeof(Vertex) || data->width <= 0 ||
          data->height <= 0 ||
          data->rgba.size() !=
              static_cast<std::size_t>(data->width) *
                  static_cast<std::size_t>(data->height) * 4 ||
          data->rgba.size() > 128ULL * 1024 * 1024) {
        rejectFrame(cb, updates, "Render upload budget/shape rejected"); return;
      }
      if (!vertices || vertices->size() != bytes) {
        vertices.reset(rhi()->newBuffer(skinSource?QRhiBuffer::Immutable:QRhiBuffer::Dynamic,
                                        QRhiBuffer::VertexBuffer,
                                        static_cast<quint32>(bytes)));
        if (!vertices->create()) {
          if(skinSource){failSkin(cb, updates, "Vertex allocation failed");return;}
          rejectFrame(cb, updates, "Vertex allocation failed"); return;
          }
      }
      if (streaming) {
        std::vector<StaticVertex> attributes;
        attributes.reserve(data->vertices.size());
        for (const auto &v:data->vertices)
          attributes.push_back({v.u,v.v,v.weight,v.r,v.g,v.b,v.alpha,v.alphaMode,v.alphaCutoff,v.cr,v.cg,v.cb,v.hasUV});
        updates->updateDynamicBuffer(vertices.get(),0,static_cast<quint32>(bytes),attributes.data());
      }
      else if(skinSource)updates->uploadStaticBuffer(vertices.get(),data->vertices.data());
      else updates->updateDynamicBuffer(vertices.get(), 0,static_cast<quint32>(bytes),data->vertices.data());
      if (data->guides.empty()) {
        floorPipeline.reset(); guidePipeline.reset();
        selectionPipeline.reset();
        guideVertices.reset();
      } else {
        const auto guideBytes = data->guides.size() * sizeof(Vertex);
        if (guideBytes > 1024 * 1024 ||
            data->gridVertices +
                    static_cast<std::uint64_t>(data->selectionVertices) + data->directionVertices >
                data->guides.size() ||
            data->directionVertices % 2 || data->selectionVertices % 2 || data->gridVertices % 2 ||
            data->guides.size() % 2) {
          rejectFrame(cb, updates, "Invalid model guide geometry"); return;
        }
        if (!guideVertices || guideVertices->size() != guideBytes) {
          if (guideVertices) retiredBuffers.push_back(std::move(guideVertices));
          guideVertices.reset(
              rhi()->newBuffer(QRhiBuffer::Dynamic, QRhiBuffer::VertexBuffer,
                               static_cast<quint32>(guideBytes)));
          if (!guideVertices->create()) {
            if(skinSource){failSkin(cb, updates, "Guide allocation failed");return;}
            rejectFrame(cb, updates, "Guide allocation failed"); return;
            }
        }
        updates->updateDynamicBuffer(guideVertices.get(), 0,
                                     static_cast<quint32>(guideBytes),
                                     data->guides.data());
        uploadedBytes += guideBytes;
      }
      const QSize size(data->width, data->height);
      if (!texture || texture->pixelSize() != size) {
        floorPipeline.reset(); guidePipeline.reset();
        selectionPipeline.reset();
        pipeline.reset();
        blendedPipeline.reset();
        uvBackgroundPipeline.reset();
        guideBindings.reset();
    bindings.reset();
        texture.reset(rhi()->newTexture(QRhiTexture::RGBA32F, size));
        if (!texture->create()) {
          if(skinSource){failSkin(cb, updates, "Float texture unavailable");return;}
          rejectFrame(cb, updates, "Float texture unavailable"); return;
          }
        if (!sampler) {
          sampler.reset(rhi()->newSampler(
              QRhiSampler::Nearest, QRhiSampler::Nearest, QRhiSampler::None,
              QRhiSampler::Repeat, QRhiSampler::Repeat));
          if (!sampler->create()) {
            if(skinSource){failSkin(cb, updates, "Sampler failed");return;}
            rejectFrame(cb, updates, "Sampler failed"); return;
            }
        }
        bindings.reset(rhi()->newShaderResourceBindings());
        configureBindings(bindings.get(), texture.get(), sampler.get());
        if (!bindings->create()) {
          if(skinSource){failSkin(cb, updates, "Bindings failed");return;}
          rejectFrame(cb, updates, "Bindings failed"); return;
          }
      }
      QRhiTextureSubresourceUploadDescription upload(
          data->rgba.data(),
          static_cast<quint32>(data->rgba.size() * sizeof(float)));
      updates->uploadTexture(
          texture.get(),
          QRhiTextureUploadDescription({QRhiTextureUploadEntry(0, 0, upload)}));
      const bool reuseTextures = extraTextures.size() == data->textures.size() &&
          std::equal(extraTextures.begin(), extraTextures.end(), data->textures.begin(),
                     [](const auto &gpu, const auto &cpu) { return gpu->source == cpu; });
      if (!reuseTextures) {
        extraTextures.clear();
        const int maxTextureSize = rhi()->resourceLimit(QRhi::TextureSizeMax);
        constexpr std::uint64_t maxExtraBytes = 2048ULL * 1024 * 1024;
        std::uint64_t totalExtraBytes = 0;
        for (const auto &src : data->textures) {
          if (!src || src->width <= 0 || src->height <= 0 ||
              maxTextureSize <= 0 || src->width > maxTextureSize ||
              src->height > maxTextureSize ||
              src->rgba.size() != static_cast<std::size_t>(src->width) *
                                      static_cast<std::size_t>(src->height) * 4 ||
              src->rgba.size() > std::numeric_limits<quint32>::max() / sizeof(float)) {
            rejectFrame(cb, updates, "Model texture shape rejected"); return;
          }
          const auto texBytes = static_cast<std::uint64_t>(src->rgba.size()) * sizeof(float);
          if (texBytes > maxExtraBytes - totalExtraBytes) {
            rejectFrame(cb, updates, "Model texture budget rejected"); return;
          }
          totalExtraBytes += texBytes;
          uploadedBytes += texBytes;
          auto extra = std::make_unique<ExtraTexture>();
          extra->source = src;
          extra->texture.reset(rhi()->newTexture(
              QRhiTexture::RGBA32F, {src->width, src->height}, 1,
              src->mipmaps
                  ? QRhiTexture::MipMapped | QRhiTexture::UsedWithGenerateMips
                  : QRhiTexture::Flags{}));
          if (!extra->texture->create()) {
            if(skinSource){failSkin(cb, updates, "Model texture allocation failed");return;}
            rejectFrame(cb, updates, "Model texture allocation failed"); return;
            }
          const auto wrap = [](int mode) {
            return mode == 1   ? QRhiSampler::ClampToEdge
                   : mode == 2 ? QRhiSampler::Mirror
                               : QRhiSampler::Repeat;
          };
          extra->sampler.reset(rhi()->newSampler(
              src->linearMag ? QRhiSampler::Linear : QRhiSampler::Nearest,
              src->linearMin ? QRhiSampler::Linear : QRhiSampler::Nearest,
              src->mipmaps
                  ? (src->linearMip ? QRhiSampler::Linear : QRhiSampler::Nearest)
                  : QRhiSampler::None,
              wrap(src->wrapU), wrap(src->wrapV)));
          if (!extra->sampler->create()) {
            if(skinSource){failSkin(cb, updates, "Model sampler allocation failed");return;}
            rejectFrame(cb, updates, "Model sampler allocation failed"); return;
            }
          extra->bindings.reset(rhi()->newShaderResourceBindings());
          configureBindings(extra->bindings.get(), extra->texture.get(), extra->sampler.get());
          if (!extra->bindings->create()) {
            if(skinSource){failSkin(cb, updates, "Model texture bindings failed");return;}
            rejectFrame(cb, updates, "Model texture bindings failed"); return;
            }
          QRhiTextureSubresourceUploadDescription pixels(
              src->rgba.data(),
              static_cast<quint32>(src->rgba.size() * sizeof(float)));
          updates->uploadTexture(extra->texture.get(),
                                 QRhiTextureUploadDescription(
                                     {QRhiTextureUploadEntry(0, 0, pixels)}));
          if (src->mipmaps)
            updates->generateMips(extra->texture.get());
          extraTextures.push_back(std::move(extra));
        }
      }
      revision = data->revision;
      uploadedFrame = data;
      activeBytes = bytes + data->rgba.size() * sizeof(float) +
                    data->guides.size() * sizeof(Vertex);
      for (const auto &src : data->textures) {
        auto w = src->width, h = src->height;
        do {
          activeBytes += static_cast<std::uint64_t>(w) * h * 16;
          if (!src->mipmaps || (w == 1 && h == 1))
            break;
          w = std::max(w / 2, 1);
          h = std::max(h / 2, 1);
        } while (true);
      }
    }
    if (streaming) {
      const auto bytes=payload->deformation.size()*sizeof(DeformedVertex);
      if (skinSource || payload->deformation.size()!=data->vertices.size() ||
          bytes>vertex_upload_budget) {
        rejectFrame(cb,updates,"ABC deformation shape/budget rejected"); return;
      }
      if (deformationFrame.lock()!=payload) {
        if (!deformationBuffer || deformationBuffer->size()!=bytes) {
          if(deformationBuffer) retiredBuffers.push_back(std::move(deformationBuffer));
          deformationBuffer.reset(rhi()->newBuffer(QRhiBuffer::Dynamic,QRhiBuffer::VertexBuffer,static_cast<quint32>(bytes)));
          if(!deformationBuffer->create()) {
            rejectFrame(cb,updates,"ABC deformation allocation failed"); return;
          }
        }
        updates->updateDynamicBuffer(deformationBuffer.get(),0,static_cast<quint32>(bytes),payload->deformation.data());
        uploadedBytes+=bytes; deformationBytes=bytes; deformationFrame=payload;
      }
    }
    if (skinSource && payload->selectionVertices && payload->revision!=guidePoseRevision) {
      constexpr std::size_t maxAnimatedGuideBytes = 16ULL * 1024 * 1024;
      if (payload->guides.empty() ||
          payload->guides.size() > maxAnimatedGuideBytes / sizeof(Vertex) ||
          payload->gridVertices +
                  static_cast<std::uint64_t>(payload->selectionVertices) +
                  payload->directionVertices >
              payload->guides.size() ||
          payload->directionVertices % 2 || payload->selectionVertices % 2 ||
          payload->gridVertices % 2 || payload->guides.size() % 2) {
        failSkin(cb, updates, "Invalid GPU animated guide geometry");
        return;
      }
      const auto bytes=payload->guides.size()*sizeof(Vertex);
      if (!guideVertices || guideVertices->size()!=bytes) {
        // The static block above may already have queued an update on this buffer in the same batch.
        if (guideVertices) retiredBuffers.push_back(std::move(guideVertices));
        guideVertices.reset(rhi()->newBuffer(QRhiBuffer::Dynamic,QRhiBuffer::VertexBuffer,static_cast<quint32>(bytes)));
        if(!guideVertices->create()){failSkin(cb, updates, "GPU animated guides allocation failed");return;}
      }
      updates->updateDynamicBuffer(guideVertices.get(),0,static_cast<quint32>(bytes),payload->guides.data());uploadedBytes+=bytes;
      guidePoseRevision=payload->revision;
    }
    if (guideVertices && !guideBindings) {
      guideBindings.reset(rhi()->newShaderResourceBindings());
      using B=QRhiShaderResourceBinding;
      guideBindings->setBindings({B::uniformBuffer(0,B::VertexStage|B::FragmentStage,uniform.get()),B::sampledTexture(1,B::FragmentStage,texture.get(),sampler.get())});
      if(!guideBindings->create()){if(skinSource){failSkin(cb, updates, "Guide bindings failed");return;}rejectFrame(cb, updates, "Guide bindings failed");return;}
    }
    trimResidents();
    if (!pipeline) {
      pipeline.reset(rhi()->newGraphicsPipeline());
      pipeline->setShaderStages(
          {{QRhiShaderStage::Vertex, shader(skinSource ? ":/shaders/skin.vert.qsb" : ":/shaders/preview.vert.qsb")},
           {QRhiShaderStage::Fragment, shader(skinProbe ? ":/shaders/skin_probe.frag.qsb" : ":/shaders/preview.frag.qsb")}});
      QRhiVertexInputLayout layout;
      layout.setBindings({QRhiVertexInputBinding(sizeof(Vertex))});
      layout.setAttributes(
          {QRhiVertexInputAttribute(0, 0, QRhiVertexInputAttribute::Float3, 0),
           QRhiVertexInputAttribute(0, 1, QRhiVertexInputAttribute::Float2, 12),
           QRhiVertexInputAttribute(0, 2, QRhiVertexInputAttribute::Float, 20),
           QRhiVertexInputAttribute(0, 3, QRhiVertexInputAttribute::Float3, 24),
           QRhiVertexInputAttribute(0, 4, QRhiVertexInputAttribute::Float3, 36),
           QRhiVertexInputAttribute(0, 5, QRhiVertexInputAttribute::Float3,
                                    48),
           QRhiVertexInputAttribute(0, 8, QRhiVertexInputAttribute::Float4, 60)});
      guideLayout=layout;
      if (streaming) {
        layout.setBindings({QRhiVertexInputBinding(sizeof(StaticVertex)),QRhiVertexInputBinding(sizeof(DeformedVertex))});
        layout.setAttributes({
            {1,0,QRhiVertexInputAttribute::Float3,0}, {0,1,QRhiVertexInputAttribute::Float2,0},
            {0,2,QRhiVertexInputAttribute::Float,8}, {1,3,QRhiVertexInputAttribute::Float3,12},
            {0,4,QRhiVertexInputAttribute::Float3,12}, {0,5,QRhiVertexInputAttribute::Float3,24},
            {0,8,QRhiVertexInputAttribute::Float4,36}});
      }
      if (skinSource) {
        layout.setBindings({QRhiVertexInputBinding(sizeof(Vertex)), QRhiVertexInputBinding(8), QRhiVertexInputBinding(8)});
        layout.setAttributes({
          {0,0,QRhiVertexInputAttribute::Float3,0}, {0,1,QRhiVertexInputAttribute::Float2,12},
          {0,2,QRhiVertexInputAttribute::Float,20}, {0,3,QRhiVertexInputAttribute::Float3,24},
          {0,4,QRhiVertexInputAttribute::Float3,36}, {0,5,QRhiVertexInputAttribute::Float3,48},
          {1,6,QRhiVertexInputAttribute::UInt2,0}, {2,7,QRhiVertexInputAttribute::UInt2,0},
          {0,8,QRhiVertexInputAttribute::Float4,60}});
      }
      pipeline->setVertexInputLayout(layout);
      pipeline->setShaderResourceBindings(bindings.get());
      pipeline->setRenderPassDescriptor(renderTarget()->renderPassDescriptor());
      pipeline->setSampleCount(renderTarget()->sampleCount());
      pipeline->setDepthTest(true);
      pipeline->setDepthWrite(true);
      pipeline->setTopology(skinProbe ? QRhiGraphicsPipeline::Points : lineMode ? QRhiGraphicsPipeline::Lines
                                     : QRhiGraphicsPipeline::Triangles);
      pipeline->setPolygonMode(wireMode ? QRhiGraphicsPipeline::Line : QRhiGraphicsPipeline::Fill);
      if (!pipeline->create()) {
        if(skinSource){failSkin(cb, updates, "Pipeline failed");return;}
        rejectFrame(cb, updates, "Pipeline failed"); return;
        }
    }
    if (data->backgroundVertices && !uvBackgroundPipeline) {
      uvBackgroundPipeline.reset(rhi()->newGraphicsPipeline());
      uvBackgroundPipeline->setShaderStages(
          {{QRhiShaderStage::Vertex, shader(skinSource ? ":/shaders/skin.vert.qsb" : ":/shaders/preview.vert.qsb")},
           {QRhiShaderStage::Fragment, shader(skinProbe ? ":/shaders/skin_probe.frag.qsb" : ":/shaders/preview.frag.qsb")}});
      uvBackgroundPipeline->setVertexInputLayout(pipeline->vertexInputLayout());
      uvBackgroundPipeline->setShaderResourceBindings(bindings.get());
      uvBackgroundPipeline->setRenderPassDescriptor(
          renderTarget()->renderPassDescriptor());
      uvBackgroundPipeline->setSampleCount(renderTarget()->sampleCount());
      uvBackgroundPipeline->setDepthTest(true);
      uvBackgroundPipeline->setDepthWrite(true);
      uvBackgroundPipeline->setTopology(QRhiGraphicsPipeline::Triangles);
      if (!uvBackgroundPipeline->create()) {
        if(skinSource){failSkin(cb, updates, "UV background pipeline failed");return;}
        rejectFrame(cb, updates, "UV background pipeline failed"); return;
        }
    }
    const bool showFloor = studioView && guideVertices && data->gridVertices >= 6;
    if (showFloor && !floorPipeline) {
      floorPipeline.reset(rhi()->newGraphicsPipeline());
      floorPipeline->setShaderStages({
          {QRhiShaderStage::Vertex, shader(":/shaders/floor.vert.qsb")},
          {QRhiShaderStage::Fragment, shader(":/shaders/floor.frag.qsb")}});
      QRhiVertexInputLayout layout;
      layout.setBindings({QRhiVertexInputBinding(sizeof(Vertex))});
      layout.setAttributes({QRhiVertexInputAttribute(0, 0, QRhiVertexInputAttribute::Float3, 0)});
      floorPipeline->setVertexInputLayout(layout);
      floorPipeline->setShaderResourceBindings(guideBindings.get());
      floorPipeline->setRenderPassDescriptor(renderTarget()->renderPassDescriptor());
      floorPipeline->setSampleCount(renderTarget()->sampleCount());
      QRhiGraphicsPipeline::TargetBlend blend;
      blend.enable = true;
      blend.srcColor = QRhiGraphicsPipeline::SrcAlpha;
      blend.dstColor = QRhiGraphicsPipeline::OneMinusSrcAlpha;
      floorPipeline->setTargetBlends({blend});
      if (!floorPipeline->create()) {
        rejectFrame(cb, updates, "Model floor pipeline failed"); return;
      }
    }
    if (guideVertices && !guidePipeline) {
      guidePipeline.reset(rhi()->newGraphicsPipeline());
      guidePipeline->setShaderStages(
          {{QRhiShaderStage::Vertex, shader(":/shaders/preview.vert.qsb")},
           {QRhiShaderStage::Fragment, shader(skinProbe ? ":/shaders/skin_probe.frag.qsb" : ":/shaders/preview.frag.qsb")}});
      guidePipeline->setVertexInputLayout(guideLayout);
      guidePipeline->setShaderResourceBindings(guideBindings.get());
      guidePipeline->setRenderPassDescriptor(
          renderTarget()->renderPassDescriptor());
      guidePipeline->setSampleCount(renderTarget()->sampleCount());
      guidePipeline->setDepthTest(true);
      guidePipeline->setDepthWrite(false);
      guidePipeline->setTopology(QRhiGraphicsPipeline::Lines);
      if (!guidePipeline->create()) {
        if(skinSource){failSkin(cb, updates, "Guide pipeline failed");return;}
        rejectFrame(cb, updates, "Guide pipeline failed"); return;
        }
    }
    if (guideVertices && payload->selectionVertices && !selectionPipeline) {
      selectionPipeline.reset(rhi()->newGraphicsPipeline());
      selectionPipeline->setShaderStages(
          {{QRhiShaderStage::Vertex, shader(":/shaders/preview.vert.qsb")},
           {QRhiShaderStage::Fragment, shader(skinProbe ? ":/shaders/skin_probe.frag.qsb" : ":/shaders/preview.frag.qsb")}});
      selectionPipeline->setVertexInputLayout(guideLayout);
      selectionPipeline->setShaderResourceBindings(guideBindings.get());
      selectionPipeline->setRenderPassDescriptor(
          renderTarget()->renderPassDescriptor());
      selectionPipeline->setSampleCount(renderTarget()->sampleCount());
      selectionPipeline->setDepthTest(false);
      selectionPipeline->setDepthWrite(false);
      selectionPipeline->setTopology(QRhiGraphicsPipeline::Lines);
      if (!selectionPipeline->create()) {
        if(skinSource){failSkin(cb, updates, "Skeleton selection pipeline failed");return;}
        rejectFrame(cb, updates, "Skeleton selection pipeline failed"); return;
        }
    }
    if (!blendedPipeline &&
        std::any_of(data->draws.begin(), data->draws.end(),
                    [](const auto &draw) { return draw.blend; })) {
      blendedPipeline.reset(rhi()->newGraphicsPipeline());
      blendedPipeline->setShaderStages(
          {{QRhiShaderStage::Vertex, shader(skinSource ? ":/shaders/skin.vert.qsb" : ":/shaders/preview.vert.qsb")},
           {QRhiShaderStage::Fragment, shader(skinProbe ? ":/shaders/skin_probe.frag.qsb" : ":/shaders/preview.frag.qsb")}});
      blendedPipeline->setVertexInputLayout(pipeline->vertexInputLayout());
      blendedPipeline->setShaderResourceBindings(bindings.get());
      blendedPipeline->setRenderPassDescriptor(
          renderTarget()->renderPassDescriptor());
      blendedPipeline->setSampleCount(renderTarget()->sampleCount());
      blendedPipeline->setDepthTest(true);
      blendedPipeline->setDepthWrite(false);
      blendedPipeline->setPolygonMode(wireMode ? QRhiGraphicsPipeline::Line : QRhiGraphicsPipeline::Fill);
      QRhiGraphicsPipeline::TargetBlend blend;
      blend.enable = true;
      blend.srcColor = QRhiGraphicsPipeline::SrcAlpha;
      blend.dstColor = QRhiGraphicsPipeline::OneMinusSrcAlpha;
      blendedPipeline->setTargetBlends({blend});
      if (!blendedPipeline->create()) {
        if(skinSource){failSkin(cb, updates, "Transparent pipeline failed");return;}
        rejectFrame(cb, updates, "Transparent pipeline failed"); return;
        }
    }
    std::array<float, uniformBytes / 4> u{};
    const auto matrix = rhi()->clipSpaceCorrMatrix() * viewMatrix;
    std::memcpy(u.data(), matrix.constData(), 64);
    u[16] = data->heat ? 1.F : 0.F;
    // The raw material renderer keeps its calibrated reference illumination.
    u[17] = data->lit ? (studioView ? 2.F : 1.F) : 0.F;
    u[18] = data->linearColour ? 1.F : 0.F;
    u[19] = data->uv ? 1.F : 0.F;
    const bool overrideMaterial = !data->uv && !data->lines &&
        (wire || (!data->heat && requestedShading > 0));
    if (overrideMaterial)
      u[19] = wire ? 4.F : requestedShading == 3 ? 5.F : static_cast<float>(requestedShading + 1);
    if(skinSource) {
      std::memcpy(u.data()+20,skinSource->display.constData(),64);
      u[36]=static_cast<float>(influenceWidth); u[37]=static_cast<float>(paletteWidth);
      u[38]=static_cast<float>(skinProbe); u[39]=static_cast<float>(data->vertices.size());
      u[40]=skinSource->boneRotationNormals ? 1.F : 0.F;
      u[41]=skinSource->morphStride?static_cast<float>(skinSource->morphPaletteBase):0.F;
      u[42]=static_cast<float>(skinSource->morphStride);
      u[43]=static_cast<float>(morphWidth);
    }
    updates->updateDynamicBuffer(uniform.get(), 0, skinSource?uniformBytes:80, u.data());
    const auto prepare = elapsed(start);
    const auto record = Clock::now();
    if (data->backgroundVertices &&
        (!data->uv || !data->lines || data->backgroundVertices != 6 ||
         data->vertices.size() < 6 || data->backgroundTexture < 0 ||
         static_cast<std::size_t>(data->backgroundTexture) >= extraTextures.size())) {
      rejectFrame(cb, updates, "Invalid UV background range"); return;
    }
    const auto guideData=payload->geometry?payload:data;
    if (guideVertices &&
        (guideData->gridVertices +
                 static_cast<std::uint64_t>(guideData->selectionVertices) +
                 guideData->directionVertices >
             guideData->guides.size() ||
         guideData->guides.size() * sizeof(Vertex) > guideVertices->size())) {
      rejectFrame(cb, updates, "Invalid guide draw range"); return;
    }
    for (const auto &draw : draws()) {
      if (draw.texture < -1 ||
          (draw.texture >= 0 &&
           static_cast<std::size_t>(draw.texture) >= extraTextures.size()) ||
          static_cast<std::uint64_t>(draw.first) + draw.count > data->vertices.size()) {
        rejectFrame(cb, updates, "Invalid draw range or texture index"); return;
      }
    }
    cb->beginPass(renderTarget(), skinProbe ? QColor(24, 24, 24, 0) : sceneBackground, {1, 0}, updates);
    cb->setGraphicsPipeline(pipeline.get());
    cb->setViewport({0, 0,
                     static_cast<float>(renderTarget()->pixelSize().width()),
                     static_cast<float>(renderTarget()->pixelSize().height())});
    cb->setShaderResources();

    if (showFloor) {
      // The first grid segment vertices all lie on the source origin plane.
      // Draw as a backdrop so inspecting below that plane still shows the mesh.
      cb->setGraphicsPipeline(floorPipeline.get());
      cb->setShaderResources(guideBindings.get());
      const QRhiCommandBuffer::VertexInput guides(guideVertices.get(), 0);
      cb->setVertexInput(0, 1, &guides);
      cb->draw(6);
      cb->setGraphicsPipeline(pipeline.get());
      cb->setShaderResources(bindings.get());
    }
    const QRhiCommandBuffer::VertexInput meshInputs[]={{vertices.get(),0},{streaming?deformationBuffer.get():skinRanges.get(),0},{morphRanges.get(),0}};
    cb->setVertexInput(0, skinSource?3:streaming?2:1, meshInputs);
    if (data->backgroundVertices) {
      cb->setGraphicsPipeline(uvBackgroundPipeline.get());
      cb->setShaderResources(
          extraTextures
              .at(static_cast<std::size_t>(data->backgroundTexture))
              ->bindings.get());
      cb->draw(data->backgroundVertices);
      cb->setGraphicsPipeline(pipeline.get());
      cb->setShaderResources(bindings.get());
    }
    const auto drawGuides = [&] {
      if (!guideVertices ||
          (!showGrid && !showAxes && !guideData->directionVertices && !guideData->selectionVertices) ||
          data->uv)
        return;
      cb->setGraphicsPipeline(guidePipeline.get());
      cb->setShaderResources(guideBindings.get());
      const QRhiCommandBuffer::VertexInput guideBinding(guideVertices.get(), 0);
      cb->setVertexInput(0, 1, &guideBinding);
      if (showGrid && guideData->gridVertices)
        cb->draw(guideData->gridVertices);
      const auto axes = static_cast<quint32>(guideData->guides.size()) -
                        guideData->gridVertices - guideData->selectionVertices - guideData->directionVertices;
      if (showAxes && axes)
        cb->draw(axes, 1, guideData->gridVertices);
      if (guideData->directionVertices)
        cb->draw(guideData->directionVertices, 1, guideData->gridVertices + axes);
      if (guideData->selectionVertices) {
        cb->setGraphicsPipeline(selectionPipeline.get());
        cb->setShaderResources(guideBindings.get());
        cb->draw(guideData->selectionVertices, 1,
                 static_cast<quint32>(guideData->guides.size()) -
                     guideData->selectionVertices);
      }
      cb->setGraphicsPipeline(pipeline.get());
      cb->setShaderResources(bindings.get());
      cb->setVertexInput(0, skinSource?3:streaming?2:1, meshInputs);
    };
    if (draws().empty() && !payload->explicitDraws) {
      cb->draw(static_cast<quint32>(data->vertices.size()) -
                   data->backgroundVertices,
               1, data->backgroundVertices);
      drawGuides();
    } else {
      const auto drawRange = [&](const DrawRange &draw) {
        cb->setShaderResources(
            draw.texture >= 0
                ? extraTextures.at(static_cast<std::size_t>(draw.texture))
                      ->bindings.get()
                : bindings.get());
        cb->draw(draw.count, 1, draw.first);
      };
      for (const auto &draw : draws())
        if (!draw.blend || overrideMaterial)
          drawRange(draw);
      drawGuides();
      if (blendedPipeline && !overrideMaterial) {
        std::vector<const DrawRange *> transparent;
        for (const auto &draw : draws())
          if (draw.blend)
            transparent.push_back(&draw);
        std::stable_sort(transparent.begin(), transparent.end(),
                         [&](const auto *a, const auto *b) {
                           return viewMatrix.map(a->center).z() >
                                  viewMatrix.map(b->center).z();
                         });
        cb->setGraphicsPipeline(blendedPipeline.get());
        for (const auto *draw : transparent)
          drawRange(*draw);
      }
    }
    cb->endPass();
    if (frameSubmitted) frameSubmitted(payload);
    if (readbackState && readbackState->completed)
      readbackCompleted = true;
    if (readback && !readback_started) {
      readback_started = true;
      auto state = std::make_shared<ReadbackState>();
      state->callback = readback;
      state->result.completed = [state] {
        auto self = state;
        const auto callback = std::move(self->callback);
        self->result.completed = {};
        if (!self->alive || self->completed)
          return;
        self->completed = true;
        if (callback)
          callback(self->result.data, self->result.pixelSize);
      };
      readbackState = state;
      auto *batch = rhi()->nextResourceUpdateBatch();
      batch->readBackTexture(QRhiReadbackDescription(colorTexture()), &state->result);
      cb->resourceUpdate(batch);
    }
    if (observe)
      observe({prepare, elapsed(record), cb->lastCompletedGpuTime(),
               residentBytes() + skinBytes + deformationBytes + uniformBytes, gpu_usage(rhi()), false, payload->revision,
               uploadedBytes,
               static_cast<std::uint32_t>(residentCache.size() + 1),
               residentHit, payload->clip, payload->seconds, bool(skinSource)});
    if (readbackState && readbackState->completed)
      readbackCompleted = true;
    if (readback && !readbackCompleted) {
      if (++readbackPasses < 120)
        update();
      else {
        readbackCompleted = true;
        if (readbackState) {
          readbackState->alive = false;
          readbackState->callback = {};
          readbackState.reset();
        }
        readback({}, {});
      }
    }
  }

private:
  struct ExtraTexture {
    std::shared_ptr<const Texture> source;
    std::unique_ptr<QRhiTexture> texture;
    std::unique_ptr<QRhiShaderResourceBindings> bindings, guideBindings;
    std::unique_ptr<QRhiSampler> sampler;
  };
  struct Resident {
    std::weak_ptr<const Frame> source;
    std::uint64_t bytes{}, revision{};
    bool lines{}, wire{};
    std::unique_ptr<QRhiBuffer> vertices, guides;
    std::unique_ptr<QRhiTexture> texture;
    std::unique_ptr<QRhiSampler> sampler;
    std::unique_ptr<QRhiShaderResourceBindings> bindings, guideBindings;
    std::vector<std::unique_ptr<ExtraTexture>> extraTextures;
    std::unique_ptr<QRhiGraphicsPipeline> pipeline, blended, background, guide, floor,
        selection;
  };
  static constexpr std::uint64_t residentBudget = 256ULL * 1024 * 1024;
  std::list<Resident> residentCache;
  std::weak_ptr<const Frame> uploadedFrame;
  std::unique_ptr<QRhiBuffer> deformationBuffer;
  std::weak_ptr<const Frame> deformationFrame;
  std::uint64_t deformationBytes{};
  bool streamMode{};
  std::uint64_t activeBytes{};
  std::uint64_t residentBytes() const {
    auto totalBytes = activeBytes;
    for (const auto &entry : residentCache)
      totalBytes += entry.bytes;
    return totalBytes;
  }
  void trimResidents() {
    std::erase_if(residentCache,
                  [](const auto &entry) { return entry.source.expired(); });
    while (!residentCache.empty() &&
           (residentCache.size() >= 4 || residentBytes() > residentBudget))
      residentCache.pop_back();
  }
  void saveActive() {
    const auto source = uploadedFrame.lock();
    if (!source || !source->cacheable || !vertices ||
        activeBytes > residentBudget)
      return;
    Resident saved;
    saved.source = source;
    saved.bytes = activeBytes;
    saved.revision = revision;
    saved.lines = lineMode;
    saved.wire = wireMode;
    saved.vertices = std::move(vertices);
    saved.guides = std::move(guideVertices);
    saved.texture = std::move(texture);
    saved.sampler = std::move(sampler);
    saved.bindings = std::move(bindings);
    saved.guideBindings=std::move(guideBindings);
    saved.extraTextures = std::move(extraTextures);
    saved.pipeline = std::move(pipeline);
    saved.blended = std::move(blendedPipeline);
    saved.background = std::move(uvBackgroundPipeline);
    saved.floor = std::move(floorPipeline);
    saved.guide = std::move(guidePipeline);
    saved.selection = std::move(selectionPipeline);
    residentCache.push_front(std::move(saved));
    uploadedFrame.reset();
    activeBytes = 0;
    revision = ~std::uint64_t{};
  }
  void restore(Resident saved) {
    pipeline = std::move(saved.pipeline);
    floorPipeline = std::move(saved.floor);
    guidePipeline = std::move(saved.guide);
    selectionPipeline = std::move(saved.selection);
    blendedPipeline = std::move(saved.blended);
    uvBackgroundPipeline = std::move(saved.background);
    extraTextures = std::move(saved.extraTextures);
    bindings = std::move(saved.bindings);
    guideBindings=std::move(saved.guideBindings);
    sampler = std::move(saved.sampler);
    texture = std::move(saved.texture);
    vertices = std::move(saved.vertices);
    guideVertices = std::move(saved.guides);
    uploadedFrame = saved.source;
    activeBytes = saved.bytes;
    revision = saved.revision;
    lineMode = saved.lines;
    wireMode = saved.wire;
  }
  std::vector<std::unique_ptr<ExtraTexture>> extraTextures;
  QRhi *owner{};
  std::shared_ptr<const Frame> payload, data;
  std::shared_ptr<const SkinData> skinSource;
  std::unique_ptr<QRhiBuffer> skinRanges, morphRanges;
  std::unique_ptr<QRhiTexture> influenceTexture, paletteTexture, morphTexture;
  int morphWidth{};
  std::unique_ptr<QRhiSampler> skinSampler;
  QRhiVertexInputLayout guideLayout;
  std::uint64_t guidePoseRevision{~std::uint64_t{}};
  std::uint64_t poseRevision{~std::uint64_t{}}, skinBytes{};
  int influenceWidth{}, paletteWidth{};
  bool skinFailed{};
  int skinProbe{},pipelineProbe{};
  std::function<void(QString, std::shared_ptr<const Frame>)> skinFailure;
  std::function<void(QString, std::shared_ptr<const Frame>)> frameFailure;
  std::weak_ptr<const Frame> failedFrame;
  std::uint64_t failedRevision{};
  bool frameFailed{};
  std::function<void(std::shared_ptr<const Frame>)> frameSubmitted;
  const std::vector<DrawRange> &draws() const { return payload->geometry?payload->draws:data->draws; }
  void configureBindings(QRhiShaderResourceBindings *srb, QRhiTexture *tex, QRhiSampler *sample) {
    using B=QRhiShaderResourceBinding;
    if (skinSource) srb->setBindings({
      B::uniformBuffer(0,B::VertexStage|B::FragmentStage,uniform.get()), B::sampledTexture(1,B::FragmentStage,tex,sample),
      B::sampledTexture(3,B::VertexStage,influenceTexture.get(),skinSampler.get()),
      B::sampledTexture(4,B::VertexStage,paletteTexture.get(),skinSampler.get()),
      B::sampledTexture(5,B::VertexStage,morphTexture.get(),skinSampler.get())});
    else srb->setBindings({B::uniformBuffer(0,B::VertexStage|B::FragmentStage,uniform.get()), B::sampledTexture(1,B::FragmentStage,tex,sample)});
  }
  void rejectFrame(QRhiCommandBuffer *cb, QRhiResourceUpdateBatch *updates,
                   const QString &reason) {
    if (updates) updates->release();
    if (!frameFailed) {
      qWarning().noquote() << "Render frame rejected:" << reason;
      if (frameFailure) frameFailure(reason, payload);
    }
    frameFailed = true;
    const auto &failureKey = payload && payload->streamGeometry ? payload : data;
    failedFrame = failureKey;
    failedRevision = failureKey ? failureKey->revision : 0;
    // A partially created resource must never be reused by the next frame.
    // initialize() retires all resources before a new payload is rendered.
    owner = nullptr;
    if (readbackState) { readbackState->alive = false; readbackState->callback = {}; readbackState.reset(); }
    if (readback && !readbackCompleted) { readbackCompleted = true; readback({}, {}); }
    if (cb) { cb->beginPass(renderTarget(), sceneBackground, {1, 0}); cb->endPass(); }
  }
  bool rejectSkin(QString reason) {
    if (!skinFailed) { qWarning().noquote()<<"GPU skinning CPU fallback:"<<reason; if(skinFailure)skinFailure(reason,payload); }
    skinFailed=true;
    if (readbackState) { readbackState->alive = false; readbackState->callback = {}; readbackState.reset(); }
    if(readback && !readbackCompleted){readbackCompleted=true;readback({},{});}
    return false;
  }
  void failSkin(QRhiCommandBuffer *cb, QRhiResourceUpdateBatch *updates,
                const QString &reason) {
    rejectSkin(reason);
    if (updates) updates->release();
    // Drop partially created resources while keeping skinFailed=true so the
    // current skinSource stays on fallback and the next starts clean.
    floorPipeline.reset(); guidePipeline.reset();
    selectionPipeline.reset();
    pipeline.reset();
    blendedPipeline.reset();
    uvBackgroundPipeline.reset();
    guideBindings.reset();
    bindings.reset();
    extraTextures.clear();
    texture.reset();
    sampler.reset();
    vertices.reset();
    guideVertices.reset();
    skinRanges.reset(); morphRanges.reset();
    influenceTexture.reset(); paletteTexture.reset(); morphTexture.reset();
    skinSampler.reset();
    uploadedFrame.reset();
    activeBytes = 0;
    revision = ~std::uint64_t{};
    if (cb) { cb->beginPass(renderTarget(), sceneBackground, {1, 0}); cb->endPass(); }
  }
  bool prepareSkin(QRhiResourceUpdateBatch *batch, std::uint64_t &uploaded) {
    if (skinFailed) return rejectSkin("GPU skinning remains unavailable");
    if(qEnvironmentVariableIsSet("FORMAVIEW_GPU_FORCE_FALLBACK"))return rejectSkin("Diagnostic forced GPU capability fallback");
    const auto limit=rhi()->resourceLimit(QRhi::TextureSizeMax);
    if (!rhi()->isFeatureSupported(QRhi::TexelFetch) || !rhi()->isFeatureSupported(QRhi::IntAttributes) ||
        !rhi()->isTextureFormatSupported(QRhiTexture::RGBA32F) || rhi()->resourceLimit(QRhi::MaxVertexInputs)<7 || limit<4)
      return rejectSkin("Required float vertex textures or integer attributes unavailable");
    // Palette = cluster matrices (16 floats each, up to morphPaletteBase*4)
    // plus morph weight rows (groups x stride floats) when morphs animate.
    const auto clusterFloats = static_cast<std::size_t>(skinSource->morphPaletteBase) * 4;
    if (data->vertices.size() > vertex_upload_budget / sizeof(Vertex) ||
        skinSource->ranges.size()!=data->vertices.size() ||
        skinSource->morphRanges.size()!=data->vertices.size() ||
        skinSource->influences.empty() || payload->palette.empty() || payload->palette.size()<clusterFloats ||
        (skinSource->morphStride && skinSource->morph.empty()) ||
        (skinSource->morphStride ? (payload->palette.size()-clusterFloats)%skinSource->morphStride : payload->palette.size()%16))
      return rejectSkin("Invalid GPU skin geometry/palette shape");
    const auto shape=[&](std::size_t floats) {
      if (!floats) return QSize{};
      const auto texels=(floats+3)/4;
      const auto width=std::min<std::size_t>(std::min(limit,1024),texels);
      const auto height=(texels+width-1)/width;
      return height>static_cast<std::size_t>(limit)?QSize{}:QSize(static_cast<int>(width),static_cast<int>(height));
    };
    const auto influenceSize=shape(skinSource->influences.size()), paletteSize=shape(payload->palette.size());
    const auto morphSize=skinSource->morphStride?shape(skinSource->morph.size()):QSize(1,1);
    if (influenceSize.isEmpty() || paletteSize.isEmpty() || morphSize.isEmpty() ||
        skinSource->influences.size()>32ULL*1024*1024 || payload->palette.size()>32ULL*1024*1024 || skinSource->morph.size()>128ULL*1024*1024)
      return rejectSkin("GPU skin texture budget exceeded");
    if (!skinRanges) {
      if(!shader(":/shaders/skin.vert.qsb").isValid())return rejectSkin("GPU skin shader unavailable");
      skinRanges.reset(rhi()->newBuffer(QRhiBuffer::Immutable,QRhiBuffer::VertexBuffer,static_cast<quint32>(skinSource->ranges.size()*8)));
      morphRanges.reset(rhi()->newBuffer(QRhiBuffer::Immutable,QRhiBuffer::VertexBuffer,static_cast<quint32>(skinSource->morphRanges.size()*8)));
      influenceTexture.reset(rhi()->newTexture(QRhiTexture::RGBA32F,influenceSize));
      paletteTexture.reset(rhi()->newTexture(QRhiTexture::RGBA32F,paletteSize));
      morphTexture.reset(rhi()->newTexture(QRhiTexture::RGBA32F,skinSource->morphStride?morphSize:QSize(1,1)));
      skinSampler.reset(rhi()->newSampler(QRhiSampler::Nearest,QRhiSampler::Nearest,QRhiSampler::None,QRhiSampler::ClampToEdge,QRhiSampler::ClampToEdge));
      if (!skinRanges->create() || !morphRanges->create() || !influenceTexture->create() || !paletteTexture->create() || !morphTexture->create() || !skinSampler->create()) {
        skinRanges.reset(); morphRanges.reset(); influenceTexture.reset(); paletteTexture.reset(); morphTexture.reset(); skinSampler.reset();
        return rejectSkin("GPU skin resource allocation failed");
      }
      batch->uploadStaticBuffer(skinRanges.get(),skinSource->ranges.data());
      if (!skinSource->morphRanges.empty())
        batch->uploadStaticBuffer(morphRanges.get(),skinSource->morphRanges.data());
      std::vector<float> padded(static_cast<std::size_t>(influenceSize.width())*influenceSize.height()*4);
      std::copy(skinSource->influences.begin(),skinSource->influences.end(),padded.begin());
      batch->uploadTexture(influenceTexture.get(),QRhiTextureUploadDescription({QRhiTextureUploadEntry(0,0,QRhiTextureSubresourceUploadDescription(padded.data(),static_cast<quint32>(padded.size()*4)))}));
      std::size_t morphBytes = 0;
      if (skinSource->morphStride) {
        std::vector<float> morphPadded(static_cast<std::size_t>(morphSize.width())*morphSize.height()*4);
        std::copy(skinSource->morph.begin(),skinSource->morph.end(),morphPadded.begin());
        batch->uploadTexture(morphTexture.get(),QRhiTextureUploadDescription({QRhiTextureUploadEntry(0,0,QRhiTextureSubresourceUploadDescription(morphPadded.data(),static_cast<quint32>(morphPadded.size()*4)))}));
        morphBytes = morphPadded.size()*4;
        uploaded+=morphBytes;
      }
      uploaded+=skinSource->ranges.size()*8+padded.size()*4;
      influenceWidth=influenceSize.width(); paletteWidth=paletteSize.width(); morphWidth=skinSource->morphStride?morphSize.width():0;
      skinBytes=skinSource->ranges.size()*8+skinSource->morphRanges.size()*8+padded.size()*4+static_cast<std::size_t>(paletteSize.width())*paletteSize.height()*16+morphBytes;
      qInfo()<<"GPU skinning active:"<<rhi()->driverInfo()<<"vertices"<<data->vertices.size()<<"clusters"<<payload->palette.size()/16<<"influence bytes"<<padded.size()*4;
    }
    if (paletteTexture->pixelSize()!=paletteSize) return rejectSkin("GPU pose palette changed geometry domain");
    if (poseRevision!=payload->revision) {
      std::vector<float> padded(static_cast<std::size_t>(paletteSize.width())*paletteSize.height()*4);
      std::copy(payload->palette.begin(),payload->palette.end(),padded.begin());
      batch->uploadTexture(paletteTexture.get(),QRhiTextureUploadDescription({QRhiTextureUploadEntry(0,0,QRhiTextureSubresourceUploadDescription(padded.data(),static_cast<quint32>(padded.size()*4)))}));
      uploaded+=padded.size()*4+uniformBytes; poseRevision=payload->revision;
    }
    return true;
  }
  QMatrix4x4 viewMatrix;
  std::uint64_t revision{~std::uint64_t{}};
  std::unique_ptr<QRhiBuffer> vertices, uniform, guideVertices;
  std::vector<std::unique_ptr<QRhiBuffer>> retiredBuffers;
  std::unique_ptr<QRhiTexture> texture;
  std::unique_ptr<QRhiSampler> sampler;
  std::unique_ptr<QRhiShaderResourceBindings> bindings, guideBindings;
  std::unique_ptr<QRhiGraphicsPipeline> pipeline;
  std::unique_ptr<QRhiGraphicsPipeline> blendedPipeline;
  std::unique_ptr<QRhiGraphicsPipeline> uvBackgroundPipeline;
  std::unique_ptr<QRhiGraphicsPipeline> guidePipeline, selectionPipeline, floorPipeline;
  QColor sceneBackground{24, 24, 24};
  bool studioView{}, showGrid{}, showAxes{}, requestedWireframe{}, wireMode{};
  int requestedShading{};
  std::function<void(Observation)> observe;
  std::function<void(QByteArray, QSize)> readback;
  struct ReadbackState {
    QRhiReadbackResult result;
    std::function<void(QByteArray, QSize)> callback;
    bool completed{};
    bool alive{true};
  };
  std::shared_ptr<ReadbackState> readbackState;
  QRhiRenderPassDescriptor *lastRenderPass{};
  int lastSampleCount{};
  bool requested{}, readback_started{}, readbackCompleted{};
  unsigned readbackPasses{};
  bool lineMode{};
};
} // namespace
Item::Item(QQuickItem *parent) : QQuickRhiItem(parent) {
  setAlphaBlending(false);
  setColorBufferFormat(TextureFormat::RGBA32F);
}
void Item::setFrame(std::shared_ptr<const Frame> value) {
  frame = std::move(value);
  update();
}
QQuickRhiItemRenderer *Item::createRenderer() { return new Renderer; }
} // namespace formaview::render
