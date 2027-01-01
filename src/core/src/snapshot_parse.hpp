#pragma once
#include "crumblt/core/ecs/snapshot.hpp"
#include "crumblt/core/json.hpp"
namespace crumblt::ecs::snapshot_parse {
bool valid_utf8_no_nul(const std::string& s);
bool validate_snapshot_semantics(WorldSnapshot& snapshot, bool check_parent_order = true);
bool validate_delta_semantics(WorldDelta& delta, bool compact = false);
bool parse_snapshot_value(const json::Value& root, WorldSnapshot& result);
} // namespace crumblt::ecs::snapshot_parse
