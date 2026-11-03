#pragma once

#include <entt/entt.hpp>
#include "crumblt/core/ecs/components.hpp"
#include "crumblt/core/ecs/snapshot.hpp"

namespace crumblt {
    // Re-export common ECS aliases
    using Registry = entt::registry;
    using Entity = entt::entity;
    constexpr auto NullEntity = entt::null;
    using WorldSnapshot = ecs::WorldSnapshot;
    using EntitySnapshot = ecs::EntitySnapshot;
} // namespace crumblt
