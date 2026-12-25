#pragma once
#include "crumblt/core/ecs/snapshot.hpp"
#include "crumblt/core/json.hpp"
namespace crumblt::ecs::snapshot_parse {
bool parse_snapshot_value(const json::Value& root, WorldSnapshot& result);
} // namespace crumblt::ecs::snapshot_parse
