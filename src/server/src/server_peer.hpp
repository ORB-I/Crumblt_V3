#pragma once
#include <cstdint>
#include <deque>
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
    // Recent FILTERED snapshots sent to this peer (oldest..newest). The back
    // entry is the current delta baseline. Bounded ring so a resync_request
    // naming a tick the client still holds can be answered with a delta from
    // that snapshot instead of a full keyframe.
    std::deque<crumblt::ecs::WorldSnapshot> sent_history;
    void push_sent_snapshot(crumblt::ecs::WorldSnapshot snap) {
        sent_history.push_back(std::move(snap));
        // 64 snapshots ~= 3.2 s at 20 Hz. Comfortably covers the client's
        // 2 s resync-request retry window so a lost recovery delta still
        // resolves via history instead of falling back to a full keyframe.
        constexpr size_t kMaxSentHistory = 64;
        while (sent_history.size() > kMaxSentHistory) sent_history.pop_front();
    }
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
    // M2 remotes opt-in: client advertised "remotes":1 in join_request.
    // Legacy clients keep remotes off and never receive ClassTag in binary
    // snapshots (their binary parser predates the class field).
    bool remotes{false};
    // M4 avatar animation opt-in: client advertised "avatar_anim_v1":1.
    // Legacy clients never receive AvatarAppearance/AvatarAnimator in
    // snapshots/deltas and keep the capsule look (Addendum B10).
    bool avatar_anim{false};
    // M5 GUI opt-in advertisement ("gui_v1":1); echoed in join_accepted.
    bool gui{false};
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
