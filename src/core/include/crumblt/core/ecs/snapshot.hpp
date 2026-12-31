#pragma once

#include <string>
#include <vector>
#include <unordered_set>
#include <cstdint>
#include <optional>
#include <entt/entt.hpp>
#include "crumblt/core/ecs/components.hpp"

namespace crumblt::ecs {

inline constexpr uint32_t kSchemaVersionV2 = 2;
inline constexpr uint32_t kSupportedSchemaVersion = 3;
inline constexpr uint32_t kSchemaVersionV1 = 1;

struct RoomSettings {
    // Workspace space identity (formerly the Baseplate Space component).
    std::string space_id{"space_alpha"};
    std::string name{"Default Room"};
    math::Vec3 gravity{0.0f, -9.81f, 0.0f};
    math::Vec3 bounds_min{-100.0f, -10.0f, -100.0f};
    math::Vec3 bounds_max{100.0f, 100.0f, 100.0f};
    uint32_t max_occupants{64};
    // Interest management (Phase 2b item 1): server replication radius in
    // world units around each recipient's avatar. 0 = unlimited (today's
    // behavior; absent in JSON = 0). Only Workspace entities with a
    // transform are culled; own avatar, other services, and transform-less
    // entities always replicate. Server-side only knob: clients ignore it.
    float interest_radius{0.0f};
    // Atmosphere/Lighting singleton (amendment §10, slice 4). Defaults are
    // the locked renderer values; absent in JSON = defaults (v1/v2 compat).
    math::Vec3 lighting_ambient{0.14f, 0.15f, 0.17f};
    math::Vec3 lighting_key_ambient{0.16f, 0.17f, 0.19f};
    math::Vec3 lighting_sky{0.12f, 0.15f, 0.22f};
    // Post-processing defaults (from PostEffect entities; wire form in
    // room JSON as room_settings.post_*, absent = these defaults).
    math::Vec3 fog_color{0.55f, 0.62f, 0.75f};
    float fog_density{0.0f};
    float vignette_strength{0.0f};
};

// Service placement + replication predicate (amendment §1-2). Unknown/future
// services default to server-only until added to the replicated table.
bool is_replicated_service(const std::string& service);

// Service naming (amendment §13, slice 3.5): canonical wire names are
// Workspace/Lighting/ServerScriptStorage/ServerStorage/ReplicatedStorage.
// Crumblt-native display labels (World/Atmosphere/ServerModules/ServerVault/
// Shared) are UI-only; canonical_service_name maps display/legacy names back
// to canonical on read (PlayerStorage[<uid>] passes through). Writes always
// emit canonical names.
std::string canonical_service_name(const std::string& service);
// Resolve a service token used in require("token.MyModule"): short alias
// ("sm", "sv", "shared", "ws"), display name ("ServerModules", "Shared",
// "World") or canonical name ("ServerScriptStorage"). Case-insensitive.
bool resolve_service_token(const std::string& token, std::string& out_canonical);
std::string service_display_name(const std::string& canonical_service);
bool is_known_service_name(const std::string& service);
bool service_allows_transform(const std::string& canonical_service);
bool service_allows_children(const std::string& canonical_service);
// Placement matrix (amendment §4/§5, execution semantics deferred to slice 5):
// returns "" when valid, else "<path>.service: <reason>" -- never a silent
// fallback. has_script is allowed in Workspace/ServerScriptStorage/
// ServerStorage/ReplicatedStorage (Server/module contexts; slice 5 adds the
// Script.context enum).
// Lighting (Atmosphere) is a settings singleton and additionally accepts
// non-physical atmosphere effects (SunField / PostEffect): has_sun or
// has_post, with no Transform/Mesh/Avatar/Script.
std::string validate_service_placement(const std::string& canonical_service,
                                       bool has_transform, bool has_mesh,
                                       bool has_avatar, bool has_script,
                                       const std::string& path,
                                       bool has_sun = false, bool has_post = false);
bool is_replicated_entity(const std::string& service, const std::string& recipient_user_id,
                          const std::string& owner_user_id);
// Script.context enum + placement matrix (amendment A-5). Wire form is the
// string ("Server"/"Client"/"Replicated"/"Editor"); Script.script_context stores
// it verbatim. Legacy absent = Server. Unknown values are rejected by schema.
std::string script_context_name(ScriptContext context);
bool script_context_from_name(const std::string& name, ScriptContext& out);
bool script_runtime_from_name(const std::string& name);
std::string validate_script_runtime_context(const std::string& runtime, ScriptContext context, const std::string& path);
// Execution-side context matrix (which side runs a Script entity):
// Server/Replicated run in the server process; Client/Replicated (and Editor
// in Studio Play Mode only) run in the client/host process.
bool script_context_runs_on_server(ScriptContext context);
bool script_context_runs_on_client(ScriptContext context, bool studio_play = false);
// Matrix validation: returns "" when valid, else "<path>.script.context: <reason>".
// Editor is allowed only when studio_only is true (Studio Play Mode).
std::string validate_script_context_placement(ScriptContext context,
                                              const std::string& canonical_service,
                                              const std::string& path, bool studio_only = false);
// Per-recipient filtered copy (amendment §2): entities failing is_replicated_entity
// are dropped, including subtrees whose parent is not replicated. Used by every
// server wire path (late-join, keyframe, delta) with the recipient session user_id.
struct WorldSnapshot;
WorldSnapshot filter_snapshot_for_recipient(const WorldSnapshot& src,
                                            const std::string& recipient_user_id);
// Interest-managed variant (Phase 2b item 1): additionally culls Workspace
// entities beyond interest_radius of recipient_pos (3D distance on entity
// transform vs recipient avatar). recipient_pos empty or radius <= 0 =
// unculled (identical to the overload above). kept_ids/hysteresis: ids in
// prev_kept use exit_radius = radius * 1.25 (anti-flap); pass the previous
// filtered-baseline id set. Spatial cell size used for the broad phase.
inline constexpr float kInterestCellSize = 16.0f;
WorldSnapshot filter_snapshot_for_recipient_interest(const WorldSnapshot& src,
                                                     const std::string& recipient_user_id,
                                                     const std::optional<math::Vec3>& recipient_pos,
                                                     float interest_radius,
                                                     const std::unordered_set<uint32_t>* prev_kept = nullptr);

struct EntitySnapshot {
    uint32_t id{0};
    bool has_name{false};
    Name name;
    bool has_transform{false};
    Transform transform;
    bool has_mesh{false};
    Mesh mesh;
    bool has_collider{false};
    BoxCollider collider;
    bool has_avatar{false};
    Avatar avatar;
    // M4 optional avatar appearance/animator components. Only serialized for
    // peers that negotiated avatar_anim_v1 (binary kinds 4/5/6) or in JSON
    // persistence; absent on legacy snapshots = capsule fallback.
    bool has_appearance{false};
    AvatarAppearance appearance;
    bool has_animator{false};
    AvatarAnimator animator;
    bool has_script{false};
    Script script;
    bool has_space{false};
    Space space;
    bool has_sun{false};
    SunField sun;
    bool has_post{false};
    PostEffect post;
    bool has_light{false};
    Light light;
    bool has_ugc_owner{false};
    UgcOwner ugc_owner;
    uint32_t parent_id{0};
    bool has_parent{false};
    std::string service{"Workspace"};
    // Optional ClassTag replication for runtime-only class tags such as
    // Folder/Model/RemoteEvent/RemoteFunction. JSON "class_name"; binary
    // flags2 bit 6 behind peer opt-in so legacy decoders stay compatible.
    bool has_class{false};
    ClassTag class_tag;
};

// Atmosphere/Lighting (amendment A1/A10, slice 4): RoomSettings is the
// source of truth. Registry ctx mirrors it so renderers that only have a
// registry can read it; capture() reads ctx back when present, so
// apply_to -> capture round-trips through one place. Absent = defaults.
RoomSettings& room_settings_ctx(entt::registry& registry);
const RoomSettings* room_settings_ctx_or_null(const entt::registry& registry);
RoomSettings room_settings_or_default(const entt::registry& registry);
void set_room_settings(entt::registry& registry, const RoomSettings& rs);

bool is_binary_snapshot_payload(const std::string& payload);

struct WorldSnapshot;
// One-time compatibility migration: moves the first legacy Space component
// (formerly on the Baseplate entity) into room_settings and clears has_space
// on every entity. Called on every snapshot/delta decode boundary.
void migrate_legacy_space(WorldSnapshot& snapshot);

struct WorldSnapshot {
    uint32_t schema_version{kSupportedSchemaVersion};
    RoomSettings room_settings;
    uint64_t tick{0};
    std::string room_name{"Room-Alpha"};
    std::vector<EntitySnapshot> entities;

    // include_avatar=false omits avatar_appearance/avatar_animator (legacy
    // peers); default true keeps room persistence/debug output complete.
    std::string to_json(bool include_avatar = true) const;
    static bool from_json(const std::string& json_str, WorldSnapshot& out_snapshot);
    // Binary wire form (item 2); JSON remains persistence/debug format.
    // include_avatar=true writes avatar-extension kinds 4/5/6 so legacy peers
    // never receive the new fields unless they advertised avatar_anim_v1.
    std::string to_binary(bool include_class = true, bool include_avatar = false) const;
    static bool from_binary(const std::string& payload, WorldSnapshot& out_snapshot);

    // Captures all entities in the registry that have Transform (and Mesh if present)
    static WorldSnapshot capture(const entt::registry& registry, uint64_t tick = 0, const std::string& room_name = "Room-Alpha");

    // Applies or updates the entity state into a target registry
    void apply_to(entt::registry& registry) const;

    // apply_to() for a receiver that may legitimately hold entities the
    // snapshot never carries (e.g. Studio Play Mode: the wire filter drops
    // server-only ServerScriptStorage/ServerStorage entities, but the editor
    // hierarchy is the authoritative place for scripts).
    // preserved_entity_ids are skipped by stale cleanup AND never have
    // their other components touched -- only ids present in this snapshot
    // are upserted. Everything else is absent-is-deleted. Single-purpose
    // helper: NOT a general "keep local ECS changes" mechanism.
    void apply_to_preserving_server_only(entt::registry& registry,
                                        const std::unordered_set<uint32_t>& preserved_entity_ids) const;

    // File persistence for complete ECS registry state
    bool save_to_file(const std::string& filepath) const;
    static bool load_from_file(const std::string& filepath, WorldSnapshot& out_snapshot);
    static WorldSnapshot create_default();
    void print_summary() const;
};

// Per-component change bits for compact binary deltas (wire kind 3).
// A bit set means "this component presence/payload differs from baseline";
// absent components are still encoded as a 0 presence byte so removals of a
// component replicate correctly.
inline constexpr uint16_t kEntityFieldParent    = 1u << 0;
inline constexpr uint16_t kEntityFieldName      = 1u << 1;
inline constexpr uint16_t kEntityFieldTransform = 1u << 2;
inline constexpr uint16_t kEntityFieldMesh      = 1u << 3;
inline constexpr uint16_t kEntityFieldCollider  = 1u << 4;
inline constexpr uint16_t kEntityFieldAvatar    = 1u << 5;
inline constexpr uint16_t kEntityFieldScript    = 1u << 6;
inline constexpr uint16_t kEntityFieldSpace     = 1u << 7;
inline constexpr uint16_t kEntityFieldUgcOwner  = 1u << 8;
inline constexpr uint16_t kEntityFieldSun       = 1u << 9;
inline constexpr uint16_t kEntityFieldPost      = 1u << 10;
inline constexpr uint16_t kEntityFieldLight     = 1u << 11;
inline constexpr uint16_t kEntityFieldService   = 1u << 12;
inline constexpr uint16_t kEntityFieldClass     = 1u << 13;
// M4 avatar extension mask bits: only sent in avatar-extension binary kinds
// (4/5/6) to peers that advertised avatar_anim_v1.
inline constexpr uint16_t kEntityFieldAppearance = 1u << 14;
inline constexpr uint16_t kEntityFieldAnimator   = 1u << 15;

// Authoritative state delta relative to a previous baseline snapshot.
struct WorldDelta {
    uint32_t schema_version{kSupportedSchemaVersion};
    RoomSettings room_settings;
    bool is_delta{true};
    uint64_t base_tick{0};
    uint64_t tick{0};
    std::string room_name{"Room-Alpha"};
    std::vector<uint32_t> removed_ids;
    std::vector<EntitySnapshot> entities;
    // Optional parallel per-entity field masks (same size as entities when
    // present). capture_delta() fills it; binary kind 3 serializes only the
    // masked components; apply_to_snapshot() merges masked components into
    // the existing entity instead of replacing it. JSON deltas and legacy
    // kind-2 binary deltas leave it empty (full entity replacement).
    std::vector<uint16_t> changed_fields;

    bool empty() const { return removed_ids.empty() && entities.empty(); }

    std::string to_json(bool include_avatar = true) const;
    static bool from_json(const std::string& json_str, WorldDelta& out_delta);
    std::string to_binary(bool include_class = true, bool include_avatar = false) const;
    static bool from_binary(const std::string& payload, WorldDelta& out_delta);
    static WorldDelta capture_delta(const WorldSnapshot& baseline, const WorldSnapshot& current);

    // Applies the delta onto a full snapshot (upserts changed entities, removes deleted IDs).
    void apply_to_snapshot(WorldSnapshot& snapshot) const;
};

} // namespace crumblt::ecs
