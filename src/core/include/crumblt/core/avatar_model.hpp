#pragma once

#include "crumblt/core/assets.hpp"
#include "crumblt/core/math.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace crumblt::avatar {

// Version marker for the parsed skinned-avatar data model and import records.
// Bump when the in-memory/loader contract changes incompatibly.
inline constexpr uint32_t kSkinnedModelFormatVersion = 1;
inline constexpr size_t kMaxJoints = 64;
inline constexpr size_t kMaxInfluences = 4;
inline constexpr size_t kMaxAnimatorStates = 8;

// Column-major 4x4 matrix (same convention as glTF / OpenGL).
struct Mat4 {
    float m[16]{
        1.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 1.0f, 0.0f,
        0.0f, 0.0f, 0.0f, 1.0f
    };

    static Mat4 identity() { return Mat4{}; }
    static Mat4 from_trs(const math::Vec3& translation, const math::Quat& rotation,
                         const math::Vec3& scale);
};

Mat4 mat4_multiply(const Mat4& a, const Mat4& b);
// Returns false (and leaves out untouched) when the matrix is singular.
bool mat4_inverse(const Mat4& in, Mat4& out);
math::Vec3 transform_point(const Mat4& mat, const math::Vec3& point);
// Upper 3x3 only (direction, not position).
math::Vec3 transform_direction(const Mat4& mat, const math::Vec3& direction);
math::Quat normalize_quat(const math::Quat& q);
math::Quat quat_slerp(const math::Quat& a, const math::Quat& b, float t);
math::Quat quat_nlerp(const math::Quat& a, const math::Quat& b, float t);

struct Joint {
    std::string name;
    int parent{-1};
    int node_index{-1};
    math::Transform rest_local;
    Mat4 inverse_bind;
};

struct Skeleton {
    std::vector<Joint> joints;
    std::unordered_map<std::string, int> joint_by_name;
    int root_joint{-1};
    // Joint whose local translation drives the character (Hips in the default
    // rig). Root-motion policy applies to this joint.
    int root_motion_joint{-1};

    int find_joint(const std::string& name) const;
    int joint_for_node(int node_index) const;
    void rebuild_lookup();
};

// Per-joint skinning matrices (globalJoint * inverseBind). Fixed capacity so
// composing a pose never allocates.
struct SkinningPalette {
    std::array<Mat4, kMaxJoints> matrices{};
    size_t count{0};
};

struct AnimationChannel {
    enum class Path : uint8_t { Translation = 0, Rotation = 1, Scale = 2 };
    enum class Interpolation : uint8_t { Linear = 0, Step = 1, CubicSpline = 2 };

    int target_node{-1};   // glTF node index
    int target_joint{-1};  // resolved joint index for the primary skeleton (-1 = non-joint)
    Path path{Path::Translation};
    Interpolation interpolation{Interpolation::Linear};
    uint8_t components{3}; // 3 for translation/scale, 4 for rotation
    std::vector<float> times;
    // Interleaved output values: components per key for LINEAR/STEP, and
    // three values per key (in-tangent, value, out-tangent) for CUBICSPLINE.
    std::vector<float> values;
};

struct AnimationClip {
    std::string name;
    float duration{0.0f};
    bool loop{true};
    // Metadata flag: the clip contains authored root motion. Sampling still
    // ignores horizontal Hips translation unless RootMotionPolicy::Allow is
    // requested explicitly.
    bool root_motion{false};
    std::vector<AnimationChannel> channels;
};

// Evaluates one channel at time (seconds, already wrapped/clamped by caller).
// Returns the sampled value with out[0..components-1] valid.
bool sample_channel(const AnimationChannel& channel, float time, float out[4]);

struct Pose {
    size_t joint_count{0};
    std::array<math::Transform, kMaxJoints> local{};
    // Bit flags per joint: bit 0 translation, bit 1 rotation, bit 2 scale.
    std::array<uint8_t, kMaxJoints> dirty{};

    void reset_to_rest(const Skeleton& skeleton);
    void clear_dirty();
};

enum class RootMotionPolicy : uint8_t { IgnoreHorizontal = 0, Allow = 1 };

// Samples a clip into a local pose. Non-looping clips clamp to [0, duration];
// looping clips wrap into [0, duration). Channels targeting non-joints are
// ignored. Horizontal (X/Z) translation of the root-motion joint is reset to
// its rest value unless policy is RootMotionPolicy::Allow.
bool evaluate_pose(const Skeleton& skeleton, const AnimationClip& clip, float time,
                   bool loop, Pose& out,
                   RootMotionPolicy policy = RootMotionPolicy::IgnoreHorizontal);

// Composes local poses to globals and fills out.matrices[i] =
// global[i] * inverse_bind[i]. No heap allocation.
bool compose_palette(const Skeleton& skeleton, const Pose& pose, SkinningPalette& out);

// Global transform of a joint in skeleton space (entity transform is applied
// by the caller in M4).
bool joint_global_transform(const Skeleton& skeleton, const Pose& pose, int joint_index, Mat4& out);
bool joint_world_position(const Skeleton& skeleton, const Pose& pose, int joint_index,
                          math::Vec3& out_position);
bool joint_world_position(const Skeleton& skeleton, const Pose& pose, const std::string& joint_name,
                          math::Vec3& out_position);

struct AnimationState {
    int clip_index{-1};
    float time{0.0f};
    float speed{1.0f};
    bool playing{true};
    bool loop{true};
    float weight{1.0f};
    float target_weight{1.0f};
    float fade_in{0.0f};
    float fade_out{0.0f};
    float fade_speed{0.0f}; // weight units per second; 0 = immediate
    bool event_started{false};
    bool event_finished{false};
    bool event_looped{false};
};

// Small stack of active animation states with per-state blend weights.
// Weight for state i in Animator::evaluate is normalized across all states.
struct Animator {
    const Skeleton* skeleton{nullptr};
    std::array<AnimationState, kMaxAnimatorStates> states{};
    size_t state_count{0};
    float default_fade{0.15f};
    bool paused{false};

    void clear();
    // Starts a clip and crossfades other active states out over fade seconds.
    // fade < 0 uses default_fade. Non-looping clips stay at their last frame
    // until replaced or stopped; use finished()/event_finished to detect end.
    bool play(const std::vector<AnimationClip>& clips, int clip_index, float fade = -1.0f,
              bool loop = true, float speed = 1.0f, float start_time = 0.0f);
    bool play(const std::vector<AnimationClip>& clips, const std::string& clip_name,
              float fade = -1.0f, bool loop = true, float speed = 1.0f, float start_time = 0.0f);
    void stop(float fade = -1.0f);
    // Advances all states by dt seconds and updates blend weights / removal.
    void update(float dt, const std::vector<AnimationClip>& clips);
    // Samples and blends into out (rest pose if no active weighted state).
    bool evaluate(const std::vector<AnimationClip>& clips, Pose& out,
                  RootMotionPolicy policy = RootMotionPolicy::IgnoreHorizontal) const;
    int current_clip() const; // newest still-weighted state, or -1
    bool finished(const std::vector<AnimationClip>& clips) const;
    bool consume_event(int& out_clip, int& out_kind); // kind 0 started, 1 finished, 2 looped
    int state_index_for_clip(int clip_index) const;
};

// ---------------------------------------------------------------------------
// Skinned model data
// ---------------------------------------------------------------------------

struct SkinnedVertex {
    math::Vec3 position;
    math::Vec3 normal;
    float u{0.0f};
    float v{0.0f};
    std::array<uint8_t, kMaxInfluences> joints{};
    std::array<float, kMaxInfluences> weights{};
};

struct SkinnedPrimitive {
    std::string name;
    std::vector<SkinnedVertex> vertices;
    std::vector<uint32_t> indices;
    int material_index{-1};
    math::Vec3 bounds_min{};
    math::Vec3 bounds_max{};
};

struct SkinnedMeshData {
    std::string name;
    int node_index{-1};
    int skin_index{-1};
    std::vector<SkinnedPrimitive> primitives;
    math::Vec3 bounds_min{};
    math::Vec3 bounds_max{};
};

struct ModelNode {
    std::string name;
    int parent{-1};
    std::vector<int> children;
    math::Transform local;
    bool is_joint{false};
    int joint_index{-1};
    int mesh_index{-1};
    int skin_index{-1};
};

struct SkinnedModelData {
    std::string name;
    uint32_t format_version{kSkinnedModelFormatVersion};
    std::string source_hash;
    std::vector<ModelNode> nodes;
    std::vector<Skeleton> skeletons;
    std::vector<SkinnedMeshData> meshes;
    std::vector<crumblt::assets::MaterialData> materials;
    std::vector<crumblt::assets::TextureData> textures;
    std::vector<AnimationClip> clips;
    math::Vec3 bounds_min{};
    math::Vec3 bounds_max{};
    bool has_geometry{false};
    std::vector<std::string> warnings;

    uint32_t triangle_count() const;
    size_t vertex_count() const;
    const Skeleton* primary_skeleton() const;
    int find_clip(const std::string& name) const;
    size_t estimate_bytes() const;
};

struct SkinnedLoadLimits {
    size_t max_file_size{64ull * 1024ull * 1024ull};
    size_t max_buffer_bytes{128ull * 1024ull * 1024ull};
    size_t max_data_uri_bytes{16ull * 1024ull * 1024ull};
    size_t max_nodes{1024};
    size_t max_joints{kMaxJoints};
    size_t max_vertices{50000};
    size_t max_triangles{100000};
    size_t max_clips{32};
    float max_clip_duration{60.0f};
    size_t max_textures{16};
    int max_texture_dimension{4096};
    size_t max_channels_per_clip{512};
    float weight_normalization_tolerance{1e-3f};
};

// Loads a skinned .glb/.gltf. Returns false with an actionable error for
// malformed/hostile files; never throws into the caller.
bool load_skinned_model(const std::string& path, SkinnedModelData& out, std::string& out_error,
                        const SkinnedLoadLimits& limits = SkinnedLoadLimits{});
// True when the document has a non-empty "skins" array (parses only the
// header/JSON, not the geometry).
bool gltf_document_has_skins(const std::string& path, bool& out_has_skins, std::string& out_error);

// ---------------------------------------------------------------------------
// CPU skinning
// ---------------------------------------------------------------------------

struct SkinnedMeshOutput {
    std::vector<math::Vec3> positions;
    std::vector<math::Vec3> normals;
};

void skin_vertex(const SkinnedVertex& vertex, const SkinningPalette& palette,
                 math::Vec3& out_position, math::Vec3& out_normal);
bool skin_primitive(const SkinnedPrimitive& primitive, const SkinningPalette& palette,
                    std::vector<math::Vec3>& out_positions, std::vector<math::Vec3>& out_normals);
// Resizes outputs to match the model and fills every mesh. Reusing the same
// output vector across frames avoids heap allocations.
bool skin_model(const SkinnedModelData& model, const SkinningPalette& palette,
                std::vector<SkinnedMeshOutput>& out);
bool compute_posed_bounds(const SkinnedModelData& model, const SkinningPalette& palette,
                          math::Vec3& out_min, math::Vec3& out_max);

// ---------------------------------------------------------------------------
// Thread-safe bounded model cache keyed by asset path + content hash
// ---------------------------------------------------------------------------

class ModelCache {
public:
    static constexpr size_t kDefaultMaxBytes = 256ull * 1024ull * 1024ull;

    explicit ModelCache(size_t max_bytes = kDefaultMaxBytes);

    // Returns a cached model when path+hash matches; otherwise parses it and
    // inserts it (evicting least-recently-used entries to stay under the cap).
    std::shared_ptr<const SkinnedModelData> load(const std::string& path,
                                                 std::string* out_error = nullptr,
                                                 bool* out_from_cache = nullptr);
    // Returns an already cached entry for exactly path+hash, or nullptr.
    std::shared_ptr<const SkinnedModelData> find(const std::string& path,
                                                 const std::string& hash);
    void evict_path(const std::string& path);
    void clear();
    void set_max_bytes(size_t max_bytes);
    size_t max_bytes() const;
    size_t entry_count() const;
    size_t byte_count() const;
    size_t hit_count() const;
    size_t miss_count() const;
    size_t eviction_count() const;

private:
    struct Entry {
        std::string key;
        std::string path;
        std::string hash;
        std::shared_ptr<const SkinnedModelData> model;
        size_t bytes{0};
    };

    mutable std::mutex mutex_;
    std::list<Entry> entries_;
    std::unordered_map<std::string, std::list<Entry>::iterator> index_;
    size_t max_bytes_{kDefaultMaxBytes};
    size_t bytes_{0};
    size_t hits_{0};
    size_t misses_{0};
    size_t evictions_{0};
};

} // namespace crumblt::avatar
