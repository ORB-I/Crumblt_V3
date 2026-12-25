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
    bool has_name{false};
    Name name;
    bool has_transform{false};
    Transform transform;
    bool has_mesh{false};
    Mesh mesh;
    bool has_collider{false};
    BoxCollider collider;
    bool has_avatar{false};
    Avatar avatar;
    bool has_script{false};
    Script script;
    bool has_space{false};
    Space space;
    bool has_ugc_owner{false};
    UgcOwner ugc_owner;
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

// Authoritative state delta relative to a previous baseline snapshot.
struct WorldDelta {
    bool is_delta{true};
    uint64_t base_tick{0};
    uint64_t tick{0};
    std::string room_name{"Room-Alpha"};
    std::vector<uint32_t> removed_ids;
    std::vector<EntitySnapshot> entities;

    bool empty() const { return removed_ids.empty() && entities.empty(); }

    std::string to_json() const;
    static bool from_json(const std::string& json_str, WorldDelta& out_delta);
    static WorldDelta capture_delta(const WorldSnapshot& baseline, const WorldSnapshot& current);

    // Applies the delta onto a full snapshot (upserts changed entities, removes deleted IDs).
    void apply_to_snapshot(WorldSnapshot& snapshot) const;
};

} // namespace crumblt::ecs
