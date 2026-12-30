#include "crumblt/core/ecs/entity_class.hpp"
#include "crumblt/core/ecs/components.hpp"
#include "crumblt/core/ecs/snapshot.hpp"

namespace crumblt::ecs {

namespace {
const std::vector<EntityClassInfo> kClasses = {
    {EntityClass::Entity, "Entity", "Base physical entity: Name, Transform, Placement.",
     true, true, false, false, false, false, false, false, false},
    {EntityClass::Part, "Part", "Visible physical part: Entity + Mesh + BoxCollider.",
     true, true, true, true, false, false, false, false, false},
    {EntityClass::Script, "Script", "Script entity with no Transform (Server/Client/Replicated/Editor context).",
     true, false, false, false, true, false, false, false, false},
    {EntityClass::ModuleScript, "ModuleScript", "Reusable Luau module with no Transform; never auto-runs, loaded with require().",
     true, false, false, false, true, false, false, false, false, true},
    {EntityClass::Sun, "Sun", "Non-physical atmosphere sun (key light).",
     true, false, false, false, false, true, false, false, false},
    {EntityClass::PostEffect, "PostEffect", "Non-physical full-screen post effect.",
     true, false, false, false, false, false, true, false, false},
    {EntityClass::Light, "Light", "Editor-only light emitter: emits from its position along its Transform rotation.",
     true, true, false, false, false, false, false, false, true},
    {EntityClass::Avatar, "Avatar", "Runtime player avatar (not convertible).",
     false, true, false, false, false, false, false, true, false},
};
} // namespace

const std::vector<EntityClassInfo>& entity_classes() { return kClasses; }

const EntityClassInfo& entity_class_info(EntityClass cls) {
    for (const auto& info : kClasses) {
        if (info.cls == cls) return info;
    }
    return kClasses.front();
}

EntityClass entity_class_of(const entt::registry& registry, entt::entity entity) {
    if (entity == entt::null || !registry.valid(entity)) return EntityClass::Entity;
    if (registry.try_get<Avatar>(entity) != nullptr) return EntityClass::Avatar;
    if (registry.try_get<PostEffect>(entity) != nullptr) return EntityClass::PostEffect;
    if (registry.try_get<SunField>(entity) != nullptr) return EntityClass::Sun;
    if (registry.try_get<Light>(entity) != nullptr) return EntityClass::Light;
    if (registry.try_get<Mesh>(entity) != nullptr) return EntityClass::Part;
    if (const auto* script = registry.try_get<Script>(entity);
        script != nullptr && registry.try_get<Transform>(entity) == nullptr) {
        return script->is_module ? EntityClass::ModuleScript : EntityClass::Script;
    }
    return EntityClass::Entity;
}

bool set_entity_class(entt::registry& registry, entt::entity entity, EntityClass target,
                      std::string* error) {
    if (entity == entt::null || !registry.valid(entity)) {
        if (error) *error = "entity is no longer valid";
        return false;
    }
    const EntityClassInfo& info = entity_class_info(target);
    if (!info.convertible) {
        if (error) *error = std::string("class '") + info.name + "' is runtime-only and cannot be assigned";
        return false;
    }

    // Remove components the target class does not own.
    if (!info.has_transform) registry.remove<Transform>(entity);
    if (!info.has_mesh) registry.remove<Mesh>(entity);
    if (!info.has_collider) registry.remove<BoxCollider>(entity);
    if (!info.has_script) registry.remove<Script>(entity);
    if (!info.has_sun) registry.remove<SunField>(entity);
    if (!info.has_post) registry.remove<PostEffect>(entity);
    if (!info.has_avatar) registry.remove<Avatar>(entity);
    if (!info.has_light) registry.remove<Light>(entity);

    // Add missing base defaults without clobbering existing components.
    if (!registry.all_of<Name>(entity)) registry.emplace<Name>(entity, "Entity");
    if (!registry.all_of<Placement>(entity)) {
        registry.emplace<Placement>(entity, Placement{0, false, "Workspace"});
    }
    if (info.has_transform && !registry.all_of<Transform>(entity)) {
        registry.emplace<Transform>(entity, math::Vec3{0.0f, 0.0f, 0.0f});
    }
    if (info.has_mesh && !registry.all_of<Mesh>(entity)) registry.emplace<Mesh>(entity);
    if (info.has_collider && !registry.all_of<BoxCollider>(entity)) registry.emplace<BoxCollider>(entity);
    if (info.has_script && !registry.all_of<Script>(entity)) registry.emplace<Script>(entity);
    if (info.has_script) {
        if (auto* sc = registry.try_get<Script>(entity)) sc->is_module = info.is_module_script;
    }
    if (info.has_sun && !registry.all_of<SunField>(entity)) registry.emplace<SunField>(entity);
    if (info.has_post && !registry.all_of<PostEffect>(entity)) registry.emplace<PostEffect>(entity);
    if (info.has_light && !registry.all_of<Light>(entity)) registry.emplace<Light>(entity);

    // Placement: keep service unless the entity leaves Lighting for a
    // physical class; always detach from the old parent.
    Placement& pl = registry.get<Placement>(entity);
    std::string svc = canonical_service_name(pl.service.empty() ? std::string{"Workspace"} : pl.service);
    const bool non_physical_effect = info.has_sun || info.has_post;
    if (!non_physical_effect && svc == "Lighting") svc = "Workspace";
    pl.service = svc;
    pl.has_parent = false;
    pl.parent_id = 0;
    return true;
}

} // namespace crumblt::ecs
