#include "snapshot_write.hpp"
namespace crumblt::ecs::snapshot_write {
bool vec3_equal(const math::Vec3& a, const math::Vec3& b) {
    return a.x == b.x && a.y == b.y && a.z == b.z;
}

bool quat_equal(const math::Quat& a, const math::Quat& b) {
    return a.x == b.x && a.y == b.y && a.z == b.z && a.w == b.w;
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

bool entity_snapshot_equal(const EntitySnapshot& a, const EntitySnapshot& b) {
    if (a.id != b.id || a.has_parent != b.has_parent || (a.has_parent && a.parent_id != b.parent_id) || a.service != b.service || a.has_name != b.has_name ||
        a.has_transform != b.has_transform || a.has_mesh != b.has_mesh ||
        a.has_collider != b.has_collider || a.has_avatar != b.has_avatar ||
        a.has_script != b.has_script || a.has_space != b.has_space ||
        a.has_ugc_owner != b.has_ugc_owner || a.has_sun != b.has_sun || a.has_post != b.has_post ||
        a.has_light != b.has_light || a.has_class != b.has_class) {
        return false;
    }
    if (a.has_name && a.name.value != b.name.value) {
        return false;
    }
    if (a.has_class && a.class_tag.name != b.class_tag.name) {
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
            a.avatar.last_input_seq != b.avatar.last_input_seq ||
            a.avatar.acked_input_seq != b.avatar.acked_input_seq ||
            a.avatar.acked_tick != b.avatar.acked_tick) {
            return false;
        }
    }
    if (a.has_script) {
        if (a.script.module_path != b.script.module_path || a.script.script_source != b.script.script_source ||
            a.script.fuel_limit != b.script.fuel_limit || a.script.is_active != b.script.is_active ||
            a.script.tick_interval != b.script.tick_interval ||
            a.script.script_context != b.script.script_context ||
            a.script.runtime != b.script.runtime ||
            a.script.is_module != b.script.is_module) {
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
    if (a.has_sun) {
        if (a.sun.intensity != b.sun.intensity || !vec3_equal(a.sun.color, b.sun.color) || a.sun.cast_shadows != b.sun.cast_shadows || !vec3_equal(a.sun.direction, b.sun.direction)) return false;
    }
    if (a.has_post) {
        if (a.post.kind != b.post.kind || a.post.enabled != b.post.enabled || a.post.strength != b.post.strength || !vec3_equal(a.post.color, b.post.color) || a.post.priority != b.post.priority) return false;
    }
    if (a.has_light) {
        if (a.light.enabled != b.light.enabled || a.light.intensity != b.light.intensity ||
            !vec3_equal(a.light.color, b.light.color) || a.light.range != b.light.range ||
            a.light.cone_angle != b.light.cone_angle) return false;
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

uint16_t entity_changed_fields(const EntitySnapshot& a, const EntitySnapshot& b) {
    uint16_t m = 0;
    if (a.service != b.service) m |= kEntityFieldService;
    if (a.has_class != b.has_class || (a.has_class && a.class_tag.name != b.class_tag.name)) m |= kEntityFieldClass;
    if (a.has_parent != b.has_parent || (a.has_parent && a.parent_id != b.parent_id)) m |= kEntityFieldParent;
    if (a.has_name != b.has_name || (a.has_name && a.name.value != b.name.value)) m |= kEntityFieldName;
    if (a.has_transform != b.has_transform ||
        (a.has_transform && (!vec3_equal(a.transform.position, b.transform.position) ||
                            !quat_equal(a.transform.rotation, b.transform.rotation) ||
                            !vec3_equal(a.transform.scale, b.transform.scale)))) {
        m |= kEntityFieldTransform;
    }
    if (a.has_mesh != b.has_mesh ||
        (a.has_mesh && (a.mesh.mesh_asset != b.mesh.mesh_asset ||
                        a.mesh.material_id != b.mesh.material_id ||
                        !vec3_equal(a.mesh.tint_color, b.mesh.tint_color) ||
                        a.mesh.is_visible != b.mesh.is_visible ||
                        a.mesh.cast_shadows != b.mesh.cast_shadows))) {
        m |= kEntityFieldMesh;
    }
    if (a.has_collider != b.has_collider ||
        (a.has_collider && (!vec3_equal(a.collider.center, b.collider.center) ||
                            !vec3_equal(a.collider.half_extents, b.collider.half_extents) ||
                            a.collider.is_static != b.collider.is_static))) {
        m |= kEntityFieldCollider;
    }
    if (a.has_avatar != b.has_avatar ||
        (a.has_avatar && (a.avatar.user_id != b.avatar.user_id ||
                          a.avatar.username != b.avatar.username ||
                          a.avatar.peer_id != b.avatar.peer_id ||
                          a.avatar.eye_height != b.avatar.eye_height ||
                          a.avatar.is_grounded != b.avatar.is_grounded ||
                          a.avatar.last_input_sent_ms != b.avatar.last_input_sent_ms ||
                          a.avatar.last_input_seq != b.avatar.last_input_seq ||
                          a.avatar.acked_input_seq != b.avatar.acked_input_seq ||
                          a.avatar.acked_tick != b.avatar.acked_tick))) {
        m |= kEntityFieldAvatar;
    }
    if (a.has_script != b.has_script ||
        (a.has_script && (a.script.module_path != b.script.module_path ||
                          a.script.script_source != b.script.script_source ||
                          a.script.fuel_limit != b.script.fuel_limit ||
                          a.script.is_active != b.script.is_active ||
                          a.script.tick_interval != b.script.tick_interval ||
                          a.script.script_context != b.script.script_context ||
                          a.script.runtime != b.script.runtime ||
                          a.script.is_module != b.script.is_module))) {
        m |= kEntityFieldScript;
    }
    if (a.has_space != b.has_space ||
        (a.has_space && (a.space.space_id != b.space.space_id ||
                         a.space.name != b.space.name ||
                         !vec3_equal(a.space.gravity, b.space.gravity) ||
                         !vec3_equal(a.space.bounds_min, b.space.bounds_min) ||
                         !vec3_equal(a.space.bounds_max, b.space.bounds_max) ||
                         a.space.max_occupants != b.space.max_occupants))) {
        m |= kEntityFieldSpace;
    }
    if (a.has_sun != b.has_sun ||
        (a.has_sun && (a.sun.intensity != b.sun.intensity ||
                       !vec3_equal(a.sun.color, b.sun.color) ||
                       a.sun.cast_shadows != b.sun.cast_shadows ||
                       !vec3_equal(a.sun.direction, b.sun.direction)))) {
        m |= kEntityFieldSun;
    }
    if (a.has_post != b.has_post ||
        (a.has_post && (a.post.kind != b.post.kind ||
                        a.post.enabled != b.post.enabled ||
                        a.post.strength != b.post.strength ||
                        !vec3_equal(a.post.color, b.post.color) ||
                        a.post.priority != b.post.priority))) {
        m |= kEntityFieldPost;
    }
    if (a.has_light != b.has_light ||
        (a.has_light && (a.light.enabled != b.light.enabled ||
                         a.light.intensity != b.light.intensity ||
                         !vec3_equal(a.light.color, b.light.color) ||
                         a.light.range != b.light.range ||
                         a.light.cone_angle != b.light.cone_angle))) {
        m |= kEntityFieldLight;
    }
    if (a.has_ugc_owner != b.has_ugc_owner ||
        (a.has_ugc_owner && (a.ugc_owner.script_id != b.ugc_owner.script_id ||
                             a.ugc_owner.instance_generation != b.ugc_owner.instance_generation ||
                             a.ugc_owner.owner_entity_id != b.ugc_owner.owner_entity_id))) {
        m |= kEntityFieldUgcOwner;
    }
    return m;
}

void append_entity_json(std::ostringstream& ss, const EntitySnapshot& e) {
    ss << "    {\n";
    ss << "      \"id\": " << e.id;
    if (e.has_parent) ss << ",\n      \"parent_id\": " << e.parent_id;
    if (e.service != "Workspace" && !e.service.empty()) ss << ",\n      \"service\": \"" << json_escape(canonical_service_name(e.service)) << "\"";

    if (e.has_name) {
        ss << ",\n      \"entity_name\": \"" << json_escape(e.name.value) << "\"";
    }

    if (e.has_class) {
        ss << ",\n      \"class_name\": \"" << json_escape(e.class_tag.name) << "\"";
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
        ss << "        \"last_input_seq\": " << e.avatar.last_input_seq;
        if (e.avatar.acked_input_seq != 0) ss << ",\n        \"acked_input_seq\": " << e.avatar.acked_input_seq;
        if (e.avatar.acked_tick != 0) ss << ",\n        \"acked_tick\": " << e.avatar.acked_tick;
        ss << "\n";
        ss << "      }";
    }

    if (e.has_script) {
        ss << ",\n      \"script\": {\n";
        ss << "        \"module_path\": \"" << json_escape(e.script.module_path) << "\",\n";
        ss << "        \"script_source\": \"" << json_escape(e.script.script_source) << "\",\n";
        ss << "        \"fuel_limit\": " << e.script.fuel_limit << ",\n";
        ss << "        \"is_active\": " << (e.script.is_active ? "true" : "false") << ",\n";
        ss << "        \"tick_interval\": " << e.script.tick_interval << ",\n";
        ss << "        \"runtime\": \"" << json_escape(e.script.runtime) << "\",\n";
        ss << "        \"context\": \"" << json_escape(e.script.script_context) << "\",\n";
        ss << "        \"module\": " << (e.script.is_module ? "true" : "false") << "\n";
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

    if (e.has_sun) {
        ss << ",\n      \"sun\": {\n";
        ss << "        \"intensity\": " << e.sun.intensity << ",\n";
        ss << "        \"color\": [" << e.sun.color.x << ", " << e.sun.color.y << ", " << e.sun.color.z << "],\n";
        ss << "        \"cast_shadows\": " << (e.sun.cast_shadows ? "true" : "false") << ",\n";
        ss << "        \"direction\": [" << e.sun.direction.x << ", " << e.sun.direction.y << ", " << e.sun.direction.z << "]\n";
        ss << "      }";
    }
    if (e.has_post) {
        ss << ",\n      \"post_effect\": {\n";
        ss << "        \"kind\": \"" << json_escape(e.post.kind) << "\",\n";
        ss << "        \"enabled\": " << (e.post.enabled ? "true" : "false") << ",\n";
        ss << "        \"strength\": " << e.post.strength << ",\n";
        ss << "        \"color\": [" << e.post.color.x << ", " << e.post.color.y << ", " << e.post.color.z << "],\n";
        ss << "        \"priority\": " << e.post.priority << "\n";
        ss << "      }";
    }
    if (e.has_light) {
        ss << ",\n      \"light\": {\n";
        ss << "        \"enabled\": " << (e.light.enabled ? "true" : "false") << ",\n";
        ss << "        \"intensity\": " << e.light.intensity << ",\n";
        ss << "        \"color\": [" << e.light.color.x << ", " << e.light.color.y << ", " << e.light.color.z << "],\n";
        ss << "        \"range\": " << e.light.range << ",\n";
        ss << "        \"cone_angle\": " << e.light.cone_angle << "\n";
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


} // namespace crumblt::ecs::snapshot_write
