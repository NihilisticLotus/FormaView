#include "scene_sdk.hpp"
#include "fbx_selection.hpp"
#include "fbx_timing.hpp"
#include "formaview/image_path.hpp"
#include <QCryptographicHash>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QUrl>
#include <QUuid>
#include <algorithm>
#include <climits>
#include <cstring>
#include <cstdio>
#include <set>
#include <cmath>
#include <map>

namespace formaview::scene_export {
namespace sk = skeletal;
[[noreturn]] void invalid(const char *message) {
  throw sk::Failure(ErrorCode::InvalidArgument, message);
}
namespace {
class ProfileStage {
public:
  explicit ProfileStage(const char *name) : name_(name), enabled_(qEnvironmentVariableIsSet("FORMAVIEW_EXPORT_PROFILE")) {
    timer_.start();
    if (enabled_) { std::fprintf(stderr,"export_profile begin %s\n",name_); std::fflush(stderr); }
  }
  ~ProfileStage() {
    finish();
  }
  void finish() {
    if (enabled_) { std::fprintf(stderr,"export_profile end %s ms=%.3f\n",name_,timer_.nsecsElapsed()/1000000.0); std::fflush(stderr); enabled_=false; }
  }
private:
  const char *name_;
  bool enabled_;
  QElapsedTimer timer_;
};
struct Destroy {
  template <class T> void operator()(T *p) const {
    if (p)
      p->Destroy();
  }
};
// The pinned 2020.2 SDK stores full FbxMatrix values but its public AMatrix
// getters decompose them into TRS, discarding shear (including producer
// round-off). Access the declared protected members through legal member
// pointers, without downcasts or assumptions about object memory layout.
// A different SDK must be validated before changing this version guard.
static_assert(FBXSDK_VERSION_MAJOR == 2020 && FBXSDK_VERSION_MINOR == 2 && FBXSDK_VERSION_POINT == 0);
struct FullClusterMatrices : FbxCluster {
  static auto transform() { return &FullClusterMatrices::mTransform; }
  static auto link() { return &FullClusterMatrices::mTransformLink; }
};
class ExactBindings {
public:
  std::vector<BindMatrices> records;
  ExactBindings(Scene &s, const QString &axes, const QString &unit) : scene_(s.scene) {
    auto sourceAxes = s.scene->GetGlobalSettings().GetAxisSystem();
    auto targetAxes = axes == "source" ? sourceAxes : axis_system(axes);
    FbxAMatrix a, b;
    sourceAxes.GetMatrix(a); targetAxes.GetMatrix(b);
    const FbxMatrix basis = FbxMatrix(b) * FbxMatrix(a).Inverse();
    const auto inverse = basis.Inverse();
    FbxMatrix scale;
    const QMap<QString, double> units{{"m", 100}, {"cm", 1}, {"mm", .1}, {"in", 2.54}};
    if (unit != "source") {
      if (!units.contains(unit)) invalid("Unknown output unit");
      const auto factor = s.scene->GetGlobalSettings().GetSystemUnit().GetScaleFactor() / units[unit];
      for (int i = 0; i < 3; ++i) scale.Set(i, i, factor);
    }
    const auto flatten = [](const FbxMatrix &m) {
      std::array<double, 16> result;
      for (int r = 0; r < 4; ++r) for (int c = 0; c < 4; ++c) {
        const auto value = m.Get(r, c);
        if (!std::isfinite(value)) invalid("Non-finite skin binding matrix");
        result[static_cast<std::size_t>(r * 4 + c)] = value;
      }
      return result;
    };
    const auto prefix = QByteArray("__FormaViewBinding_") + QUuid::createUuid().toByteArray(QUuid::Id128) + '_';
    std::set<FbxCluster *> seen;
    for (int m = 0; m < s.scene->GetSrcObjectCount<FbxMesh>(); ++m) {
      const auto *mesh = s.scene->GetSrcObject<FbxMesh>(m);
      for (int d = 0; d < mesh->GetDeformerCount(FbxDeformer::eSkin); ++d) {
        auto *skin = static_cast<FbxSkin *>(mesh->GetDeformer(d, FbxDeformer::eSkin));
        for (int i = 0; i < skin->GetClusterCount(); ++i) {
          s.check();
          auto *cluster = skin->GetCluster(i);
          if (!seen.insert(cluster).second) continue;
          if (!cluster->GetLink()) invalid("Skin cluster has no linked bone");
          const auto &link = cluster->*FullClusterMatrices::link();
          if (!std::isfinite(link.Determinant()) || link.Determinant() == 0)
            invalid("Singular skin binding matrix");
          BindMatrices record;
          record.marker = prefix + QByteArray::number(records.size());
          record.name = cluster->GetName();
          record.transform = flatten(basis * (link.Inverse() * (cluster->*FullClusterMatrices::transform())) * inverse);
          record.link = flatten(scale * basis * link * inverse);
          s.reserve(sizeof(BindMatrices) + 128 + static_cast<std::uint64_t>(2 * record.marker.size() + record.name.size()));
          names_.emplace(record.marker.toStdString(), record.name);
          records.push_back(std::move(record)); clusters_.push_back(cluster);
        }
      }
    }
  }
  void tag() {
    tagged_ = true;
    for (std::size_t i = 0; i < records.size(); ++i) clusters_[i]->SetName(records[i].marker.constData());
    // DeepConvertScene may replace mesh/deformer objects. Only markers, not
    // those object pointers, may be used after coordinate conversion.
    clusters_.clear();
  }
  ~ExactBindings() {
    if (tagged_) for (int i = 0; i < scene_->GetSrcObjectCount<FbxCluster>(); ++i) {
      auto *cluster = scene_->GetSrcObject<FbxCluster>(i);
      const auto found = names_.find(cluster->GetName());
      if (found != names_.end()) cluster->SetName(found->second.constData());
    }
  }
private:
  FbxScene *scene_{};
  std::vector<FbxCluster *> clusters_;
  std::map<std::string, QByteArray, std::less<>> names_;
  bool tagged_{};
};
QString key(const char *name) {
  return QString::fromUtf8(name).replace('\\', '/');
}
class Stream final : public FbxStream {
public:
  QByteArray data;
  Stream(QByteArray source, std::uint64_t limit, std::stop_token stop,
         bool writable)
      : data(std::move(source)),
        limit_(std::min<std::uint64_t>(limit, INT_MAX)), stop_(stop),
        writable_(writable) {}
  EState GetState() override { return open_ ? eOpen : eClosed; }
  bool Open(void *) override {
    position_ = 0;
    open_ = true;
    return true;
  }
  bool Close() override {
    open_ = false;
    return true;
  }
  bool Flush() override { return !error_; }
  int Write(const void *p, int size) override {
    if (!writable_ || size < 0 || stop_.stop_requested() || error_ ||
        static_cast<std::uint64_t>(size) > limit_ - position_) {
      error_ = 1;
      return 0;
    }
    try {
      const auto end = position_ + size;
      if (end > data.size())
        data.resize(end);
      if (size)
        std::memcpy(data.data() + position_, p, static_cast<std::size_t>(size));
      position_ = end;
      return size;
    } catch (...) {
      error_ = 1;
      return 0;
    }
  }
  int Read(void *p, int size) const override {
    if (size < 0 || stop_.stop_requested() || error_ ||
        position_ > data.size()) {
      error_ = 1;
      return 0;
    }
    const auto count = std::min<qint64>(size, data.size() - position_);
    if (count)
      std::memcpy(p, data.constData() + position_,
                  static_cast<std::size_t>(count));
    position_ += count;
    return static_cast<int>(count);
  }
  int GetReaderID() const override { return -1; }
  int GetWriterID() const override { return -1; }
  void Seek(const FbxInt64 &offset, const FbxFile::ESeekPos &origin) override {
    const qint64 base = origin == FbxFile::eBegin ? 0
                        : origin == FbxFile::eEnd ? data.size()
                                                  : position_;
    if (offset < -base || offset > static_cast<qint64>(limit_) - base) {
      error_ = 1;
      return;
    }
    position_ = base + offset;
  }
  long GetPosition() const override { return static_cast<long>(position_); }
  void SetPosition(long p) override {
    if (p < 0 || static_cast<std::uint64_t>(p) > limit_)
      error_ = 1;
    else
      position_ = p;
  }
  int GetError() const override { return error_; }
  void ClearError() override {}

private:
  std::uint64_t limit_;
  std::stop_token stop_;
  bool writable_, open_{};
  mutable qint64 position_{};
  mutable int error_{};
};
bool progress(void *data, float, const char *) {
  return !static_cast<Scene *>(data)->stop.stop_requested();
}
FbxCallback::State read_media(void *user, FbxClassId, const char *name,
                              const void *data, size_t size) {
  auto &s = *static_cast<Scene *>(user);
  try {
    s.reserve(size);
    if (size > INT_MAX)
      invalid("Embedded media exceeds byte limit");
    s.media.insert(key(name), QByteArray(static_cast<const char *>(data),
                                         static_cast<qsizetype>(size)));
    return FbxCallback::eHandled;
  } catch (const std::exception &e) {
    s.callback_error = QString::fromUtf8(e.what());
    return FbxCallback::eFailure;
  }
}
FbxCallback::State write_media(void *user, FbxClassId, const char *name,
                               const void **data, size_t *size) {
  auto &s = *static_cast<Scene *>(user);
  try {
    const auto it = s.media.constFind(key(name));
    // Always handle the callback; never let SDK open an unchecked path.
    *data = it == s.media.cend() ? nullptr : it->constData();
    *size = it == s.media.cend() ? 0 : static_cast<size_t>(it->size());
    return s.stop.stop_requested() ? FbxCallback::eFailure
                                   : FbxCallback::eHandled;
  } catch (...) {
    *data = nullptr;
    *size = 0;
    return FbxCallback::eFailure;
  }
}
QString id(const Scene &s, int i) {
  return s.metadata["sha256"].toString() + "/animation/" + QString::number(i);
}
QJsonObject snapshot(const InputSnapshot &s) {
  return {{"path", QString::fromStdWString(s.resolved_path.wstring())},
          {"sha256", QString::fromStdString(s.content_sha256)},
          {"file_identity", QString::fromStdString(s.file_identity)},
          {"size", static_cast<qint64>(s.size_bytes)},
          {"modified_ticks", QString::number(s.modified_ticks)}};
}
} // namespace
Scene::Scene(const std::filesystem::path &p, Loader reader, sk::Limits budget,
             std::stop_token token)
    : path(p), load(std::move(reader)), limits(budget), stop(token),
      manager(FbxManager::Create()) {
  if (!manager)
    throw sk::Failure(ErrorCode::ResourceLimit, "Cannot allocate FBX manager");
  auto *io = FbxIOSettings::Create(manager.get(), IOSROOT);
  manager->SetIOSettings(io);
  io->SetBoolProp(IMP_FBX_EXTRACT_EMBEDDED_DATA, true);
  io->SetBoolProp(EXP_FBX_EMBEDDED, true);
  scene = FbxScene::Create(manager.get(), "FormaView scene export");
}
void Scene::check() const {
  if (stop.stop_requested())
    throw sk::Failure(ErrorCode::Cancelled, "Scene export cancelled");
}
void Scene::reserve(std::uint64_t bytes) {
  check();
  if (bytes > limits.decoded_bytes - allocated)
    throw sk::Failure(ErrorCode::ResourceLimit,
                      "Scene decoded budget exceeded");
  allocated += bytes;
}
void Scene::loss(const QString &code, const QString &detail) {
  const QJsonObject value{{"code", code}, {"detail", detail}};
  if (!losses.contains(value))
    losses.append(value);
}
std::filesystem::path Scene::relative(const QString &uri) const {
  const auto decoded = QUrl::fromPercentEncoding(uri.toUtf8());
  if (decoded.isEmpty() || decoded.contains(QChar(0)) ||
      decoded.contains(':') || decoded.startsWith('/') ||
      decoded.startsWith('\\'))
    invalid("Resource URI must be a relative local path");
  return (path.parent_path() / std::filesystem::path(decoded.toStdWString()))
      .lexically_normal();
}
QString Scene::image(const QString &uri, const std::optional<QByteArray> &content) {
  const auto source = QString(uri).replace('\\', '/');
  if (!content && media_sources.contains(source))
    return media_sources[source];
  auto bytes = content ? *content : load(relative(source));
  if (bytes.isEmpty())
    invalid("Empty texture payload");
  // Resource names are not identities: an embedded image may have the same
  // name as a different external image. Give every payload its own FBX name.
  const auto digest = QString::fromLatin1(
      QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
  const auto suffix = QFileInfo(source).suffix();
  const auto name = "formaview-media-" + digest + (suffix.isEmpty() ? "" : "." + suffix);
  if (!media.contains(name)) {
    reserve(static_cast<std::uint64_t>(bytes.size()));
    media.insert(name, std::move(bytes));
  }
  if (!content)
    media_sources.insert(source, name);
  return name;
}
FbxFileTexture *Scene::texture(const QString &name, const QString &uv) {
  auto *t = FbxFileTexture::Create(scene, name.toUtf8().constData());
  t->SetFileName(name.toUtf8().constData());
  t->SetRelativeFileName(name.toUtf8().constData());
  t->SetTextureUse(FbxTexture::eStandard);
  t->SetMappingType(FbxTexture::eUV);
  t->UVSet.Set(FbxString(uv.toUtf8().constData()));
  return t;
}
void Scene::preload_media() {
  for (int i = 0; i < scene->GetSrcObjectCount<FbxFileTexture>(); ++i) {
    check();
    auto *t = scene->GetSrcObject<FbxFileTexture>(i);
    const auto name = key(t->GetFileName());
    const auto relative_name = key(t->GetRelativeFileName());
    QString payload_name = name;
    std::optional<QByteArray> content;
    if (media.contains(name))
      content = media[name];
    else if (media.contains(relative_name)) {
      content = media[relative_name];
      payload_name = relative_name;
    }
    QStringList errors;
    // FBX stores file paths, not URI-escaped glTF references. Try the producer's
    // primary path first, then the relocated path beside the source FBX. Both
    // go through the scoped loader, which also protects failed source paths.
    for (const auto &candidate : {name, relative_name}) {
      if (content)
        break;
      if (candidate.isEmpty())
        continue;
      try {
        const auto p = std::filesystem::path(candidate.toStdWString());
        content = load(p.is_absolute() ? p : path.parent_path() / p);
        if (content->isEmpty()) {
          content.reset();
          invalid("Empty texture payload");
        }
        payload_name = candidate;
      } catch (const sk::Failure &e) {
        if (e.error.code == ErrorCode::Cancelled ||
            e.error.code == ErrorCode::ResourceLimit)
          throw;
        errors.append(candidate + ": " + QString::fromUtf8(e.what()));
      }
    }
    if (content) {
      // Imported Texture and Video objects can retain different path aliases.
      // Synchronize both SDK filenames to the same in-memory payload key so
      // the write callback embeds the checked bytes without opening a file.
      const auto stored = image(payload_name, content).toUtf8();
      t->SetFileName(stored.constData());
      t->SetRelativeFileName(stored.constData());
    } else {
      loss("external_texture_unavailable", errors.isEmpty()
               ? "FBX texture has no file path" : errors.join("; "));
    }
  }
}
FbxAxisSystem axis_system(const QString &name) {
  using A = FbxAxisSystem;
  if (name == "maya" || name == "houdini")
    return A::MayaYUp;
  if (name == "3ds-max" || name == "blender")
    return A::Max;
  if (name == "unreal")
    return A(A::eZAxis, static_cast<A::EFrontVector>(-A::eParityEven),
             A::eLeftHanded);
  if (name == "cinema4d" || name == "unity")
    return A(A::eYAxis, static_cast<A::EFrontVector>(-A::eParityOdd),
             A::eLeftHanded);
  invalid("Unknown output axis preset");
}
FbxAMatrix matrix(const formaview::Matrix4 &value) {
  FbxAMatrix result;
  for (int r = 0; r < 4; ++r)
    for (int c = 0; c < 4; ++c)
      result[r][c] = value[static_cast<size_t>(c * 4 + r)];
  return result;
}
void string_property(FbxObject *object, const char *name, const QString &text) {
  auto property = FbxProperty::Create(object, FbxStringDT, name);
  property.ModifyFlag(FbxPropertyFlags::eUserDefined, true);
  property.Set(FbxString(text.toUtf8().constData()));
}
struct Document::Impl {
  Scene source;
  explicit Impl(const std::filesystem::path &p, Loader l, sk::Limits b,
                std::stop_token t)
      : source(p, std::move(l), b, t) {}
};
Document::Document(std::unique_ptr<Impl> p) : impl_(std::move(p)) {}
Document::Document(Document &&) noexcept = default;
Document::~Document() = default;
bool handles(const QString &s) {
#ifdef FORMAVIEW_GLTF_EXPORT
  if (s == "gltf" || s == "glb" || s == "vrm")
    return true;
#endif
  return s == "fbx" || s == "obj" || s == "pmx" || s == "abc";
}
Document Document::read(const std::filesystem::path &path,
                        const QByteArray &bytes, Loader loader,
                        sk::Limits limits, std::stop_token stop,
                        bool inventory_only, const QJsonArray *selected_clips,
                        const QJsonObject *options) {
  ProfileStage profile("scene_read");
  auto impl = std::make_unique<Impl>(path, std::move(loader), limits, stop);
  auto &s = impl->source;
  const auto ext =
      QFileInfo(QString::fromStdWString(path.wstring())).suffix().toLower();
  s.metadata = {
      {"format", ext},
      {"sha256", QString::fromLatin1(
                     QCryptographicHash::hash(bytes, QCryptographicHash::Sha256)
                         .toHex())}};
  if (ext == "obj")
    read_obj(s, bytes);
  else if (ext == "abc")
    read_abc(s, bytes, options ? *options : QJsonObject{}, inventory_only);
  else if (ext == "pmx")
    read_pmx(s, bytes);
#ifdef FORMAVIEW_GLTF_EXPORT
  else if (ext == "gltf" || ext == "glb" || ext == "vrm")
    read_gltf(s, bytes);
#endif
  else if (ext == "fbx") {
    validate_fbx_structure(bytes, limits.decoded_bytes, stop);
    Stream stream(bytes, limits.input_bytes, stop, false);
    std::unique_ptr<Stream> selectedStream;
    const std::unique_ptr<FbxImporter, Destroy> importer(
        FbxImporter::Create(s.manager.get(), "source"));
    const auto format =
        s.manager->GetIOPluginRegistry()->FindReaderIDByExtension("fbx");
    if (!importer->Initialize(&stream, nullptr, format,
                              s.manager->GetIOSettings()))
      invalid(importer->GetStatus().GetErrorString());
    // The FBX take directory supplies stable source order and time spans.
    // Inventory needs the full dependency graph, not millions of curve keys.
    // A per-clip export imports only its selected takes, retaining SDK-native
    // curves and interpolation rather than resampling or pruning precision.
    if (inventory_only || selected_clips) {
      std::set<QString> names;
      const auto count = importer->GetAnimStackCount();
      // An absent take directory does not prove that the object graph has no
      // animation: legacy files may carry stacks without directory entries.
      bool unambiguous = count > 0;
      if (count > static_cast<int>(limits.clips))
        throw sk::Failure(ErrorCode::ResourceLimit,"Scene clip budget exceeded");
      for (int i = 0; i < count; ++i) {
        const auto *take = importer->GetTakeInfo(i);
        if (!take || (take->mImportName.GetLen() && take->mImportName != take->mName) ||
            take->mLocalTimeSpan.GetStop() <= take->mLocalTimeSpan.GetStart() ||
            !names.insert(QString::fromUtf8(take->mName.Buffer())).second) { unambiguous = false; break; }
        s.clip_catalog.append(QJsonObject{{"id",id(s,i)},{"name",QString::fromUtf8(take->mName.Buffer())},
          {"start",take->mLocalTimeSpan.GetStart().GetSecondDouble()},{"end",take->mLocalTimeSpan.GetStop().GetSecondDouble()}});
      }
      s.has_clip_catalog = unambiguous;
      if (unambiguous) {
        for (int i = 0; i < count; ++i)
          importer->GetTakeInfo(i)->mSelect = !inventory_only && selected_clips && selected_clips->contains(id(s,i));
        if (!inventory_only && selected_clips && selected_clips->size() == 1)
          for (int i = 0; i < count; ++i)
            if (selected_clips->contains(id(s,i)))
              s.manager->GetIOSettings()->SetStringProp(IMP_FBX_CURRENT_TAKE_NAME,importer->GetTakeInfo(i)->mName);
        if (inventory_only || (selected_clips && selected_clips->isEmpty()))
          s.manager->GetIOSettings()->SetBoolProp(IMP_FBX_ANIMATION,false);
      } else s.clip_catalog = {}; // Preserve the full-load path for ambiguous take names.
    }
    if (s.has_clip_catalog) apply_actorx_rates(bytes, s.clip_catalog, stop);
    if (s.has_clip_catalog && !inventory_only && selected_clips) {
      if (auto selectedBytes = select_fbx_takes(bytes,s.clip_catalog,*selected_clips,stop)) {
        if (qEnvironmentVariableIsSet("FORMAVIEW_EXPORT_PROFILE")) {
          std::fprintf(stderr,"export_profile selected_binary_bytes=%lld original_bytes=%lld\n",static_cast<long long>(selectedBytes->size()),static_cast<long long>(bytes.size()));
          std::fflush(stderr);
        }
        selectedStream=std::make_unique<Stream>(std::move(*selectedBytes),limits.input_bytes,stop,false);
        if (!importer->Initialize(selectedStream.get(),nullptr,format,s.manager->GetIOSettings()))
          invalid(importer->GetStatus().GetErrorString());
      }
    }
    auto *callback =
        FbxEmbeddedFileCallback::Create(s.manager.get(), "source media");
    callback->RegisterReadFunction(read_media, &s);
    importer->SetEmbeddedFileReadCallback(callback);
    importer->SetProgressCallback(progress, &s);
    bool imported;
    { ProfileStage importProfile("sdk_import"); imported = importer->Import(s.scene); }
    if (!imported) {
      s.check();
      invalid(importer->GetStatus().GetErrorString());
    }
    if (!s.callback_error.isEmpty())
      invalid(s.callback_error.toUtf8().constData());
    if (qEnvironmentVariableIsSet("FORMAVIEW_EXPORT_PROFILE")) {
      std::fprintf(stderr,"export_profile sdk_scene stacks=%d curves=%d nodes=%d\n",s.scene->GetSrcObjectCount<FbxAnimStack>(),s.scene->GetSrcObjectCount<FbxAnimCurve>(),s.scene->GetNodeCount());
      std::fflush(stderr);
    }
    for (qsizetype i = 0; i < s.clip_catalog.size(); ++i) {
      auto clip = s.clip_catalog[i].toObject();
      if (!clip.contains("fps")) clip["fps"] = fbx_timing::playback_rate(s.scene);
      s.clip_catalog[i] = clip;
    }
    { ProfileStage mediaProfile("preload_media"); s.preload_media(); }
  } else
    invalid("Unsupported scene input");
  s.check();
  if (s.scene->GetNodeCount() > static_cast<int>(limits.bones) ||
      s.scene->GetSrcObjectCount<FbxAnimStack>() >
          static_cast<int>(limits.clips))
    throw sk::Failure(ErrorCode::ResourceLimit,
                      "Scene node/clip budget exceeded");
  std::uint64_t elements{};
  ProfileStage inventoryProfile("scene_inventory");
  for (int i = 0; i < s.scene->GetSrcObjectCount<FbxMesh>(); ++i) {
    const auto *mesh = s.scene->GetSrcObject<FbxMesh>(i);
    elements += static_cast<std::uint64_t>(mesh->GetControlPointsCount()) +
                mesh->GetPolygonVertexCount();
  }
  for (int i = 0; i < s.scene->GetSrcObjectCount<FbxAnimCurve>(); ++i)
    elements += s.scene->GetSrcObject<FbxAnimCurve>(i)->KeyGetCount();
  if (elements > limits.elements)
    throw sk::Failure(ErrorCode::ResourceLimit,
                      "Scene geometry/animation element budget exceeded");
  return Document(std::move(impl));
}
QJsonObject Document::inspect() const {
  auto &s = impl_->source;
  QJsonArray clips;
  for (int i = 0; i < s.scene->GetSrcObjectCount<FbxAnimStack>(); ++i) {
    auto *stack = s.scene->GetSrcObject<FbxAnimStack>(i);
    const auto span = stack->GetLocalTimeSpan();
    clips.append(QJsonObject{
        {"id", id(s, i)},
        {"name", QString::fromUtf8(stack->GetName())},
        {"start", span.GetStart().GetSecondDouble()},
        {"end", span.GetStop().GetSecondDouble()},
        {"fps", fbx_timing::playback_rate(s.scene)}});
  }
  if (s.has_clip_catalog) clips = s.clip_catalog;
  return {{"clips", clips},
          {"has_mesh", s.declared_mesh.value_or(s.scene->GetSrcObjectCount<FbxMesh>() > 0)},
          {"nodes", s.scene->GetNodeCount()},
          {"meshes", s.scene->GetSrcObjectCount<FbxMesh>()},
          {"losses", s.losses},
          {"source_metadata", s.metadata},
          {"root_motion", "source"}};
}
QByteArray Document::encode(const QJsonObject &options, QJsonObject &result, bool validate_static_only) {
  ProfileStage profile("scene_encode");
  ProfileStage preparationProfile("geometry_skin_axes_prepare");
  auto &s = impl_->source;
  const auto source = inspect();
  QJsonArray selected, exported;
  if (options.contains("clip_ids"))
    selected = options["clip_ids"].toArray();
  else if (options.contains("clip_id"))
    selected.append(options["clip_id"]);
  std::vector<FbxAnimStack *> remove;
  for (const auto &v : source["clips"].toArray()) {
    if (selected.contains(v.toObject()["id"]))
      exported.append(v);
  }
  if (selected.size() != exported.size())
    invalid("Select existing source clip IDs");
  const auto stackCount = s.scene->GetSrcObjectCount<FbxAnimStack>();
  for (int i = 0; i < stackCount; ++i) {
    auto *stack = s.scene->GetSrcObject<FbxAnimStack>(i);
    bool keep = false;
    if (s.has_clip_catalog) {
      for (const auto &v : exported)
        if (v.toObject()["name"].toString() == QString::fromUtf8(stack->GetName())) { keep = true; break; }
    } else keep = selected.contains(id(s,i));
    if (!keep) remove.push_back(stack);
  }
  if (static_cast<std::size_t>(stackCount) - remove.size() !=
      static_cast<std::size_t>(exported.size()))
    invalid("Selected animation stack count does not match the imported scene");
  for (auto *stack : remove)
    stack->Destroy();
  if (s.scene->GetSrcObjectCount<FbxAnimStack>()) {
    auto *first = s.scene->GetSrcObject<FbxAnimStack>(0);
    s.scene->SetCurrentAnimationStack(first);
    // An extracted take may have a different source FPS from the enclosing
    // file. This edits the display rate only; never scale the curve times.
    const auto fps = exported.first().toObject()["fps"].toDouble();
    if (fps > 0 && fps != fbx_timing::playback_rate(s.scene))
      fbx_timing::set_playback_rate(s.scene->GetGlobalSettings(), fps);
    auto span = first->GetLocalTimeSpan();
    for (int i = 1; i < s.scene->GetSrcObjectCount<FbxAnimStack>(); ++i) {
      const auto next = s.scene->GetSrcObject<FbxAnimStack>(i)->GetLocalTimeSpan();
      span.Set(std::min(span.GetStart(), next.GetStart()), std::max(span.GetStop(), next.GetStop()));
    }
    s.scene->GetGlobalSettings().SetTimelineDefaultTimeSpan(span);
  }
  if (!options["include_mesh"].toBool(true)) {
    for (int i = 0; i < s.scene->GetNodeCount(); ++i)
      if (auto *node = s.scene->GetNode(i); node->GetMesh())
        node->SetNodeAttribute(nullptr);
    while (s.scene->GetSrcObjectCount<FbxMesh>()) {
      auto *mesh = s.scene->GetSrcObject<FbxMesh>(0);
      if (mesh->GetDeformerCount(FbxDeformer::eBlendShape))
        s.loss("morph_mesh_omitted",
               "Animation-only output omits mesh-based blend shapes.");
      mesh->Destroy();
    }
  }
  const auto axes = options["output_axes"].toString("source"),
             unit = options["output_unit"].toString("source");
  ExactBindings bindings(s, axes, unit);
  bindings.tag();
  if (axes != "source")
    axis_system(axes).DeepConvertScene(s.scene);
  const QMap<QString, double> units{
      {"m", 1}, {"cm", .01}, {"mm", .001}, {"in", .0254}};
  if (unit != "source") {
    if (!units.contains(unit))
      invalid("Unknown output unit");
    FbxSystemUnit(units[unit] * 100).ConvertScene(s.scene);
  }
  s.check();
  result = source;
  result["clips"] = exported;
  result["losses"] = s.losses;
  result["output_coordinates"] = QJsonObject{
      {"preset", axes},
      {"unit", unit},
      {"metres_per_unit",
       s.scene->GetGlobalSettings().GetSystemUnit().GetScaleFactor() / 100.0}};
  result["embedded_media"] = s.media.size();
  // The static batch preflight has already parsed all geometry, checked
  // dependencies, bindings, axis/unit conversion and losses. Only the
  // approved convert needs SDK serialization and binary bind restoration.
  if (validate_static_only) return {};
  Stream stream({}, s.limits.decoded_bytes, s.stop, true);
  preparationProfile.finish();
  ProfileStage writerProfile("fbx_write");
  const std::unique_ptr<FbxExporter, Destroy> exporter(
      FbxExporter::Create(s.manager.get(), "output"));
  const auto format =
      s.manager->GetIOPluginRegistry()->FindWriterIDByDescription(
          "FBX binary (*.fbx)");
  if (!exporter->Initialize(&stream, nullptr, format,
                            s.manager->GetIOSettings()))
    invalid(exporter->GetStatus().GetErrorString());
  auto *callback =
      FbxEmbeddedFileCallback::Create(s.manager.get(), "output media");
  callback->RegisterWriteFunction(write_media, &s);
  exporter->SetEmbeddedFileWriteCallback(callback);
  exporter->SetProgressCallback(progress, &s);
  if (!exporter->Export(s.scene)) {
    s.check();
    invalid(exporter->GetStatus().GetErrorString());
  }
  s.check();
  if (stream.GetError())
    throw sk::Failure(ErrorCode::ResourceLimit,
                      "FBX output byte budget exceeded");
  writerProfile.finish();
  return restore_fbx_bind_matrices(stream.data, bindings.records, s.limits.decoded_bytes, s.stop);
}
QJsonObject execute(const QJsonObject &request, const AccessScope &scope,
                    sk::Limits limits, std::stop_token stop,
                    std::span<const InputSnapshot> protected_inputs,
                    const std::function<void(const QJsonObject &)> &observer,
                    std::span<const std::filesystem::path> reserved,
                    const std::filesystem::path &approved) {
  const auto operationName = request["operation"].toString().toUtf8();
  ProfileStage profile(operationName.constData());
  std::vector<InputLease> leases;
  std::vector<InputSnapshot> inputs(protected_inputs.begin(),
                                    protected_inputs.end());
  QJsonArray sources, references;
  std::uint64_t total{};
  const auto load = [&](const std::filesystem::path &path) {
    ProfileStage loadProfile("source_snapshot_and_read");
    // Even missing or out-of-scope resources remain source paths. A tolerated
    // texture-read loss must never make that path eligible for publication.
    InputSnapshot referenced;
    referenced.resolved_path = path.lexically_normal();
    inputs.push_back(referenced);
    const auto reference = QString::fromStdWString(referenced.resolved_path.wstring());
    if (!references.contains(reference))
      references.append(reference);
    auto lease = InputLease::open(scope, path, limits.input_bytes, stop);
    const auto snapshot_value = lease.snapshot();
    if (snapshot_value.size_bytes > limits.input_bytes - total)
      throw sk::Failure(ErrorCode::ResourceLimit,
                        "Scene input byte budget exceeded");
    total += snapshot_value.size_bytes;
    QFile file(QString::fromStdWString(
        imaging::nativeImagePath(snapshot_value.resolved_path).wstring()));
    if (!file.open(QIODevice::ReadOnly))
      throw sk::Failure(ErrorCode::Io, "Cannot read scene input");
    const auto data = file.readAll();
    if (static_cast<std::uint64_t>(data.size()) != snapshot_value.size_bytes ||
        QCryptographicHash::hash(data, QCryptographicHash::Sha256)
                .toHex()
                .toStdString() != snapshot_value.content_sha256)
      throw sk::Failure(ErrorCode::InputChanged,
                        "Scene input changed while reading");
    inputs.push_back(snapshot_value);
    sources.append(snapshot(snapshot_value));
    leases.push_back(std::move(lease));
    return data;
  };
  const auto path =
      std::filesystem::path(request["input"].toString().toStdWString());
  const auto bytes = load(path);
  const auto input = leases.front().snapshot();
  const auto operation = request["operation"].toString();
  const auto options = request["options"].toObject();
  QJsonArray selected;
  if (options.contains("clip_ids")) selected = options["clip_ids"].toArray();
  else if (options.contains("clip_id")) selected.append(options["clip_id"]);
  const bool abc = QFileInfo(QString::fromStdWString(input.resolved_path.wstring()))
                       .suffix().compare("abc", Qt::CaseInsensitive) == 0;
  if (!abc && (options.contains("abc_sample") || options.contains("abc_seconds") ||
               options.contains("abc_source_sha256")))
    invalid("abc_sample applies only to ABC inputs");
  // The previewed frame is bound to the previewed content, not only its path.
  if (options.contains("abc_source_sha256") &&
      options["abc_source_sha256"].toString().compare(
          QString::fromStdString(input.content_sha256), Qt::CaseInsensitive))
    throw sk::Failure(ErrorCode::InputChanged,
                      "ABC source changed since the previewed frame");
  // One bounded, worker-local prepared output bridges preflight -> convert.
  // Only self-contained FBX is eligible: dependencies (including failed reads)
  // disable reuse. The primary source is freshly leased and hashed above.
  struct PreparedOutput { QByteArray key, encoded; QJsonObject result; };
  static thread_local PreparedOutput prepared;
  auto canonicalRequest = request;
  for (const auto *key : {"operation", "approval_digest", "acknowledge_losses"})
    canonicalRequest.remove(key);
  const QJsonObject cacheIdentity{{"input",snapshot(input)},{"request",canonicalRequest},
    {"limits",QJsonArray{qint64(limits.input_bytes),qint64(limits.decoded_bytes),
                         qint64(limits.chunks),qint64(limits.bones),qint64(limits.clips),qint64(limits.elements)}}};
  const auto cacheKey = QJsonDocument(cacheIdentity).toJson(QJsonDocument::Compact);
  const bool reuse = operation == "convert" && !prepared.key.isEmpty() && prepared.key == cacheKey;
  std::optional<Document> document;
  if (!reuse)
    document.emplace(Document::read(input.resolved_path, bytes, load, limits, stop,
                                    operation == "inspect", operation == "inspect" ? nullptr : &selected,
                                    &options));
  if (operation == "inspect") {
    auto result = document->inspect();
    result["version"] = 1;
    result["input"] = snapshot(input);
    result["sources"] = sources;
    result["referenced_sources"] = references;
    return result;
  }
  model_export::validate_options(options);
  if (options.contains("bake_policy") || options.contains("bake_memory_mib") ||
      options.contains("max_sample_subdivisions"))
    invalid("FBX bake options require a PSA animation");
  for (const auto key_name :
       {"reference", "animation", "companion", "pairing_policy"})
    if (options.contains(key_name))
      invalid("Pairing files are only supported for ActorX inputs");
  if (options.contains("coordinates") && options["coordinates"] != "source")
    invalid("Scene inputs use their source coordinate convention");
  const auto mode = request["conflict"].toString("skip");
  if (mode != "skip" && mode != "rename" && mode != "overwrite")
    invalid("Unknown conflict policy");
  const auto conflict = mode == "rename"      ? ConflictPolicy::Rename
                        : mode == "overwrite" ? ConflictPolicy::Overwrite
                                              : ConflictPolicy::Skip;
  const auto destination =
      std::filesystem::path(request["output"].toString().toStdWString());
  const std::filesystem::path tree(request.value("output_tree_root").toString().toStdWString());
  const auto output =
      approved.empty()
          ? allocate_output(scope, destination, input, conflict, reserved, stop, tree)
          : inspect_output(scope, approved, input, conflict, tree);
  if (QFileInfo(QString::fromStdWString(output.path.wstring()))
          .suffix()
          .compare("fbx", Qt::CaseInsensitive))
    invalid("Output requires .fbx suffix");
  if (conflict == ConflictPolicy::Rename && output.exists)
    throw sk::Failure(ErrorCode::Conflict,
                      "Approved name is occupied; preflight again");
  require_output_not_input(output, inputs);
  const bool static_preflight = operation == "preflight" && options["static_mesh"].toBool();
  QJsonObject result;
  QByteArray encoded;
  if (reuse) {
    encoded = std::move(prepared.encoded); result = std::move(prepared.result);
    prepared = {};
    if (qEnvironmentVariableIsSet("FORMAVIEW_EXPORT_PROFILE"))
      std::fprintf(stderr,"export_profile prepared_output_hit\n");
  } else {
    encoded = document->encode(options, result, static_preflight);
    if (options["static_mesh"].toBool() && !result["has_mesh"].toBool())
      invalid("Static FBX batch input has no mesh");
  }
  if (operation == "preflight") {
    prepared = {};
    if (!static_preflight &&
        QFileInfo(QString::fromStdWString(input.resolved_path.wstring())).suffix().compare("fbx",Qt::CaseInsensitive)==0 &&
        sources.size()==1 && references.size()==1 && result["losses"].toArray().isEmpty() &&
        encoded.size() <= 32*1024*1024)
      prepared = {cacheKey,encoded,result};
  }
  auto canonical = request;
  canonical.remove("operation");
  canonical.remove("approval_digest");
  canonical.remove("acknowledge_losses");
  QJsonArray roots_in, roots_out;
  for (const auto &root : scope.input_roots)
    roots_in.append(QString::fromStdWString(root.wstring()));
  for (const auto &root : scope.output_roots)
    roots_out.append(QString::fromStdWString(root.wstring()));
  const QJsonObject approval_data{
      {"request", canonical},
      {"sources", sources},
      {"referenced_sources", references},
      {"losses", result["losses"]},
      {"scope_inputs", roots_in},
      {"scope_outputs", roots_out},
      {"overwrite", scope.allow_overwrite},
      {"output", QString::fromStdWString(output.path.wstring())},
      {"policy", QString::fromStdString(scope.policy_revision)},
      {"implementation", "M12-scene-v7-take-time"}};
  const auto approval = QString::fromLatin1(
      QCryptographicHash::hash(
          QJsonDocument(approval_data).toJson(QJsonDocument::Compact),
          QCryptographicHash::Sha256)
          .toHex());
  result["version"] = 1;
  result["input"] = snapshot(input);
  result["sources"] = sources;
  result["referenced_sources"] = references;
  result["target"] = "fbx";
  result["output"] = QString::fromStdWString(output.path.wstring());
  result["output_exists"] = output.exists;
  result["approval_digest"] = approval;
  if (static_preflight)
    result["validation_stage"] = "scene-and-options";
  else
    result["encoded_bytes"] = encoded.size();
  if (operation == "preflight")
    return result;
  if (operation != "convert")
    invalid("Unknown scene operation");
  if (request["approval_digest"] != approval)
    throw sk::Failure(
        ErrorCode::InputChanged,
        "Scene sources or export options changed; preflight again");
  if (!result["losses"].toArray().isEmpty() &&
      request["acknowledge_losses"] != true)
    invalid("Scene export losses require acknowledgement");
  const auto hash = QString::fromLatin1(
      QCryptographicHash::hash(encoded, QCryptographicHash::Sha256).toHex());
  ProfileStage commitProfile("transaction_write_commit");
  OutputTransaction transaction(scope, output.path, input, conflict, inputs, tree);
  const auto notify = [&](const OutputIntent &intent) {
    if (observer)
      observer(
          {{"temporary", QString::fromStdWString(intent.temporary.wstring())},
           {"destination",
            QString::fromStdWString(intent.destination.wstring())},
           {"file_identity", QString::fromStdString(intent.file_identity)},
           {"output_sha256", hash},
           {"result", result}});
  };
  notify(transaction.temporary());
  transaction.write(
      std::as_bytes(
          std::span(encoded.constData(), static_cast<size_t>(encoded.size()))),
      stop);
  const auto committed = transaction.commit(stop, notify);
  result["status"] = committed.skipped ? "skipped" : "succeeded";
  result["committed_output"] =
      QString::fromStdWString(committed.path.wstring());
  if (!committed.skipped)
    result["output_sha256"] = hash;
  return result;
}
} // namespace formaview::scene_export
