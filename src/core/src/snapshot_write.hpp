#pragma once
#include "crumblt/core/ecs/snapshot.hpp"
#include <sstream>
namespace crumblt::ecs::snapshot_write {
void append_entity_json(std::ostringstream& ss, const EntitySnapshot& e, bool include_avatar = true);
bool entity_snapshot_equal(const EntitySnapshot& a, const EntitySnapshot& b);
// Bitmask of kEntityField* components that differ between baseline and
// current (for compact partial binary deltas). 0 = identical.
uint16_t entity_changed_fields(const EntitySnapshot& baseline, const EntitySnapshot& current);
} // namespace crumblt::ecs::snapshot_write
