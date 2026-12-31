#include "snapshot_write.hpp"
namespace crumblt::ecs::snapshot_write {
namespace {
bool appearance_equal(const AvatarAppearance& a, const AvatarAppearance& b) {
    return a.model_asset == b.model_asset && a.model_hash == b.model_hash &&
           a.scale == b.scale && a.height == b.height &&
           a.tint.x == b.tint.x && a.tint.y == b.tint.y && a.tint.z == b.tint.z &&
           a.body_color.x == b.body_color.x && a.body_color.y == b.body_color.y && a.body_color.z == b.body_color.z &&
           a.shirt_color.x == b.shirt_color.x && a.shirt_color.y == b.shirt_color.y && a.shirt_color.z == b.shirt_color.z &&
           a.pants_color.x == b.pants_color.x && a.pants_color.y == b.pants_color.y && a.pants_color.z == b.pants_color.z;
}
bool animator_equal(const AvatarAnimator& a, const AvatarAnimator& b) {
    return a.current_clip == b.current_clip && a.queued_one_shot == b.queued_one_shot &&
           a.clip_time == b.clip_time && a.speed == b.speed && a.loop == b.loop &&
           a.paused == b.paused && a.crossfade_time == b.crossfade_time &&
           a.playback_authority == b.playback_authority &&
           a.locomotion_state == b.locomotion_state &&
           a.clip_start_tick == b.clip_start_tick && a.one_shot_clip == b.one_shot_clip &&
           a.one_shot_start_tick == b.one_shot_start_tick && a.one_shot_speed == b.one_shot_speed &&
           a.one_shot_seq == b.one_shot_seq &&
           a.locomotion_clips == b.locomotion_clips;
}
} // namespace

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
        a.has_appearance != b.has_appearance || a.has_animator != b.has_animator ||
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
    if (a.has_appearance && !appearance_equal(a.appearance, b.appearance)) {
        return false;
    }
    if (a.has_animator && !animator_equal(a.animator, b.animator)) {
        return false;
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
    if (a.has_appearance != b.has_appearance ||
        (a.has_appearance && !appearance_equal(a.appearance, b.appearance))) {
        m |= kEntityFieldAppearance;
    }
    if (a.has_animator != b.has_animator ||
        (a.has_animator && !animator_equal(a.animator, b.animator))) {
        m |= kEntityFieldAnimator;
    }
    return m;
}

void append_entity_json(std::ostringstream& ss, const EntitySnapshot& e, bool include_avatar) {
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

    if (include_avatar && e.has_appearance) {
        const AvatarAppearance& ap = e.appearance;
        ss << ",\n      \"avatar_appearance\": {\n";
        ss << "        \"model_asset\": \"" << json_escape(ap.model_asset) << "\",\n";
        ss << "        \"model_hash\": \"" << json_escape(ap.model_hash) << "\",\n";
        ss << "        \"scale\": " << ap.scale << ",\n";
        ss << "        \"height\": " << ap.height << ",\n";
        ss << "        \"tint\": [" << ap.tint.x << ", " << ap.tint.y << ", " << ap.tint.z << "],\n";
        ss << "        \"body_color\": [" << ap.body_color.x << ", " << ap.body_color.y << ", " << ap.body_color.z << "],\n";
        ss << "        \"shirt_color\": [" << ap.shirt_color.x << ", " << ap.shirt_color.y << ", " << ap.shirt_color.z << "],\n";
        ss << "        \"pants_color\": [" << ap.pants_color.x << ", " << ap.pants_color.y << ", " << ap.pants_color.z << "]\n";
        ss << "      }";
    }

    if (include_avatar && e.has_animator) {
        const AvatarAnimator& an = e.animator;
        ss << ",\n      \"avatar_animator\": {\n";
        ss << "        \"current_clip\": \"" << json_escape(an.current_clip) << "\",\n";
        ss << "        \"queued_one_shot\": \"" << json_escape(an.queued_one_shot) << "\",\n";
        ss << "        \"clip_time\": " << an.clip_time << ",\n";
        ss << "        \"speed\": " << an.speed << ",\n";
        ss << "        \"loop\": " << (an.loop ? "true" : "false") << ",\n";
        ss << "        \"paused\": " << (an.paused ? "true" : "false") << ",\n";
        ss << "        \"crossfade_time\": " << an.crossfade_time << ",\n";
        ss << "        \"playback_authority\": " << static_cast<unsigned>(an.playback_authority) << ",\n";
        ss << "        \"locomotion_state\": " << static_cast<unsigned>(an.locomotion_state) << ",\n";
        ss << "        \"clip_start_tick\": " << an.clip_start_tick << ",\n";
        ss << "        \"one_shot_clip\": \"" << json_escape(an.one_shot_clip) << "\",\n";
        ss << "        \"one_shot_start_tick\": " << an.one_shot_start_tick << ",\n";
        ss << "        \"one_shot_speed\": " << an.one_shot_speed << ",\n";
        ss << "        \"one_shot_seq\": " << an.one_shot_seq << ",\n";
        ss << "        \"locomotion_clips\": [";
        for (size_t li = 0; li < an.locomotion_clips.size(); ++li) {
            if (li) ss << ", ";
            ss << "\"" << json_escape(an.locomotion_clips[li]) << "\"";
        }
        ss << "]\n";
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
