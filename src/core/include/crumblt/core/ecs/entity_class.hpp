#pragma once

#include <cstdint>
#include <string>
#include <vector>
#include <entt/entt.hpp>

namespace crumblt::ecs {

// Core entity archetypes ("base classes"). Every entity is one of these:
// a class owns its required base components; any other component present is
// an attached extra. Classes are shared by the editor Inspector and the
// snapshot/schema layer so all entity types have one editable definition.
enum class EntityClass : uint8_t {
    Entity,
    Part,
    Script,
    ModuleScript,
    Sun,
    PostEffect,
    Light,
    Avatar,
};

struct EntityClassInfo {
    EntityClass cls;
    const char* name;
    const char* description;
    bool convertible;   // selectable as a conversion target in Studio
    bool has_transform;
    bool has_mesh;
    bool has_collider;
    bool has_script;
    bool has_sun;
    bool has_post;
    bool has_avatar;
    bool has_light;
    bool is_module_script{false}; // Script class variant: ModuleScript
};

const std::vector<EntityClassInfo>& entity_classes();
const EntityClassInfo& entity_class_info(EntityClass cls);
EntityClass entity_class_of(const entt::registry& registry, entt::entity entity);

// Convert an entity to the target class. Removes components the class does
// not own, adds missing class defaults without clobbering existing ones,
// keeps UgcOwner/Name/Placement, clears any parent, and moves an entity out
// of Lighting to Workspace when the target is not a non-physical effect.
// Non-convertible targets (Avatar) are rejected.
bool set_entity_class(entt::registry& registry, entt::entity entity, EntityClass target,
                      std::string* error = nullptr);

} // namespace crumblt::ecs
