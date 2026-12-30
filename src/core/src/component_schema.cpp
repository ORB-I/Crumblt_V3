#include "crumblt/core/ecs/component_schema.hpp"
#include <cstddef>

namespace crumblt::ecs {

namespace {
// Field tables. Order = Inspector display order (mirrors the previous
// hand-written blocks). Rotation is the Transform euler cache field.
const FieldSchema kTransformFields[] = {
    {"Position", FieldKind::Vec3, offsetof(Transform, position), 0.1f},
    {"Rotation", FieldKind::EulerDeg, offsetof(Transform, rotation)},
    {"Scale", FieldKind::Vec3, offsetof(Transform, scale), 0.1f, 0.01f, 100.0f, true},
};
const FieldSchema kMeshFields[] = {
    {"Asset", FieldKind::String, offsetof(Mesh, mesh_asset)},
    {"Material", FieldKind::String, offsetof(Mesh, material_id)},
    {"Tint Color", FieldKind::Color3, offsetof(Mesh, tint_color)},
    {"Visible", FieldKind::Bool, offsetof(Mesh, is_visible)},
    {"Cast Shadows", FieldKind::Bool, offsetof(Mesh, cast_shadows)},
};
const FieldSchema kAvatarFields[] = {
    {"User ID", FieldKind::String, offsetof(Avatar, user_id)},
    {"Username", FieldKind::String, offsetof(Avatar, username)},
    {"Peer ID", FieldKind::UInt32, offsetof(Avatar, peer_id)},
    {"Eye Height", FieldKind::Float, offsetof(Avatar, eye_height), 0.05f, 0.5f, 3.0f, true},
    {"Grounded", FieldKind::Bool, offsetof(Avatar, is_grounded)},
    {"Last Input Sent Ms", FieldKind::Int64, offsetof(Avatar, last_input_sent_ms)},
    {"Last Input Seq", FieldKind::UInt64, offsetof(Avatar, last_input_seq)},
    {"Acked Input Seq", FieldKind::UInt64, offsetof(Avatar, acked_input_seq)},
    {"Acked Tick", FieldKind::UInt64, offsetof(Avatar, acked_tick)},
};
const FieldSchema kScriptFields[] = {
    {"Module", FieldKind::String, offsetof(Script, module_path)},
    {"Source", FieldKind::Multiline, offsetof(Script, script_source)},
    {"Context", FieldKind::String, offsetof(Script, script_context)},
    {"Runtime", FieldKind::String, offsetof(Script, runtime)},
    {"Fuel Limit", FieldKind::UInt64, offsetof(Script, fuel_limit)},
    {"Active", FieldKind::Bool, offsetof(Script, is_active)},
    {"Tick Interval", FieldKind::UInt32, offsetof(Script, tick_interval)},
    {"Module Script", FieldKind::Bool, offsetof(Script, is_module)},
};
const FieldSchema kSpaceFields[] = {
    {"Space ID", FieldKind::String, offsetof(Space, space_id)},
    {"Space Name", FieldKind::String, offsetof(Space, name)},
    {"Gravity", FieldKind::Vec3, offsetof(Space, gravity), 0.1f},
    {"Bounds Min", FieldKind::Vec3, offsetof(Space, bounds_min), 0.5f},
    {"Bounds Max", FieldKind::Vec3, offsetof(Space, bounds_max), 0.5f},
    {"Max Occupants", FieldKind::UInt32, offsetof(Space, max_occupants)},
};
const FieldSchema kNameFields[] = {
    {"Value", FieldKind::String, offsetof(Name, value)},
};
const FieldSchema kColliderFields[] = {
    {"Center", FieldKind::Vec3, offsetof(BoxCollider, center), 0.1f},
    {"Half Extents", FieldKind::Vec3, offsetof(BoxCollider, half_extents), 0.1f},
    {"Static", FieldKind::Bool, offsetof(BoxCollider, is_static)},
};
const FieldSchema kUgcOwnerFields[] = {
    {"Script ID", FieldKind::String, offsetof(UgcOwner, script_id)},
    {"Instance Generation", FieldKind::UInt64, offsetof(UgcOwner, instance_generation)},
    {"Owner Entity ID", FieldKind::UInt32, offsetof(UgcOwner, owner_entity_id)},
};
const FieldSchema kSunFields[] = {
    {"Intensity", FieldKind::Float, offsetof(SunField, intensity), 0.05f, 0.0f, 4.0f, true},
    {"Color", FieldKind::Color3, offsetof(SunField, color)},
    {"Cast Shadows", FieldKind::Bool, offsetof(SunField, cast_shadows)},
    {"Direction", FieldKind::Vec3, offsetof(SunField, direction)},
};
const FieldSchema kPostFields[] = {
    {"Kind", FieldKind::String, offsetof(PostEffect, kind)},
    {"Enabled", FieldKind::Bool, offsetof(PostEffect, enabled)},
    {"Strength", FieldKind::Float, offsetof(PostEffect, strength), 0.02f, 0.0f, 4.0f, true},
    {"Color", FieldKind::Color3, offsetof(PostEffect, color)},
    {"Priority", FieldKind::Int64, offsetof(PostEffect, priority)},
};
const FieldSchema kLightFields[] = {
    {"Enabled", FieldKind::Bool, offsetof(Light, enabled)},
    {"Intensity", FieldKind::Float, offsetof(Light, intensity), 0.05f, 0.0f, 100.0f, true},
    {"Color", FieldKind::Color3, offsetof(Light, color)},
    {"Range", FieldKind::Float, offsetof(Light, range), 0.1f, 0.1f, 1000.0f, true},
    {"Cone Angle", FieldKind::Float, offsetof(Light, cone_angle), 0.5f, 1.0f, 180.0f, true},
};
const FieldSchema kPlacementFields[] = {
    {"Parent ID", FieldKind::UInt32, offsetof(Placement, parent_id)},
    {"Has Parent", FieldKind::Bool, offsetof(Placement, has_parent)},
    {"Service", FieldKind::String, offsetof(Placement, service)},
};

template <size_t N>
ComponentSchema make_schema(const char* name, const FieldSchema (&fields)[N]) {
    return ComponentSchema{name, name, fields, N};
}
} // namespace

const std::vector<ComponentSchema>& component_schemas() {
    static const std::vector<ComponentSchema> schemas = {
        make_schema("Transform", kTransformFields),
        make_schema("Mesh", kMeshFields),
        make_schema("Avatar", kAvatarFields),
        make_schema("Script", kScriptFields),
        make_schema("Space", kSpaceFields),
        make_schema("Name", kNameFields),
        make_schema("BoxCollider", kColliderFields),
        make_schema("UgcOwner", kUgcOwnerFields),
        make_schema("Placement", kPlacementFields),
        make_schema("SunField", kSunFields),
        make_schema("PostEffect", kPostFields),
        make_schema("Light", kLightFields),
    };
    return schemas;
}

} // namespace crumblt::ecs