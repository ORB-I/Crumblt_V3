#pragma once

#include <array>
#include <string>
#include <cstdint>
#include <unordered_map>
#include "crumblt/core/math.hpp"

namespace crumblt::ecs {

// 0. Name Component: Creator-facing display name used by the Hierarchy panel and saved rooms
struct Name {
    std::string value;

    Name() = default;
    explicit Name(std::string name) : value(std::move(name)) {}
};

// 1. Transform Component: Spatial coordinates, orientation, and scale
struct Transform {
    math::Vec3 position{0.0f, 0.0f, 0.0f};
    math::Quat rotation{math::Quat::identity()};
    math::Vec3 scale{1.0f, 1.0f, 1.0f};

    Transform() = default;
    Transform(const math::Transform& tf)
        : position(tf.position), rotation(tf.rotation), scale(tf.scale) {}
    Transform(const math::Vec3& pos)
        : position(pos), rotation(math::Quat::identity()), scale(1.0f, 1.0f, 1.0f) {}
    Transform(const math::Vec3& pos, const math::Quat& rot, const math::Vec3& scl)
        : position(pos), rotation(rot), scale(scl) {}

    math::Transform to_math() const {
        return math::Transform(position, rotation, scale);
    }
};

// 2. Mesh Component: Visual representation, geometry asset, and material properties
struct Mesh {
    std::string mesh_asset{"models/primitive_cube.obj"};
    std::string material_id{"materials/default.mat"};
    math::Vec3 tint_color{1.0f, 1.0f, 1.0f};
    bool is_visible{true};
    bool cast_shadows{true};

    Mesh() = default;
    Mesh(std::string asset, std::string material = "materials/default.mat")
        : mesh_asset(std::move(asset)), material_id(std::move(material)) {}
};

// 3. Avatar Component: User identity, peer linkage, and avatar representation
struct Avatar {
    std::string user_id;
    std::string username{"Guest"};
    uint32_t peer_id{0};
    float eye_height{1.6f};
    bool is_grounded{true};
    // Carried in replication only: last client movement input applied to this
    // avatar, used to measure input-to-remote-render latency.
    int64_t last_input_sent_ms{0};
    uint64_t last_input_seq{0};
    // Phase 2b reconciliation ack (server-authoritative): last input seq the
    // server actually applied to this avatar + the server tick it applied on.
    // Future clients replay unacked inputs from their predicted position
    // after rewinding to this authoritative transform; 0 = none acked yet.
    // Optional on the wire (absent in older snapshots/rooms = 0).
    uint64_t acked_input_seq{0};
    uint64_t acked_tick{0};

    Avatar() = default;
    Avatar(std::string uid, std::string uname, uint32_t peer = 0)
        : user_id(std::move(uid)), username(std::move(uname)), peer_id(peer) {}
};

// 3b. AvatarAppearance Component: skinned avatar model reference + scale and
// per-part tints (M4 / Addendum B3). model_asset empty = legacy capsule
// fallback for v1.5.0 rooms and old snapshots. Optional on the wire; only
// sent to peers that advertise avatar_anim_v1. Collision stays capsule-driven.
struct AvatarAppearance {
    std::string model_asset;
    std::string model_hash;
    float scale{1.0f};
    float height{1.9f};
    // Multiplicative tint colors (white = keep the authored texture/material).
    math::Vec3 tint{1.0f, 1.0f, 1.0f};
    math::Vec3 body_color{1.0f, 1.0f, 1.0f};   // Face material
    math::Vec3 shirt_color{1.0f, 1.0f, 1.0f};  // Torso/Arm materials
    math::Vec3 pants_color{1.0f, 1.0f, 1.0f};  // Leg materials
};

// 3c. AvatarAnimator Component: high-level animation intent (M4 / Addendum B3).
// Replicates appearance + script-driven clip intent + one-shot requests, never
// per-bone transforms. Locomotion (Idle/Walk/Run/Jump/Fall) is derived on each
// client from velocity + grounded. current_clip empty = built-in locomotion;
// a non-empty current_clip is a script override that locks locomotion until
// cleared. clip_start_tick lets late joiners/offset receivers align playback.
struct AvatarAnimator {
    std::string current_clip;
    std::string queued_one_shot;
    float clip_time{0.0f};
    float speed{1.0f};
    bool loop{true};
    bool paused{false};
    float crossfade_time{0.15f};
    // 0 = server authoritative, 1 = owning client cosmetic override.
    uint8_t playback_authority{0};
    // Last derived locomotion state (0 Idle,1 Walk,2 Run,3 Jump,4 Fall);
    // informational / fallback when no velocity is available.
    uint8_t locomotion_state{0};
    uint64_t clip_start_tick{0};
    std::string one_shot_clip;
    uint64_t one_shot_start_tick{0};
    float one_shot_speed{1.0f};
    uint32_t one_shot_seq{0};
    // Optional per-state clip overrides (Idle/Walk/Run/Jump/Fall). Empty string
    // keeps the built-in clip for that state (B4: scripts can override).
    std::array<std::string, 5> locomotion_clips{};
};

// 4. Script Component: WebAssembly / sandboxed logic attached to entities
// Execution context (amendment A-5, slice 5). Execution is stubbed this slice:
// forbidden placements are schema-rejected and must never silently run server-side.
enum class ScriptContext : uint8_t { Server = 0, Client = 1, Replicated = 2, Editor = 3, Module = 4 };

struct Script {
    std::string module_path;
    std::string script_context{"Server"};
    std::string runtime{"wasm"}; // wasm | luau (legacy rooms default wasm)
    std::string script_source;
    uint64_t fuel_limit{10000};
    bool is_active{true};
    uint32_t tick_interval{1};
    // ModuleScript: never auto-runs; loaded on demand via require() by
    // Luau scripts on the same machine (module runs in requirer's context).
    bool is_module{false};

    Script() = default;
    Script(std::string path, uint64_t fuel = 10000)
        : module_path(std::move(path)), fuel_limit(fuel) {}
};

// 5. Space Component: World/zone context, boundaries, and environment rules
struct Space {
    std::string space_id{"default_space"};
    std::string name{"Default Room"};
    math::Vec3 gravity{0.0f, -9.81f, 0.0f};
    math::Vec3 bounds_min{-100.0f, -10.0f, -100.0f};
    math::Vec3 bounds_max{100.0f, 100.0f, 100.0f};
    uint32_t max_occupants{64};

    Space() = default;
    Space(std::string id, std::string space_name)
        : space_id(std::move(id)), name(std::move(space_name)) {}
};

// 6. BoxCollider Component: local-space box collider. The final world AABB is
// derived from the entity's Transform scale/rotation.
// is_static == true (inspector "Static" checked) anchors the part in place.
// is_static == false makes it a dynamic body in Play Mode: it falls under
// gravity, collides with static and other dynamic parts, and can be pushed by
// players. Player capsules are dynamic too but are not stored as BoxColliders.
struct BoxCollider {
    math::Vec3 center{0.0f, 0.0f, 0.0f};
    math::Vec3 half_extents{0.5f, 0.5f, 0.5f};
    bool is_static{true};

    BoxCollider() = default;
    BoxCollider(const math::Vec3& c, const math::Vec3& h, bool stat = true)
        : center(c), half_extents(h), is_static(stat) {}
};

// 7. UGC Ownership Component: identifies the script instance that spawned an
// entity. Ownership is keyed by a stable script ID plus a monotonically
// increasing instance generation so a reloaded script can distinguish its new
// instance from entities left behind by an older one. Persisted with the room
// so a crashed script's props are always orphaned-but-tagged, never untracked.
struct UgcOwner {
    std::string script_id;
    uint64_t instance_generation{0};
    uint32_t owner_entity_id{0}; // Script component entity ID; 0 for autoloaded modules.

    UgcOwner() = default;
    UgcOwner(std::string id, uint64_t generation, uint32_t owner = 0)
        : script_id(std::move(id)), instance_generation(generation), owner_entity_id(owner) {}
};

// 8. Placement Component: hierarchy parent + service container (amendment 2026-12-25).
// parent_id is only meaningful when has_parent is true (entity 0 is a valid
// parent, so 0 cannot double as "none"). Absent placement = Workspace root child.
// Service nodes themselves are structural and never serialized as entities.
struct Placement {
    uint32_t parent_id{0};
    bool has_parent{false};
    std::string service{"Workspace"};
};

// 9. SunField Component: the room key light as a placeable object. When a
// SunField entity exists in Workspace, its Transform direction (eye -
// target, normalized) replaces the fixed key_light_direction() for BOTH
// the fixed-function lights and the shader light matrix; intensity
// multiplies the key diffuse. At most one SunField matters (first by id).
struct SunField {
    float intensity{1.0f};
    math::Vec3 color{0.82f, 0.82f, 0.80f};
    bool cast_shadows{true};
    // World-space direction TOWARD the light (normalized by the renderer).
    // Sun effects are non-physical: they live in Lighting (Atmosphere)
    // without a Transform; legacy rooms with a Transform still use its
    // position as the direction so they keep rendering unchanged.
    math::Vec3 direction{-0.45f, 0.65f, 1.0f};
    SunField() = default;
    SunField(float i, const math::Vec3& c, bool cs) : intensity(i), color(c), cast_shadows(cs) {}
};

// 10. PostEffect Component: full-screen post-processing, driven by
// entities of this component anywhere in Workspace. Renderers resolve
// the highest-priority enabled effect of each kind per frame:
//   "vignette"   darken screen edges (a = strength)
//   "colorgrade" lift/gamma/gain tint (color = tint, a = strength)
//   "grayscale"  desaturate by strength
//   "invert"     invert colors by strength (1 = full invert)
//   "fog"        depth fog toward fog_color (a = density)
struct PostEffect {
    std::string kind{"vignette"};
    bool enabled{true};
    float strength{0.45f};
    math::Vec3 color{0.85f, 0.88f, 1.0f};
    int priority{0};
    PostEffect() = default;
    PostEffect(std::string k, bool e, float s, const math::Vec3& c, int p)
        : kind(std::move(k)), enabled(e), strength(s), color(c), priority(p) {}
};

// 11. Light Component: an editor-placeable light source with NO physical
// geometry. It emits from its Transform position along the Transform's local
// -Z axis (rotation applied), so both position and aim live on Transform.
// cone_angle is the full cone angle in degrees: 180 means omnidirectional.
struct Light {
    bool enabled{true};
    float intensity{1.5f};
    math::Vec3 color{1.0f, 0.94f, 0.82f};
    float range{12.0f};
    float cone_angle{45.0f};
    Light() = default;
    Light(bool e, float i, const math::Vec3& c, float r, float a)
        : enabled(e), intensity(i), color(c), range(r), cone_angle(a) {}
};

// 12. Script attributes (scripting API v2): per-node typed values set via
// node:SetAttribute / read via node:GetAttribute. Runtime-only (not part of
// the room snapshot yet); schema-typed: number, string, bool, Vector3.
struct AttributeValue {
    enum class Type : uint8_t { Number = 0, String = 1, Bool = 2, Vector3 = 3 };
    Type type{Type::Number};
    double number{0.0};
    bool boolean{false};
    std::string text;
    math::Vec3 vec{0.0f, 0.0f, 0.0f};
};
struct ScriptAttributes {
    std::unordered_map<std::string, AttributeValue> values;
};

// 13. Class tag for hierarchy classes that have no component archetype of
// their own (Folder, Model) created through node:CreateChild at runtime.
struct ClassTag {
    std::string name;
    ClassTag() = default;
    explicit ClassTag(std::string n) : name(std::move(n)) {}
};
} // namespace crumblt::ecs
