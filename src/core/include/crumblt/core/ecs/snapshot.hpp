#pragma once

#include <string>
#include <vector>
#include <cstdint>
#include <optional>
#include <entt/entt.hpp>
#include "crumblt/core/ecs/components.hpp"

namespace crumblt::ecs {

struct EntitySnapshot {
    uint32_t id{0};
    bool has_transform{false};
    Transform transform;
    bool has_mesh{false};
    Mesh mesh;
    bool has_avatar{false};
    Avatar avatar;
    bool has_script{false};
    Script script;
    bool has_space{false};
    Space space;
};

struct WorldSnapshot {
    uint64_t tick{0};
    std::string room_name{"Room-Alpha"};
    std::vector<EntitySnapshot> entities;

    std::string to_json() const;
    static bool from_json(const std::string& json_str, WorldSnapshot& out_snapshot);

    // Captures all entities in the registry that have Transform (and Mesh if present)
    static WorldSnapshot capture(const entt::registry& registry, uint64_t tick = 0, const std::string& room_name = "Room-Alpha");

    // Applies or updates the entity state into a target registry
    void apply_to(entt::registry& registry) const;

    // File persistence for complete ECS registry state
    bool save_to_file(const std::string& filepath) const;
    static bool load_from_file(const std::string& filepath, WorldSnapshot& out_snapshot);
    static WorldSnapshot create_default();
    void print_summary() const;
};

} // namespace crumblt::ecs
