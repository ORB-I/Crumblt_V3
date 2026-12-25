#pragma once
#include "crumblt/core/ecs/snapshot.hpp"
#include <sstream>
namespace crumblt::ecs::snapshot_write {
void append_entity_json(std::ostringstream& ss, const EntitySnapshot& e);
bool entity_snapshot_equal(const EntitySnapshot& a, const EntitySnapshot& b);
} // namespace crumblt::ecs::snapshot_write
