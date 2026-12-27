#pragma once
#include <cstdint>
#include <filesystem>
#include <string>
#include <unordered_set>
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
    // Interest (Phase 2b item 1): ids kept last tick (hysteresis prev set)
    // + wire counters surfaced in status.json.
    std::unordered_set<uint32_t> interest_kept;
    uint64_t sent_packets{0};
    uint64_t sent_bytes{0};
    uint32_t last_visible_entities{0};
};
struct PeerSession {
    PeerReplicationState rep;
    // Item 2 binary wire: true only when the peer advertised it in
    // join_request ("binary_wire":1). Default false = JSON (released
    // clients unchanged). Late-join snapshot at CONNECT is always JSON.
    bool binary_wire{false};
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
