#pragma once
#include "studio_types.hpp"
#include "crumblt/core/ecs.hpp"
namespace crumblt::studio_headless {
int run_headless_self_tests(crumblt::Registry& registry, crumblt::studio_types::AssetCache& asset_cache, entt::entity& selected_entity);
} // namespace crumblt::studio_headless
