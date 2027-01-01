#include "snapshot_parse.hpp"
#include <algorithm>
#include <cmath>
#include <iostream>
#include <limits>
namespace crumblt::ecs {
namespace snapshot_parse {
bool valid_utf8_no_nul(const std::string& s) {
    const size_t n = s.size();
    for (size_t i = 0; i < n;) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c == 0) return false;
        if (c < 0x80) { ++i; continue; }
        size_t extra = 0;
        unsigned char lo = 0x80, hi = 0xBF;
        if (c >= 0xC2 && c <= 0xDF) {
            extra = 1;
        } else if (c == 0xE0) {
            extra = 2; lo = 0xA0;
        } else if (c >= 0xE1 && c <= 0xEC) {
            extra = 2;
        } else if (c == 0xED) {
            extra = 2; hi = 0x9F;
        } else if (c >= 0xEE && c <= 0xEF) {
            extra = 2;
        } else if (c == 0xF0) {
            extra = 3; lo = 0x90;
        } else if (c >= 0xF1 && c <= 0xF3) {
            extra = 3;
        } else if (c == 0xF4) {
            extra = 3; hi = 0x8F;
        } else {
            return false;
        }
        if (i + extra >= n) return false;
        const unsigned char c1 = static_cast<unsigned char>(s[i + 1]);
        if (c1 < lo || c1 > hi) return false;
        for (size_t j = 2; j <= extra; ++j) {
            const unsigned char cc = static_cast<unsigned char>(s[i + j]);
            if (cc < 0x80 || cc > 0xBF) return false;
        }
        i += extra + 1;
    }
    return true;
}

namespace {
constexpr size_t kMaxSnapshotBytes = 16u * 1024u * 1024u;
constexpr size_t kMaxSnapshotEntities = 100000;
constexpr size_t kMaxStringBytes = 512;
constexpr size_t kMaxAssetBytes = 1024;
constexpr size_t kMaxScriptSourceBytes = 512u * 1024u;
constexpr double kMaxNumericValue = 1e30;
constexpr double kMaxExactUint = 9007199254740992.0;

bool valid_text(const std::string& s, size_t max_bytes) {
    return s.size() <= max_bytes && valid_utf8_no_nul(s);
}

bool valid_float(float v) {
    return std::isfinite(v) && std::fabs(static_cast<double>(v)) <= kMaxNumericValue;
}

bool valid_float_range(float v, double lo, double hi) {
    const double d = static_cast<double>(v);
    return std::isfinite(d) && d >= lo && d <= hi;
}

bool valid_vec3(const math::Vec3& v) {
    return valid_float(v.x) && valid_float(v.y) && valid_float(v.z);
}

bool valid_quat(const math::Quat& q) {
    return valid_float(q.x) && valid_float(q.y) && valid_float(q.z) && valid_float(q.w);
}

bool validate_room_settings(const RoomSettings& rs) {
    if (!valid_text(rs.space_id, kMaxStringBytes) ||
        !valid_text(rs.name, kMaxStringBytes)) {
        return false;
    }
    if (!valid_vec3(rs.gravity) || !valid_vec3(rs.bounds_min) ||
        !valid_vec3(rs.bounds_max) || !valid_vec3(rs.lighting_ambient) ||
        !valid_vec3(rs.lighting_key_ambient) || !valid_vec3(rs.lighting_sky) ||
        !valid_vec3(rs.fog_color)) {
        return false;
    }
    return rs.max_occupants <= 100000u &&
           valid_float_range(rs.interest_radius, 0.0, 100000.0) &&
           valid_float_range(rs.fog_density, 0.0, 10.0) &&
           valid_float_range(rs.vignette_strength, 0.0, 2.0);
}

bool validate_entity_semantics(EntitySnapshot& e) {
    if (!valid_text(e.service, kMaxStringBytes)) return false;
    e.service = canonical_service_name(e.service);
    if (e.has_name && !valid_text(e.name.value, kMaxStringBytes)) return false;
    if (e.has_class) {
        const std::string& cls = e.class_tag.name;
        if (cls.empty() || cls.size() > 64 || !valid_utf8_no_nul(cls)) return false;
        for (unsigned char c : cls) {
            if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                  (c >= '0' && c <= '9') || c == '_')) {
                return false;
            }
        }
    }
    if (e.has_transform) {
        if (!valid_vec3(e.transform.position) || !valid_quat(e.transform.rotation) ||
            !valid_vec3(e.transform.scale)) {
            return false;
        }
    }
    if (e.has_mesh) {
        if (!valid_text(e.mesh.mesh_asset, kMaxAssetBytes) ||
            !valid_text(e.mesh.material_id, kMaxAssetBytes) ||
            !valid_vec3(e.mesh.tint_color)) {
            return false;
        }
    }
    if (e.has_collider) {
        if (!valid_vec3(e.collider.center) || !valid_vec3(e.collider.half_extents)) {
            return false;
        }
    }
    if (e.has_avatar) {
        if (!valid_text(e.avatar.user_id, 128) ||
            !valid_text(e.avatar.username, 64) ||
            !valid_float(e.avatar.eye_height)) {
            return false;
        }
    }
    if (e.has_appearance) {
        if (!valid_text(e.appearance.model_asset, kMaxAssetBytes) ||
            !valid_text(e.appearance.model_hash, 128) ||
            !valid_float_range(e.appearance.scale, 0.01, 100.0) ||
            !valid_float_range(e.appearance.height, 0.05, 100.0) ||
            !valid_vec3(e.appearance.tint) || !valid_vec3(e.appearance.body_color) ||
            !valid_vec3(e.appearance.shirt_color) || !valid_vec3(e.appearance.pants_color)) {
            return false;
        }
    }
    if (e.has_animator) {
        if (!valid_text(e.animator.current_clip, 128) ||
            !valid_text(e.animator.queued_one_shot, 128) ||
            !valid_text(e.animator.one_shot_clip, 128) ||
            !valid_float_range(e.animator.clip_time, 0.0, 1e9) ||
            !valid_float_range(e.animator.speed, 0.0, 100.0) ||
            !valid_float_range(e.animator.crossfade_time, 0.0, 10.0) ||
            !valid_float_range(e.animator.one_shot_speed, 0.0, 100.0) ||
            e.animator.locomotion_state > 4) {
            return false;
        }
        for (const auto& clip : e.animator.locomotion_clips) {
            if (!valid_text(clip, 128)) return false;
        }
    }
    if (e.has_script) {
        if (!valid_text(e.script.module_path, kMaxStringBytes) ||
            !valid_text(e.script.script_source, kMaxScriptSourceBytes)) {
            return false;
        }
        if (!script_runtime_from_name(e.script.runtime)) return false;
        ScriptContext parsed = ScriptContext::Server;
        if (!script_context_from_name(e.script.script_context, parsed)) return false;
        e.script.script_context = script_context_name(parsed);
        if (parsed == ScriptContext::Module) e.script.is_module = true;
        if (e.script.is_module) e.script.script_context = "Module";
    }
    if (e.has_space) {
        if (!valid_text(e.space.space_id, kMaxStringBytes) ||
            !valid_text(e.space.name, kMaxStringBytes) ||
            !valid_vec3(e.space.gravity) || !valid_vec3(e.space.bounds_min) ||
            !valid_vec3(e.space.bounds_max) || e.space.max_occupants > 100000u) {
            return false;
        }
    }
    if (e.has_sun) {
        if (!valid_float_range(e.sun.intensity, 0.0, 100.0) ||
            !valid_vec3(e.sun.color) || !valid_vec3(e.sun.direction)) {
            return false;
        }
    }
    if (e.has_post) {
        if (!valid_text(e.post.kind, 32) || e.post.kind.empty() ||
            !valid_float_range(e.post.strength, -10.0, 100.0) ||
            !valid_vec3(e.post.color) ||
            e.post.priority < -1000000 || e.post.priority > 1000000) {
            return false;
        }
    }
    if (e.has_light) {
        if (!valid_float_range(e.light.intensity, 0.0, 100.0) ||
            !valid_vec3(e.light.color) ||
            !valid_float_range(e.light.range, 0.1, 1000.0) ||
            !valid_float_range(e.light.cone_angle, 1.0, 180.0)) {
            return false;
        }
    }
    if (e.has_ugc_owner) {
        if (!valid_text(e.ugc_owner.script_id, kMaxAssetBytes)) return false;
    }
    return true;
}
} // namespace

bool validate_snapshot_semantics(WorldSnapshot& snapshot, bool check_parent_order) {
    if (!validate_room_settings(snapshot.room_settings)) return false;
    if (!valid_text(snapshot.room_name, kMaxStringBytes)) return false;
    if (snapshot.entities.size() > kMaxSnapshotEntities) return false;
    std::unordered_set<uint32_t> seen_ids;
    seen_ids.reserve(snapshot.entities.size());
    for (auto& e : snapshot.entities) {
        if (!seen_ids.insert(e.id).second) return false;
        if (check_parent_order && e.has_parent) {
            if (e.parent_id == e.id || seen_ids.find(e.parent_id) == seen_ids.end()) return false;
        }
        if (!validate_entity_semantics(e)) return false;
    }
    return true;
}

bool validate_delta_semantics(WorldDelta& delta, bool compact) {
    if (!validate_room_settings(delta.room_settings)) return false;
    if (!valid_text(delta.room_name, kMaxStringBytes)) return false;
    if (delta.removed_ids.size() > kMaxSnapshotEntities ||
        delta.entities.size() > kMaxSnapshotEntities) {
        return false;
    }
    std::unordered_set<uint32_t> seen_ids;
    seen_ids.reserve(delta.entities.size());
    for (auto& e : delta.entities) {
        if (!seen_ids.insert(e.id).second) return false;
        if (e.has_parent) {
            if (e.parent_id == e.id) return false;
            if (!compact && seen_ids.find(e.parent_id) == seen_ids.end()) return false;
        }
        if (!validate_entity_semantics(e)) return false;
    }
    return true;
}

namespace {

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

} // namespace
bool parse_snapshot_value(const json::Value& root, WorldSnapshot& result) {
    if (!root.is_object()) return false;
    const json::Value* type = root.find("type");
    if (type) {
        if (!type->is_string() || type->as_string() != "snapshot") return false;
    }
    {
        uint64_t sv = kSchemaVersionV1;
        if (!read_uint(root, "schema_version", 4294967295.0, sv, false)) return false;
        if (sv > kSupportedSchemaVersion) return false; // unsupported_schema_version: reject newer, never misparse
        result.schema_version = static_cast<uint32_t>(sv);
    }
    if (!read_uint(root, "tick", kMaxExactUint, result.tick, false)) return false;
    if (const json::Value* rs = root.find("room_settings")) {
        if (!rs->is_object()) return false;
        if (!read_string(*rs, "space_id", result.room_settings.space_id, kMaxStringBytes, false)) return false;
        if (!read_string(*rs, "name", result.room_settings.name, kMaxStringBytes, false)) return false;
        if (!read_float_array(*rs, "gravity", 3, &result.room_settings.gravity.x)) return false;
        if (!read_float_array(*rs, "bounds_min", 3, &result.room_settings.bounds_min.x)) return false;
        if (!read_float_array(*rs, "bounds_max", 3, &result.room_settings.bounds_max.x)) return false;
        uint64_t occ = result.room_settings.max_occupants;
        if (!read_uint(*rs, "max_occupants", 100000.0, occ, false)) return false;
        result.room_settings.max_occupants = static_cast<uint32_t>(occ);
        if (!read_float_array(*rs, "lighting_ambient", 3, &result.room_settings.lighting_ambient.x)) return false;
        if (!read_float_array(*rs, "lighting_key_ambient", 3, &result.room_settings.lighting_key_ambient.x)) return false;
        if (!read_float_array(*rs, "lighting_sky", 3, &result.room_settings.lighting_sky.x)) return false;
        if (!read_float_array(*rs, "fog_color", 3, &result.room_settings.fog_color.x)) return false;
        { double fd = result.room_settings.fog_density; if (!read_number(*rs, "fog_density", fd)) return false; if (fd < 0.0 || !std::isfinite(fd) || fd > 10.0) return false; result.room_settings.fog_density = static_cast<float>(fd); }
        { double vs2 = result.room_settings.vignette_strength; if (!read_number(*rs, "vignette_strength", vs2)) return false; if (vs2 < 0.0 || !std::isfinite(vs2) || vs2 > 2.0) return false; result.room_settings.vignette_strength = static_cast<float>(vs2); }
        { double ir = result.room_settings.interest_radius; if (!read_number(*rs, "interest_radius", ir)) return false; if (ir < 0.0 || !std::isfinite(ir) || ir > 100000.0) return false; result.room_settings.interest_radius = static_cast<float>(ir); }
    }
    if (!read_string(root, "room_name", result.room_name, kMaxStringBytes, false)) return false;

    const json::Value* entities = root.find("entities");
    if (!entities || !entities->is_array()) return false;
    if (entities->size() > kMaxSnapshotEntities) return false;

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
        {
            uint64_t pid = 0;
            if (read_uint(ent, "parent_id", static_cast<double>(std::numeric_limits<uint32_t>::max()), pid, false)) {
                if (ent.find("parent_id")) { e.has_parent = true; e.parent_id = static_cast<uint32_t>(pid); }
            } else return false;
            std::string svc;
            if (read_string(ent, "service", svc, kMaxStringBytes, false) && !svc.empty()) e.service = canonical_service_name(svc);
        }

        if (ent.find("entity_name")) {
            if (!read_string(ent, "entity_name", e.name.value, kMaxStringBytes, true)) return false;
            e.has_name = true;
        }

        if (ent.find("class_name")) {
            std::string cls;
            if (!read_string(ent, "class_name", cls, 64, true)) return false;
            e.has_class = true;
            e.class_tag.name = cls;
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
            uint64_t ack_seq = e.avatar.acked_input_seq;
            if (!read_uint(*avatar, "acked_input_seq", kMaxExactUint, ack_seq, false)) return false;
            e.avatar.acked_input_seq = ack_seq;
            uint64_t ack_tick = e.avatar.acked_tick;
            if (!read_uint(*avatar, "acked_tick", kMaxExactUint, ack_tick, false)) return false;
            e.avatar.acked_tick = ack_tick;
        }

        if (const json::Value* ap = ent.find("avatar_appearance")) {
            if (!ap->is_object()) return false;
            e.has_appearance = true;
            if (!read_string(*ap, "model_asset", e.appearance.model_asset, kMaxAssetBytes, false) ||
                !read_string(*ap, "model_hash", e.appearance.model_hash, 128, false)) {
                return false;
            }
            { double v = e.appearance.scale; if (!read_number(*ap, "scale", v)) return false; if (v < 0.01 || v > 100.0) return false; e.appearance.scale = static_cast<float>(v); }
            { double v = e.appearance.height; if (!read_number(*ap, "height", v)) return false; if (v < 0.05 || v > 100.0) return false; e.appearance.height = static_cast<float>(v); }
            if (!read_float_array(*ap, "tint", 3, &e.appearance.tint.x) ||
                !read_float_array(*ap, "body_color", 3, &e.appearance.body_color.x) ||
                !read_float_array(*ap, "shirt_color", 3, &e.appearance.shirt_color.x) ||
                !read_float_array(*ap, "pants_color", 3, &e.appearance.pants_color.x)) {
                return false;
            }
        }

        if (const json::Value* an = ent.find("avatar_animator")) {
            if (!an->is_object()) return false;
            e.has_animator = true;
            if (!read_string(*an, "current_clip", e.animator.current_clip, 128, false) ||
                !read_string(*an, "queued_one_shot", e.animator.queued_one_shot, 128, false)) {
                return false;
            }
            { double v = e.animator.clip_time; if (!read_number(*an, "clip_time", v)) return false; if (v < 0.0 || v > 1e9) return false; e.animator.clip_time = static_cast<float>(v); }
            { double v = e.animator.speed; if (!read_number(*an, "speed", v)) return false; if (v < 0.0 || v > 100.0) return false; e.animator.speed = static_cast<float>(v); }
            bool present = false;
            if (!read_bool(*an, "loop", e.animator.loop, present)) return false;
            if (!read_bool(*an, "paused", e.animator.paused, present)) return false;
            { double v = e.animator.crossfade_time; if (!read_number(*an, "crossfade_time", v)) return false; if (v < 0.0 || v > 10.0) return false; e.animator.crossfade_time = static_cast<float>(v); }
            uint64_t auth = e.animator.playback_authority;
            if (!read_uint(*an, "playback_authority", 255.0, auth, false)) return false;
            e.animator.playback_authority = static_cast<uint8_t>(auth);
            uint64_t loco = e.animator.locomotion_state;
            if (!read_uint(*an, "locomotion_state", 4.0, loco, false)) return false;
            e.animator.locomotion_state = static_cast<uint8_t>(loco);
            uint64_t cst = e.animator.clip_start_tick;
            if (!read_uint(*an, "clip_start_tick", kMaxExactUint, cst, false)) return false;
            e.animator.clip_start_tick = cst;
            if (!read_string(*an, "one_shot_clip", e.animator.one_shot_clip, 128, false)) return false;
            uint64_t ost = e.animator.one_shot_start_tick;
            if (!read_uint(*an, "one_shot_start_tick", kMaxExactUint, ost, false)) return false;
            e.animator.one_shot_start_tick = ost;
            { double v = e.animator.one_shot_speed; if (!read_number(*an, "one_shot_speed", v)) return false; if (v < 0.0 || v > 100.0) return false; e.animator.one_shot_speed = static_cast<float>(v); }
            uint64_t seq = e.animator.one_shot_seq;
            if (!read_uint(*an, "one_shot_seq", 4294967295.0, seq, false)) return false;
            e.animator.one_shot_seq = static_cast<uint32_t>(seq);
            if (const json::Value* lc = an->find("locomotion_clips")) {
                if (!lc->is_array() || lc->as_array().size() != 5) return false;
                for (size_t li = 0; li < 5; ++li) {
                    const json::Value& item = lc->as_array()[li];
                    if (!item.is_string() || item.as_string().size() > 128) return false;
                    e.animator.locomotion_clips[li] = item.as_string();
                }
            }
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
            // Script.is_module (ModuleScript): legacy absent = false.
            e.script.is_module = false;
            if (const json::Value* mv = script->find("module")) {
                if (!mv->is_bool()) return false;
                e.script.is_module = mv->as_bool();
            }
            // Script.runtime: legacy absent = wasm. Present-but-unknown is
            // rejected by the shared semantic validator below.
            {
                std::string rt = "wasm";
                if (!read_string(*script, "runtime", rt, kMaxStringBytes, false)) return false;
                e.script.runtime = script->find("runtime") ? rt : "wasm";
            }
            // Script.context (amendment A-5): legacy absent = Server + one
            // deprecation warning per load. Enum validation and Module
            // normalization are shared with the binary decoder.
            {
                std::string ctx = "Server";
                if (!read_string(*script, "context", ctx, kMaxStringBytes, false)) return false;
                if (script->find("context")) {
                    e.script.script_context = ctx;
                } else {
                    e.script.script_context = "Server";
                    static bool warned = false;
                    if (!warned) { warned = true; std::cerr << "[Crumblt] Script.context absent (legacy); defaulting to Server (deprecation)\n"; }
                }
            }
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

        if (const json::Value* sun = ent.find("sun")) {
            if (!sun->is_object()) return false;
            e.has_sun = true;
            { double iv = e.sun.intensity; if (!read_number(*sun, "intensity", iv)) return false; if (iv < 0.0 || !std::isfinite(iv) || iv > 100.0) return false; e.sun.intensity = static_cast<float>(iv); }
            if (!read_float_array(*sun, "color", 3, &e.sun.color.x)) return false;
            if (const json::Value* cs = sun->find("cast_shadows")) { if (!cs->is_bool()) return false; e.sun.cast_shadows = cs->as_bool(); }
            if (!read_float_array(*sun, "direction", 3, &e.sun.direction.x)) return false;
        }

        if (const json::Value* pe = ent.find("post_effect")) {
            if (!pe->is_object()) return false;
            e.has_post = true;
            if (!read_string(*pe, "kind", e.post.kind, kMaxStringBytes, false)) return false;
            if (e.post.kind.empty() || e.post.kind.size() > 32) return false;
            if (const json::Value* en = pe->find("enabled")) { if (!en->is_bool()) return false; e.post.enabled = en->as_bool(); }
            { double sv = e.post.strength; if (!read_number(*pe, "strength", sv)) return false; if (sv < -10.0 || !std::isfinite(sv) || sv > 100.0) return false; e.post.strength = static_cast<float>(sv); }
            if (!read_float_array(*pe, "color", 3, &e.post.color.x)) return false;
            { double pv = e.post.priority; if (!read_number(*pe, "priority", pv)) return false; if (pv < -1000000.0 || pv > 1000000.0) return false; e.post.priority = static_cast<int>(pv); }
        }

        if (const json::Value* li = ent.find("light")) {
            if (!li->is_object()) return false;
            e.has_light = true;
            if (const json::Value* en = li->find("enabled")) { if (!en->is_bool()) return false; e.light.enabled = en->as_bool(); }
            { double iv = e.light.intensity; if (!read_number(*li, "intensity", iv)) return false; if (iv < 0.0 || !std::isfinite(iv) || iv > 100.0) return false; e.light.intensity = static_cast<float>(iv); }
            if (!read_float_array(*li, "color", 3, &e.light.color.x)) return false;
            { double rv = e.light.range; if (!read_number(*li, "range", rv)) return false; if (rv < 0.1 || !std::isfinite(rv) || rv > 1000.0) return false; e.light.range = static_cast<float>(rv); }
            { double av = e.light.cone_angle; if (!read_number(*li, "cone_angle", av)) return false; if (av < 1.0 || !std::isfinite(av) || av > 180.0) return false; e.light.cone_angle = static_cast<float>(av); }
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
    migrate_legacy_space(result);
    if (!validate_snapshot_semantics(result)) return false;
    return true;
}
} // namespace snapshot_parse
} // namespace crumblt::ecs
