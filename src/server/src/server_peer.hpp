#pragma once
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>
#include "crumblt/core/ecs.hpp"
#include "crumblt/core/ecs/snapshot.hpp"
#include "crumblt/core/math.hpp"
namespace crumblt::server_peer {
struct RoomRuntimePaths {
    bool room_mode{false};
    std::string room_id;
    std::filesystem::path rooms_dir;
    std::filesystem::path room_dir;
    std::filesystem::path room_json;
    std::filesystem::path state_json;
    std::filesystem::path status_json;
    std::filesystem::path persist_path;
};
struct PeerReplicationState {
    bool has_baseline{false};
    crumblt::ecs::WorldSnapshot baseline;
};
struct PeerSession {
    PeerReplicationState rep;
    bool joined{false};
    bool legacy{false};
    bool join_rejected{false};
    std::string token;
    std::string token_tag;
    std::string user_id;
    std::string username;
    uint32_t entity_id{0};
};
bool is_valid_room_id_value(const std::string& id);
uint32_t world_max_occupants(const crumblt::Registry& registry);
crumblt::math::Vec3 world_spawn_position(const crumblt::Registry& registry, size_t index);
crumblt::ecs::WorldSnapshot capture_persistent_snapshot(const crumblt::Registry& registry, uint64_t tick, const std::string& room_name);
} // namespace crumblt::server_peer
