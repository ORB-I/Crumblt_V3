#include "crumblt/core/ecs/snapshot.hpp"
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

bool valid_utf8_no_nul(const std::string& s) {
    for (size_t i = 0; i < s.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c == 0) return false;
        if (c < 0x80) continue;
        size_t extra = 0;
        if ((c & 0xE0) == 0xC0) {
            if (c < 0xC2) return false;
            extra = 1;
        } else if ((c & 0xF0) == 0xE0) {
            extra = 2;
        } else if ((c & 0xF8) == 0xF0) {
            if (c > 0xF4) return false;
            extra = 3;
        } else {
            return false;
        }
        if (i + extra >= s.size()) return false;
        for (size_t j = 1; j <= extra; ++j) {
            const unsigned char cc = static_cast<unsigned char>(s[i + j]);
            if ((cc & 0xC0) != 0x80) return false;
        }
        i += extra;
    }
    return true;
}

bool read_string(const json::Value& obj, const char* key, std::string& out,
                 size_t max_bytes, bool required) {
    const json::Value* v = obj.find(key);
    if (!v) return !required;
    if (!v->is_string()) return false;
    const std::string& s = v->as_string();
    if (s.size() > max_bytes || !valid_utf8_no_nul(s)) return false;
    out = s;
    return true;
}

bool read_bool(const json::Value& obj, const char* key, bool& out, bool& present) {
    const json::Value* v = obj.find(key);
    present = false;
    if (!v) return true;
    if (!v->is_bool()) return false;
    out = v->as_bool();
    present = true;
    return true;
}

bool read_number(const json::Value& obj, const char* key, double& out) {
    const json::Value* v = obj.find(key);
    if (!v) return true;
    if (!v->is_number() || !std::isfinite(v->as_number()) ||
        std::fabs(v->as_number()) > kMaxNumericValue) {
        return false;
    }
    out = v->as_number();
    return true;
}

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

bool read_int64(const json::Value& obj, const char* key, int64_t& out) {
    const json::Value* v = obj.find(key);
    if (!v) return true;
    if (!v->is_number() || !std::isfinite(v->as_number())) return false;
    const double n = v->as_number();
    if (std::floor(n) != n || std::fabs(n) > kMaxExactUint) return false;
    out = static_cast<int64_t>(n);
    return true;
}

bool read_float_array(const json::Value& obj, const char* key, size_t expected,
                      float* out) {
    const json::Value* v = obj.find(key);
    if (!v) return true;
    if (!v->is_array() || v->size() != expected) return false;
    const auto& arr = v->as_array();
    for (size_t i = 0; i < expected; ++i) {
        if (!arr[i].is_number() || !std::isfinite(arr[i].as_number()) ||
            std::fabs(arr[i].as_number()) > kMaxNumericValue) {
            return false;
        }
        if (!std::isfinite(static_cast<float>(arr[i].as_number()))) return false;
        out[i] = static_cast<float>(arr[i].as_number());
    }
    return true;
}

bool parse_snapshot_value(const json::Value& root, WorldSnapshot& result) {
    if (!root.is_object()) return false;
    const json::Value* type = root.find("type");
    if (type) {
        if (!type->is_string() || type->as_string() != "snapshot") return false;
    }
    if (!read_uint(root, "tick", kMaxExactUint, result.tick, false)) return false;
    if (!read_string(root, "room_name", result.room_name, kMaxStringBytes, false)) return false;

    const json::Value* entities = root.find("entities");
    if (!entities || !entities->is_array()) return false;
    if (entities->size() > kMaxSnapshotEntities) return false;

    std::unordered_set<uint32_t> seen_ids;
    seen_ids.reserve(entities->size());
    result.entities.clear();
    result.entities.reserve(entities->size());
    for (size_t i = 0; i < entities->size(); ++i) {
        const json::Value& ent = entities->as_array()[i];
        if (!ent.is_object()) return false;
        EntitySnapshot e;
        uint64_t id = 0;
        if (!read_uint(ent, "id", static_cast<double>(std::numeric_limits<uint32_t>::max()),
                       id, true)) {
            return false;
        }
        e.id = static_cast<uint32_t>(id);
        if (!seen_ids.insert(e.id).second) return false;

        if (ent.find("entity_name")) {
            if (!read_string(ent, "entity_name", e.name.value, kMaxStringBytes, true)) return false;
            e.has_name = true;
        }

        if (const json::Value* tf = ent.find("transform")) {
            if (!tf->is_object()) return false;
            e.has_transform = true;
            if (!read_float_array(*tf, "position", 3, &e.transform.position.x) ||
                !read_float_array(*tf, "rotation", 4, &e.transform.rotation.x) ||
                !read_float_array(*tf, "scale", 3, &e.transform.scale.x)) {
                return false;
            }
        }

        if (const json::Value* mesh = ent.find("mesh")) {
            if (!mesh->is_object()) return false;
            e.has_mesh = true;
            if (!read_string(*mesh, "asset", e.mesh.mesh_asset, kMaxAssetBytes, false) ||
                !read_string(*mesh, "material", e.mesh.material_id, kMaxAssetBytes, false) ||
                !read_float_array(*mesh, "tint", 3, &e.mesh.tint_color.x)) {
                return false;
            }
            bool present = false;
            if (!read_bool(*mesh, "visible", e.mesh.is_visible, present)) return false;
            if (!read_bool(*mesh, "cast_shadows", e.mesh.cast_shadows, present)) return false;
        }

        if (const json::Value* collider = ent.find("collider")) {
            if (!collider->is_object()) return false;
            e.has_collider = true;
            if (!read_float_array(*collider, "center", 3, &e.collider.center.x) ||
                !read_float_array(*collider, "half_extents", 3, &e.collider.half_extents.x)) {
                return false;
            }
            bool present = false;
            if (!read_bool(*collider, "static", e.collider.is_static, present)) return false;
        }

        if (const json::Value* avatar = ent.find("avatar")) {
            if (!avatar->is_object()) return false;
            e.has_avatar = true;
            if (!read_string(*avatar, "user_id", e.avatar.user_id, 128, false) ||
                !read_string(*avatar, "username", e.avatar.username, 64, false)) {
                return false;
            }
            uint64_t peer_id = e.avatar.peer_id;
            if (!read_uint(*avatar, "peer_id", static_cast<double>(std::numeric_limits<uint32_t>::max()),
                           peer_id, false)) {
                return false;
            }
            e.avatar.peer_id = static_cast<uint32_t>(peer_id);
            double eye_height = e.avatar.eye_height;
            if (!read_number(*avatar, "eye_height", eye_height)) return false;
            e.avatar.eye_height = static_cast<float>(eye_height);
            bool present = false;
            if (!read_bool(*avatar, "is_grounded", e.avatar.is_grounded, present)) return false;
            if (!read_int64(*avatar, "last_input_sent_ms", e.avatar.last_input_sent_ms)) return false;
            uint64_t seq = e.avatar.last_input_seq;
            if (!read_uint(*avatar, "last_input_seq", kMaxExactUint, seq, false)) return false;
            e.avatar.last_input_seq = seq;
        }

        if (const json::Value* script = ent.find("script")) {
            if (!script->is_object()) return false;
            e.has_script = true;
            if (!read_string(*script, "module_path", e.script.module_path, kMaxStringBytes, false) ||
                !read_string(*script, "script_source", e.script.script_source,
                             kMaxScriptSourceBytes, false)) {
                return false;
            }
            uint64_t fuel = e.script.fuel_limit;
            if (!read_uint(*script, "fuel_limit", kMaxExactUint, fuel, false)) return false;
            e.script.fuel_limit = fuel;
            bool present = false;
            if (!read_bool(*script, "is_active", e.script.is_active, present)) return false;
            uint64_t interval = e.script.tick_interval;
            if (!read_uint(*script, "tick_interval", 4294967295.0, interval, false)) return false;
            e.script.tick_interval = static_cast<uint32_t>(interval);
        }

        if (const json::Value* space = ent.find("space")) {
            if (!space->is_object()) return false;
            e.has_space = true;
            if (!read_string(*space, "space_id", e.space.space_id, kMaxStringBytes, false) ||
                !read_string(*space, "name", e.space.name, kMaxStringBytes, false) ||
                !read_float_array(*space, "gravity", 3, &e.space.gravity.x) ||
                !read_float_array(*space, "bounds_min", 3, &e.space.bounds_min.x) ||
                !read_float_array(*space, "bounds_max", 3, &e.space.bounds_max.x)) {
                return false;
            }
            uint64_t occupants = e.space.max_occupants;
            if (!read_uint(*space, "max_occupants", 100000.0, occupants, false)) return false;
            e.space.max_occupants = static_cast<uint32_t>(occupants);
        }

        if (const json::Value* owner = ent.find("ugc_owner")) {
            if (!owner->is_object()) return false;
            e.has_ugc_owner = true;
            if (!read_string(*owner, "script_id", e.ugc_owner.script_id, kMaxAssetBytes, false)) {
                return false;
            }
            uint64_t generation = e.ugc_owner.instance_generation;
            if (!read_uint(*owner, "instance_generation", kMaxExactUint, generation, false)) {
                return false;
            }
            e.ugc_owner.instance_generation = generation;
            uint64_t owner_id = e.ugc_owner.owner_entity_id;
            if (!read_uint(*owner, "owner_entity_id", static_cast<double>(std::numeric_limits<uint32_t>::max()),
                           owner_id, false)) {
                return false;
            }
            e.ugc_owner.owner_entity_id = static_cast<uint32_t>(owner_id);
        }

        result.entities.push_back(std::move(e));
    }
    return true;
}
} // namespace

static bool vec3_equal(const math::Vec3& a, const math::Vec3& b) {
    return a.x == b.x && a.y == b.y && a.z == b.z;
}

static bool quat_equal(const math::Quat& a, const math::Quat& b) {
    return a.x == b.x && a.y == b.y && a.z == b.z && a.w == b.w;
}

static std::string json_escape(const std::string& in) {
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

static bool entity_snapshot_equal(const EntitySnapshot& a, const EntitySnapshot& b) {
    if (a.id != b.id || a.has_name != b.has_name ||
        a.has_transform != b.has_transform || a.has_mesh != b.has_mesh ||
        a.has_collider != b.has_collider || a.has_avatar != b.has_avatar ||
        a.has_script != b.has_script || a.has_space != b.has_space ||
        a.has_ugc_owner != b.has_ugc_owner) {
        return false;
    }
    if (a.has_name && a.name.value != b.name.value) {
        return false;
    }
    if (a.has_transform) {
        if (!vec3_equal(a.transform.position, b.transform.position) ||
            !quat_equal(a.transform.rotation, b.transform.rotation) ||
            !vec3_equal(a.transform.scale, b.transform.scale)) {
            return false;
        }
    }
    if (a.has_mesh) {
        if (a.mesh.mesh_asset != b.mesh.mesh_asset || a.mesh.material_id != b.mesh.material_id ||
            !vec3_equal(a.mesh.tint_color, b.mesh.tint_color) ||
            a.mesh.is_visible != b.mesh.is_visible || a.mesh.cast_shadows != b.mesh.cast_shadows) {
            return false;
        }
    }
    if (a.has_collider) {
        if (!vec3_equal(a.collider.center, b.collider.center) ||
            !vec3_equal(a.collider.half_extents, b.collider.half_extents) ||
            a.collider.is_static != b.collider.is_static) {
            return false;
        }
    }
    if (a.has_avatar) {
        if (a.avatar.user_id != b.avatar.user_id || a.avatar.username != b.avatar.username ||
            a.avatar.peer_id != b.avatar.peer_id || a.avatar.eye_height != b.avatar.eye_height ||
            a.avatar.is_grounded != b.avatar.is_grounded ||
            a.avatar.last_input_sent_ms != b.avatar.last_input_sent_ms ||
            a.avatar.last_input_seq != b.avatar.last_input_seq) {
            return false;
        }
    }
    if (a.has_script) {
        if (a.script.module_path != b.script.module_path || a.script.script_source != b.script.script_source ||
            a.script.fuel_limit != b.script.fuel_limit || a.script.is_active != b.script.is_active ||
            a.script.tick_interval != b.script.tick_interval) {
            return false;
        }
    }
    if (a.has_space) {
        if (a.space.space_id != b.space.space_id || a.space.name != b.space.name ||
            !vec3_equal(a.space.gravity, b.space.gravity) ||
            !vec3_equal(a.space.bounds_min, b.space.bounds_min) ||
            !vec3_equal(a.space.bounds_max, b.space.bounds_max) ||
            a.space.max_occupants != b.space.max_occupants) {
            return false;
        }
    }
    if (a.has_ugc_owner) {
        if (a.ugc_owner.script_id != b.ugc_owner.script_id ||
            a.ugc_owner.instance_generation != b.ugc_owner.instance_generation ||
            a.ugc_owner.owner_entity_id != b.ugc_owner.owner_entity_id) {
            return false;
        }
    }
    return true;
}

static void append_entity_json(std::ostringstream& ss, const EntitySnapshot& e) {
    ss << "    {\n";
    ss << "      \"id\": " << e.id;

    if (e.has_name) {
        ss << ",\n      \"entity_name\": \"" << json_escape(e.name.value) << "\"";
    }

    if (e.has_transform) {
        ss << ",\n      \"transform\": {\n";
        ss << "        \"position\": [" << e.transform.position.x << ", " << e.transform.position.y << ", " << e.transform.position.z << "],\n";
        ss << "        \"rotation\": [" << e.transform.rotation.x << ", " << e.transform.rotation.y << ", " << e.transform.rotation.z << ", " << e.transform.rotation.w << "],\n";
        ss << "        \"scale\": [" << e.transform.scale.x << ", " << e.transform.scale.y << ", " << e.transform.scale.z << "]\n";
        ss << "      }";
    }

    if (e.has_mesh) {
        ss << ",\n      \"mesh\": {\n";
        ss << "        \"asset\": \"" << json_escape(e.mesh.mesh_asset) << "\",\n";
        ss << "        \"material\": \"" << json_escape(e.mesh.material_id) << "\",\n";
        ss << "        \"tint\": [" << e.mesh.tint_color.x << ", " << e.mesh.tint_color.y << ", " << e.mesh.tint_color.z << "],\n";
        ss << "        \"visible\": " << (e.mesh.is_visible ? "true" : "false") << ",\n";
        ss << "        \"cast_shadows\": " << (e.mesh.cast_shadows ? "true" : "false") << "\n";
        ss << "      }";
    }

    if (e.has_collider) {
        ss << ",\n      \"collider\": {\n";
        ss << "        \"center\": [" << e.collider.center.x << ", " << e.collider.center.y << ", " << e.collider.center.z << "],\n";
        ss << "        \"half_extents\": [" << e.collider.half_extents.x << ", " << e.collider.half_extents.y << ", " << e.collider.half_extents.z << "],\n";
        ss << "        \"static\": " << (e.collider.is_static ? "true" : "false") << "\n";
        ss << "      }";
    }

    if (e.has_avatar) {
        ss << ",\n      \"avatar\": {\n";
        ss << "        \"user_id\": \"" << json_escape(e.avatar.user_id) << "\",\n";
        ss << "        \"username\": \"" << json_escape(e.avatar.username) << "\",\n";
        ss << "        \"peer_id\": " << e.avatar.peer_id << ",\n";
        ss << "        \"eye_height\": " << e.avatar.eye_height << ",\n";
        ss << "        \"is_grounded\": " << (e.avatar.is_grounded ? "true" : "false") << ",\n";
        ss << "        \"last_input_sent_ms\": " << e.avatar.last_input_sent_ms << ",\n";
        ss << "        \"last_input_seq\": " << e.avatar.last_input_seq << "\n";
        ss << "      }";
    }

    if (e.has_script) {
        ss << ",\n      \"script\": {\n";
        ss << "        \"module_path\": \"" << json_escape(e.script.module_path) << "\",\n";
        ss << "        \"script_source\": \"" << json_escape(e.script.script_source) << "\",\n";
        ss << "        \"fuel_limit\": " << e.script.fuel_limit << ",\n";
        ss << "        \"is_active\": " << (e.script.is_active ? "true" : "false") << ",\n";
        ss << "        \"tick_interval\": " << e.script.tick_interval << "\n";
        ss << "      }";
    }

    if (e.has_space) {
        ss << ",\n      \"space\": {\n";
        ss << "        \"space_id\": \"" << json_escape(e.space.space_id) << "\",\n";
        ss << "        \"name\": \"" << json_escape(e.space.name) << "\",\n";
        ss << "        \"gravity\": [" << e.space.gravity.x << ", " << e.space.gravity.y << ", " << e.space.gravity.z << "],\n";
        ss << "        \"bounds_min\": [" << e.space.bounds_min.x << ", " << e.space.bounds_min.y << ", " << e.space.bounds_min.z << "],\n";
        ss << "        \"bounds_max\": [" << e.space.bounds_max.x << ", " << e.space.bounds_max.y << ", " << e.space.bounds_max.z << "],\n";
        ss << "        \"max_occupants\": " << e.space.max_occupants << "\n";
        ss << "      }";
    }

    if (e.has_ugc_owner) {
        ss << ",\n      \"ugc_owner\": {\n";
        ss << "        \"script_id\": \"" << json_escape(e.ugc_owner.script_id) << "\",\n";
        ss << "        \"instance_generation\": " << e.ugc_owner.instance_generation << ",\n";
        ss << "        \"owner_entity_id\": " << e.ugc_owner.owner_entity_id << "\n";
        ss << "      }";
    }

    ss << "\n    }";
}

std::string WorldSnapshot::to_json() const {
    std::ostringstream ss;
    ss << "{\n";
    ss << "  \"type\": \"snapshot\",\n";
    ss << "  \"tick\": " << tick << ",\n";
    ss << "  \"room_name\": \"" << json_escape(room_name) << "\",\n";
    ss << "  \"entities\": [\n";

    for (size_t i = 0; i < entities.size(); ++i) {
        append_entity_json(ss, entities[i]);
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
    if (!parse_snapshot_value(root, result)) return false;
    out_snapshot = std::move(result);
    return true;
}
WorldSnapshot WorldSnapshot::capture(const entt::registry& registry, uint64_t tick, const std::string& room_name) {
    WorldSnapshot snap;
    snap.tick = tick;
    snap.room_name = room_name;

    // Iterate all entities with a Transform component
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

        if (auto* script = registry.try_get<Script>(entity)) {
            e_snap.has_script = true;
            e_snap.script = *script;
        }

        if (auto* space = registry.try_get<Space>(entity)) {
            e_snap.has_space = true;
            e_snap.space = *space;
        }

        if (auto* owner = registry.try_get<UgcOwner>(entity)) {
            e_snap.has_ugc_owner = true;
            e_snap.ugc_owner = *owner;
        }

        snap.entities.push_back(e_snap);
    }

    return snap;
}

void WorldSnapshot::apply_to(entt::registry& registry) const {
    using entity_traits = entt::entt_traits<entt::entity>;
    std::unordered_set<uint32_t> present_ids;
    present_ids.reserve(entities.size());
    for (const auto& e_snap : entities) {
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
    for (auto entity : stale) {
        if (registry.valid(entity)) {
            registry.destroy(entity);
        }
    }

    for (const auto& e_snap : entities) {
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
        if (e_snap.has_script) {
            registry.emplace_or_replace<Script>(entity, e_snap.script);
        } else {
            registry.remove<Script>(entity);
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
    }
}

std::string WorldDelta::to_json() const {
    std::ostringstream ss;
    ss << "{\n";
    ss << "  \"is_delta\": true,\n";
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
        append_entity_json(ss, entities[i]);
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
    if (!parse_snapshot_value(root, base_parse)) return false;
    result.tick = base_parse.tick;
    result.room_name = base_parse.room_name;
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

    out_delta = std::move(result);
    return true;
}
WorldDelta WorldDelta::capture_delta(const WorldSnapshot& baseline, const WorldSnapshot& current) {
    WorldDelta delta;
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
        if (it == baseline_by_id.end() || !entity_snapshot_equal(*it->second, e)) {
            delta.entities.push_back(e);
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

    for (const auto& update : entities) {
        auto it = index_by_id.find(update.id);
        if (it == index_by_id.end()) {
            index_by_id[update.id] = snapshot.entities.size();
            snapshot.entities.push_back(update);
        } else {
            snapshot.entities[it->second] = update;
        }
    }

    if (!removed_ids.empty()) {
        std::unordered_set<uint32_t> removed(removed_ids.begin(), removed_ids.end());
        snapshot.entities.erase(
            std::remove_if(snapshot.entities.begin(), snapshot.entities.end(),
                [&](const EntitySnapshot& e) { return removed.find(e.id) != removed.end(); }),
            snapshot.entities.end()
        );
    }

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
    base.has_space = true;
    base.space = Space("space_alpha", "Main Plaza World");
    snap.entities.push_back(base);

    return snap;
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
            std::cout << "   - Script: Module='" << e.script.module_path << "', FuelLimit=" << e.script.fuel_limit
                      << ", Active=" << (e.script.is_active ? "true" : "false") << "\n";
        }
        if (e.has_space) {
            std::cout << "   - Space: ID='" << e.space.space_id << "', Name='" << e.space.name
                      << "', Occupants=" << e.space.max_occupants << "\n";
        }
    }
    std::cout << "=======================================================\n\n";
}

} // namespace crumblt::ecs
