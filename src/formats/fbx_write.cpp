#include "formaview/fbx.hpp"
#include "formaview/image_path.hpp"
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include "fbx_timing.hpp"
#include <limits>
#include <memory>
#include <optional>
#include <set>
#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#endif

namespace formaview::skeletal {
namespace {
// The product service exports to bounded memory and lets OutputTransaction own
// the only filesystem publication. A killed preflight cannot leave SDK files.
class ExportStream final : public FbxStream {
public:
    std::vector<std::byte> data;
    ExportStream(std::uint64_t limit, std::stop_token stop)
        : limit_(std::min<std::uint64_t>(limit, LONG_MAX)), stop_(stop) {}
    EState GetState() override { return open_ ? eOpen : eClosed; }
    bool Open(void *) override { open_ = true; position_ = 0; return true; }
    bool Close() override { open_ = false; position_ = 0; return true; }
    bool Flush() override { return !error_; }
    int Write(const void *source, int size) override {
        if (error_ || stop_.stop_requested() || size < 0 ||
            static_cast<std::uint64_t>(size) > limit_ - position_) {
            error_ = 1;
            return 0;
        }
        try {
            const auto end = position_ + static_cast<std::size_t>(size);
            if (end > data.size()) data.resize(end);
            if (size) std::memcpy(data.data() + position_, source, static_cast<std::size_t>(size));
            position_ = end;
            return size;
        } catch (const std::bad_alloc &) { error_ = 1; return 0; }
    }
    int Read(void *destination, int size) const override {
        if (size < 0 || position_ > data.size()) return 0;
        const auto count = std::min(static_cast<std::size_t>(size), data.size() - position_);
        if (count) std::memcpy(destination, data.data() + position_, count);
        position_ += count;
        return static_cast<int>(count);
    }
    int GetReaderID() const override { return -1; }
    int GetWriterID() const override { return -1; }
    void Seek(const FbxInt64 &offset, const FbxFile::ESeekPos &origin) override {
        const auto base = origin == FbxFile::eBegin ? 0LL : origin == FbxFile::eEnd
            ? static_cast<FbxInt64>(data.size()) : static_cast<FbxInt64>(position_);
        if (offset < -base || offset > static_cast<FbxInt64>(limit_) - base) { error_ = 1; return; }
        position_ = static_cast<std::size_t>(base + offset);
    }
    long GetPosition() const override { return static_cast<long>(position_); }
    void SetPosition(long value) override {
        if (value < 0 || static_cast<std::uint64_t>(value) > limit_) { error_ = 1; return; }
        position_ = static_cast<std::size_t>(value);
    }
    int GetError() const override { return error_; }
    void ClearError() override {} // Budget/cancellation errors are sticky.
private:
    std::uint64_t limit_;
    std::stop_token stop_;
    mutable std::size_t position_{};
    bool open_{};
    int error_{};
};
void cancelled(std::stop_token stop) {
    if (stop.stop_requested())
        throw Failure(ErrorCode::Cancelled, "FBX export cancelled");
}
bool progress(void *user, float, const char *) {
    return !static_cast<std::stop_token *>(user)->stop_requested();
}
// FBX 2014 (7.4) stores legacy KTime ticks. The SDK converts from its
// internal tick rate on export. Round once, using the same clock for the
// scene, stack, terminal hold and every curve, rather than truncating seconds.
FbxTime animation_time(double seconds) {
    return FbxTime(std::llround(seconds * static_cast<double>(FBXSDK_TC_SECOND)));
}
FbxAMatrix sdk_matrix(const Matrix4 &value) {
    FbxAMatrix m;
    for (int row = 0; row < 4; ++row)
        for (int col = 0; col < 4; ++col)
            m[row][col] = value[static_cast<std::size_t>(col * 4 + row)];
    return m;
}
FbxVector4 rotation(const Transform &t) {
    FbxAMatrix m;
    m.SetQ(FbxQuaternion(t.rotation.x, t.rotation.y, t.rotation.z, t.rotation.w));
    return m.GetR();
}
std::string utf8(const std::filesystem::path &p) {
    const auto s = p.u8string();
    return {reinterpret_cast<const char *>(s.data()), s.size()};
}
struct Temporary {
    std::filesystem::path path;
    ~Temporary() {
        std::error_code ec;
        if (!path.empty())
            std::filesystem::remove(path, ec);
    }
};
void convention(const Coordinates &c) {
    if (c.up != Axis::PositiveZ || c.forward != Axis::PositiveX || c.handedness != Handedness::Right ||
        !c.metres_per_unit || std::abs(*c.metres_per_unit - 0.01) > 1e-12)
        throw Failure(
            ErrorCode::Unsupported,
            "Writer requires explicit verified Z-up/X-forward right-handed centimetre numerical convention");
}
FbxAxisSystem output_axes(FbxAxisPreset preset) {
    using A = FbxAxisSystem;
    switch (preset) {
    case FbxAxisPreset::Source:
        return A(A::eZAxis, static_cast<A::EFrontVector>(-A::eParityEven), A::eRightHanded);
    case FbxAxisPreset::Maya:
    case FbxAxisPreset::Houdini: return A::MayaYUp;
    case FbxAxisPreset::Unreal:
        return A(A::eZAxis, static_cast<A::EFrontVector>(-A::eParityEven), A::eLeftHanded);
    case FbxAxisPreset::Max:
    case FbxAxisPreset::Blender: return A::Max;
    case FbxAxisPreset::Cinema4D:
    case FbxAxisPreset::Unity:
        return A(A::eYAxis, static_cast<A::EFrontVector>(-A::eParityOdd), A::eLeftHanded);
    }
    throw Failure(ErrorCode::InvalidArgument, "Invalid output axis preset");
}
} // namespace
std::string fbx_writer_version() { return FBXSDK_VERSION_STRING; }
static FbxWriteResult write_actor_fbx(const ActorAsset &a, std::size_t first_clip, const std::filesystem::path &output,
                              const ActorAsset *paired, const FbxWriteOptions &options, bool model_only,
                              std::vector<std::byte> *encoded = nullptr,
                              std::span<const std::size_t> clips = {},
                              std::vector<FbxWriteResult> *clip_results = nullptr,
                              bool validate_only = false) {
    cancelled(options.stop);
    if (!model_only && (!a.animation || first_clip >= a.sequences.size() || a.bones.empty()))
        throw Failure(ErrorCode::InvalidArgument, "Writer requires an ActorX animation first_clip");
    convention(a.source.coordinates);
    const auto target_axes = output_axes(options.output_axes);
    if (!std::isfinite(options.output_metres_per_unit) || options.output_metres_per_unit <= 0 ||
        options.output_metres_per_unit > 1e6 || options.output_metres_per_unit < 1e-9)
        throw Failure(ErrorCode::InvalidArgument, "Invalid output length unit");
    if (!std::isfinite(options.max_world_matrix_error) || options.max_world_matrix_error <= 0 ||
        !std::isfinite(options.fallback_error_limit) ||
        (options.fallback_error_limit != 0 && options.fallback_error_limit < options.max_world_matrix_error) ||
        (options.max_sample_subdivisions && !std::has_single_bit(options.max_sample_subdivisions)))
        throw Failure(ErrorCode::InvalidArgument, "Invalid FBX bake accuracy or subdivision limit");
    if (model_only && (a.animation || !a.mesh || !options.include_mesh || options.psa_config))
        throw Failure(ErrorCode::InvalidArgument, "Model export requires a PSK mesh without animation options");
    std::vector<std::size_t> selection;
    if (!model_only) {
        if (clips.empty()) selection.push_back(first_clip);
        else selection.assign(clips.begin(), clips.end());
    }
    if (selection.size() > options.limits.clips)
        throw Failure(ErrorCode::ResourceLimit, "Too many selected clips");
    std::set<std::size_t> unique_clips;
    for (const auto selected : selection)
        if (selected >= a.sequences.size() || !unique_clips.insert(selected).second)
            throw Failure(ErrorCode::InvalidArgument, "Clip indices must exist and be distinct");
    if (clip_results) clip_results->clear();
    const Sequence model_sequence{};
    const auto &first_sequence = model_only ? model_sequence : a.sequences[first_clip];
    for (const auto selected : selection) {
    const auto &seq = a.sequences[selected];
    if (seq.frame_count <= 0 || !std::isfinite(seq.fps) || seq.fps <= 0 || !seq.uniform_key_deltas)
        throw Failure(ErrorCode::Unsupported, "Invalid or unsupported first_clip timing");
    const auto maximum_seconds = static_cast<double>(FBXSDK_TC_INFINITY) / FBXSDK_TC_LEGACY_SECOND;
    if (!std::isfinite(seq.time.source_end_seconds) || seq.time.source_end_seconds <= 0 ||
        seq.time.source_end_seconds >= maximum_seconds || seq.fps > FBXSDK_TC_SECOND ||
        animation_time(seq.time.source_end_seconds).Get() < seq.frame_count)
        throw Failure(ErrorCode::Unsupported, "Clip duration exceeds FBX tick range");
    }
    const auto name_supported = [](const std::string &name) {
        return !name.empty() &&
               std::all_of(name.begin(), name.end(), [](unsigned char c) { return c >= 32 && c < 127; });
    };
    for (const auto selected : selection)
        if (!name_supported(a.sequences[selected].source.original_name))
            throw Failure(ErrorCode::Unsupported,
                          "ActorX writer currently requires ASCII names; source bytes are retained by reader");
    auto pairing = !model_only && paired ? pair(a, *paired, 1e-4, options.pairing_policy) : Pairing{};
    if (model_only) {
        paired = &a;
        pairing.compatible = true;
        for (std::size_t j = 0; j < a.bones.size(); ++j) {
            if (!a.bones[j].default_local_valid || !a.bones[j].bind_world)
                throw Failure(ErrorCode::Unsupported, "Model skeleton requires valid reference transforms");
            pairing.animation_to_mesh.push_back(static_cast<std::uint32_t>(j));
            pairing.parents.push_back(a.bones[j].parent);
        }
    }
    if (!paired && std::any_of(a.bones.begin(), a.bones.end(),
                               [](const auto &bone) { return !bone.default_local_valid; }))
        throw Failure(ErrorCode::Unsupported,
                      "PSA reference records are placeholders; supply an explicit reference PSK");
    if (options.psa_config && !paired)
        throw Failure(ErrorCode::InvalidArgument, "PSA companion requires a paired reference PSK");
    if (paired) {
        convention(paired->source.coordinates);
        if (!pairing.compatible)
            throw Failure(ErrorCode::InvalidArgument,
                          "PSK pairing failed: " +
                              (pairing.reasons.empty() ? std::string{} : pairing.reasons.front()));
        for (const auto selected : selection)
            (void)evaluate_paired(a, pairing, selected, 0, options.psa_config, options.stop);
    }
    std::set<std::string> names;
    for (const auto &b : a.bones)
        if (!name_supported(b.source.original_name) || !names.insert(b.source.original_name).second)
            throw Failure(ErrorCode::Unsupported,
                          "Writer requires nonempty unique ASCII bone names; reader retains source bytes");
    std::uint64_t initial_samples{};
    for (const auto selected : selection) {
        const auto count = static_cast<std::uint64_t>(a.sequences[selected].frame_count) + 1;
        if (count > options.limits.elements - initial_samples)
            throw Failure(ErrorCode::ResourceLimit, "Combined animation sample budget exceeded");
        initial_samples += count;
    }
    auto total_curve_samples = initial_samples;
    if (initial_samples > options.limits.elements || a.bones.size() > options.limits.bones)
        throw Failure(ErrorCode::ResourceLimit, "FBX animation work budget exceeded");
    struct CurveProfile {
        std::vector<std::array<bool, 3>> constant; // translation, rotation, scale
        std::uint64_t rotation_channels{}, source_keys{};
    };
    std::vector<CurveProfile> profiles;
    // A bone can be held throughout the first stack or the opening frames.
    // Discover its first actual motion before scoring charts across all stacks.
    std::vector<std::optional<Vec3>> opening_axis(model_only ? 0 : a.bones.size());
    std::uint64_t estimate{}, remaining_refinement_cost{};
    const auto charge = [&](std::uint64_t count, std::uint64_t bytes) {
        if (count > (options.limits.decoded_bytes - estimate) / bytes)
            throw Failure(ErrorCode::ResourceLimit, "FBX source curve/mesh estimate exceeds export budget; "
                          "use plan_fbx_clips with fewer clips per file or raise bake_memory_mib");
        estimate += count * bytes;
    };
    // Reserve source keys for ALL stacks before allowing any one stack to
    // refine. Include the audit and both generations of the adaptive grid.
    constexpr std::uint64_t grid_bytes = 64;
    charge(initial_samples, grid_bytes);
    for (const auto selected : selection) {
        const auto &seq = a.sequences[selected];
        const auto pose_at = [&](double seconds) {
            return paired ? evaluate_paired(a, pairing, selected, seconds, options.psa_config, options.stop)
                          : evaluate(a, selected, seconds, options.stop);
        };
        const auto first = pose_at(0);
        CurveProfile profile;
        profile.constant.assign(a.bones.size(), {true, true, true});
        const auto same_vector = [](const Vec3 &x, const Vec3 &y) {
            return x.x == y.x && x.y == y.y && x.z == y.z;
        };
        for (std::int32_t frame = 1; frame < seq.frame_count; ++frame) {
            const auto pose = pose_at(static_cast<double>(frame) / seq.fps);
            for (std::size_t j = 0; j < a.bones.size(); ++j) {
                const auto &x = first.local[j], &y = pose.local[j];
                auto &constant = profile.constant[j];
                constant[0] &= same_vector(x.translation, y.translation);
                constant[2] &= same_vector(x.scale, y.scale);
                const auto &q = x.rotation, &r = y.rotation;
                constant[1] &= (q.x == r.x && q.y == r.y && q.z == r.z && q.w == r.w) ||
                               (q.x == -r.x && q.y == -r.y && q.z == -r.z && q.w == -r.w);
                if (!constant[1] && !opening_axis[j]) {
                    FbxAMatrix from, to;
                    from.SetR(rotation(x));
                    to.SetR(rotation(y));
                    const auto delta = (to * from.Inverse()).GetQ();
                    const auto length = std::hypot(delta[0], delta[1], delta[2]);
                    if (length > 1e-10)
                        opening_axis[j] = Vec3{delta[0] / length, delta[1] / length, delta[2] / length};
                }
            }
        }
        // Each stack owns its constants: different clips may have different held poses.
        // Reserve fixed curve/profile overhead as well as 256 bytes per actual key.
        charge(a.bones.size(), 9 * 4096);
        for (const auto &constant : profile.constant)
            for (std::size_t group = 0; group < 3; ++group) {
                const auto keys = 3 * (constant[group] ? 1ULL : static_cast<std::uint64_t>(seq.frame_count) + 1);
                charge(keys, 256);
                profile.source_keys += keys;
                if (group == 1 && !constant[group]) profile.rotation_channels += 3;
            }
        // Cost of adding one midpoint to each moving source interval.
        // Already bounded by the charged grid and uncompressed source keys.
        if (profile.rotation_channels)
            remaining_refinement_cost += (profile.rotation_channels * 256 + grid_bytes) *
                                         static_cast<std::uint64_t>(seq.frame_count - 1);
        profiles.push_back(std::move(profile));
    }
    if (paired && options.include_mesh) {
        const auto &m = *paired->mesh;
        // ActorAsset is a public value type, so callers may supply data that
        // did not pass through the ActorX reader's index/domain checks.
        if (m.points.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()) ||
            (!m.normals.empty() && m.normals.size() != m.points.size()) ||
            (!m.colours.empty() && m.colours.size() != m.wedges.size()))
            throw Failure(ErrorCode::InvalidArgument, "Invalid FBX mesh attribute domains");
        for (const auto &w : m.wedges) {
            cancelled(options.stop);
            if (w.point >= m.points.size() || w.material >= m.materials.size())
                throw Failure(ErrorCode::InvalidArgument, "FBX mesh wedge index out of range");
        }
        for (const auto &face : m.faces) {
            cancelled(options.stop);
            if (face.material >= m.materials.size() ||
                std::any_of(face.wedges.begin(), face.wedges.end(),
                            [&](auto index) { return index >= m.wedges.size(); }))
                throw Failure(ErrorCode::InvalidArgument, "FBX mesh face index out of range");
        }
        for (const auto &[name, uv] : m.extra_uvs) {
            (void)name;
            if (uv.size() != m.wedges.size())
                throw Failure(ErrorCode::InvalidArgument, "Invalid FBX mesh UV domain");
        }
        for (const auto &w : m.weights) {
            cancelled(options.stop);
            if (w.point >= m.points.size() || w.bone >= paired->bones.size() || !std::isfinite(w.value))
                throw Failure(ErrorCode::InvalidArgument, "Invalid FBX skin influence");
        }
        charge(m.points.size(), 512);
        charge(m.faces.size(), 2048);
        charge(m.weights.size(), 256);
        for (const auto &w : m.weights)
            if (w.value < 0)
                throw Failure(ErrorCode::Unsupported,
                              "Negative source weights need a separately verified FBX link mode");
        for (const auto &material : m.materials)
            if (!name_supported(material.name))
                throw Failure(ErrorCode::Unsupported,
                              "ActorX material name encoding is not verified for writing");
        for (const auto &c : paired->chunks)
            if (c.name == "MRPHINFO" || c.name == "MRPHDATA")
                throw Failure(ErrorCode::Unsupported,
                              "Morph chunks are retained by reader but not supported by this writer");
    }
    if (validate_only) return {};
    // A normalized blend of nonnegative influences stays within the largest
    // influence error. Bound each influence over its bind-local point box, so
    // the animation audit also covers vertices away from the joint origin.
    struct SkinBounds {
        bool active{};
        std::array<double, 3> minimum{}, maximum{};
        Matrix4 correction{};
    };
    std::vector<SkinBounds> skin_bounds;
    std::vector<FbxAMatrix> sdk_bind_world;
    if (paired && options.include_mesh) {
        charge(a.bones.size(), sizeof(SkinBounds) + sizeof(FbxAMatrix) + sizeof(Matrix4) + sizeof(std::uint32_t));
        skin_bounds.resize(a.bones.size());
        sdk_bind_world.resize(a.bones.size());
        std::vector<Matrix4> source_inverse(a.bones.size());
        std::vector<std::uint32_t> mesh_to_animation(a.bones.size());
        for (std::size_t j = 0; j < a.bones.size(); ++j)
            mesh_to_animation[pairing.animation_to_mesh[j]] = static_cast<std::uint32_t>(j);
        for (std::size_t j = 0; j < paired->bones.size(); ++j) {
            cancelled(options.stop);
            const auto &source = *paired->bones[j].bind_world;
            const auto raw = sdk_matrix(source);
            sdk_bind_world[j].SetTRS(raw.GetT(), raw.GetR(), raw.GetS());
            Matrix4 retained{};
            for (int row = 0; row < 4; ++row)
                for (int col = 0; col < 4; ++col) {
                    retained[row * 4 + col] = sdk_bind_world[j][col][row];
                    const auto delta = std::abs(source[row * 4 + col] - retained[row * 4 + col]);
                    if (!std::isfinite(delta) || delta > 1e-4)
                        throw Failure(ErrorCode::Unsupported,
                                      "FBX bind transform cannot preserve source matrix accuracy: " +
                                          paired->bones[j].source.original_name);
                }
            source_inverse[j] = inverse(source);
            skin_bounds[mesh_to_animation[j]].correction = multiply(inverse(retained), source);
        }
        for (const auto &w : paired->mesh->weights) {
            cancelled(options.stop);
            if (w.value == 0) continue;
            const auto &point = paired->mesh->points[w.point];
            const auto &inv = source_inverse[w.bone];
            auto &bounds = skin_bounds[mesh_to_animation[w.bone]];
            for (std::size_t row = 0; row < 3; ++row) {
                const auto value = inv[row*4]*point.x + inv[row*4+1]*point.y + inv[row*4+2]*point.z + inv[row*4+3];
                if (!std::isfinite(value)) throw Failure(ErrorCode::Unsupported, "Nonfinite bind-local point");
                bounds.minimum[row] = bounds.active ? std::min(bounds.minimum[row], value) : value;
                bounds.maximum[row] = bounds.active ? std::max(bounds.maximum[row], value) : value;
            }
            bounds.active = true;
        }
    }
    const auto skin_error_bound = [&](std::size_t bone, const Matrix4 &actual, const Matrix4 &expected) {
        if (skin_bounds.empty() || !skin_bounds[bone].active) return 0.0;
        const auto &bounds = skin_bounds[bone];
        const auto adjusted = multiply(actual, bounds.correction);
        double result{};
        for (std::size_t row = 0; row < 3; ++row) {
            double low = adjusted[row*4+3] - expected[row*4+3], high = low;
            for (std::size_t col = 0; col < 3; ++col) {
                const auto delta = adjusted[row*4+col] - expected[row*4+col];
                const auto lower = delta * bounds.minimum[col], upper = delta * bounds.maximum[col];
                low += std::min(lower,upper); high += std::max(lower,upper);
            }
            const auto bound = std::max(std::abs(low), std::abs(high));
            if (!std::isfinite(bound)) throw Failure(ErrorCode::Unsupported, "Nonfinite FBX skin audit bound");
            result = std::max(result, bound);
        }
        return result;
    };
    (void)estimate; // Conservative cooperative admission, not an SDK allocator hard cap.
    const auto native_output =
        encoded ? std::filesystem::path{} : imaging::nativeImagePath(output);
    Temporary temporary;
    if (!encoded) {
    if (std::filesystem::exists(native_output))
        throw Failure(ErrorCode::Conflict, "FBX output already exists");
    if (!std::filesystem::is_directory(native_output.parent_path()))
        throw Failure(ErrorCode::Io, "FBX output directory does not exist");
    // Reserve a unique sibling without racing another writer. SDK writes only this private file.
    for (unsigned i = 0; i < 100; ++i) {
        auto candidate = output;
        candidate +=
            L".formaview-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(i) + L".tmp";
        auto native_candidate = imaging::nativeImagePath(candidate);
        HANDLE handle = CreateFileW(native_candidate.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                    FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle != INVALID_HANDLE_VALUE) {
            CloseHandle(handle);
            temporary.path = std::move(native_candidate);
            break;
        }
    }
    if (temporary.path.empty())
        throw Failure(ErrorCode::Io, "Cannot reserve FBX temporary output");
    }
    ExportStream stream(options.limits.decoded_bytes, options.stop);
    const auto destroy = [](FbxManager *p) {
        if (p)
            p->Destroy();
    };
    std::unique_ptr<FbxManager, decltype(destroy)> manager{FbxManager::Create(), destroy};
    if (!manager)
        throw Failure(ErrorCode::ResourceLimit, "FBX SDK manager allocation failed");
    auto *io = FbxIOSettings::Create(manager.get(), IOSROOT);
    manager->SetIOSettings(io);
    auto *scene = FbxScene::Create(manager.get(), "FormaView ActorX first_clip");
    scene->GetGlobalSettings().SetSystemUnit(FbxSystemUnit::cm);
    scene->GetGlobalSettings().SetAxisSystem(FbxAxisSystem(
        FbxAxisSystem::eZAxis, static_cast<FbxAxisSystem::EFrontVector>(-FbxAxisSystem::eParityEven),
        FbxAxisSystem::eRightHanded));
    fbx_timing::set_playback_rate(scene->GetGlobalSettings(), model_only ? 30.0 : first_sequence.fps);
    auto *info = FbxDocumentInfo::Create(manager.get(), "Source information");
    info->mTitle = model_only ? "ActorX model" : first_sequence.source.original_name.c_str();
    info->mAuthor = "FormaView";
    const auto provenance =
        "ActorX bounded-error Euler bake. Original source key samples and real seconds retained. "
        "Terminal hold at exclusive source end. PSA SHA256=" +
        a.source.identity.sha256 +
        "; reference PSK SHA256=" + (paired ? paired->source.identity.sha256 : "none") +
        "; RemoveTracks companion SHA256=" +
        (options.psa_config ? options.psa_config->source.identity.sha256 : "none") + "; pairing policy=" +
        (options.pairing_policy == PairingPolicy::ReferenceSkeleton ? "reference-skeleton"
                                                                    : "strict-records");
    info->mComment = model_only ? "ActorX source model; no animation generated" : provenance.c_str();
    scene->SetSceneInfo(info);
    std::vector<fbxsdk::FbxNode *> nodes;
    std::vector<FbxAMatrix> inverse_reference_rotations;
    const auto first_pose = model_only ? Pose{} : (paired
        ? evaluate_paired(a, pairing, selection.front(), 0, options.psa_config, options.stop)
        : evaluate(a, selection.front(), 0, options.stop));
    // Choose a fixed Euler chart per bone from equivalent axis bases. A rest
    // pose (or even the first frame) may put later motion near XYZ's Y=90
    // singularity. Minimise actual midpoint Euler interpolation error;
    // this only conditions the representation, the world-space audit below
    // still decides whether the result meets the unchanged accuracy contract.
    std::vector<std::array<FbxAMatrix, 8>> basis_candidates(model_only ? 0 : a.bones.size());
    std::vector<std::array<double, 8>> basis_scores(model_only ? 0 : a.bones.size());
    std::vector<std::array<double, 8>> basis_pitches(model_only ? 0 : a.bones.size());
    const std::array<FbxVector4, 7> offsets{{{0,0,0}, {90,0,0}, {-90,0,0},
        {0,90,0}, {0,-90,0}, {0,0,90}, {0,0,-90}}};
    if (!model_only) {
        for (std::size_t j = 0; j < a.bones.size(); ++j) {
            FbxAMatrix first; first.SetR(rotation(first_pose.local[j]));
            for (std::size_t c = 0; c < offsets.size(); ++c) {
                FbxAMatrix offset; offset.SetR(offsets[c]);
                basis_candidates[j][c] = (first * offset).Inverse();
            }
            // SLERP on an interval is rotation about a fixed axis. Align the
            // chart's Z axis with that motion: Rz(t) * R0 then has a linear Z
            // Euler channel, even for a large opening rotation. Axis-aligned
            // +/-90-degree charts alone can leave this arc badly conditioned.
            basis_candidates[j][7] = basis_candidates[j][0];
            if (opening_axis[j]) {
                const auto &[x, y, z] = *opening_axis[j];
                FbxQuaternion align = z < -0.999999999 ? FbxQuaternion(1,0,0,0)
                                                     : FbxQuaternion(-y,x,0,1+z);
                align.Normalize();
                FbxAMatrix chart; chart.SetQ(align);
                basis_candidates[j][7] = chart.Inverse();
            }
        }
        for (const auto selected : selection) {
            const auto &seq = a.sequences[selected];
            const auto sample = [&](double seconds) {
                return paired ? evaluate_paired(a, pairing, selected, seconds, options.psa_config, options.stop)
                              : evaluate(a, selected, seconds, options.stop);
            };
            auto start = sample(0);
            for (std::int64_t frame = 0; frame + 1 < seq.frame_count; ++frame) {
                const auto middle = sample((frame + .5) / seq.fps);
                auto finish = sample((frame + 1.0) / seq.fps);
                for (std::size_t j = 0; j < a.bones.size(); ++j) {
                    const auto matrix = [](const Transform &t) {
                        FbxAMatrix r; const auto &q = t.rotation;
                        r.SetQ(FbxQuaternion(q.x,q.y,q.z,q.w)); return r;
                    };
                    const auto r0 = matrix(start.local[j]), r1 = matrix(finish.local[j]), rm = matrix(middle.local[j]);
                    for (std::size_t c = 0; c < basis_candidates[j].size(); ++c) {
                        const auto &basis = basis_candidates[j][c];
                        const auto from = (basis * r0).GetR();
                        auto to = (basis * r1).GetR();
                        basis_pitches[j][c] = std::max({basis_pitches[j][c], std::abs(from[1]),
                            std::abs(to[1]), std::abs((basis * rm).GetR()[1])});
                        FbxVector4 alternate(to[0]+180, 180-to[1], to[2]+180);
                        double distance{}, alternate_distance{};
                        for (int axis = 0; axis < 3; ++axis) {
                            to[axis] += 360 * std::round((from[axis]-to[axis])/360);
                            alternate[axis] += 360 * std::round((from[axis]-alternate[axis])/360);
                            distance += (to[axis]-from[axis])*(to[axis]-from[axis]);
                            alternate_distance += (alternate[axis]-from[axis])*(alternate[axis]-from[axis]);
                        }
                        if (alternate_distance < distance) to = alternate;
                        FbxAMatrix interpolated; interpolated.SetR((from+to)*.5);
                        const auto expected = basis * rm;
                        for (int row = 0; row < 3; ++row) for (int col = 0; col < 3; ++col)
                            basis_scores[j][c] = std::max(basis_scores[j][c],
                                std::abs(interpolated[row][col]-expected[row][col]));
                    }
                }
                start = std::move(finish);
            }
        }
        // Low midpoint error alone can choose a chart grazing a pole elsewhere
        // in the clip. Weight by the chart Jacobian's conditioning as well.
        for (std::size_t j = 0; j < a.bones.size(); ++j)
            for (std::size_t c = 0; c < basis_scores[j].size(); ++c) {
                const auto cosine = std::cos(basis_pitches[j][c] * std::acos(-1.0) / 180.0);
                basis_scores[j][c] /= std::max(1e-12, cosine * cosine);
            }
    }
    nodes.reserve(a.bones.size());
    for (std::size_t j = 0; j < a.bones.size(); ++j) {
        cancelled(options.stop);
        const auto &b = a.bones[j];
        auto *n = fbxsdk::FbxNode::Create(scene, b.source.original_name.c_str());
        // Blender treats FBX "Root" model nodes as armature containers, dropping the
        // joint from its bone collection. LimbNode preserves the named root joint.
        auto *attribute = FbxSkeleton::Create(scene, b.source.original_name.c_str());
        attribute->SetSkeletonType(FbxSkeleton::eLimbNode);
        n->SetNodeAttribute(attribute);
        const auto &t = paired ? paired->bones[pairing.animation_to_mesh[j]].default_local : b.default_local;
        const auto best = model_only ? 0 : static_cast<std::size_t>(std::min_element(basis_scores[j].begin(), basis_scores[j].end()) - basis_scores[j].begin());
        const auto r = model_only ? rotation(t) : basis_candidates[j][best].Inverse().GetR();
        FbxAMatrix reference_rotation;
        reference_rotation.SetR(r);
        inverse_reference_rotations.push_back(reference_rotation.Inverse());
        n->LclTranslation.Set(FbxDouble3(t.translation.x, t.translation.y, t.translation.z));
        // PreRotation * LclRotation retains both animation and the unanimated
        // reference pose, irrespective of the fixed basis chosen above.
        n->SetRotationActive(true);
        n->SetPreRotation(fbxsdk::FbxNode::eSourcePivot, r);
        FbxAMatrix rest_rotation;
        rest_rotation.SetQ(FbxQuaternion(t.rotation.x, t.rotation.y, t.rotation.z, t.rotation.w));
        const auto rest_relative = (reference_rotation.Inverse() * rest_rotation).GetR();
        n->LclRotation.Set(FbxDouble3(rest_relative[0], rest_relative[1], rest_relative[2]));
        n->LclScaling.Set(FbxDouble3(t.scale.x, t.scale.y, t.scale.z));
        n->SetRotationOrder(fbxsdk::FbxNode::eSourcePivot, eEulerXYZ);
        n->SetTransformationInheritType(FbxTransform::eInheritRSrs);
        nodes.push_back(n);
    }
    for (std::size_t j = 0; j < nodes.size(); ++j) {
        const auto parent = paired ? pairing.parents[j] : a.bones[j].parent;
        (parent ? nodes[*parent] : scene->GetRootNode())->AddChild(nodes[j]);
    }
    // Candidate charts are only needed during node setup, not during baking.
    decltype(basis_candidates){}.swap(basis_candidates);
    decltype(basis_scores){}.swap(basis_scores);
    decltype(basis_pitches){}.swap(basis_pitches);
    if (!skin_bounds.empty())
        for (std::size_t j = 0; j < nodes.size(); ++j) {
            cancelled(options.stop);
            const auto actual = nodes[j]->EvaluateGlobalTransform(); // No stack: reference pose.
            Matrix4 world{};
            for (int row = 0; row < 4; ++row) for (int col = 0; col < 4; ++col)
                world[row*4+col] = actual[col][row];
            if (skin_error_bound(j, world, *paired->bones[pairing.animation_to_mesh[j]].bind_world) > options.max_world_matrix_error)
                throw Failure(ErrorCode::Unsupported, "FBX bind pose cannot preserve skinned vertex accuracy: " + a.bones[j].source.original_name);
        }
    FbxWriteResult result;
    double scene_end{};
    std::size_t profile_index{};
    for (const auto selected : selection) {
    const auto &profile = profiles[profile_index++];
    const auto clip = selected;
    const auto &seq = a.sequences[clip];
    const auto samples = static_cast<std::uint64_t>(seq.frame_count) + 1;
    result = {};
    auto *stack = FbxAnimStack::Create(scene, seq.source.original_name.c_str());
    auto *layer = FbxAnimLayer::Create(scene, "BaseLayer");
    stack->AddMember(layer);
    const FbxTime begin = animation_time(0), end = animation_time(seq.time.source_end_seconds);
    FbxTimeSpan span(begin, end);
    stack->SetLocalTimeSpan(span);
    stack->SetReferenceTimeSpan(span);
    scene_end = std::max(scene_end, seq.time.source_end_seconds);
    const auto scene_stop = animation_time(scene_end);
    FbxTimeSpan scene_span(begin, scene_stop);
    scene->GetGlobalSettings().SetTimelineDefaultTimeSpan(scene_span);
    std::vector<std::array<FbxAnimCurve *, 9>> curves(nodes.size());
    constexpr const char *channels[]{FBXSDK_CURVENODE_COMPONENT_X, FBXSDK_CURVENODE_COMPONENT_Y,
                                     FBXSDK_CURVENODE_COMPONENT_Z};
    for (std::size_t j = 0; j < nodes.size(); ++j)
        for (std::size_t c = 0; c < 3; ++c) {
            curves[j][c] = nodes[j]->LclTranslation.GetCurve(layer, channels[c], true);
            curves[j][c + 3] = nodes[j]->LclRotation.GetCurve(layer, channels[c], true);
            curves[j][c + 6] = nodes[j]->LclScaling.GetCurve(layer, channels[c], true);
        }
    result.source_fps = seq.fps;
    const auto pose_at = [&](double seconds) {
        return paired ? evaluate_paired(a, pairing, clip, seconds, options.psa_config, options.stop)
                      : evaluate(a, clip, seconds, options.stop);
    };
    // A knot describes the cell to its right. Splitting a failing cell must
    // not double every other key in the same source interval (or stack).
    struct Knot {
        double seconds;
        std::uint32_t divisions;
        bool source;
    };
    std::vector<Knot> grid;
    grid.reserve(static_cast<std::size_t>(samples));
    for (std::int32_t i = 0; i < seq.frame_count; ++i)
        grid.push_back({static_cast<double>(i) / seq.fps, 1, true});
    grid.push_back({seq.time.source_end_seconds, 1, true});
    const auto sample_bytes = profile.rotation_channels * 256 + grid_bytes;
    const auto spare = std::min<std::uint64_t>(
        options.limits.elements - total_curve_samples,
        (options.limits.decoded_bytes - estimate) / sample_bytes);
    // Soft share in bounded mode only. An easy earlier take must not use
    // every spare byte when later takes will also need to refine. Unused
    // space carries forward; the hard ceiling still applies to the file.
    const auto intervals = profile.rotation_channels ? samples - 2 : 0;
    const auto share = remaining_refinement_cost == 0 ? spare : std::min(spare,
        static_cast<std::uint64_t>(static_cast<double>(options.limits.decoded_bytes - estimate) *
                                   intervals / remaining_refinement_cost));
    remaining_refinement_cost -= intervals * sample_bytes;
    const auto allowed_error = std::max(options.max_world_matrix_error, options.fallback_error_limit);
    const auto display_frames = a.sequences[selection.front()].fps / seq.fps;
    double skin_position_bound{};
    for (;;) {
        const auto bake_samples = grid.size();
        std::uint32_t subdivisions = 1;
        for (auto &cs : curves)
            for (auto *c : cs) {
                c->KeyClear();
                c->KeyModifyBegin();
            }
        std::vector<FbxVector4> previous(nodes.size());
        for (std::uint64_t frame = 0; frame < bake_samples; ++frame) {
            cancelled(options.stop);
            const auto &knot = grid[static_cast<std::size_t>(frame)];
            subdivisions = std::max(subdivisions, knot.divisions);
            const auto seconds = knot.seconds;
            const auto pose = pose_at(seconds);
            const auto time = animation_time(seconds);
            const bool source_key = knot.source;
            for (std::size_t j = 0; j < nodes.size(); ++j) {
                const auto &constant = profile.constant[j];
                if (frame && constant[1] && (!source_key || (constant[0] && constant[2]))) continue;
                const auto &t = pose.local[j];
                FbxVector4 r(0, 0, 0);
                if (!frame || !constant[1]) {
                    FbxAMatrix animated_rotation;
                    animated_rotation.SetQ(FbxQuaternion(t.rotation.x, t.rotation.y, t.rotation.z, t.rotation.w));
                    r = (inverse_reference_rotations[j] * animated_rotation).GetR();
                    if (frame)
                        for (int c = 0; c < 3; ++c)
                            r[c] += 360 * std::round((previous[j][c] - r[c]) / 360);
                    previous[j] = r;
                }
                const std::array<double, 9> values{
                    t.translation.x, t.translation.y, t.translation.z, r[0], r[1], r[2],
                    t.scale.x,       t.scale.y,       t.scale.z};
                for (std::size_t c = 0; c < 9; ++c) {
                    const auto group = c / 3;
                    if (profile.constant[j][group] ? frame != 0 : (group != 1 && !source_key))
                        continue;
                    auto *curve = curves[j][c];
                    const auto expected_key = curve->KeyGetCount();
                    const auto key = curve->KeyAdd(time);
                    if (key < 0 || key != expected_key)
                        throw Failure(ErrorCode::Unsupported, "FBX key times collide at FBX time resolution");
                    if (!std::isfinite(values[c]) || std::abs(values[c]) > std::numeric_limits<float>::max())
                        throw Failure(ErrorCode::Unsupported, "FBX curve value exceeds finite float range");
                    curve->KeySetValue(key, static_cast<float>(values[c]));
                    curve->KeySetInterpolation(key, FbxAnimCurveDef::eInterpolationLinear);
                }
            }
        }
        for (auto &cs : curves)
            for (auto *c : cs)
                c->KeyModifyEnd();
        // XYZ has equivalent branches (x,y,z) and (x+180,180-y,z+180).
        // Per-axis 360-degree wrapping alone jumps branches near Y=+/-90.
        // Unroll chooses a continuous equivalent representation without adding keys.
        // This fixes branch discontinuities, not the general Euler-versus-SLERP difference.
        for (auto &cs : curves) {
            cancelled(options.stop);
            FbxAnimCurve *rotations[]{cs[3], cs[4], cs[5]};
            FbxAnimCurveFilterUnroll unroll;
            if (!unroll.Apply(rotations, 3))
                throw Failure(ErrorCode::Unsupported, "FBX Euler continuity filter failed");
        }
        scene->SetCurrentAnimationStack(stack);
        scene->GetAnimationEvaluator()->Reset();
        // Audit every knot, including the terminal hold. For a candidate
        // that already fails even the hard limit, midpoint probes are
        // sufficient to request refinement. Every accepted candidate also
        // passes both quarter-point probes in every cell.
        double error{}, world_error{}, key_error{};
        skin_position_bound = 0;
        std::size_t worst_bone{};
        double worst_time{};
        const auto audit = [&](double seconds) {
            cancelled(options.stop);
            const auto expected = pose_at(seconds);
            const auto time = animation_time(seconds);
            double peak{};
            for (std::size_t j = 0; j < nodes.size(); ++j) {
                const auto &actual = nodes[j]->EvaluateGlobalTransform(time);
                Matrix4 world{};
                double delta{};
                for (int row = 0; row < 4; ++row)
                    for (int col = 0; col < 4; ++col) {
                        const auto index = row * 4 + col;
                        world[index] = actual[col][row];
                        const auto difference = std::abs(expected.world[j][index] - world[index]);
                        if (!std::isfinite(difference))
                            throw Failure(ErrorCode::Unsupported, "Nonfinite FBX bake audit matrix");
                        delta = std::max(delta, difference);
                    }
                world_error = std::max(world_error, delta);
                if (!skin_bounds.empty() && skin_bounds[j].active) {
                    const auto bound = skin_error_bound(j, world, expected.world[j]);
                    skin_position_bound = std::max(skin_position_bound, bound);
                    delta = std::max(delta, bound);
                }
                peak = std::max(peak, delta);
                if (delta > error) {
                    error = delta;
                    worst_bone = j;
                    worst_time = seconds;
                }
            }
            return peak;
        };
        std::vector<double> errors(bake_samples - 1);
        std::vector<std::size_t> split;
        for (std::size_t i = 0; i < bake_samples; ++i) {
            key_error = std::max(key_error, audit(grid[i].seconds));
            if (i + 1 == bake_samples) break;
            const auto width = grid[i + 1].seconds - grid[i].seconds;
            errors[i] = audit(grid[i].seconds + width * 0.5);
            if (errors[i] <= allowed_error) {
                for (const auto fraction : {0.25, 0.75})
                    errors[i] = std::max(errors[i], audit(grid[i].seconds + width * fraction));
            }
            if (errors[i] > options.max_world_matrix_error) split.push_back(i);
        }
        result = {subdivisions, seq.fps, seq.fps * subdivisions, world_error,
                  bake_samples, skin_position_bound, {}};
        if (error <= options.max_world_matrix_error) break;

        const auto used = bake_samples - samples;
        const auto available = spare - used;
        // FBX float key values have a precision floor, e.g. on a long
        // skinned lever. More interpolated keys cannot fix an existing key.
        // Some DCCs merge adjacent keys within 0.01 display frames. Use
        // the actual shared playback rate, even for mixed-rate files.
        const auto diagnostic = [&] {
            return "; clip=" + seq.source.original_name + "; bone=" + a.bones[worst_bone].source.original_name +
                   "; seconds=" + std::to_string(worst_time) + "; subdivisions=" + std::to_string(subdivisions) +
                   "; audit error=" + std::to_string(error);
        };
        const auto accept = [&](const char *reason) {
            if (error > options.fallback_error_limit) return false;
            result.precision_limit = reason;
            return true;
        };
        if (key_error > options.max_world_matrix_error && accept("key_precision")) break;
        const auto dense = [&](std::size_t i) {
            return display_frames <= 0.02 * grid[i].divisions;
        };
        const bool pressure = used + split.size() > share;
        if (pressure && accept("memory_budget")) break;
        if (options.fallback_error_limit) {
            // A difficult cell elsewhere must not force further subdivision
            // of a cell already at its cap and inside the approved tolerance.
            const auto limit = options.max_sample_subdivisions;
            const auto bounded = [&](std::size_t i) {
                return errors[i] <= allowed_error &&
                       (pressure || dense(i) || grid[i].divisions == limit);
            };
            if (!split.empty() && std::all_of(split.begin(), split.end(), bounded) &&
                accept(std::any_of(split.begin(), split.end(), dense) ? "key_spacing" : "subdivision_limit"))
                break;
            std::erase_if(split, bounded);
        }
        if (split.empty() || !profile.rotation_channels || key_error > allowed_error)
            throw Failure(ErrorCode::Unsupported, "FBX curve precision cannot meet requested accuracy" + diagnostic());
        if (available == 0)
            throw Failure(ErrorCode::ResourceLimit, "FBX bake budget exhausted; use fewer clips per file or raise "
                          "bake_memory_mib within the host limit" + diagnostic());

        // Spend the remaining space on the worst cells first, without
        // constructing an over-budget candidate or losing the last audit.
        if (split.size() > available) {
            std::partial_sort(split.begin(), split.begin() + available, split.end(),
                [&](auto l, auto r) { return errors[l] == errors[r] ? l < r : errors[l] > errors[r]; });
            split.resize(static_cast<std::size_t>(available));
            std::sort(split.begin(), split.end());
        }
        std::vector<Knot> refined;
        refined.reserve(grid.size() + split.size());
        auto next = split.begin();
        for (std::size_t i = 0; i < grid.size(); ++i) {
            refined.push_back(grid[i]);
            if (next == split.end() || *next != i) continue;
            ++next;
            const auto middle = (grid[i].seconds + grid[i + 1].seconds) * 0.5;
            if (grid[i].divisions == options.max_sample_subdivisions ||
                grid[i].divisions > std::numeric_limits<std::uint32_t>::max() / 2 ||
                animation_time(middle) <= animation_time(grid[i].seconds) ||
                animation_time(middle) >= animation_time(grid[i + 1].seconds)) {
                if (accept("subdivision_limit")) break;
                throw Failure(ErrorCode::Unsupported, "FBX rotation bake cannot meet requested transform accuracy" +
                              diagnostic());
            }
            refined.back().divisions *= 2;
            refined.push_back({middle, grid[i].divisions * 2, false});
        }
        if (!result.precision_limit.empty()) break;
        grid.swap(refined);
    }
    const auto metadata = [&](const char *name, double value) {
        auto property = FbxProperty::Create(stack, FbxDoubleDT, name);
        if (selection.size() == 1) {
            auto legacy = FbxProperty::Create(info, FbxDoubleDT, name);
            legacy.ModifyFlag(FbxPropertyFlags::eUserDefined, true);
            legacy.Set(value);
        }
        property.ModifyFlag(FbxPropertyFlags::eUserDefined, true);
        property.Set(value);
    };
    metadata("FormaViewSourceFPS", seq.fps);
    metadata("FormaViewSourceFrames", seq.frame_count);
    metadata("FormaViewBakeFPS", result.bake_fps);
    metadata("FormaViewBakeSubdivisions", result.sample_subdivisions);
    metadata("FormaViewAuditedWorldMatrixError", result.audited_world_matrix_error);
    metadata("FormaViewTargetError", options.max_world_matrix_error);
    metadata("FormaViewPrecisionReduced", result.precision_limit.empty() ? 0.0 : 1.0);
    if (!skin_bounds.empty()) metadata("FormaViewAuditedSkinPositionBound", skin_position_bound);
    metadata("FormaViewCurveKeys", static_cast<double>(profile.source_keys +
        (result.samples - samples) * profile.rotation_channels));
    // Timeline rate describes source playback. Adaptive subframe keys retain
    // their exact FBX tick times independently of this display/editing rate.
    auto source_id = FbxProperty::Create(stack, FbxStringDT, "FormaViewSourceClipID");
    source_id.ModifyFlag(FbxPropertyFlags::eUserDefined, true);
    source_id.Set(FbxString(seq.source.identity.stable_id().value.c_str()));
    estimate += (result.samples - samples) * sample_bytes;
    total_curve_samples += result.samples - samples;
    if (clip_results) clip_results->push_back(result);
    } // Pure models contain no animation stacks or curves.
    if (!selection.empty()) {
        scene->SetCurrentAnimationStack(scene->GetSrcObject<FbxAnimStack>(0));
        scene->GetAnimationEvaluator()->Reset();
    }
    if (paired && options.include_mesh) {
        cancelled(options.stop);
        const auto &m = *paired->mesh;
        auto *mesh = fbxsdk::FbxMesh::Create(scene, "ActorXMesh");
        auto *mesh_node = fbxsdk::FbxNode::Create(scene, "ActorXMesh");
        mesh_node->SetNodeAttribute(mesh);
        scene->GetRootNode()->AddChild(mesh_node);
        mesh->InitControlPoints(static_cast<int>(m.points.size()));
        for (std::size_t p = 0; p < m.points.size(); ++p) {
            const auto v = m.points[p];
            mesh->SetControlPointAt(FbxVector4(v.x, v.y, v.z), static_cast<int>(p));
        }
        for (const auto &material : m.materials) {
            auto *mat = FbxSurfacePhong::Create(scene, material.name.c_str());
            for (std::size_t k = 0; k < material.properties.size(); ++k) {
                const auto name = "ActorX_Property_" + std::to_string(k);
                auto property = FbxProperty::Create(mat, FbxIntDT, name.c_str());
                property.ModifyFlag(FbxPropertyFlags::eUserDefined, true);
                property.Set(static_cast<FbxInt>(material.properties[k]));
            }
            mesh_node->AddMaterial(mat);
        }
        auto *mats = mesh->CreateElementMaterial();
        mats->SetMappingMode(FbxLayerElement::eByPolygon);
        mats->SetReferenceMode(FbxLayerElement::eIndexToDirect);
        auto *smoothing = mesh->CreateElementSmoothing();
        smoothing->SetMappingMode(FbxLayerElement::eByPolygon);
        smoothing->SetReferenceMode(FbxLayerElement::eDirect);
        for (const auto &face : m.faces) {
            cancelled(options.stop);
            smoothing->GetDirectArray().Add(static_cast<int>(face.smoothing));
            mesh->BeginPolygon(face.material);
            for (auto it = face.wedges.rbegin(); it != face.wedges.rend(); ++it)
                mesh->AddPolygon(static_cast<int>(m.wedges[*it].point));
            mesh->EndPolygon();
        }
        if (!m.normals.empty()) {
            auto *ns = mesh->CreateElementNormal();
            ns->SetMappingMode(FbxLayerElement::eByControlPoint);
            ns->SetReferenceMode(FbxLayerElement::eDirect);
            for (const auto v : m.normals)
                ns->GetDirectArray().Add(FbxVector4(v.x, v.y, v.z));
        }
        if (!m.colours.empty()) {
            auto *cs = mesh->CreateElementVertexColor();
            cs->SetMappingMode(FbxLayerElement::eByPolygonVertex);
            cs->SetReferenceMode(FbxLayerElement::eDirect);
            for (const auto &face : m.faces)
                for (auto it = face.wedges.rbegin(); it != face.wedges.rend(); ++it) {
                    const auto c = m.colours[*it];
                    cs->GetDirectArray().Add(
                        FbxColor(c[0] / 255.0, c[1] / 255.0, c[2] / 255.0, c[3] / 255.0));
                }
        }
        // Put shared attributes on layer zero before extra UV sets create layers.
        // Some importers read only the first normal/color element.
        auto uv = [&](const char *name, const std::vector<Vec2> *extra) {
            auto *set = mesh->CreateElementUV(name);
            set->SetMappingMode(FbxLayerElement::eByPolygonVertex);
            set->SetReferenceMode(FbxLayerElement::eDirect);
            for (const auto &face : m.faces)
                for (auto it = face.wedges.rbegin(); it != face.wedges.rend(); ++it) {
                    const auto value = extra ? (*extra)[*it] : m.wedges[*it].uv;
                    set->GetDirectArray().Add(FbxVector2(value.x, 1 - value.y));
                }
        };
        uv("UV0", nullptr);
        for (const auto &[name, values] : m.extra_uvs)
            uv(name.c_str(), &values);
        if (!nodes.empty()) {
        auto *skin = fbxsdk::FbxSkin::Create(scene, "ActorXSkin");
        skin->SetSkinningType(fbxsdk::FbxSkin::eLinear);
        std::vector<std::uint32_t> mesh_to_animation(nodes.size());
        for (std::size_t j = 0; j < nodes.size(); ++j)
            mesh_to_animation[pairing.animation_to_mesh[j]] = static_cast<std::uint32_t>(j);
        std::vector<fbxsdk::FbxCluster *> clusters(nodes.size());
        for (std::size_t j = 0; j < nodes.size(); ++j) {
            auto *c = fbxsdk::FbxCluster::Create(scene, paired->bones[j].source.original_name.c_str());
            c->SetLink(nodes[mesh_to_animation[j]]);
            c->SetLinkMode(fbxsdk::FbxCluster::eNormalize);
            c->SetTransformMatrix(FbxAMatrix());
            // Cluster matrix access uses the SDK's TRS representation. Near an
            // Euler singularity this can differ slightly from a raw matrix;
            // inversion amplifies the difference and rejects an otherwise valid
            // bind pose. Use the same bounded representation in cluster and pose.
            c->SetTransformLinkMatrix(sdk_bind_world[j]);
            skin->AddCluster(c);
            clusters[j] = c;
        }
        for (const auto &w : m.weights) {
            cancelled(options.stop);
            clusters[w.bone]->AddControlPointIndex(static_cast<int>(w.point), w.value);
        }
        mesh->AddDeformer(skin);
        auto *bind = FbxPose::Create(scene, "ActorXBindPose");
        bind->SetIsBindPose(true);
        bind->Add(mesh_node, FbxMatrix(FbxAMatrix()));
        for (std::size_t j = 0; j < nodes.size(); ++j)
            bind->Add(nodes[mesh_to_animation[j]], FbxMatrix(sdk_bind_world[j]));
        scene->AddPose(bind);
        FbxStatus bind_status;
        if (!bind->IsValidBindPose(scene->GetRootNode(), 1e-4, &bind_status))
            throw Failure(ErrorCode::InvalidArgument,
                          "FBX SDK rejected bind pose: " + std::string(bind_status.GetErrorString()));
    }
    }
    cancelled(options.stop);
    // Convert the entire hierarchy, curves, geometry, bind poses and clusters.
    // ConvertScene alone cannot represent a handedness change.
    if (target_axes != scene->GetGlobalSettings().GetAxisSystem())
        target_axes.DeepConvertScene(scene);
    const FbxSystemUnit target_unit(options.output_metres_per_unit * 100.0);
    if (target_unit != scene->GetGlobalSettings().GetSystemUnit())
        target_unit.ConvertScene(scene);
    scene->GetAnimationEvaluator()->Reset();
    cancelled(options.stop);
    const auto destroy_exporter = [](FbxExporter *p) {
        if (p)
            p->Destroy();
    };
    std::unique_ptr<FbxExporter, decltype(destroy_exporter)> exporter{
        FbxExporter::Create(manager.get(), "FormaView exporter"), destroy_exporter};
    if (!exporter)
        throw Failure(ErrorCode::ResourceLimit, "FBX SDK exporter allocation failed");
    auto stop = options.stop;
    exporter->SetProgressCallback(progress, &stop);
    const auto format = manager->GetIOPluginRegistry()->FindWriterIDByDescription("FBX binary (*.fbx)");
    if (format < 0 || !(encoded ? exporter->Initialize(&stream, nullptr, format, io)
                               : exporter->Initialize(utf8(temporary.path).c_str(), format, io)) ||
        !exporter->SetFileExportVersion(FBX_2014_00_COMPATIBLE))
        throw Failure(ErrorCode::Io, "FBX SDK initialize/version failed: " +
                                         std::string(exporter->GetStatus().GetErrorString()));
    if (!exporter->Export(scene)) {
        cancelled(stop);
        if (stream.GetError())
            throw Failure(ErrorCode::ResourceLimit, "FBX encoded output exceeded memory stream budget");
        throw Failure(ErrorCode::Io,
                      "FBX SDK export failed: " + std::string(exporter->GetStatus().GetErrorString()));
    }
    exporter.reset();
    // Drop SDK curves, mesh, evaluator and export scratch before returning the
    // encoded bytes to the transaction / starting the next batch item.
    manager.reset();
    cancelled(stop);
    if (encoded) {
        if (stream.GetError() || stream.data.empty())
            throw Failure(ErrorCode::ResourceLimit, "FBX encoded output stream failed");
        *encoded = std::move(stream.data);
        return result;
    }
    // MoveFileEx without REPLACE_EXISTING atomically refuses an output created meanwhile.
    if (!MoveFileExW(temporary.path.c_str(), native_output.c_str(), MOVEFILE_WRITE_THROUGH))
        throw Failure(std::filesystem::exists(native_output) ? ErrorCode::Conflict : ErrorCode::Io,
                      "Cannot commit FBX output");
    temporary.path.clear();
    return result;
}
void validate_fbx_export(const ActorAsset &asset, std::span<const std::size_t> clips,
                         const ActorAsset *paired, const FbxWriteOptions &options) {
    (void)write_actor_fbx(asset, clips.empty() ? 0 : clips.front(), {}, paired,
                         options, !asset.animation, nullptr, clips, nullptr, true);
}
FbxWriteResult write_fbx_clip(const ActorAsset &animation, std::size_t clip,
                              const std::filesystem::path &output, const ActorAsset *paired,
                              const FbxWriteOptions &options) {
    return write_actor_fbx(animation, clip, output, paired, options, false);
}
void write_fbx_model(const ActorAsset &model, const std::filesystem::path &output,
                     const FbxWriteOptions &options) {
    (void)write_actor_fbx(model, 0, output, nullptr, options, true);
}
std::vector<std::byte> encode_fbx_model(const ActorAsset &model, const FbxWriteOptions &options) {
    std::vector<std::byte> encoded;
    (void)write_actor_fbx(model, 0, {}, nullptr, options, true, &encoded);
    return encoded;
}
std::vector<std::byte> encode_fbx_clip(const ActorAsset &animation, std::size_t clip,
    const ActorAsset *paired, const FbxWriteOptions &options, FbxWriteResult *result) {
    std::vector<std::byte> encoded;
    const auto bake = write_actor_fbx(animation, clip, {}, paired, options, false, &encoded);
    if (result) *result = bake;
    return encoded;
}
std::vector<std::byte> encode_fbx_clips(const ActorAsset &animation, std::span<const std::size_t> clips,
    const ActorAsset *paired, const FbxWriteOptions &options, std::vector<FbxWriteResult> *results) {
    if (clips.empty()) throw Failure(ErrorCode::InvalidArgument, "Select at least one animation clip");
    std::vector<std::byte> encoded;
    (void)write_actor_fbx(animation, clips.front(), {}, paired, options, false, &encoded, clips, results);
    return encoded;
}
} // namespace formaview::skeletal
