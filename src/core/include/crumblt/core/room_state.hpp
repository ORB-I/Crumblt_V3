#pragma once

#include <string>
#include <vector>
#include <cstdint>
#include "crumblt/core/math.hpp"

namespace crumblt {

struct EntityState {
    uint32_t id{0};
    std::string name;
    math::Transform transform;
};

struct RoomState {
    std::string room_name{"DefaultRoom"};
    uint64_t tick{0};
    std::vector<EntityState> entities;

    static RoomState create_default();
    std::string to_json() const;
    static bool from_json(const std::string& json_str, RoomState& out_state);

    bool save_to_file(const std::string& filepath) const;
    static bool load_from_file(const std::string& filepath, RoomState& out_state);
    void print() const;
};

} // namespace crumblt
