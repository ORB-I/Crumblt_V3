#pragma once

#include <cstdint>
#include <string>
#include <vector>
#include "crumblt/core/ecs/components.hpp"

namespace crumblt::ecs {

// Data-driven component schema (Phase 2b item 4). The Studio Inspector
// iterates this table instead of hand-written per-component blocks, and
// snapshot/room-schema evolution can grow from the same field list.
// `offset` is the offsetof() of the bound member; value access goes
// through the typed draw function in the Inspector (no void* writes).

enum class FieldKind : uint8_t {
    String,        // std::string
    Vec3,          // math::Vec3 (DragFloat3)
    Color3,        // math::Vec3 (ColorEdit3)
    Float,         // float
    Bool,          // bool
    UInt32,        // uint32_t
    UInt64,        // uint64_t
    Int64,         // int64_t
    EulerDeg,      // Transform::rotation only (quaternion displayed as euler)
    Multiline,     // std::string, InputTextMultiline (Script source)
};

struct FieldSchema {
    const char* name;        // Inspector label
    FieldKind kind;
    size_t offset;           // offsetof(component, field)
    float drag_speed{0.1f};  // Float/Vec3
    float drag_min{0.0f};
    float drag_max{0.0f};
    bool has_range{false};
};

struct ComponentSchema {
    const char* name;
    const char* component;   // "Transform"/"Mesh"/... (Inspector header)
    // field pointer + count; filled by component_schemas()
    const FieldSchema* fields{nullptr};
    size_t field_count{0};
};

const std::vector<ComponentSchema>& component_schemas();

} // namespace crumblt::ecs