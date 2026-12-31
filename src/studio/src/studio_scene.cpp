#include "studio_all.hpp"
#include "crumblt/core/avatar_animation.hpp"
#include <GL/gl.h>
#include <cmath>
#include <iostream>
#include <fstream>
#include <filesystem>
namespace crumblt::studio_scene {
using crumblt::studio_types::AssetCache;
using crumblt::studio_types::Camera;
using crumblt::studio_types::Ray;
using crumblt::studio_types::ViewportRect;
;

// Rotates the editor camera in place (free look). The camera position is
// unchanged; only the look direction rotates while preserving the current
// look distance so picking and gizmo matrices remain consistent.
void camera_free_look(Camera& camera, float delta_x, float delta_y) {
    const crumblt::math::Vec3 offset = camera.target - camera.pos;
    const float distance = std::max(0.5f, offset.length());
    const crumblt::math::Vec3 forward = offset.length() > 1e-5f
        ? offset.normalized() : crumblt::math::Vec3(0.0f, 0.0f, -1.0f);
    float yaw = std::atan2(-forward.x, -forward.z);
    float pitch = std::asin(std::max(-1.0f, std::min(1.0f, forward.y)));
    constexpr float kLookSensitivity = 0.0045f;
    yaw -= delta_x * kLookSensitivity;
    pitch = std::max(-1.5f, std::min(1.5f, pitch - delta_y * kLookSensitivity));
    const float cos_pitch = std::cos(pitch);
    const crumblt::math::Vec3 look_dir(
        -cos_pitch * std::sin(yaw),
        std::sin(pitch),
        -cos_pitch * std::cos(yaw));
    camera.target = camera.pos + look_dir * distance;
}

;

// --- Imported asset cache (glTF/GLB models + textures) -------------------

;

// Uploads a decoded RGBA texture to OpenGL (call only with an active GL context).
unsigned int upload_texture_gl(const crumblt::assets::TextureData& texture) {
    if (texture.width <= 0 || texture.height <= 0 || texture.rgba.empty()) return 0;
    GLuint id = 0;
    glGenTextures(1, &id);
    glBindTexture(GL_TEXTURE_2D, id);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, texture.width, texture.height, 0,
                 GL_RGBA, GL_UNSIGNED_BYTE, texture.rgba.data());
    glBindTexture(GL_TEXTURE_2D, 0);
    return static_cast<unsigned int>(id);
}

// Local-space bounds used for picking and selection outlines. Imported
// models use their real AABB; built-in primitives keep the unit cube.
void entity_local_bounds(const crumblt::Registry& registry, entt::entity entity,
                         AssetCache& assets, crumblt::math::Vec3& out_min,
                         crumblt::math::Vec3& out_max) {
    out_min = crumblt::math::Vec3(-0.5f, -0.5f, -0.5f);
    out_max = crumblt::math::Vec3(0.5f, 0.5f, 0.5f);
    const auto* avatar = registry.try_get<crumblt::ecs::Avatar>(entity);
    const auto* mesh = registry.try_get<crumblt::ecs::Mesh>(entity);
    if (avatar || !mesh || mesh->mesh_asset.empty()) return;
    if (!crumblt::assets::is_model_path(mesh->mesh_asset)) return;
    AssetCache::ModelEntry* entry = assets.get_model(mesh->mesh_asset);
    if (!entry || !entry->loaded || !entry->data.has_geometry) return;
    out_min = entry->data.bounds_min;
    out_max = entry->data.bounds_max;
    // Guard against flat/empty bounds along an axis so the entity stays pickable.
    for (int axis = 0; axis < 3; ++axis) {
        float* mn = axis == 0 ? &out_min.x : (axis == 1 ? &out_min.y : &out_min.z);
        float* mx = axis == 0 ? &out_max.x : (axis == 1 ? &out_max.y : &out_max.z);
        if (*mx - *mn < 0.01f) {
            const float c = (*mn + *mx) * 0.5f;
            *mn = c - 0.005f;
            *mx = c + 0.005f;
        }
    }
}

// --- Viewport camera + mouse picking helpers ----------------------------

crumblt::math::Vec3 cross3(const crumblt::math::Vec3& a, const crumblt::math::Vec3& b) {
    return crumblt::math::Vec3(
        a.y * b.z - a.z * b.y,
        a.z * b.x - a.x * b.z,
        a.x * b.y - a.y * b.x);
}

crumblt::math::Vec3 rotate_by_quat(const crumblt::math::Quat& q, const crumblt::math::Vec3& v) {
    const crumblt::math::Vec3 u(q.x, q.y, q.z);
    const crumblt::math::Vec3 t = cross3(u, v) * 2.0f;
    return v + t * q.w + cross3(u, t);
}

crumblt::math::Quat quat_conjugate_normalized(const crumblt::math::Quat& q) {
    const float len = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    if (len < 1e-8f) return crumblt::math::Quat::identity();
    return crumblt::math::Quat(-q.x / len, -q.y / len, -q.z / len, q.w / len);
}

;

// Builds a world-space picking ray from the mouse position, matching the
// 60 degree perspective projection used by render_scene_3d().
Ray camera_mouse_ray(const Camera& camera, const ViewportRect& viewport, const ImVec2& mouse) {
    const crumblt::math::Vec3 forward = (camera.target - camera.pos).normalized();
    crumblt::math::Vec3 right = cross3(forward, crumblt::math::Vec3(0.0f, 1.0f, 0.0f));
    if (right.length() < 1e-5f) right = crumblt::math::Vec3(1.0f, 0.0f, 0.0f);
    right = right.normalized();
    const crumblt::math::Vec3 up = cross3(right, forward).normalized();

    const float ndc_x = ((mouse.x - viewport.x) / std::max(1.0f, viewport.width)) * 2.0f - 1.0f;
    const float ndc_y = 1.0f - ((mouse.y - viewport.y) / std::max(1.0f, viewport.height)) * 2.0f;
    const float aspect = viewport.width / std::max(1.0f, viewport.height);
    const float tan_half_fov = std::tan(60.0f * 0.5f * 0.017453292519943295f);

    Ray ray;
    ray.origin = camera.pos;
    ray.direction = (forward + right * (ndc_x * aspect * tan_half_fov) +
                     up * (ndc_y * tan_half_fov)).normalized();
    return ray;
}

// Intersects a world-space ray with an entity's oriented local-space bounds.
bool ray_intersects_bounds(const Ray& ray, const crumblt::ecs::Transform& tf,
                           const crumblt::math::Vec3& bounds_min,
                           const crumblt::math::Vec3& bounds_max, float& out_t) {
    const crumblt::math::Quat inv_rotation = quat_conjugate_normalized(tf.rotation);
    const crumblt::math::Vec3 local_origin =
        rotate_by_quat(inv_rotation, ray.origin - tf.position);
    const crumblt::math::Vec3 local_dir = rotate_by_quat(inv_rotation, ray.direction);

    const float origin[3] = { local_origin.x, local_origin.y, local_origin.z };
    const float dir[3] = { local_dir.x, local_dir.y, local_dir.z };
    const float scale[3] = { tf.scale.x, tf.scale.y, tf.scale.z };
    const float bmin[3] = { bounds_min.x, bounds_min.y, bounds_min.z };
    const float bmax[3] = { bounds_max.x, bounds_max.y, bounds_max.z };

    float tmin = 0.0f;
    float tmax = 1e30f;
    for (int axis = 0; axis < 3; ++axis) {
        float axis_scale = scale[axis];
        if (std::fabs(axis_scale) < 1e-6f) {
            axis_scale = (axis_scale < 0.0f) ? -1e-6f : 1e-6f;
        }
        const float lo = std::min(bmin[axis], bmax[axis]);
        const float hi = std::max(bmin[axis], bmax[axis]);
        const float o = origin[axis] / axis_scale;
        const float d = dir[axis] / axis_scale;
        if (std::fabs(d) < 1e-8f) {
            if (o < lo || o > hi) return false;
        } else {
            float t1 = (lo - o) / d;
            float t2 = (hi - o) / d;
            if (t1 > t2) std::swap(t1, t2);
            tmin = std::max(tmin, t1);
            tmax = std::min(tmax, t2);
            if (tmin > tmax) return false;
        }
    }
    if (tmax < 0.0f) return false;
    out_t = (tmin > 0.0f) ? tmin : tmax;
    return true;
}

entt::entity pick_entity_under_mouse(const crumblt::Registry& registry, AssetCache& assets,
                                     const Camera& camera, const ViewportRect& viewport,
                                     const ImVec2& mouse) {
    if (!viewport.valid || viewport.width < 1.0f || viewport.height < 1.0f) return entt::null;
    const Ray ray = camera_mouse_ray(camera, viewport, mouse);

    entt::entity best = entt::null;
    float best_t = 1e30f;
    auto view = registry.view<crumblt::ecs::Transform>();
    for (auto entity : view) {
        const auto& tf = registry.get<crumblt::ecs::Transform>(entity);
        const auto* mesh = registry.try_get<crumblt::ecs::Mesh>(entity);
        const auto* avatar = registry.try_get<crumblt::ecs::Avatar>(entity);
        if (!avatar && mesh && !mesh->is_visible) continue;

        crumblt::math::Vec3 bounds_min, bounds_max;
        entity_local_bounds(registry, entity, assets, bounds_min, bounds_max);

        float t = 0.0f;
        if (ray_intersects_bounds(ray, tf, bounds_min, bounds_max, t) && t < best_t) {
            best_t = t;
            best = entity;
        }
    }
    return best;
}

bool ray_plane_y(const Ray& ray, float plane_y, crumblt::math::Vec3& out_hit) {
    if (std::fabs(ray.direction.y) < 1e-6f) return false;
    const float t = (plane_y - ray.origin.y) / ray.direction.y;
    if (t < 0.0f) return false;
    out_hit = ray.origin + ray.direction * t;
    return true;
}

// Ground point (y = plane_y) under a viewport pixel; falls back to the camera target.
crumblt::math::Vec3 viewport_ground_point(const Camera& camera, const ViewportRect& viewport,
                                          const ImVec2& mouse, float plane_y) {
    if (viewport.valid) {
        const Ray ray = camera_mouse_ray(camera, viewport, mouse);
        crumblt::math::Vec3 hit;
        if (ray_plane_y(ray, plane_y, hit) &&
            std::fabs(hit.x) < 200.0f && std::fabs(hit.z) < 200.0f) {
            return hit;
        }
    }
    return crumblt::math::Vec3(camera.target.x, plane_y, camera.target.z);
}

// --- Entity authoring helpers -------------------------------------------

std::string entity_display_name(const crumblt::Registry& registry, entt::entity entity) {
    if (const auto* name = registry.try_get<crumblt::ecs::Name>(entity); name && !name->value.empty()) {
        return name->value;
    }
    if (const auto* avatar = registry.try_get<crumblt::ecs::Avatar>(entity)) {
        return "Avatar: " + avatar->username;
    }
    if (const auto* mesh = registry.try_get<crumblt::ecs::Mesh>(entity)) {
        return mesh->mesh_asset;
    }
    return "Entity #" + std::to_string(static_cast<uint32_t>(entity));
}

std::string sanitize_entity_name(const std::string& raw) {
    const size_t begin = raw.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos) return {};
    const size_t end = raw.find_last_not_of(" \t\r\n");
    std::string out;
    out.reserve(end - begin + 1);
    for (size_t i = begin; i <= end; ++i) {
        const unsigned char ch = static_cast<unsigned char>(raw[i]);
        if (ch < 0x20) continue; // strip control characters
        out += raw[i];
    }
    return out;
}

std::string next_entity_name(const crumblt::Registry& registry) {
    auto name_view = registry.view<const crumblt::ecs::Name>();
    for (int index = 1; index < 100000; ++index) {
        const std::string candidate = "Entity " + std::to_string(index);
        bool taken = false;
        for (auto [entity, name] : name_view.each()) {
            (void)entity;
            if (name.value == candidate) {
                taken = true;
                break;
            }
        }
        if (!taken) return candidate;
    }
    return "Entity";
}

namespace {
bool is_auto_entity_name(const std::string& name) {
    static const std::string prefix = "Entity ";
    if (name.size() <= prefix.size() || name.compare(0, prefix.size(), prefix) != 0) return false;
    for (size_t i = prefix.size(); i < name.size(); ++i) {
        if (name[i] < '0' || name[i] > '9') return false;
    }
    return true;
}
} // namespace

std::string next_script_name(const crumblt::Registry& registry, bool is_module) {
    const std::string base = is_module ? "ModuleScript" : "Script";
    auto name_view = registry.view<const crumblt::ecs::Name>();
    auto name_taken = [&](const std::string& candidate) {
        for (auto [entity, name] : name_view.each()) {
            (void)entity;
            if (name.value == candidate) return true;
        }
        return false;
    };
    if (!name_taken(base)) return base;
    for (int index = 2; index < 100000; ++index) {
        const std::string candidate = base + " " + std::to_string(index);
        if (!name_taken(candidate)) return candidate;
    }
    return base;
}

std::string next_unique_entity_name(const crumblt::Registry& registry, const std::string& base) {
    const std::string stem = base.empty() ? std::string{"Entity"} : base;
    auto name_view = registry.view<const crumblt::ecs::Name>();
    auto name_taken = [&](const std::string& candidate) {
        for (auto [entity, name] : name_view.each()) {
            (void)entity;
            if (name.value == candidate) return true;
        }
        return false;
    };
    if (!name_taken(stem)) return stem;
    for (int index = 2; index < 100000; ++index) {
        const std::string candidate = stem + " " + std::to_string(index);
        if (!name_taken(candidate)) return candidate;
    }
    return stem;
}

void name_script_from_class(crumblt::Registry& registry, entt::entity entity, bool is_module) {
    if (entity == entt::null || !registry.valid(entity)) return;
    auto* name = registry.try_get<crumblt::ecs::Name>(entity);
    if (!name) return;
    if (!is_auto_entity_name(name->value)) return;
    name->value = next_script_name(registry, is_module);
}

entt::entity create_named_entity(crumblt::Registry& registry, const std::string& name,
                                 const crumblt::math::Vec3& position) {
    entt::entity entity = registry.create();
    registry.emplace<crumblt::ecs::Name>(entity, name);
    registry.emplace<crumblt::ecs::Transform>(entity, position);
    registry.emplace<crumblt::ecs::Placement>(entity, crumblt::ecs::Placement{0, false, "Workspace"});
    return entity;
}

void rename_entity(crumblt::Registry& registry, entt::entity entity, const std::string& raw_name) {
    if (entity == entt::null || !registry.valid(entity)) return;
    const std::string clean = sanitize_entity_name(raw_name);
    if (clean.empty()) return;
    if (auto* name = registry.try_get<crumblt::ecs::Name>(entity)) {
        name->value = clean;
    } else {
        registry.emplace<crumblt::ecs::Name>(entity, clean);
    }
}

entt::entity duplicate_entity(crumblt::Registry& registry, entt::entity source) {
    if (source == entt::null || !registry.valid(source)) return entt::null;

    entt::entity copy = registry.create();

    const bool atmosphere_effect = registry.try_get<crumblt::ecs::SunField>(source) != nullptr ||
                                   registry.try_get<crumblt::ecs::PostEffect>(source) != nullptr;
    if (const auto* transform = registry.try_get<crumblt::ecs::Transform>(source)) {
        auto copy_transform = *transform;
        copy_transform.position.x += 0.75f;
        registry.emplace<crumblt::ecs::Transform>(copy, copy_transform);
    } else if (!atmosphere_effect) {
        // Non-effects keep a Transform so bare/script entities stay placeable
        // in World; atmosphere effects are non-physical and stay Transform-less.
        registry.emplace<crumblt::ecs::Transform>(copy, crumblt::math::Vec3{});
    }

    if (const auto* mesh = registry.try_get<crumblt::ecs::Mesh>(source)) {
        registry.emplace<crumblt::ecs::Mesh>(copy, *mesh);
    }
    if (const auto* collider = registry.try_get<crumblt::ecs::BoxCollider>(source)) {
        registry.emplace<crumblt::ecs::BoxCollider>(copy, *collider);
    } else if (registry.try_get<crumblt::ecs::Mesh>(copy)) {
        registry.emplace<crumblt::ecs::BoxCollider>(copy);
    }
    if (const auto* sun = registry.try_get<crumblt::ecs::SunField>(source)) {
        registry.emplace<crumblt::ecs::SunField>(copy, *sun);
    }
    if (const auto* post = registry.try_get<crumblt::ecs::PostEffect>(source)) {
        registry.emplace<crumblt::ecs::PostEffect>(copy, *post);
    }
    if (const auto* light = registry.try_get<crumblt::ecs::Light>(source)) {
        registry.emplace<crumblt::ecs::Light>(copy, *light);
    }
    if (const auto* script = registry.try_get<crumblt::ecs::Script>(source)) {
        registry.emplace<crumblt::ecs::Script>(copy, *script);
    }

    if (const auto* pl = registry.try_get<crumblt::ecs::Placement>(source)) {
        registry.emplace<crumblt::ecs::Placement>(copy, *pl);
    } else {
        registry.emplace<crumblt::ecs::Placement>(copy, crumblt::ecs::Placement{0, false, entity_service(registry, source)});
    }

    std::string base_name = entity_display_name(registry, source);
    if (base_name.empty()) base_name = "Entity";
    registry.emplace<crumblt::ecs::Name>(copy, base_name + " Copy");
    return copy;
}

void delete_entity(crumblt::Registry& registry, entt::entity entity) {
    if (entity == entt::null || !registry.valid(entity)) return;
    registry.destroy(entity);
}

namespace {
std::string next_free_name(const crumblt::Registry& registry, const std::string& stem) {
    auto name_view = registry.view<const crumblt::ecs::Name>();
    for (int index = 1; index < 100000; ++index) {
        const std::string candidate = stem + " " + std::to_string(index);
        bool taken = false;
        for (auto [entity, name] : name_view.each()) {
            (void)entity;
            if (name.value == candidate) { taken = true; break; }
        }
        if (!taken) return candidate;
    }
    return stem;
}

// Default hello-world server script, in the existing WAT shape
// (scripts/demo_ugc.wat). The first tick logs once; edit freely in the
// Script Editor pane -- this is just a starting point, not a sandbox.
const char* kDefaultServerScriptWat =
    ";; Crumblt server script (generated by Studio).\n"
    ";; Exports: init, on_tick, on_user_enter, on_user_leave.\n"
    ";; Edit in the Script Editor pane; Save writes back to scripts/.\n"
    ";; Host imports live under the env module (see scripts/demo_ugc.wat).\n"
    "(module\n"
    "  (import \"env\" \"get_users\" (func $get_users (result i32)))\n"
    "  (memory (export \"memory\") 1)\n"
    "  (global $greeted (mut i32) (i32.const 0))\n"
    "  (func (export \"init\")\n"
    "    (call $get_users)\n"
    "    drop)\n"
    "  (func (export \"on_tick\")\n"
    "    (if (i32.eqz (global.get $greeted))\n"
    "      (then\n"
    "        (global.set $greeted (i32.const 1))\n"
    "        (call $get_users)\n"
    "        drop)))\n"
    "  (func (export \"on_user_enter\") (param i32 i32 i32 i32))\n"
    "  (func (export \"on_user_leave\") (param i32 i32 i32 i32)))\n";
// Default hello-world server script (Luau twin of the WASM template
// above, same exports). env.* is bound 1:1 with the WASM host ABI;
// optional rx/ry/rz rotation args are Luau-only sugar.
const char* kDefaultServerScriptLuau =
    "-- Crumblt server script (generated by Studio, Luau).\n"
    "-- Exports: init, on_tick(dt), on_user_enter, on_user_leave.\n"
    "-- Edit in the Script Editor pane; Save writes back to scripts/.\n"
    "-- print/warn go to the Developer Console (and the server log).\n"
    "local greeted = false\n"
    "\n"
    "function init()\n"
    "  print('Crumblt Luau script started')\n"
    "end\n"
    "\n"
    "function on_tick(dt)\n"
    "  if not greeted and env.get_users() > 0 then\n"
    "    greeted = true\n"
    "    print('Hello from Luau on_tick!')\n"
    "  end\n"
    "end\n"
    "\n"
    "function on_user_enter(user_id)\n"
    "  print('user entered:', user_id)\n"
    "end\n"
    "\n"
    "function on_user_leave(user_id)\n"
    "end\n";


// Default ModuleScript (Luau): returns a table; require() it from any
// Luau script (require(id), require('Name'), require('scripts/foo.luau')).
const char* kDefaultModuleScriptLuau =
    "-- Crumblt ModuleScript (Luau, generated by Studio).\n"
    "-- Runs once per requiring script. Functions defined here are the exports\n"
    "-- (no return needed; a returned value overrides them).\n"
    "-- Require from a script: local m = require('sm.Name') then m.init()\n"
    "-- where sm = services.ServerModules (use shared.Name in Shared).\n"
    "\n"
    "function init()\n"
    "  print('Hello world')\n"
    "end\n";
// Default ModuleScript (WASM/WAT): valid module shell. The Luau require()
// registry is Luau-only, so WASM ModuleScripts cannot be required.
const char* kDefaultModuleScriptWat =
    ";; Crumblt ModuleScript (WASM, generated by Studio).\n"
    ";; ModuleScripts are require-able from Luau only.\n"
    "(module\n"
    "  (memory (export \"memory\") 1)\n"
    "  (func (export \"init\")))\n";

std::string default_script_template(bool luau, bool is_module) {
    if (is_module) return luau ? kDefaultModuleScriptLuau : kDefaultModuleScriptWat;
    return luau ? kDefaultServerScriptLuau : kDefaultServerScriptWat;
}

std::string script_module_stem(const std::string& name) {
    std::string out;
    for (char ch : name) {
        const unsigned char uch = static_cast<unsigned char>(ch);
        if (uch >= 'A' && uch <= 'Z') out += static_cast<char>(uch - 'A' + 'a');
        else if ((uch >= 'a' && uch <= 'z') || (uch >= '0' && uch <= '9') || ch == '_') out += ch;
        else if (ch == ' ' || ch == '-') { if (!out.empty() && out.back() != '_') out += '_'; }
    }
    while (!out.empty() && out.back() == '_') out.pop_back();
    if (out.empty()) out = "script";
    return out;
}
} // namespace

entt::entity create_part(crumblt::Registry& registry, const std::string& name, const crumblt::math::Vec3& position, const std::string& service) {
    entt::entity entity = registry.create();
    registry.emplace<crumblt::ecs::Name>(entity, name);
    registry.emplace<crumblt::ecs::Transform>(entity, position);
    registry.emplace<crumblt::ecs::Mesh>(entity);
    registry.emplace<crumblt::ecs::BoxCollider>(entity);
    registry.emplace<crumblt::ecs::Placement>(entity, crumblt::ecs::Placement{0, false, service});
    return entity;
}

entt::entity create_avatar_entity(crumblt::Registry& registry, const std::string& name,
                                  const crumblt::math::Vec3& position,
                                  const std::string& service) {
    entt::entity entity = registry.create();
    registry.emplace<crumblt::ecs::Name>(entity, name);
    registry.emplace<crumblt::ecs::Transform>(entity, position);
    registry.emplace<crumblt::ecs::Avatar>(entity, std::string{}, name, 0u);
    registry.emplace<crumblt::ecs::AvatarAppearance>(entity, crumblt::avatar::default_animated_appearance());
    registry.emplace<crumblt::ecs::AvatarAnimator>(entity, crumblt::avatar::default_avatar_animator());
    registry.emplace<crumblt::ecs::Mesh>(entity, "models/avatar_capsule.obj", "materials/player.mat");
    const std::string svc = crumblt::ecs::canonical_service_name(service.empty() ? std::string{"Workspace"} : service);
    registry.emplace<crumblt::ecs::Placement>(entity, crumblt::ecs::Placement{0, false, svc});
    return entity;
}

entt::entity create_sun(crumblt::Registry& registry, const std::string& name,
                        const std::string& service, const crumblt::math::Vec3& direction) {
    entt::entity entity = registry.create();
    registry.emplace<crumblt::ecs::Name>(entity, name);
    crumblt::ecs::SunField sf;
    sf.direction = direction;
    registry.emplace<crumblt::ecs::SunField>(entity, sf);
    // Non-physical atmosphere effect: no Transform, no mesh, no marker.
    const std::string svc = crumblt::ecs::canonical_service_name(service.empty() ? std::string{"Lighting"} : service);
    registry.emplace<crumblt::ecs::Placement>(entity, crumblt::ecs::Placement{0, false, svc});
    return entity;
}

entt::entity create_post_effect(crumblt::Registry& registry, const std::string& name, const std::string& kind, const std::string& service) {
    entt::entity entity = registry.create();
    registry.emplace<crumblt::ecs::Name>(entity, name);
    crumblt::ecs::PostEffect pe;
    pe.kind = kind;
    if (kind == "fog") { pe.strength = 0.35f; pe.color = crumblt::math::Vec3{0.55f, 0.62f, 0.75f}; }
    else if (kind == "colorgrade") { pe.strength = 0.6f; pe.color = crumblt::math::Vec3{1.08f, 0.96f, 0.82f}; }
    else if (kind == "invert") { pe.strength = 1.0f; }
    else if (kind == "vignette") { pe.strength = 0.9f; }
    // Non-physical atmosphere effect: no Transform, no mesh, no marker.
    registry.emplace<crumblt::ecs::PostEffect>(entity, pe);
    const std::string svc = crumblt::ecs::canonical_service_name(service.empty() ? std::string{"Lighting"} : service);
    registry.emplace<crumblt::ecs::Placement>(entity, crumblt::ecs::Placement{0, false, svc});
    return entity;
}

entt::entity create_light(crumblt::Registry& registry, const std::string& name,
                          const crumblt::math::Vec3& position,
                          const std::string& service,
                          const crumblt::math::Quat& rotation) {
    entt::entity entity = registry.create();
    registry.emplace<crumblt::ecs::Name>(entity, name);
    crumblt::ecs::Transform tf;
    tf.position = position;
    tf.rotation = rotation;
    registry.emplace<crumblt::ecs::Transform>(entity, tf);
    registry.emplace<crumblt::ecs::Light>(entity);
    // No Mesh / BoxCollider / Avatar / Script: the light has no physical body.
    const std::string svc = crumblt::ecs::canonical_service_name(service.empty() ? std::string{"Workspace"} : service);
    registry.emplace<crumblt::ecs::Placement>(entity, crumblt::ecs::Placement{0, false, svc});
    return entity;
}

entt::entity create_script_entity(crumblt::Registry& registry, const std::string& name,
                                  const std::string& service, const std::string& runtime,
                                  const std::string& context, bool is_module) {
    const bool luau = runtime == "luau";
    const std::string source = default_script_template(luau, is_module);
    entt::entity entity = registry.create();
    registry.emplace<crumblt::ecs::Name>(entity, name);
    registry.emplace<crumblt::ecs::Placement>(entity, crumblt::ecs::Placement{0, false, service});
    const std::string stem = script_module_stem(name);
    const std::string module_path = "scripts/" + stem + (luau ? ".luau" : ".wat");
    {
        std::error_code ec;
        std::filesystem::create_directories("scripts", ec);
        std::ofstream out(module_path, std::ios::binary | std::ios::trunc);
        if (out.is_open()) out << source;
    }
    crumblt::ecs::Script script;
    script.module_path = module_path;
    script.script_context = context.empty() ? std::string("Server") : context;
    if (is_module) {
        script.script_context = "Module";
    } else {
        crumblt::ecs::ScriptContext parsed = crumblt::ecs::ScriptContext::Server;
        if (crumblt::ecs::script_context_from_name(script.script_context, parsed)) {
            if (parsed == crumblt::ecs::ScriptContext::Module) script.is_module = true;
            script.script_context = crumblt::ecs::script_context_name(parsed);
        }
    }
    script.runtime = luau ? "luau" : "wasm";
    script.is_module = is_module || script.is_module;
    script.script_source = source;
    registry.emplace<crumblt::ecs::Script>(entity, std::move(script));
    return entity;
}

entt::entity create_server_script(crumblt::Registry& registry, const std::string& name, const std::string& service,
                                 const std::string& runtime) {
    return create_script_entity(registry, name, service, runtime, "Server", false);
}

void ensure_script_defaults(crumblt::Registry& registry, entt::entity entity, const std::string& runtime) {
    if (entity == entt::null || !registry.valid(entity)) return;
    auto* script = registry.try_get<crumblt::ecs::Script>(entity);
    if (!script) return;
    const std::string rt = runtime.empty() ? (script->runtime.empty() ? std::string{"wasm"} : script->runtime) : runtime;
    const bool luau = rt == "luau";
    script->runtime = luau ? "luau" : "wasm";
    {
        crumblt::ecs::ScriptContext parsed = crumblt::ecs::ScriptContext::Server;
        if (script->script_context.empty()) {
            script->script_context = script->is_module ? "Module" : "Server";
        } else if (crumblt::ecs::script_context_from_name(script->script_context, parsed)) {
            if (parsed == crumblt::ecs::ScriptContext::Module) script->is_module = true;
            script->script_context = script->is_module ? "Module"
                                                       : crumblt::ecs::script_context_name(parsed);
        }
    }
    const bool seeded_source = script->script_source.empty();
    if (seeded_source) script->script_source = default_script_template(luau, script->is_module);
    if (script->module_path.empty()) {
        const std::string stem = script_module_stem(entity_display_name(registry, entity));
        script->module_path = "scripts/" + stem + (luau ? ".luau" : ".wat");
    }
    std::error_code ec;
    const std::filesystem::path target(script->module_path);
    if (seeded_source || !std::filesystem::exists(target, ec)) {
        if (target.has_parent_path()) std::filesystem::create_directories(target.parent_path(), ec);
        std::ofstream out(target, std::ios::binary | std::ios::trunc);
        if (out.is_open()) out << script->script_source;
    }
}

bool entity_is_script_only(const crumblt::Registry& registry, entt::entity entity) {
    if (entity == entt::null || !registry.valid(entity)) return false;
    return registry.try_get<crumblt::ecs::Script>(entity) != nullptr &&
           registry.try_get<crumblt::ecs::Transform>(entity) == nullptr &&
           registry.try_get<crumblt::ecs::Mesh>(entity) == nullptr &&
           registry.try_get<crumblt::ecs::Avatar>(entity) == nullptr;
}



// --- Service placement (slice 3.5): canonical service of an entity --------
// Entities without a Placement component default to Workspace root children
// (v1/flat compat). Display names are Crumblt-native; wire names canonical.
std::string entity_service(const crumblt::Registry& registry, entt::entity entity) {
    if (auto* pl = registry.try_get<crumblt::ecs::Placement>(entity)) {
        return crumblt::ecs::canonical_service_name(pl->service);
    }
    return "Workspace";
}

bool set_entity_service(crumblt::Registry& registry, entt::entity entity,
                        const std::string& canonical_service, std::string& error) {
    if (entity == entt::null || !registry.valid(entity)) { error = "entity is no longer valid"; return false; }
    const std::string canon = crumblt::ecs::canonical_service_name(canonical_service);
    bool has_transform = registry.try_get<crumblt::ecs::Transform>(entity) != nullptr;
    const bool has_mesh = registry.try_get<crumblt::ecs::Mesh>(entity) != nullptr;
    const bool has_avatar = registry.try_get<crumblt::ecs::Avatar>(entity) != nullptr;
    const bool has_script = registry.try_get<crumblt::ecs::Script>(entity) != nullptr;
    const bool has_sun = registry.try_get<crumblt::ecs::SunField>(entity) != nullptr;
    const bool has_post = registry.try_get<crumblt::ecs::PostEffect>(entity) != nullptr;
    // Moving a pure atmosphere effect into Lighting strips its physical
    // Transform; a legacy Sun with a Transform keeps its look by baking the
    // old position (direction toward light) into SunField::direction.
    if (canon == "Lighting" && (has_sun || has_post) && has_transform &&
        !has_mesh && !has_avatar && !has_script) {
        if (auto* sun = registry.try_get<crumblt::ecs::SunField>(entity)) {
            if (const auto* tf = registry.try_get<crumblt::ecs::Transform>(entity)) {
                if (tf->position.length() > 1e-5f) sun->direction = tf->position;
            }
        }
        registry.remove<crumblt::ecs::Transform>(entity);
        has_transform = false;
    }
    const std::string name = entity_display_name(registry, entity);
    const std::string path = "entities/" + name + ".service";
    const std::string err = crumblt::ecs::validate_service_placement(
        canon, has_transform, has_mesh, has_avatar, has_script, path, has_sun, has_post);
    if (!err.empty()) { error = err + " (rejected; no fallback applied)"; return false; }
    // Slice 5: Script.context matrix (Studio moves may carry Editor scripts,
    // so studio_only=true here; shipped room JSON still rejects Editor).
    if (const auto* scr = registry.try_get<crumblt::ecs::Script>(entity)) {
        crumblt::ecs::ScriptContext ctx;
        const std::string cname = crumblt::ecs::script_context_from_name(scr->script_context, ctx)
            ? crumblt::ecs::script_context_name(ctx) : scr->script_context;
        if (!crumblt::ecs::script_context_from_name(scr->script_context, ctx)) {
            error = path + ".script.context: unknown Script.context \"" + scr->script_context + "\" (rejected; no fallback applied)";
            return false;
        }
        const std::string cerr = crumblt::ecs::validate_script_context_placement(ctx, canon, "entities/" + name, true);
        if (!cerr.empty()) { error = cerr + " (rejected; no fallback applied)"; return false; }
        (void)cname;
    }
    crumblt::ecs::Placement pl;
    if (auto* old = registry.try_get<crumblt::ecs::Placement>(entity)) pl = *old;
    pl.service = canon;
    pl.has_parent = false;
    pl.parent_id = 0;
    registry.emplace_or_replace<crumblt::ecs::Placement>(entity, pl);
    return true;
}

bool set_entity_parent(crumblt::Registry& registry, entt::entity entity, uint32_t parent_id, std::string& error) {
    if (entity == entt::null || !registry.valid(entity)) { error = "entity is no longer valid"; return false; }
    const uint32_t self_id = static_cast<uint32_t>(entity);
    const std::string name = entity_display_name(registry, entity);
    const std::string path = "entities/" + name;
    if (parent_id == self_id) { error = path + ".parent_id: entity cannot parent itself"; return false; }
    entt::entity parent = registry.valid(static_cast<entt::entity>(parent_id))
        ? static_cast<entt::entity>(parent_id) : entt::null;
    if (parent_id != 0 && parent == entt::null) { error = path + ".parent_id: parent " + std::to_string(parent_id) + " not found"; return false; }
    // Cycle check: walk up from parent.
    {
        entt::entity cur = parent;
        std::unordered_set<uint32_t> guard;
        while (cur != entt::null && registry.valid(cur)) {
            const uint32_t cid = static_cast<uint32_t>(cur);
            if (cid == self_id) { error = path + ".parent_id: move would create a cycle"; return false; }
            if (!guard.insert(cid).second) break;
            const auto* pl = registry.try_get<crumblt::ecs::Placement>(cur);
            cur = (pl && pl->has_parent && registry.valid(static_cast<entt::entity>(pl->parent_id)))
                ? static_cast<entt::entity>(pl->parent_id) : entt::null;
        }
    }
    // Open parenting: cross-service parents are allowed (child keeps its own
    // service; replication still gates on the child service).
    const std::string svc = entity_service(registry, entity);
    const std::string psvc = parent == entt::null ? std::string{} : entity_service(registry, parent);
    if (parent != entt::null && !crumblt::ecs::service_allows_children(psvc)) {
        error = path + ".parent_id: " + psvc + " (Atmosphere) holds settings and non-physical effects and takes no children";
        return false;
    }
    crumblt::ecs::Placement pl;
    if (auto* old = registry.try_get<crumblt::ecs::Placement>(entity)) pl = *old;
    pl.service = svc;
    pl.has_parent = parent != entt::null;
    pl.parent_id = parent_id;
    registry.emplace_or_replace<crumblt::ecs::Placement>(entity, pl);
    return true;
}

} // namespace crumblt::studio_scene


namespace crumblt::studio_types::studio_scene_fwd {
std::string entity_display_name(const crumblt::Registry& registry, entt::entity entity) { return crumblt::studio_scene::entity_display_name(registry, entity); }
}
