#pragma once

#include <cstdint>
#include <string>

namespace crumblt::room {

struct RoomSummary {
    std::string room_name{"Untitled Room"};
    uint32_t max_occupants{64};
    size_t entity_count{0};
};

// Strictly validates uploaded JSON against the ECS room snapshot schema:
// syntax, root object, entities array, and every known component's field
// types/array lengths. Returns false and a clear error message on rejection.
bool validate_room_json(const std::string& text, std::string& error,
                        RoomSummary* summary = nullptr);

} // namespace crumblt::room
