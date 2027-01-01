#pragma once

#include "crumblt/core/avatar_animation.hpp"
#include "crumblt/core/ecs/snapshot.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace crumblt::avatar {

// True when the path is a safe logical avatar asset id: a relative path under
// assets/ with a .glb/.gltf extension and no drive, UNC, absolute, traversal,
// backslash, control or Windows-reserved components.
bool is_safe_avatar_asset_path(const std::string& logical_path);

// Resolve a logical asset path ("assets/models/avatar/...glb") against the
// current working directory, the executable directory and its ancestors.
// Only safe logical ids that resolve, after canonicalization, to a regular
// .glb/.gltf file strictly inside one of those assets directories are
// returned; absolute/local, UNC and traversal paths are rejected.
std::string resolve_avatar_asset_path(const std::string& logical_path);

// True only for the legacy capsule fallback mesh ("avatar_capsule"). An
// imported model placed as a regular Mesh is not an avatar just because
// its asset path happens to contain the word "avatar" (for example
// assets/models/avatar_animated_v3/avatar_animated_v3.glb).
bool is_legacy_avatar_capsule_asset(const std::string& mesh_asset);

// Inputs for one avatar draw. The caller is expected to have already pushed
// the avatar's world transform onto the GL matrix stack (translate/rotate/
// scale), so CPU-skinned positions are in avatar-local space.
struct AvatarDrawInput {
    uint32_t entity_id{0};      // runtime cache key (entity id)
    uint32_t frame_id{0};       // monotonically increasing render frame id
    std::string asset_path;     // logical path; empty => capsule fallback
    std::string expected_hash;  // optional SHA-256; mismatch => capsule fallback
    math::Vec3 position{0.0f, 0.0f, 0.0f}; // world position (bounds / joints)
    math::Quat rotation{0.0f, 0.0f, 0.0f, 1.0f};
    // Entity transform scale combined with appearance_scale for GL and joint
    // world-position math (caller pushes translate/rotate/scale(entity * appearance)).
    math::Vec3 entity_scale{1.0f, 1.0f, 1.0f};
    float appearance_scale{1.0f};
    bool has_appearance{false};
    bool has_animator{false};
    ecs::AvatarAnimator animator{};
    math::Vec3 tint{1.0f, 1.0f, 1.0f};
    math::Vec3 body_color{1.0f, 1.0f, 1.0f};
    math::Vec3 shirt_color{1.0f, 1.0f, 1.0f};
    math::Vec3 pants_color{1.0f, 1.0f, 1.0f};
    bool grounded{true};
    math::Vec3 velocity{0.0f, 0.0f, 0.0f};
    uint64_t server_tick{0};
    float dt{0.016f};
    bool visible{true};
    bool cast_shadows{true};
    // Studio inspector preview pin (re-applied each frame with the caller's
    // accumulated preview time).
    bool preview{false};
    std::string preview_clip;
    float preview_time{0.0f};
    float preview_speed{1.0f};
    bool preview_loop{true};
    bool preview_paused{false};
    // Draw skeleton lines (joint dots + bones) after the model.
    bool draw_bones{false};
    // Cosmetic only: skip the built-in update (Studio pins preview via the
    // fields above; nothing else currently needs this).
    bool freeze_animation{false};
};

enum class AvatarDrawPass { Color, Shadow };

struct AvatarRenderStats {
    size_t skinned_this_frame{0};
    size_t capped_this_frame{0};
    uint64_t draw_calls{0};
    uint64_t fallback_calls{0};   // model missing / hash mismatch / unparseable
    uint64_t shadow_draw_calls{0};
    double last_frame_skin_ms{0.0};
    double last_16_skin_ms{0.0};
    double peak_skin_ms{0.0};
    size_t cached_models{0};
    size_t cached_entities{0};
    double frame_budget_ms{4.0};
};

// Shared skinned-avatar renderer (fixed-function GL 1.1 compat: vertex
// arrays + textured lighting, so client, Studio viewport, Play Mode and the
// shadow depth pass all share identical skinning math).
class AvatarRenderer {
public:
    static constexpr size_t kMaxSkinnedAvatars = 64;
    static constexpr double kFrameBudgetMs = 4.0;

    AvatarRenderer();
    ~AvatarRenderer();
    AvatarRenderer(const AvatarRenderer&) = delete;
    AvatarRenderer& operator=(const AvatarRenderer&) = delete;

    // Draws one avatar. Returns false when the caller must draw the capsule
    // fallback (missing/mismatched/unparseable asset, no skeleton, cap hit,
    // or non-Windows build). Shadow pass reuses the last skinned pose (no
    // second animation step); it never advances runtime time.
    bool draw(const AvatarDrawInput& in, AvatarDrawPass pass = AvatarDrawPass::Color);

    void remove_entity(uint32_t entity_id);
    void prune(const std::unordered_set<uint32_t>& live_ids);
    void clear();

    // Runtime for an entity (after at least one draw attempt) or nullptr.
    AvatarAnimationRuntime* runtime_for(uint32_t entity_id);

    // Posed joint world positions (name, world position) for the last drawn
    // frame; false when the entity has no skinned model. Also usable for
    // nameplate/attachment anchoring and console/debug output.
    bool joint_world_positions(uint32_t entity_id,
                               std::vector<std::pair<std::string, math::Vec3>>& out) const;

    const AvatarRenderStats& stats() const { return stats_; }
    void reset_stats();

    // Non-GL helpers (safe to call headlessly, e.g. console commands/tests).
    // Verifies the file exists/parses and (when non-empty) its SHA-256 matches.
    static bool model_available(const std::string& asset_path, const std::string& expected_hash,
                                std::string* out_error = nullptr,
                                std::vector<std::string>* out_clips = nullptr);
    static std::vector<std::string> model_clip_names(const std::string& asset_path);
    static std::vector<std::string> model_joint_names(const std::string& asset_path);
    static std::string model_resolved_hash(const std::string& asset_path);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    AvatarRenderStats stats_{};
};

// Process-wide renderer used by client/Studio/Play Mode. Call clear()/reset()
// when joining/leaving a room so GL textures and runtimes are released.
AvatarRenderer& shared_renderer();
void reset_shared_renderer();
const AvatarRenderStats& shared_stats();

// CPU-only benchmark helper (no GL): simulates N avatars with the default
// rig for frames frames and returns the average skinning + evaluation time
// per frame in milliseconds. Used by tests and documented in the M4 report.
struct AvatarSkinBenchmark {
    size_t avatars{16};
    size_t frames{120};
    double avg_ms_per_frame{0.0};
    double max_ms_per_frame{0.0};
    size_t vertices_per_avatar{0};
};
AvatarSkinBenchmark benchmark_skin_avatars(size_t avatars = 16, size_t frames = 120,
                                           const std::string& asset_path = kDefaultAvatarModelAsset);

} // namespace crumblt::avatar
