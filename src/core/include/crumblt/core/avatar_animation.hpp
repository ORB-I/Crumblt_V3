#pragma once

#include "crumblt/core/avatar_model.hpp"
#include "crumblt/core/ecs/components.hpp"

#include <array>
#include <cstdint>
#include <entt/entt.hpp>
#include <string>
#include <vector>

namespace crumblt::avatar {

// Default player model shipped with the client/Studio packages (see
// assets/models/avatar/blocky_avatar.NOTICE.txt). Logical asset path relative
// to the repository/runtime working directory plus content hash. This is the
// visible player avatar only, never an insertable scene avatar. The legacy
// animated rig (avatar_animated_v3.glb) stays packaged for older rooms.
inline constexpr const char* kDefaultAvatarModelAsset =
    "assets/models/avatar/blocky_avatar.glb";
inline constexpr const char* kDefaultAvatarModelHash =
    "9ddb4406135374b90974b3fbe7389d6bc1e570482ffb7e8b80128563c948e77e";

// Server replication tick rate is 20 Hz; used only to align one-shot start
// ticks when a client joins or receives a request late.
inline constexpr float kAvatarServerTickSeconds = 0.05f;

inline constexpr size_t kMaxQueuedOneShots = 8;
inline constexpr float kMaxAvatarClipNameBytes = 128.0f;

// M4 default appearance/animator for new rooms, Play Mode dummies and
// script-spawned NPC avatars. Legacy v1.5.0 rooms keep the capsule because
// their snapshots carry no AvatarAppearance at all (or an empty model_asset).
ecs::AvatarAppearance default_animated_appearance();
ecs::AvatarAnimator default_avatar_animator();

// Built-in humanoid locomotion states (B4).
enum class LocomotionState : uint8_t { Idle = 0, Walk = 1, Run = 2, Jump = 3, Fall = 4 };
inline constexpr size_t kLocomotionStateCount = 5;

const char* locomotion_state_name(LocomotionState state);
bool parse_locomotion_state(const std::string& name, LocomotionState& out);

struct StateMachineConfig {
    // Grounded horizontal speed thresholds (m/s):
    //   speed < walk_threshold                     -> Idle
    //   walk_threshold <= speed < run_threshold    -> Walk
    //   speed >= run_threshold                     -> Run
    float walk_threshold{0.15f};
    float run_threshold{4.0f};
    // Airborne: vertical velocity > jump_upward_speed -> Jump, else Fall.
    float jump_upward_speed{0.5f};
    // Reference speeds for foot-sync playback scaling and the clamp bounds.
    float walk_reference_speed{2.0f};
    float run_reference_speed{6.0f};
    float min_playback_scale{0.5f};
    float max_playback_scale{1.5f};
    // Crossfades (seconds): locomotion <-> locomotion 0.15, anything touching
    // Jump/Fall 0.10, one-shots blend in over 0.10.
    float locomotion_fade{0.15f};
    float air_fade{0.10f};
    float one_shot_fade{0.10f};
    // Per-state clip names; scripts can override with set_locomotion_clip.
    std::array<std::string, kLocomotionStateCount> clips{
        std::string{"Idle"}, std::string{"Walk"}, std::string{"Run"},
        std::string{"Jump"}, std::string{"Fall"}};
    // Final fallback when a state clip cannot be resolved (B4).
    std::string default_clip{"Idle"};
    RootMotionPolicy root_motion{RootMotionPolicy::IgnoreHorizontal};
};

// Built-in alias table for common glTF clip names (case-insensitive).
// Returns nullptr when state has no more aliases.
const char* locomotion_alias(LocomotionState state, size_t index);

// Locomotion decision from grounded + velocity (pure; unit-testable).
LocomotionState compute_locomotion_state(bool grounded, const math::Vec3& velocity,
                                         const StateMachineConfig& config);
// Playback rate for a locomotion state from horizontal speed, clamped to
// [min_playback_scale, max_playback_scale]. Idle/Jump/Fall return 1.0.
float locomotion_playback_rate(LocomotionState state, float horizontal_speed,
                               const StateMachineConfig& config);

struct AnimationEventRecord {
    // 0 = started, 1 = finished, 2 = looped (matches Animator::consume_event).
    uint8_t kind{0};
    std::string clip;
};

// Runtime animation controller for one avatar entity. It owns a low-level
// Animator (clip blending) and implements the built-in humanoid state
// machine, script overrides, one-shot queue, replicated intent handling and
// transient events. Rendering backends keep one instance per entity; scripts
// interact through the ECS AvatarAnimator component (replicated) or the direct
// play/stop/queue methods below (local preview/cosmetic use).
class AvatarAnimationRuntime {
public:
    AvatarAnimationRuntime() = default;

    void reset();
    void set_model(const SkinnedModelData* model);
    const SkinnedModelData* model() const { return model_; }
    void set_config(const StateMachineConfig& config);
    const StateMachineConfig& config() const { return config_; }

    // Exact match, then case-insensitive, then built-in alias table. Returns
    // -1 when no clip matches (scripts: missing clip keeps the current clip).
    int resolve_script_clip(const std::string& name) const;
    // Exact / case-insensitive lookup only (no aliases or defaults).
    int find_clip(const std::string& name) const;
    // Locomotion lookup order: configured clip (exact, case-insensitive) ->
    // alias table -> configured default clip -> -1.
    int resolve_state_clip(LocomotionState state, bool* used_fallback = nullptr) const;
    bool has_clip(const std::string& name) const { return resolve_script_clip(name) >= 0; }
    std::vector<std::string> clip_names() const;

    // Direct controls (preview / tests / local cosmetic scripts).
    bool play_clip(const std::string& name, float speed = 1.0f, bool loop = true,
                   float fade = -1.0f, float start_time = 0.0f, bool restart = true);
    void stop_clip(float fade = -1.0f);
    bool queue_clip(const std::string& name, float speed = 1.0f, float fade = -1.0f);
    void clear_override();
    void set_locomotion_clip(LocomotionState state, const std::string& clip_name);
    void set_default_clip(const std::string& clip_name);
    // Studio inspector preview: pins an evaluated clip/time without driving
    // the state machine. Pass clip_name empty (or call clear_preview) to stop.
    bool set_preview(const std::string& clip_name, float time, float speed = 1.0f,
                     bool loop = true, bool paused = false);
    void clear_preview();
    bool preview_active() const { return preview_active_; }

    // Advances one frame. velocity is the entity's world velocity (m/s),
    // grounded its ground contact flag. intent is the replicated/ECS
    // AvatarAnimator component (may be null); server_tick is the snapshot tick
    // used to align one-shot/override start offsets (0 = local/unknown).
    void update(float dt, bool grounded, const math::Vec3& velocity,
                const ecs::AvatarAnimator* intent, uint64_t server_tick);
    bool evaluate(Pose& out) const;

    LocomotionState locomotion_state() const { return locomotion_; }
    int active_clip_index() const { return active_clip_index_; }
    const std::string& active_clip_name() const { return active_clip_name_; }
    float active_clip_time() const;
    float playback_speed() const { return active_speed_; }
    bool override_active() const { return api_override_active_ || intent_override_active_; }
    size_t queued_one_shot_count() const { return one_shot_count_; }
    bool one_shot_active() const { return source_ == Source::OneShot; }
    const std::vector<AnimationEventRecord>& frame_events() const { return events_; }
    SkinningPalette& palette() { return palette_; }
    const SkinningPalette& palette() const { return palette_; }

    // One-time warnings (missing clips etc.); returns true when a warning was
    // pending and moves it to out_warning.
    bool consume_warning(std::string& out_warning);
    void push_warning(const std::string& warning);

    Animator& animator() { return animator_; }
    const Animator& animator() const { return animator_; }

private:
    enum class Source : uint8_t { None, Locomotion, Override, OneShot };
    struct OneShotRequest {
        std::string clip;
        float speed{1.0f};
        float fade{0.10f};
        float start_offset{0.0f};
    };

    void warn_once(std::string& slot, const std::string& message);
    int cached_state_clip(LocomotionState state);
    void start_clip(int clip_index, const std::string& name, bool loop, float speed,
                    float fade, float start_time, Source source);
    void start_one_shot(const OneShotRequest& request);
    bool start_next_one_shot();
    void cancel_one_shots();
    void handle_animator_events();
    void finish_one_shot();
    float state_rate(LocomotionState state, const math::Vec3& velocity) const;

    const SkinnedModelData* model_{nullptr};
    StateMachineConfig config_;
    Animator animator_;
    Pose pose_scratch_;
    SkinningPalette palette_;

    Source source_{Source::None};
    LocomotionState locomotion_{LocomotionState::Idle};
    int active_clip_index_{-1};
    std::string active_clip_name_;
    bool active_loop_{true};
    float active_speed_{1.0f};
    bool started_{false};
    std::array<int, kLocomotionStateCount> resolved_state_{{-2, -2, -2, -2, -2}};

    // Direct API override.
    bool api_override_active_{false};
    std::string api_override_clip_;
    int api_override_index_{-1};
    bool api_override_loop_{true};
    float api_override_speed_{1.0f};
    float api_override_fade_{-1.0f};
    float api_override_start_time_{0.0f};
    bool api_override_restart_{true};

    // Replicated intent override (AvatarAnimator.current_clip).
    bool intent_override_active_{false};
    std::string intent_override_key_;
    std::string intent_override_clip_;
    int intent_override_index_{-1};
    bool intent_override_loop_{true};
    float intent_override_speed_{1.0f};
    float intent_override_fade_{0.15f};

    // One-shot queue (fixed capacity, ring buffer).
    std::array<OneShotRequest, kMaxQueuedOneShots> one_shots_{};
    size_t one_shot_head_{0};
    size_t one_shot_count_{0};
    uint32_t last_one_shot_seq_{0};
    OneShotRequest current_one_shot_{};

    // Studio inspector preview pin.
    bool preview_active_{false};
    std::string preview_clip_;
    float preview_time_{0.0f};
    float preview_speed_{1.0f};
    bool preview_loop_{true};
    bool preview_paused_{false};

    std::vector<AnimationEventRecord> events_;
    std::array<std::string, kLocomotionStateCount> base_clips_{
        std::string{"Idle"}, std::string{"Walk"}, std::string{"Run"},
        std::string{"Jump"}, std::string{"Fall"}};
    std::array<bool, kLocomotionStateCount> warned_state_{{false, false, false, false, false}};
    std::string warned_override_clip_;
    std::string warned_default_;
    std::string pending_warning_;
};

// Script event naming/payload for animation events (animation_started,
// animation_finished, animation_looped). Payload JSON: {"entity_id":N,"clip":"Name"}.
const char* animation_event_name(uint8_t kind);
std::string animation_event_payload_json(uint32_t entity_id, const AnimationEventRecord& record);

// --- M4 scripting helpers shared by the Luau and WASM host ABIs ---
// Resolves the asset path and loads/validates through a process-wide bounded
// ModelCache (exact content hash when expected_hash is non-empty). Returns
// nullptr with out_error when missing/unparseable/mismatched/unskinned.
const SkinnedModelData* script_avatar_model(const std::string& asset_path,
                                            const std::string& expected_hash,
                                            std::string* out_error = nullptr);
std::vector<std::string> script_avatar_clips(const std::string& asset_path,
                                             const std::string& expected_hash);
// Exact/case-insensitive/alias lookup (same rules as resolve_script_clip).
int script_avatar_resolve_clip(const SkinnedModelData& model, const std::string& clip_name);
std::vector<std::string> script_avatar_joint_names(const std::string& asset_path,
                                                   const std::string& expected_hash);
// Joint position in world space (entity transform + appearance scale). Uses
// the entity's current AvatarAnimator intent with dt=0 (rest pose fallback).
bool script_avatar_joint_position(entt::registry& registry, entt::entity entity,
                                  const std::string& joint_name, math::Vec3& out_world);

// CPU skinning helper shared by renderers/tests: evaluate the runtime pose,
// compose the palette and skin every mesh into out. Handles models without
// clips/skeletons by falling back to the rest pose. Returns false only when
// the model has no usable skeleton/geometry.
bool skin_runtime_avatar(const SkinnedModelData& model, AvatarAnimationRuntime& runtime,
                         std::vector<SkinnedMeshOutput>& out, Pose& out_pose,
                         math::Vec3* out_bounds_min = nullptr,
                         math::Vec3* out_bounds_max = nullptr);

} // namespace crumblt::avatar
