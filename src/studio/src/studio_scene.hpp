#pragma once
#include "studio_types.hpp"
namespace crumblt::studio_scene {
using crumblt::studio_types::AssetCache;
using crumblt::studio_types::Camera;
using crumblt::studio_types::Ray;
using crumblt::studio_types::ViewportRect;
void camera_free_look(Camera& camera, float delta_x, float delta_y);
unsigned int upload_texture_gl(const crumblt::assets::TextureData& texture);
void entity_local_bounds(const crumblt::Registry& registry, entt::entity entity, AssetCache& assets, crumblt::math::Vec3& out_min, crumblt::math::Vec3& out_max);
crumblt::math::Vec3 cross3(const crumblt::math::Vec3& a, const crumblt::math::Vec3& b);
crumblt::math::Vec3 rotate_by_quat(const crumblt::math::Quat& q, const crumblt::math::Vec3& v);
crumblt::math::Quat quat_conjugate_normalized(const crumblt::math::Quat& q);
Ray camera_mouse_ray(const Camera& camera, const ViewportRect& viewport, const ImVec2& mouse);
bool ray_intersects_bounds(const Ray& ray, const crumblt::ecs::Transform& tf, const crumblt::math::Vec3& bounds_min, const crumblt::math::Vec3& bounds_max, float& out_t);
entt::entity pick_entity_under_mouse(const crumblt::Registry& registry, AssetCache& assets, const Camera& camera, const ViewportRect& viewport, const ImVec2& mouse);
bool ray_plane_y(const Ray& ray, float plane_y, crumblt::math::Vec3& out_hit);
crumblt::math::Vec3 viewport_ground_point(const Camera& camera, const ViewportRect& viewport, const ImVec2& mouse, float plane_y = 0.0f);
std::string entity_display_name(const crumblt::Registry& registry, entt::entity entity);
std::string sanitize_entity_name(const std::string& raw);
std::string next_entity_name(const crumblt::Registry& registry);
// Unique display name for a newly added entity: base if free, else base 2/3/...
std::string next_unique_entity_name(const crumblt::Registry& registry, const std::string& base);
// Default display name for a newly added script: "Script" or "ModuleScript",
// with a numeric suffix ("Script 2", ...) when the base name is already used.
std::string next_script_name(const crumblt::Registry& registry, bool is_module);
// Renames an entity that still has an auto-generated "Entity N" name to the
// script type name, so script entities are recognizable in the hierarchy.
void name_script_from_class(crumblt::Registry& registry, entt::entity entity, bool is_module);
entt::entity create_named_entity(crumblt::Registry& registry, const std::string& name, const crumblt::math::Vec3& position);
void rename_entity(crumblt::Registry& registry, entt::entity entity, const std::string& raw_name);
entt::entity duplicate_entity(crumblt::Registry& registry, entt::entity source);
void delete_entity(crumblt::Registry& registry, entt::entity entity);
entt::entity create_part(crumblt::Registry& registry, const std::string& name, const crumblt::math::Vec3& position, const std::string& service);
// Atmosphere effects are non-physical: they carry no Transform and live in
// the Lighting (Atmosphere) service by default. Sun direction points toward
// the light.
entt::entity create_sun(crumblt::Registry& registry, const std::string& name,
                        const std::string& service = "Lighting",
                        const crumblt::math::Vec3& direction = crumblt::math::Vec3{-0.45f, 0.65f, 1.0f});
entt::entity create_post_effect(crumblt::Registry& registry, const std::string& name,
                                const std::string& kind, const std::string& service = "Lighting");
// Light entities have no physical geometry: only Name, Transform (position +
// aim through rotation; local -Z is the emission direction), Light and
// Placement. Lives in Workspace by default (Lighting rejects Transforms).
// Animated avatar entity: Name, Transform, Avatar, default AvatarAppearance
// and AvatarAnimator, plus the legacy capsule Mesh fallback, in Workspace.
entt::entity create_avatar_entity(crumblt::Registry& registry, const std::string& name,
                                  const crumblt::math::Vec3& position,
                                  const std::string& service = "Workspace");
entt::entity create_light(crumblt::Registry& registry, const std::string& name,
                          const crumblt::math::Vec3& position,
                          const std::string& service = "Workspace",
                          const crumblt::math::Quat& rotation = crumblt::math::Quat{});
entt::entity create_script_entity(crumblt::Registry& registry, const std::string& name,
                                  const std::string& service, const std::string& runtime = "wasm",
                                  const std::string& context = "Server", bool is_module = false);
entt::entity create_server_script(crumblt::Registry& registry, const std::string& name, const std::string& service,
                                 const std::string& runtime = "wasm");
// Seeds starter source/module file when an entity is converted to a Script
// class with an empty module (runtime "wasm" or "luau").
void ensure_script_defaults(crumblt::Registry& registry, entt::entity entity, const std::string& runtime = "wasm");
bool entity_is_script_only(const crumblt::Registry& registry, entt::entity entity);
std::string entity_service(const crumblt::Registry& registry, entt::entity entity);
bool set_entity_service(crumblt::Registry& registry, entt::entity entity, const std::string& canonical_service, std::string& error);
bool set_entity_parent(crumblt::Registry& registry, entt::entity entity, uint32_t parent_id, std::string& error);
} // namespace crumblt::studio_scene
