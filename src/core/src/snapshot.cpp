#include "crumblt/core/ecs/snapshot.hpp"
#include "snapshot_parse.hpp"
#include "snapshot_write.hpp"
#include "crumblt/core/io.hpp"
#include "crumblt/core/json.hpp"
#include <sstream>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <filesystem>
#include <unordered_set>
#include <algorithm>
#include <cmath>
#include <limits>

namespace crumblt::ecs {

namespace {
constexpr size_t kMaxSnapshotBytes = 16u * 1024u * 1024u;
constexpr size_t kMaxSnapshotEntities = 100000;
constexpr size_t kMaxStringBytes = 512;
constexpr size_t kMaxAssetBytes = 1024;
constexpr size_t kMaxScriptSourceBytes = 512u * 1024u;
constexpr double kMaxNumericValue = 1e30;
constexpr double kMaxExactUint = 9007199254740992.0;




bool read_uint(const json::Value& obj, const char* key, double max_value, uint64_t& out,
               bool required) {
    const json::Value* v = obj.find(key);
    if (!v) return !required;
    if (!v->is_number() || !std::isfinite(v->as_number())) return false;
    const double n = v->as_number();
    if (std::floor(n) != n || n < 0.0 || n > max_value) return false;
    out = static_cast<uint64_t>(n);
    return true;
}


std::string json_escape(const std::string& in) {
    std::string out;
    out.reserve(in.size() + 8);
    for (char c : in) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    break; // Drop other control characters rather than emit invalid JSON.
                }
                out += c;
                break;
        }
    }
    return out;
}

} // namespace

std::string WorldSnapshot::to_json(bool include_avatar) const {
    std::ostringstream ss;
    ss << "{\n";
    ss << "  \"type\": \"snapshot\",\n";
    ss << "  \"schema_version\": " << schema_version << ",\n";
    ss << "  \"room_settings\": { \"space_id\": \"" << json_escape(room_settings.space_id) << "\", \"name\": \"" << json_escape(room_settings.name) << "\", \"gravity\": [" << room_settings.gravity.x << ", " << room_settings.gravity.y << ", " << room_settings.gravity.z << "], \"bounds_min\": [" << room_settings.bounds_min.x << ", " << room_settings.bounds_min.y << ", " << room_settings.bounds_min.z << "], \"bounds_max\": [" << room_settings.bounds_max.x << ", " << room_settings.bounds_max.y << ", " << room_settings.bounds_max.z << "], \"max_occupants\": " << room_settings.max_occupants << ", \"lighting_ambient\": [" << room_settings.lighting_ambient.x << ", " << room_settings.lighting_ambient.y << ", " << room_settings.lighting_ambient.z << "], \"lighting_key_ambient\": [" << room_settings.lighting_key_ambient.x << ", " << room_settings.lighting_key_ambient.y << ", " << room_settings.lighting_key_ambient.z << "], \"lighting_sky\": [" << room_settings.lighting_sky.x << ", " << room_settings.lighting_sky.y << ", " << room_settings.lighting_sky.z << "], \"fog_color\": [" << room_settings.fog_color.x << ", " << room_settings.fog_color.y << ", " << room_settings.fog_color.z << "], \"fog_density\": " << room_settings.fog_density << ", \"vignette_strength\": " << room_settings.vignette_strength << ", \"interest_radius\": " << room_settings.interest_radius << " },\n";
    ss << "  \"tick\": " << tick << ",\n";
    ss << "  \"room_name\": \"" << json_escape(room_name) << "\",\n";
    ss << "  \"entities\": [\n";

    for (size_t i = 0; i < entities.size(); ++i) {
        snapshot_write::append_entity_json(ss, entities[i], include_avatar);
        ss << (i + 1 < entities.size() ? "," : "") << "\n";
    }

    ss << "  ]\n";
    ss << "}\n";
    return ss.str();
}

bool WorldSnapshot::from_json(const std::string& json_str, WorldSnapshot& out_snapshot) {
    if (json_str.empty() || json_str.size() > kMaxSnapshotBytes) return false;
    json::Value root;
    std::string parse_error;
    if (!json::Value::parse(json_str, root, parse_error)) return false;
    WorldSnapshot result;
    if (!snapshot_parse::parse_snapshot_value(root, result)) return false;
    out_snapshot = std::move(result);
    return true;
}
RoomSettings& room_settings_ctx(entt::registry& registry) {
    if (!registry.ctx().contains<RoomSettings>()) registry.ctx().emplace<RoomSettings>();
    return registry.ctx().get<RoomSettings>();
}
const RoomSettings* room_settings_ctx_or_null(const entt::registry& registry) {
    return registry.ctx().contains<RoomSettings>() ? &registry.ctx().get<RoomSettings>() : nullptr;
}
RoomSettings room_settings_or_default(const entt::registry& registry) {
    if (const RoomSettings* p = room_settings_ctx_or_null(registry)) return *p;
    return RoomSettings{};
}
void set_room_settings(entt::registry& registry, const RoomSettings& rs) {
    room_settings_ctx(registry) = rs;
}

WorldSnapshot WorldSnapshot::capture(const entt::registry& registry, uint64_t tick, const std::string& room_name) {
    WorldSnapshot snap;
    snap.tick = tick;
    snap.room_name = room_name;
    snap.room_settings = room_settings_or_default(registry);

    // Placement is captured from Placement components; entities without one
    // default to Workspace root children (v1 compat).
    auto view = registry.view<const Transform>();
    for (auto [entity, transform] : view.each()) {
        EntitySnapshot e_snap;
        e_snap.id = static_cast<uint32_t>(entity);
        e_snap.has_transform = true;
        e_snap.transform = transform;

        if (auto* name = registry.try_get<Name>(entity)) {
            e_snap.has_name = true;
            e_snap.name = *name;
        }

        if (auto* mesh = registry.try_get<Mesh>(entity)) {
            e_snap.has_mesh = true;
            e_snap.mesh = *mesh;
        }

        if (auto* collider = registry.try_get<BoxCollider>(entity)) {
            e_snap.has_collider = true;
            e_snap.collider = *collider;
        }

        if (auto* avatar = registry.try_get<Avatar>(entity)) {
            e_snap.has_avatar = true;
            e_snap.avatar = *avatar;
        }
        if (auto* appearance = registry.try_get<AvatarAppearance>(entity)) {
            e_snap.has_appearance = true;
            e_snap.appearance = *appearance;
        }
        if (auto* animator = registry.try_get<AvatarAnimator>(entity)) {
            e_snap.has_animator = true;
            e_snap.animator = *animator;
        }

        if (auto* script = registry.try_get<Script>(entity)) {
            e_snap.has_script = true;
            e_snap.script = *script;
        }

        if (auto* sun = registry.try_get<SunField>(entity)) {
            e_snap.has_sun = true;
            e_snap.sun = *sun;
        }
        if (auto* post = registry.try_get<PostEffect>(entity)) {
            e_snap.has_post = true;
            e_snap.post = *post;
        }
        if (auto* light = registry.try_get<Light>(entity)) {
            e_snap.has_light = true;
            e_snap.light = *light;
        }
        if (auto* space = registry.try_get<Space>(entity)) {
            e_snap.has_space = true;
            e_snap.space = *space;
        }

        if (auto* pl = registry.try_get<Placement>(entity)) {
            e_snap.has_parent = pl->has_parent;
            e_snap.parent_id = pl->parent_id;
            if (!pl->service.empty()) e_snap.service = canonical_service_name(pl->service);
        }
        if (auto* owner = registry.try_get<UgcOwner>(entity)) {
            e_snap.has_ugc_owner = true;
            e_snap.ugc_owner = *owner;
        }
        if (auto* tag = registry.try_get<ClassTag>(entity)) {
            e_snap.has_class = true;
            e_snap.class_tag = *tag;
        }

        snap.entities.push_back(e_snap);
    }

    // Entities with Placement but no Transform (e.g. ServerScriptStorage
    // script entities materialized by the server / Studio Play Mode) are
    // part of the structural snapshot. Previously capture() only saw
    // Transform entities, which is also why saved rooms could not carry
    // script entities at all.
    {
        std::unordered_set<uint32_t> have;
        have.reserve(snap.entities.size() * 2);
        for (const auto& e : snap.entities) have.insert(e.id);
        for (auto [entity, pl] : registry.view<const Placement>().each()) {
            const uint32_t id = static_cast<uint32_t>(entity);
            if (have.count(id)) continue;
            EntitySnapshot e_snap;
            e_snap.id = id;
            e_snap.has_parent = pl.has_parent;
            e_snap.parent_id = pl.parent_id;
            e_snap.service = canonical_service_name(pl.service);
            if (auto* name = registry.try_get<Name>(entity)) { e_snap.has_name = true; e_snap.name = *name; }
            if (auto* script = registry.try_get<Script>(entity)) { e_snap.has_script = true; e_snap.script = *script; }
            if (auto* mesh = registry.try_get<Mesh>(entity)) { e_snap.has_mesh = true; e_snap.mesh = *mesh; }
            if (auto* collider = registry.try_get<BoxCollider>(entity)) { e_snap.has_collider = true; e_snap.collider = *collider; }
            if (auto* avatar = registry.try_get<Avatar>(entity)) { e_snap.has_avatar = true; e_snap.avatar = *avatar; }
            if (auto* appearance = registry.try_get<AvatarAppearance>(entity)) { e_snap.has_appearance = true; e_snap.appearance = *appearance; }
            if (auto* animator = registry.try_get<AvatarAnimator>(entity)) { e_snap.has_animator = true; e_snap.animator = *animator; }
            if (auto* space = registry.try_get<Space>(entity)) { e_snap.has_space = true; e_snap.space = *space; }
            if (auto* sun = registry.try_get<SunField>(entity)) { e_snap.has_sun = true; e_snap.sun = *sun; }
            if (auto* post = registry.try_get<PostEffect>(entity)) { e_snap.has_post = true; e_snap.post = *post; }
            if (auto* light = registry.try_get<Light>(entity)) { e_snap.has_light = true; e_snap.light = *light; }
            if (auto* owner = registry.try_get<UgcOwner>(entity)) { e_snap.has_ugc_owner = true; e_snap.ugc_owner = *owner; }
            if (auto* tag = registry.try_get<ClassTag>(entity)) { e_snap.has_class = true; e_snap.class_tag = *tag; }
            snap.entities.push_back(std::move(e_snap));
            have.insert(id);
        }
    }

    // ClassTag-only entities (no Transform and no Placement): replicate the
    // class name so runtime-created markers are never silently dropped.
    {
        std::unordered_set<uint32_t> have;
        have.reserve(snap.entities.size() * 2);
        for (const auto& e : snap.entities) have.insert(e.id);
        for (auto [entity, tag] : registry.view<const ClassTag>().each()) {
            const uint32_t id = static_cast<uint32_t>(entity);
            if (have.count(id)) continue;
            EntitySnapshot e_snap;
            e_snap.id = id;
            e_snap.has_class = true;
            e_snap.class_tag = tag;
            if (auto* name = registry.try_get<Name>(entity)) { e_snap.has_name = true; e_snap.name = *name; }
            if (auto* pl = registry.try_get<Placement>(entity)) {
                e_snap.has_parent = pl->has_parent;
                e_snap.parent_id = pl->parent_id;
                if (!pl->service.empty()) e_snap.service = canonical_service_name(pl->service);
            }
            snap.entities.push_back(std::move(e_snap));
            have.insert(id);
        }
    }

    // Renderer-input components on bare entities (no Transform, no
    // Placement, e.g. a PostEffect created by hand): capture them too so
    // screen-space post effects and sun state are never silently dropped.
    {
        std::unordered_set<uint32_t> have;
        have.reserve(snap.entities.size() * 2);
        for (const auto& e : snap.entities) have.insert(e.id);
        auto add = [&](entt::entity entity) {
            const uint32_t id = static_cast<uint32_t>(entity);
            if (have.count(id)) return;
            EntitySnapshot e_snap;
            e_snap.id = id;
            bool any = false;
            if (auto* post = registry.try_get<PostEffect>(entity)) { e_snap.has_post = true; e_snap.post = *post; any = true; }
            if (auto* sun = registry.try_get<SunField>(entity)) { e_snap.has_sun = true; e_snap.sun = *sun; any = true; }
            if (auto* light = registry.try_get<Light>(entity)) { e_snap.has_light = true; e_snap.light = *light; any = true; }
            if (!any) return;
            if (auto* name = registry.try_get<Name>(entity)) { e_snap.has_name = true; e_snap.name = *name; }
            snap.entities.push_back(std::move(e_snap));
            have.insert(id);
        };
        for (auto entity : registry.view<const PostEffect>()) add(entity);
        for (auto entity : registry.view<const SunField>()) add(entity);
        for (auto entity : registry.view<const Light>()) add(entity);
    }

    // Topological order (parents before children) so saved rooms and wire
    // snapshots always reload: parse + schema both require it.
    {
        std::unordered_map<uint32_t, size_t> by_id;
        by_id.reserve(snap.entities.size() * 2);
        for (size_t i = 0; i < snap.entities.size(); ++i) by_id[snap.entities[i].id] = i;
        std::vector<EntitySnapshot> ordered;
        ordered.reserve(snap.entities.size());
        std::vector<char> done(snap.entities.size(), 0);
        std::function<void(size_t)> emit = [&](size_t idx) {
            if (done[idx]) return;
            done[idx] = 1;
            const auto& e = snap.entities[idx];
            if (e.has_parent) {
                auto pit = by_id.find(e.parent_id);
                if (pit != by_id.end() && pit->second != idx) emit(pit->second);
            }
            ordered.push_back(snap.entities[idx]);
        };
        for (size_t i = 0; i < snap.entities.size(); ++i) emit(i);
        snap.entities = std::move(ordered);
    }

    return snap;
}

namespace {
void apply_snapshot_impl(const WorldSnapshot& snap, entt::registry& registry,
                             const std::unordered_set<uint32_t>* preserved_ids) {
    const std::unordered_set<uint32_t> kEmpty;
    const std::unordered_set<uint32_t>& keep = preserved_ids != nullptr ? *preserved_ids : kEmpty;
    set_room_settings(registry, snap.room_settings);
    using entity_traits = entt::entt_traits<entt::entity>;
    std::unordered_set<uint32_t> present_ids;
    present_ids.reserve(snap.entities.size() + keep.size());
    for (uint32_t id : keep) present_ids.insert(id);
    for (const auto& e_snap : snap.entities) {
        present_ids.insert(e_snap.id);
    }

    // Remove entities that are no longer present in the authoritative snapshot
    // *before* creating snapshot entities. Destroying stale entities first frees
    // any entity indices that a snapshot reuses with a different version tag;
    // otherwise create(hint) would allocate a fresh unrelated entity for those
    // indices and the snapshot would duplicate them on every apply.
    std::vector<entt::entity> stale;
    auto view = registry.view<Transform>();
    for (auto entity : view) {
        if (present_ids.find(static_cast<uint32_t>(entity)) == present_ids.end()) {
            stale.push_back(entity);
        }
    }
    // Placed entities without Transform (ServerScriptStorage materializations
    // during Play Mode) must also be cleaned when the snapshot drops them,
    // or stop_play_mode's edit-snapshot restore would leak them.
    for (auto entity : registry.view<Placement>()) {
        if (present_ids.find(static_cast<uint32_t>(entity)) == present_ids.end() &&
            (!registry.valid(entity) || !registry.try_get<Transform>(entity))) {
            stale.push_back(entity);
        }
    }
    for (auto entity : stale) {
        if (registry.valid(entity)) {
            registry.destroy(entity);
        }
    }

    for (const auto& e_snap : snap.entities) {
        if (keep.count(e_snap.id) != 0) continue;
        auto entity = static_cast<entt::entity>(e_snap.id);

        if (!registry.valid(entity)) {
            // If a live entity still occupies the same index under a different
            // version tag, destroy it so create(hint) can preserve the snapshot ID.
            const auto raw_index = entity_traits::to_entity(entity);
            if (raw_index < registry.storage<entt::entity>().size()) {
                const auto live_version = registry.current(entity);
                const entt::entity live = entity_traits::construct(raw_index, live_version);
                if (live != entity && registry.valid(live)) {
                    registry.destroy(live);
                }
            }
            entity = registry.create(entity);
        }

        if (e_snap.has_transform) {
            registry.emplace_or_replace<Transform>(entity, e_snap.transform);
        }
        if (e_snap.has_name) {
            registry.emplace_or_replace<Name>(entity, e_snap.name);
        } else {
            registry.remove<Name>(entity);
        }
        if (e_snap.has_mesh) {
            registry.emplace_or_replace<Mesh>(entity, e_snap.mesh);
        } else {
            registry.remove<Mesh>(entity);
        }
        if (e_snap.has_collider) {
            registry.emplace_or_replace<BoxCollider>(entity, e_snap.collider);
        } else {
            registry.remove<BoxCollider>(entity);
        }
        if (e_snap.has_avatar) {
            registry.emplace_or_replace<Avatar>(entity, e_snap.avatar);
        } else {
            registry.remove<Avatar>(entity);
        }
        if (e_snap.has_appearance) {
            registry.emplace_or_replace<AvatarAppearance>(entity, e_snap.appearance);
        } else {
            registry.remove<AvatarAppearance>(entity);
        }
        if (e_snap.has_animator) {
            registry.emplace_or_replace<AvatarAnimator>(entity, e_snap.animator);
        } else {
            registry.remove<AvatarAnimator>(entity);
        }
        if (e_snap.has_script) {
            registry.emplace_or_replace<Script>(entity, e_snap.script);
        } else {
            registry.remove<Script>(entity);
        }
        if (e_snap.has_sun) {
            registry.emplace_or_replace<SunField>(entity, e_snap.sun);
        } else {
            registry.remove<SunField>(entity);
        }
        if (e_snap.has_post) {
            registry.emplace_or_replace<PostEffect>(entity, e_snap.post);
        } else {
            registry.remove<PostEffect>(entity);
        }
        if (e_snap.has_light) {
            registry.emplace_or_replace<Light>(entity, e_snap.light);
        } else {
            registry.remove<Light>(entity);
        }
        if (e_snap.has_space) {
            registry.emplace_or_replace<Space>(entity, e_snap.space);
        } else {
            registry.remove<Space>(entity);
        }
        if (e_snap.has_ugc_owner) {
            registry.emplace_or_replace<UgcOwner>(entity, e_snap.ugc_owner);
        } else {
            registry.remove<UgcOwner>(entity);
        }
        if (e_snap.has_class) {
            registry.emplace_or_replace<ClassTag>(entity, e_snap.class_tag);
        } else {
            registry.remove<ClassTag>(entity);
        }
        {
            Placement pl; pl.has_parent = e_snap.has_parent; pl.parent_id = e_snap.parent_id; pl.service = canonical_service_name(e_snap.service.empty() ? "Workspace" : e_snap.service);
            registry.emplace_or_replace<Placement>(entity, pl);
        }
    }
}
} // namespace

void WorldSnapshot::apply_to(entt::registry& registry) const {
    apply_snapshot_impl(*this, registry, nullptr);
}

void WorldSnapshot::apply_to_preserving_server_only(
    entt::registry& registry,
    const std::unordered_set<uint32_t>& preserved_entity_ids) const {
    apply_snapshot_impl(*this, registry, &preserved_entity_ids);
}

std::string WorldDelta::to_json(bool include_avatar) const {
    std::ostringstream ss;
    ss << "{\n";
    ss << "  \"is_delta\": true,\n";
    ss << "  \"schema_version\": " << schema_version << ",\n";
    ss << "  \"base_tick\": " << base_tick << ",\n";
    ss << "  \"tick\": " << tick << ",\n";
    ss << "  \"room_name\": \"" << json_escape(room_name) << "\",\n";
    ss << "  \"removed_ids\": [";
    for (size_t i = 0; i < removed_ids.size(); ++i) {
        if (i > 0) ss << ", ";
        ss << removed_ids[i];
    }
    ss << "],\n";
    ss << "  \"entities\": [\n";
    for (size_t i = 0; i < entities.size(); ++i) {
        snapshot_write::append_entity_json(ss, entities[i], include_avatar);
        ss << (i + 1 < entities.size() ? "," : "") << "\n";
    }
    ss << "  ]\n";
    ss << "}\n";
    return ss.str();
}

bool WorldDelta::from_json(const std::string& json_str, WorldDelta& out_delta) {
    if (json_str.empty() || json_str.size() > kMaxSnapshotBytes) return false;
    json::Value root;
    std::string parse_error;
    if (!json::Value::parse(json_str, root, parse_error) || !root.is_object()) return false;
    const json::Value* is_delta = root.find("is_delta");
    if (!is_delta || !is_delta->is_bool() || !is_delta->as_bool()) return false;

    WorldDelta result;
    result.is_delta = true;
    if (!read_uint(root, "base_tick", kMaxExactUint, result.base_tick, false)) return false;
    WorldSnapshot base_parse;
    if (!snapshot_parse::parse_snapshot_value(root, base_parse)) return false;
    result.tick = base_parse.tick;
    result.room_name = base_parse.room_name;
    result.schema_version = base_parse.schema_version;
    result.room_settings = base_parse.room_settings;
    result.entities = std::move(base_parse.entities);

    if (const json::Value* removed = root.find("removed_ids")) {
        if (!removed->is_array() || removed->size() > kMaxSnapshotEntities) return false;
        result.removed_ids.reserve(removed->size());
        for (const auto& item : removed->as_array()) {
            if (!item.is_number() || !std::isfinite(item.as_number())) return false;
            const double n = item.as_number();
            if (std::floor(n) != n || n < 0.0 || n > 4294967295.0) return false;
            result.removed_ids.push_back(static_cast<uint32_t>(n));
        }
    }

    if (!snapshot_parse::validate_delta_semantics(result, false)) return false;
    out_delta = std::move(result);
    return true;
}
WorldDelta WorldDelta::capture_delta(const WorldSnapshot& baseline, const WorldSnapshot& current) {
    WorldDelta delta;
    delta.schema_version = current.schema_version;
    delta.room_settings = current.room_settings;
    delta.base_tick = baseline.tick;
    delta.tick = current.tick;
    delta.room_name = current.room_name;

    std::unordered_map<uint32_t, const EntitySnapshot*> baseline_by_id;
    baseline_by_id.reserve(baseline.entities.size());
    for (const auto& e : baseline.entities) {
        baseline_by_id[e.id] = &e;
    }

    std::unordered_set<uint32_t> current_ids;
    current_ids.reserve(current.entities.size());
    for (const auto& e : current.entities) {
        current_ids.insert(e.id);
        auto it = baseline_by_id.find(e.id);
        if (it == baseline_by_id.end()) {
            // New entity: carry every present component plus service so a
            // sparse decode reconstructs it completely.
            uint16_t mask = kEntityFieldService;
            if (e.has_parent) mask |= kEntityFieldParent;
            if (e.has_name) mask |= kEntityFieldName;
            if (e.has_transform) mask |= kEntityFieldTransform;
            if (e.has_mesh) mask |= kEntityFieldMesh;
            if (e.has_collider) mask |= kEntityFieldCollider;
            if (e.has_avatar) mask |= kEntityFieldAvatar;
            if (e.has_appearance) mask |= kEntityFieldAppearance;
            if (e.has_animator) mask |= kEntityFieldAnimator;
            if (e.has_script) mask |= kEntityFieldScript;
            if (e.has_space) mask |= kEntityFieldSpace;
            if (e.has_ugc_owner) mask |= kEntityFieldUgcOwner;
            if (e.has_sun) mask |= kEntityFieldSun;
            if (e.has_post) mask |= kEntityFieldPost;
            if (e.has_light) mask |= kEntityFieldLight;
            if (e.has_class) mask |= kEntityFieldClass;
            delta.entities.push_back(e);
            delta.changed_fields.push_back(mask);
        } else {
            const uint16_t mask = snapshot_write::entity_changed_fields(*it->second, e);
            if (mask != 0) {
                delta.entities.push_back(e);
                delta.changed_fields.push_back(mask);
            }
        }
    }

    for (const auto& e : baseline.entities) {
        if (current_ids.find(e.id) == current_ids.end()) {
            delta.removed_ids.push_back(e.id);
        }
    }

    return delta;
}

void WorldDelta::apply_to_snapshot(WorldSnapshot& snapshot) const {
    std::unordered_map<uint32_t, size_t> index_by_id;
    index_by_id.reserve(snapshot.entities.size());
    for (size_t i = 0; i < snapshot.entities.size(); ++i) {
        index_by_id[snapshot.entities[i].id] = i;
    }

    const bool partial = !changed_fields.empty() && changed_fields.size() == entities.size();
    for (size_t i = 0; i < entities.size(); ++i) {
        const auto& update = entities[i];
        auto it = index_by_id.find(update.id);
        if (it == index_by_id.end()) {
            index_by_id[update.id] = snapshot.entities.size();
            snapshot.entities.push_back(update);
            continue;
        }
        EntitySnapshot& dst = snapshot.entities[it->second];
        if (!partial) {
            dst = update;
            continue;
        }
        const uint16_t mask = changed_fields[i];
        if (mask & kEntityFieldService) dst.service = update.service;
        if (mask & kEntityFieldParent) { dst.has_parent = update.has_parent; dst.parent_id = update.parent_id; }
        if (mask & kEntityFieldName) { dst.has_name = update.has_name; dst.name = update.name; }
        if (mask & kEntityFieldTransform) { dst.has_transform = update.has_transform; dst.transform = update.transform; }
        if (mask & kEntityFieldMesh) { dst.has_mesh = update.has_mesh; dst.mesh = update.mesh; }
        if (mask & kEntityFieldCollider) { dst.has_collider = update.has_collider; dst.collider = update.collider; }
        if (mask & kEntityFieldAvatar) { dst.has_avatar = update.has_avatar; dst.avatar = update.avatar; }
        if (mask & kEntityFieldAppearance) { dst.has_appearance = update.has_appearance; dst.appearance = update.appearance; }
        if (mask & kEntityFieldAnimator) { dst.has_animator = update.has_animator; dst.animator = update.animator; }
        if (mask & kEntityFieldScript) { dst.has_script = update.has_script; dst.script = update.script; }
        if (mask & kEntityFieldSpace) { dst.has_space = update.has_space; dst.space = update.space; }
        if (mask & kEntityFieldUgcOwner) { dst.has_ugc_owner = update.has_ugc_owner; dst.ugc_owner = update.ugc_owner; }
        if (mask & kEntityFieldSun) { dst.has_sun = update.has_sun; dst.sun = update.sun; }
        if (mask & kEntityFieldPost) { dst.has_post = update.has_post; dst.post = update.post; }
        if (mask & kEntityFieldLight) { dst.has_light = update.has_light; dst.light = update.light; }
        if (mask & kEntityFieldClass) { dst.has_class = update.has_class; dst.class_tag = update.class_tag; }
    }

    if (!removed_ids.empty()) {
        std::unordered_set<uint32_t> removed(removed_ids.begin(), removed_ids.end());
        snapshot.entities.erase(
            std::remove_if(snapshot.entities.begin(), snapshot.entities.end(),
                [&](const EntitySnapshot& e) { return removed.find(e.id) != removed.end(); }),
            snapshot.entities.end()
        );
    }

    snapshot.schema_version = schema_version;
    snapshot.room_settings = room_settings;
    snapshot.tick = tick;
    if (!room_name.empty()) {
        snapshot.room_name = room_name;
    }
}

bool WorldSnapshot::save_to_file(const std::string& filepath) const {
    std::string tmp_path = filepath + ".tmp";
    {
        std::ofstream file(tmp_path, std::ios::trunc);
        if (!file.is_open()) {
            std::cerr << "[WorldSnapshot] Failed to open file for writing: " << tmp_path << "\n";
            return false;
        }
        file << to_json();
        file.flush();
        if (!file.good()) {
            std::cerr << "[WorldSnapshot] Failed while writing snapshot file: " << tmp_path << "\n";
            return false;
        }
    }

    // Atomic-ish swap: move the fully written temp file over the target.
    std::error_code ec;
    std::filesystem::rename(tmp_path, filepath, ec);
    if (ec) {
        std::filesystem::remove(filepath, ec);
        ec.clear();
        std::filesystem::rename(tmp_path, filepath, ec);
        if (ec) {
            std::cerr << "[WorldSnapshot] Failed to replace snapshot file: " << filepath
                      << " (" << ec.message() << ")\n";
            return false;
        }
    }
    return true;
}

bool WorldSnapshot::load_from_file(const std::string& filepath, WorldSnapshot& out_snapshot) {
    std::string content;
    std::string error;
    if (!crumblt::io::read_file(filepath, content, &error, kMaxSnapshotBytes)) {
        return false;
    }
    return from_json(content, out_snapshot);
}

WorldSnapshot WorldSnapshot::create_default() {
    WorldSnapshot snap;
    snap.tick = 0;
    snap.room_name = "Room-Alpha-Authoritative";

    // Single large baseplate: 100 x 100 footprint, 1 unit thick, top surface at y = 0.
    EntitySnapshot base;
    base.id = 0;
    base.has_name = true;
    base.name = Name("Baseplate");
    base.has_transform = true;
    base.transform = Transform(
        math::Vec3(0.0f, -0.5f, 0.0f),
        math::Quat::identity(),
        math::Vec3(100.0f, 1.0f, 100.0f));
    base.has_mesh = true;
    base.mesh = Mesh("models/primitive_cube.obj", "materials/default.mat");
    base.mesh.tint_color = math::Vec3(80.0f / 255.0f, 80.0f / 255.0f, 80.0f / 255.0f);
    base.has_collider = true;
    base.collider = BoxCollider();
    snap.entities.push_back(base);

    // Space rules live on the Workspace service (room_settings), not on the
    // Baseplate entity; keep the legacy default values for starter rooms.
    snap.room_settings.space_id = "space_alpha";
    snap.room_settings.name = "Main Plaza World";

    return snap;
}

void migrate_legacy_space(WorldSnapshot& snapshot) {
    bool migrated = false;
    for (auto& e : snapshot.entities) {
        if (!e.has_space) continue;
        if (!migrated) {
            snapshot.room_settings.space_id = e.space.space_id;
            snapshot.room_settings.name = e.space.name;
            snapshot.room_settings.gravity = e.space.gravity;
            snapshot.room_settings.bounds_min = e.space.bounds_min;
            snapshot.room_settings.bounds_max = e.space.bounds_max;
            snapshot.room_settings.max_occupants = e.space.max_occupants;
            migrated = true;
        }
        e.has_space = false;
        e.space = Space{};
    }
}

void WorldSnapshot::print_summary() const {
    std::cout << "\n=======================================================\n";
    std::cout << " ECS REGISTRY SNAPSHOT: Room '" << room_name << "' @ Tick " << tick << "\n";
    std::cout << " Total Entities: " << entities.size() << "\n";
    std::cout << "-------------------------------------------------------\n";
    for (const auto& e : entities) {
        std::cout << " Entity [" << e.id << "]:\n";
        if (e.has_name) {
            std::cout << "   - Name: '" << e.name.value << "'\n";
        }
        if (e.has_transform) {
            std::cout << "   - Transform: Pos(" << e.transform.position.x << ", " << e.transform.position.y << ", " << e.transform.position.z
                      << ") Rot(" << e.transform.rotation.x << ", " << e.transform.rotation.y << ", " << e.transform.rotation.z << ", " << e.transform.rotation.w
                      << ") Scale(" << e.transform.scale.x << ", " << e.transform.scale.y << ", " << e.transform.scale.z << ")\n";
        }
        if (e.has_mesh) {
            std::cout << "   - Mesh: Asset='" << e.mesh.mesh_asset << "', Material='" << e.mesh.material_id
                      << "', Visible=" << (e.mesh.is_visible ? "true" : "false")
                      << ", Tint=(" << e.mesh.tint_color.x << ", " << e.mesh.tint_color.y << ", " << e.mesh.tint_color.z << ")\n";
        }
        if (e.has_avatar) {
            std::cout << "   - Avatar: UserID='" << e.avatar.user_id << "', Name='" << e.avatar.username
                      << "', PeerID=" << e.avatar.peer_id << ", EyeHeight=" << e.avatar.eye_height << "\n";
        }
        if (e.has_script) {
            std::cout << "   - Script: Module='" << e.script.module_path << "', Context='" << e.script.script_context << "', FuelLimit=" << e.script.fuel_limit
                      << ", Active=" << (e.script.is_active ? "true" : "false") << "\n";
        }
        if (e.has_space) {
            std::cout << "   - Space: ID='" << e.space.space_id << "', Name='" << e.space.name
                      << "', Occupants=" << e.space.max_occupants << "\n";
        }
    }
    std::cout << "=======================================================\n\n";
}


namespace {
WorldSnapshot filter_snapshot_impl(const WorldSnapshot& src, const std::string& recipient_user_id,
                                   const std::optional<math::Vec3>& recipient_pos, float interest_radius,
                                   const std::unordered_set<uint32_t>* prev_kept) {
    WorldSnapshot out;
    out.schema_version = src.schema_version;
    out.room_settings = src.room_settings;
    out.tick = src.tick;
    out.room_name = src.room_name;
    out.entities.reserve(src.entities.size());
    // Parent closure: a replicated child whose parent is not replicated cannot
    // be placed on the client tree; drop the whole subtree root (children
    // pointing at a dropped parent) rather than orphaning them as roots.
    std::unordered_set<uint32_t> kept;
    kept.reserve(src.entities.size());
    for (const auto& e : src.entities) {
        std::string owner = e.has_avatar ? e.avatar.user_id : std::string{};
        if (owner.empty() && e.service.rfind("PlayerStorage[", 0) == 0) {
            const size_t b = e.service.find('[');
            const size_t epos = e.service.rfind(']');
            if (b != std::string::npos && epos != std::string::npos && epos > b + 1)
                owner = e.service.substr(b + 1, epos - b - 1);
        }
        if (!is_replicated_entity(e.service, recipient_user_id, owner)) continue;
        // Interest: Workspace + transform only; own avatar always kept.
        if (recipient_pos && interest_radius > 0.0f && e.service == "Workspace" && e.has_transform) {
            const bool own_avatar = e.has_avatar && !recipient_user_id.empty() && e.avatar.user_id == recipient_user_id;
            if (!own_avatar) {
                const float r = (prev_kept && prev_kept->count(e.id)) ? interest_radius * 1.25f : interest_radius;
                const math::Vec3 d = e.transform.position - *recipient_pos;
                if (d.dot(d) > r * r) continue;
            }
        }
        if (e.has_parent && kept.find(e.parent_id) == kept.end()) continue; // parent not replicated -> subtree dropped
        kept.insert(e.id);
        out.entities.push_back(e);
    }
    return out;
}
} // namespace

WorldSnapshot filter_snapshot_for_recipient(const WorldSnapshot& src, const std::string& recipient_user_id) {
    return filter_snapshot_impl(src, recipient_user_id, std::nullopt, 0.0f, nullptr);
}

WorldSnapshot filter_snapshot_for_recipient_interest(const WorldSnapshot& src,
                                                     const std::string& recipient_user_id,
                                                     const std::optional<math::Vec3>& recipient_pos,
                                                     float interest_radius,
                                                     const std::unordered_set<uint32_t>* prev_kept) {
    return filter_snapshot_impl(src, recipient_user_id, recipient_pos, interest_radius, prev_kept);
}

} // namespace crumblt::ecs
