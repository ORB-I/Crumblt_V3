#include "crumblt/core/room_schema.hpp"
#include "crumblt/core/json.hpp"
#include "crumblt/core/ecs/snapshot.hpp"
#include "crumblt/core/gui.hpp"

#include <cmath>
#include <cstdint>
#include <limits>
#include <set>
#include <sstream>

namespace crumblt::room {

namespace {

using json::Value;

constexpr size_t kMaxRoomJsonBytes = 16u * 1024u * 1024u;
constexpr size_t kMaxEntities = 10000;
constexpr size_t kMaxScriptSourceBytes = 512u * 1024u;
constexpr double kMaxExactUint = 9007199254740992.0;
constexpr double kMaxUint32 = 4294967295.0;

bool fail(std::string& error, const std::string& path, const std::string& message) {
    error = path + ": " + message;
    return false;
}

bool string_value_valid(const std::string& s, size_t max_bytes, bool allow_whitespace_controls) {
    if (s.size() > max_bytes) return false;
    for (unsigned char c : s) {
        if (c == 0) return false;
        if (allow_whitespace_controls && (c == '\n' || c == '\r' || c == '\t')) continue;
        if (c < 0x20 || c == 0x7f) return false;
    }
    return true;
}

bool expect_string(const Value& object, const char* key, const std::string& path,
                   std::string& error, size_t max_bytes = 512,
                   bool allow_whitespace_controls = false) {
    const Value* value = object.find(key);
    if (!value) return true;
    if (!value->is_string()) return fail(error, path + "." + key, "expected string");
    if (!string_value_valid(value->as_string(), max_bytes, allow_whitespace_controls)) {
        return fail(error, path + "." + key, "string is too long or contains invalid characters");
    }
    return true;
}

bool expect_bool(const Value& object, const char* key, const std::string& path,
                 std::string& error) {
    const Value* value = object.find(key);
    if (!value) return true;
    if (!value->is_bool()) return fail(error, path + "." + key, "expected boolean");
    return true;
}

bool expect_number(const Value& object, const char* key, const std::string& path,
                   std::string& error, bool integer = false, bool non_negative = false,
                   double max_value = 1e30) {
    const Value* value = object.find(key);
    if (!value) return true;
    if (!value->is_number()) return fail(error, path + "." + key, "expected number");
    const double number = value->as_number();
    if (!std::isfinite(number)) return fail(error, path + "." + key, "expected finite number");
    if (integer && std::floor(number) != number) {
        return fail(error, path + "." + key, "expected integer");
    }
    if (non_negative && number < 0.0) {
        return fail(error, path + "." + key, "expected non-negative number");
    }
    if (number > max_value || number < -max_value) {
        return fail(error, path + "." + key, "number is out of range");
    }
    return true;
}

bool expect_number_array(const Value& object, const char* key, size_t expected_size,
                         const std::string& path, std::string& error) {
    const Value* value = object.find(key);
    if (!value) return true;
    if (!value->is_array()) return fail(error, path + "." + key, "expected array");
    if (value->size() != expected_size) {
        return fail(error, path + "." + key,
                    "expected " + std::to_string(expected_size) + " numbers");
    }
    for (size_t i = 0; i < value->size(); ++i) {
        const Value& item = value->as_array()[i];
        if (!item.is_number() || !std::isfinite(item.as_number())) {
            return fail(error, path + "." + key + "[" + std::to_string(i) + "]",
                        "expected finite number");
        }
        if (std::fabs(item.as_number()) > 1e30) {
            return fail(error, path + "." + key + "[" + std::to_string(i) + "]",
                        "number is out of range");
        }
    }
    return true;
}

bool validate_transform(const Value& entity, const std::string& path, std::string& error) {
    const Value* transform = entity.find("transform");
    if (!transform) return true;
    const std::string base = path + ".transform";
    if (!transform->is_object()) return fail(error, base, "expected object");
    return expect_number_array(*transform, "position", 3, base, error) &&
           expect_number_array(*transform, "rotation", 4, base, error) &&
           expect_number_array(*transform, "scale", 3, base, error);
}

bool is_known_service(const std::string& s) {
    return crumblt::ecs::is_known_service_name(s);
}

bool validate_entity(const Value& entity, size_t index, std::string& error,
                     std::set<uint32_t>& seen_ids, bool& has_space, uint32_t& max_occupants) {
    const std::string path = "entities[" + std::to_string(index) + "]";
    if (!entity.is_object()) return fail(error, path, "expected object");

    const Value* id = entity.find("id");
    if (!id) return fail(error, path + ".id", "missing required field");
    if (!id->is_number() || !std::isfinite(id->as_number())) {
        return fail(error, path + ".id", "expected number");
    }
    const double id_number = id->as_number();
    if (std::floor(id_number) != id_number || id_number < 0.0 ||
        id_number > static_cast<double>(std::numeric_limits<uint32_t>::max())) {
        return fail(error, path + ".id", "expected unsigned 32-bit integer");
    }
    const uint32_t entity_id = static_cast<uint32_t>(id_number);
    if (!seen_ids.insert(entity_id).second) {
        return fail(error, path + ".id", "duplicate entity id " + std::to_string(entity_id));
    }

    if (!expect_number(entity, "parent_id", path, error, true, true, kMaxUint32)) return false;
    if (const Value* pid = entity.find("parent_id")) {
        const uint32_t parent_id = static_cast<uint32_t>(pid->as_number());
        if (parent_id == entity_id) return fail(error, path + ".parent_id", "entity cannot parent itself");
        if (!seen_ids.count(parent_id)) return fail(error, path + ".parent_id", "parent_id must reference an earlier entity (topological order)");
    }
    if (const Value* svc = entity.find("service")) {
        if (!svc->is_string()) return fail(error, path + ".service", "expected string");
        if (!is_known_service(svc->as_string())) return fail(error, path + ".service", "unknown service \"" + svc->as_string() + "\"");
        const std::string canon = crumblt::ecs::canonical_service_name(svc->as_string());
        const bool placement_has_transform = entity.find("transform") != nullptr;
        const bool placement_has_mesh = entity.find("mesh") != nullptr;
        const bool placement_has_avatar = entity.find("avatar") != nullptr;
        const bool placement_has_script = entity.find("script") != nullptr;
        const bool placement_has_sun = entity.find("sun") != nullptr;
        const bool placement_has_post = entity.find("post_effect") != nullptr;
        const std::string placement_error = crumblt::ecs::validate_service_placement(
            canon, placement_has_transform, placement_has_mesh, placement_has_avatar, placement_has_script, path,
            placement_has_sun, placement_has_post);
        // Amendment §13 (slice 3.5): no silent fallback -- reject with path.
        // Lighting/settings entities and storage Transforms fail here; the
        // internal ServerScriptStorage materialization (no Transform) passes.
        // Open placement: only Lighting singleton placement rejects here.
        if (!placement_error.empty()) return fail(error, path + ".service", placement_error);
    }
    if (!expect_string(entity, "entity_name", path, error)) return false;
    if (!validate_transform(entity, path, error)) return false;

    if (const Value* mesh = entity.find("mesh")) {
        const std::string base = path + ".mesh";
        if (!mesh->is_object()) return fail(error, base, "expected object");
        if (!expect_string(*mesh, "asset", base, error, 1024) ||
            !expect_string(*mesh, "material", base, error, 1024) ||
            !expect_number_array(*mesh, "tint", 3, base, error) ||
            !expect_bool(*mesh, "visible", base, error) ||
            !expect_bool(*mesh, "cast_shadows", base, error)) {
            return false;
        }
    }

    if (const Value* collider = entity.find("collider")) {
        const std::string base = path + ".collider";
        if (!collider->is_object()) return fail(error, base, "expected object");
        if (!expect_number_array(*collider, "center", 3, base, error) ||
            !expect_number_array(*collider, "half_extents", 3, base, error) ||
            !expect_bool(*collider, "static", base, error)) {
            return false;
        }
    }

    if (const Value* light = entity.find("light")) {
        const std::string base = path + ".light";
        if (!light->is_object()) return fail(error, base, "expected object");
        if (!expect_bool(*light, "enabled", base, error) ||
            !expect_number(*light, "intensity", base, error, false, true, 100.0) ||
            !expect_number_array(*light, "color", 3, base, error) ||
            !expect_number(*light, "range", base, error, false, true, 1000.0) ||
            !expect_number(*light, "cone_angle", base, error, false, true, 180.0)) {
            return false;
        }
        if (const Value* rv = light->find("range")) {
            if (rv->is_number() && rv->as_number() < 0.1) return fail(error, base + ".range", "expected number in [0.1, 1000]");
        }
        if (const Value* av = light->find("cone_angle")) {
            if (av->is_number() && av->as_number() < 1.0) return fail(error, base + ".cone_angle", "expected number in [1, 180]");
        }
    }

    if (const Value* avatar = entity.find("avatar")) {
        const std::string base = path + ".avatar";
        if (!avatar->is_object()) return fail(error, base, "expected object");
        if (!expect_string(*avatar, "user_id", base, error, 128) ||
            !expect_string(*avatar, "username", base, error, 64) ||
            !expect_number(*avatar, "peer_id", base, error, true, true, kMaxUint32) ||
            !expect_number(*avatar, "eye_height", base, error, false, false, 1e9) ||
            !expect_number(*avatar, "last_input_sent_ms", base, error, false, false, kMaxExactUint) ||
            !expect_number(*avatar, "last_input_seq", base, error, true, true, kMaxExactUint) ||
            !expect_number(*avatar, "acked_input_seq", base, error, true, true, kMaxExactUint) ||
            !expect_number(*avatar, "acked_tick", base, error, true, true, kMaxExactUint) ||
            !expect_bool(*avatar, "is_grounded", base, error)) {
            return false;
        }
    }

    // M4 optional avatar appearance/animator components. Absent on legacy
    // v1.5.0 rooms (capsule fallback); validated when present.
    if (const Value* ap = entity.find("avatar_appearance")) {
        const std::string base = path + ".avatar_appearance";
        if (!ap->is_object()) return fail(error, base, "expected object");
        if (!expect_string(*ap, "model_asset", base, error, 1024) ||
            !expect_string(*ap, "model_hash", base, error, 128) ||
            !expect_number(*ap, "scale", base, error, false, true, 100.0) ||
            !expect_number(*ap, "height", base, error, false, true, 100.0) ||
            !expect_number_array(*ap, "tint", 3, base, error) ||
            !expect_number_array(*ap, "body_color", 3, base, error) ||
            !expect_number_array(*ap, "shirt_color", 3, base, error) ||
            !expect_number_array(*ap, "pants_color", 3, base, error)) {
            return false;
        }
        const Value* scale = ap->find("scale");
        if (scale && scale->as_number() < 0.01) return fail(error, base + ".scale", "scale is too small");
        const Value* height = ap->find("height");
        if (height && height->as_number() < 0.05) return fail(error, base + ".height", "height is too small");
    }

    if (const Value* an = entity.find("avatar_animator")) {
        const std::string base = path + ".avatar_animator";
        if (!an->is_object()) return fail(error, base, "expected object");
        if (!expect_string(*an, "current_clip", base, error, 128) ||
            !expect_string(*an, "queued_one_shot", base, error, 128) ||
            !expect_string(*an, "one_shot_clip", base, error, 128) ||
            !expect_number(*an, "clip_time", base, error, false, true, 1e9) ||
            !expect_number(*an, "speed", base, error, false, true, 100.0) ||
            !expect_number(*an, "crossfade_time", base, error, false, true, 10.0) ||
            !expect_number(*an, "playback_authority", base, error, true, true, 255.0) ||
            !expect_number(*an, "locomotion_state", base, error, true, true, 4.0) ||
            !expect_number(*an, "clip_start_tick", base, error, true, true, kMaxExactUint) ||
            !expect_number(*an, "one_shot_start_tick", base, error, true, true, kMaxExactUint) ||
            !expect_number(*an, "one_shot_speed", base, error, false, true, 100.0) ||
            !expect_number(*an, "one_shot_seq", base, error, true, true, kMaxUint32) ||
            !expect_bool(*an, "loop", base, error) ||
            !expect_bool(*an, "paused", base, error)) {
            return false;
        }
        if (const Value* lc = an->find("locomotion_clips")) {
            if (!lc->is_array() || lc->as_array().size() != 5) {
                return fail(error, base + ".locomotion_clips", "expected array of 5 strings");
            }
            for (size_t li = 0; li < lc->as_array().size(); ++li) {
                const Value& item = lc->as_array()[li];
                if (!item.is_string() || item.as_string().size() > 128) {
                    return fail(error, base + ".locomotion_clips", "expected 5 strings (<=128 bytes)");
                }
            }
        }
    }

    if (const Value* script = entity.find("script")) {
        const std::string base = path + ".script";
        if (!script->is_object()) return fail(error, base, "expected object");
        if (!expect_string(*script, "module_path", base, error, 512) ||
            !expect_string(*script, "context", base, error, 512) ||
            !expect_string(*script, "runtime", base, error, 512) ||
            !expect_string(*script, "script_source", base, error, kMaxScriptSourceBytes, true) ||
            !expect_number(*script, "fuel_limit", base, error, true, true, kMaxExactUint) ||
            !expect_bool(*script, "is_active", base, error) ||
            !expect_number(*script, "tick_interval", base, error, true, true, kMaxUint32) ||
            (script->find("module") != nullptr && !script->find("module")->is_bool())) {
            return false;
        }
        // Script.context matrix (amendment A-5): legacy absent = Server.
        // Unknown enums rejected; Editor never ships in room JSON. The
        // service of this entity decides legality (default Workspace).
        {
            crumblt::ecs::ScriptContext parsed_context;
            std::string context_name = "Server";
            if (const Value* cv = script->find("context")) {
                if (!cv->is_string() ||
                    !crumblt::ecs::script_context_from_name(cv->as_string(), parsed_context)) {
                    return fail(error, base + ".context", "unknown Script.context enum value");
                }
                context_name = cv->as_string();
                (void)context_name;
            } else {
                parsed_context = crumblt::ecs::ScriptContext::Server;
            }
            std::string entity_service = "Workspace";
            if (const Value* svc = entity.find("service")) {
                if (svc->is_string()) entity_service = crumblt::ecs::canonical_service_name(svc->as_string());
            }
            const std::string ctx_error = crumblt::ecs::validate_script_context_placement(
                parsed_context, entity_service, path, false);
            std::string runtime_name = "wasm";
            if (const Value* rv = script->find("runtime")) {
                if (!rv->is_string() || !crumblt::ecs::script_runtime_from_name(rv->as_string())) {
                    return fail(error, base + ".runtime", "unknown Script.runtime enum value (expected \"wasm\" or \"luau\")");
                }
                runtime_name = rv->as_string();
            }
            const std::string rt_error = crumblt::ecs::validate_script_runtime_context(runtime_name, parsed_context, path);
            if (!rt_error.empty()) return fail(error, base + ".runtime", rt_error);
            // No SSS exemption for context: a Server script in SSS is legal via
            // the matrix; Client/Editor/Replicated-in-SSS still reject here.
            if (!ctx_error.empty()) {
                return fail(error, path + ".script", ctx_error);
            }
        }
    }

    if (const Value* space = entity.find("space")) {
        const std::string base = path + ".space";
        if (!space->is_object()) return fail(error, base, "expected object");
        if (!expect_string(*space, "space_id", base, error, 256) ||
            !expect_string(*space, "name", base, error, 256) ||
            !expect_number_array(*space, "gravity", 3, base, error) ||
            !expect_number_array(*space, "bounds_min", 3, base, error) ||
            !expect_number_array(*space, "bounds_max", 3, base, error) ||
            !expect_number(*space, "max_occupants", base, error, true, true, 1024.0)) {
            return false;
        }
        if (const Value* occupants = space->find("max_occupants")) {
            if (occupants->is_number() && occupants->as_number() <= 0.0) {
                return fail(error, base + ".max_occupants", "expected a positive integer");
            }
        }
        if (!has_space) {
            has_space = true;
            if (const Value* occupants = space->find("max_occupants")) {
                max_occupants = static_cast<uint32_t>(occupants->as_number());
            }
        }
    }

    if (const Value* owner = entity.find("ugc_owner")) {
        const std::string base = path + ".ugc_owner";
        if (!owner->is_object()) return fail(error, base, "expected object");
        if (!expect_string(*owner, "script_id", base, error, 1024) ||
            !expect_number(*owner, "instance_generation", base, error, true, true, kMaxExactUint) ||
            !expect_number(*owner, "owner_entity_id", base, error, true, true, kMaxUint32)) {
            return false;
        }
    }

    return true;
}

} // namespace

bool validate_room_json(const std::string& text, std::string& error, RoomSummary* summary) {
    if (text.empty() || text.size() > kMaxRoomJsonBytes) {
        return fail(error, "$", "room JSON is empty or exceeds the 16 MiB limit");
    }
    json::Value root;
    if (!json::Value::parse(text, root, error)) {
        error = "invalid JSON: " + error;
        return false;
    }
    if (!root.is_object()) return fail(error, "$", "expected a JSON object");

    if (const Value* type = root.find("type")) {
        if (!type->is_string() || type->as_string() != "snapshot") {
            return fail(error, "type", "expected \"snapshot\"");
        }
    }
    if (!expect_string(root, "room_name", "$", error, 512)) return false;
    if (!expect_number(root, "tick", "$", error, true, true, kMaxExactUint)) return false;
    if (const Value* sv = root.find("schema_version")) {
        if (!sv->is_number() || std::floor(sv->as_number()) != sv->as_number() || sv->as_number() > static_cast<double>(ecs::kSupportedSchemaVersion))
            return fail(error, "schema_version", "unsupported_schema_version");
    }
    bool rs_has_max_occupants = false;
    uint32_t rs_max_occupants = 64;
    if (const Value* rs = root.find("room_settings")) {
        if (!rs->is_object()) return fail(error, "room_settings", "expected object");
        if (!expect_string(*rs, "space_id", "room_settings", error, 512) ||
            !expect_string(*rs, "name", "room_settings", error, 512) ||
            !expect_number_array(*rs, "gravity", 3, "room_settings", error) ||
            !expect_number_array(*rs, "bounds_min", 3, "room_settings", error) ||
            !expect_number_array(*rs, "bounds_max", 3, "room_settings", error) ||
            !expect_number(*rs, "max_occupants", "room_settings", error, true, true, 100000.0) ||
            !expect_number_array(*rs, "lighting_ambient", 3, "room_settings", error) ||
            !expect_number_array(*rs, "lighting_key_ambient", 3, "room_settings", error) ||
            !expect_number_array(*rs, "lighting_sky", 3, "room_settings", error) ||
            !expect_number(*rs, "interest_radius", "room_settings", error, false, true, 100000.0)) return false;
        if (const Value* occ = rs->find("max_occupants")) {
            if (occ->is_number() && occ->as_number() > 0.0) {
                rs_has_max_occupants = true;
                rs_max_occupants = static_cast<uint32_t>(occ->as_number());
            }
        }
    }

    const Value* entities = root.find("entities");
    if (!entities) return fail(error, "entities", "missing required field");
    if (!entities->is_array()) return fail(error, "entities", "expected array");
    if (entities->size() == 0) {
        return fail(error, "entities", "room must contain at least one entity");
    }
    if (entities->size() > kMaxEntities) {
        return fail(error, "entities", "too many entities (maximum " + std::to_string(kMaxEntities) + ")");
    }

    std::set<uint32_t> seen_ids;
    bool has_space = false;
    uint32_t max_occupants = 64;
    for (size_t i = 0; i < entities->size(); ++i) {
        if (!validate_entity(entities->as_array()[i], i, error, seen_ids,
                             has_space, max_occupants)) {
            return false;
        }
    }

    if (root.find("ui")) {
        bool present = false;
        std::string uerr;
        crumblt::gui::GuiDocument tmp;
        if (!crumblt::gui::gui_room_ui_from_json(text, tmp, present, &uerr)) {
            return fail(error, "ui", uerr);
        }
        if (!present) return fail(error, "ui", "expected object");
    }

    if (summary) {
        summary->entity_count = entities->size();
        summary->max_occupants = rs_has_max_occupants ? rs_max_occupants : max_occupants;
        if (const Value* name = root.find("room_name")) {
            if (name->is_string() && !name->as_string().empty()) {
                summary->room_name = name->as_string();
            }
        }
    }
    return true;
}

} // namespace crumblt::room
