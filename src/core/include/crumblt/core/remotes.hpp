#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

#include "crumblt/core/ecs.hpp"
#include "crumblt/core/json.hpp"
#include "crumblt/core/math.hpp"

namespace crumblt::remotes {

enum class RemoteKind : uint8_t { Event = 0, Function = 1 };
enum class RemoteSide : uint8_t { Server = 0, Client = 1 };

inline const char* kind_name(RemoteKind kind) {
    return kind == RemoteKind::Function ? "function" : "event";
}

struct RemoteLimits {
    size_t max_payload_bytes{16u * 1024u};
    size_t hard_payload_bytes{64u * 1024u};
    int max_depth{8};
    size_t max_table_entries{256};
    size_t max_string_bytes{16u * 1024u};
    double player_rate{30.0};
    double player_burst{60.0};
    double entity_rate{10.0};
    double entity_burst{20.0};
    size_t max_pending_invokes{64};
};

struct RemoteStats {
    uint64_t sent_fire{0};
    uint64_t sent_invoke{0};
    uint64_t received_fire{0};
    uint64_t received_invoke{0};
    uint64_t rejected_payload{0};
    uint64_t rejected_rate{0};
    uint64_t rejected_remote{0};
    uint64_t bytes_out{0};
    uint64_t bytes_in{0};
};

struct RemoteHooks {
    // Event delivery. caller_id is the calling player's avatar entity id on
    // the server, or 0 for server-originated traffic on the client.
    std::function<void(const std::string& name, const std::string& payload_json, uint32_t caller_id)> on_event;
    // Function delivery. Return true and set result_json on success; return
    // false and set error on failure. caller_id is 0 for server->client calls.
    std::function<bool(const std::string& name, const std::string& payload_json, uint32_t caller_id,
                       std::string& result_json, std::string& error)> on_invoke;
    // Result of an invoke this side sent. result_json is compact JSON ("null"
    // when absent). error is non-empty when ok is false.
    std::function<void(uint32_t cid, bool ok, const std::string& result_json, const std::string& error)> on_result;
    // Correlation-tagged asynchronous / delivery error (events have no result).
    std::function<void(uint32_t cid, const std::string& error)> on_error;
};

// Validates a JSON payload against the remote limits and returns its compact
// serialization. Errors are prefixed with ERR_SERIALIZE (or ERR_INVALID_ARG).
bool validate_payload(const std::string& payload_json, const RemoteLimits& limits,
                      std::string& canonical_out, std::string& error);
bool validate_payload_value(const json::Value& value, const RemoteLimits& limits,
                            std::string& canonical_out, std::string& error);

// Shared registry scan used by production resolvers: finds the lowest-id
// RemoteEvent/RemoteFunction entity whose Name matches and whose ClassTag
// matches the requested kind. Looks in id_to_entity when provided, otherwise
// scans the ECS ClassTag/Name views.
bool find_remote_entity_in_registry(const crumblt::Registry& registry,
                                    const std::unordered_map<uint32_t, entt::entity>* id_to_entity,
                                    const std::string& name, RemoteKind kind, uint32_t& out_id);

class RemoteRuntime {
public:
    explicit RemoteRuntime(RemoteSide side, RemoteLimits limits = {});

    RemoteSide side() const { return side_; }
    const RemoteLimits& limits() const { return limits_; }
    // Apply the manifest's clamped max_payload_bytes to serialized remote
    // payloads. Raises the hard parser cap when the manifest allows more.
    void set_max_payload_bytes(size_t bytes) {
        limits_.max_payload_bytes = bytes;
        if (limits_.hard_payload_bytes < bytes) limits_.hard_payload_bytes = bytes;
    }
    const RemoteStats& stats() const { return stats_; }
    void reset_stats() { stats_ = {}; }
    uint64_t rejected_serialize() const { return stats_.rejected_payload; }

    // Injectable clock (seconds). Server ticks call set_time(tick / 20.0).
    void set_time(double seconds);
    double time() const { return now_; }
    void advance(double seconds) { now_ += seconds; }

    void set_hooks(RemoteHooks hooks) { hooks_ = std::move(hooks); }
    RemoteHooks& hooks() { return hooks_; }

    void set_send_to_server(std::function<void(const std::string& json, bool reliable)> cb) {
        send_to_server_ = std::move(cb);
    }
    void set_send_to_client(std::function<void(uint32_t peer_id, const std::string& json, bool reliable)> cb) {
        send_to_client_ = std::move(cb);
    }
    void set_peer_provider(std::function<std::vector<uint32_t>()> cb) { peer_provider_ = std::move(cb); }
    void set_peer_position(std::function<bool(uint32_t, math::Vec3&)> cb) { peer_position_ = std::move(cb); }
    void set_remote_resolver(std::function<bool(const std::string&, RemoteKind, uint32_t&)> cb) {
        remote_resolver_ = std::move(cb);
    }

    // Optional explicit registry (used by tests and by script-created remotes;
    // production hosts also install a resolver that scans the ECS world).
    void register_remote(uint32_t entity_id, const std::string& name, RemoteKind kind);
    void unregister_remote(uint32_t entity_id);
    bool has_registered_remote(const std::string& name, RemoteKind kind) const;
    uint32_t registered_remote_id(const std::string& name, RemoteKind kind) const;

    // Client -> server calls (return false / 0 and fill error on local failure).
    bool client_fire_server(const std::string& name, RemoteKind kind, const std::string& payload_json,
                            bool reliable, std::string& error);
    uint32_t client_invoke_server(const std::string& name, RemoteKind kind, const std::string& payload_json,
                                  std::string& error);

    // Server -> client fan-out. peer_id is the recipient avatar entity id.
    bool server_fire_clients(uint32_t peer_id, const std::string& name, const std::string& payload_json,
                             bool reliable, std::string& error);
    bool server_fire_all(const std::string& name, const std::string& payload_json, bool reliable,
                         std::string& error);
    bool server_fire_radius(const math::Vec3& center, float radius, const std::string& name,
                            const std::string& payload_json, bool reliable, std::string& error);
    uint32_t server_invoke_client(uint32_t peer_id, const std::string& name, const std::string& payload_json,
                                  std::string& error);

    // Incoming wire packets. on_client_packet runs on the server with the
    // sender mapped to its joined player/avatar id; on_server_packet runs on
    // clients. Both accept either compact or pretty JSON.
    void on_client_packet(uint32_t peer_id, const std::string& json);
    void on_server_packet(const std::string& json);

    void on_peer_disconnect(uint32_t peer_id);
    void on_disconnect(const std::string& reason);

    // Test helper: whether an invoke correlation id is still pending locally.
    bool has_pending_invoke(uint32_t cid) const { return pending_local_.find(cid) != pending_local_.end(); }
    size_t pending_invoke_count() const { return pending_local_.size(); }

private:
    struct Bucket {
        double tokens{0.0};
        double last_time{0.0};
        bool initialized{false};
    };
    struct RemoteInfo {
        uint32_t entity_id{0};
        std::string name;
        RemoteKind kind{RemoteKind::Event};
    };
    struct Pending {
        uint32_t peer_id{0}; // server: target peer; client: 0
        RemoteKind kind{RemoteKind::Event};
        bool is_invoke{false};
    };

    static std::string key_for(const std::string& name, RemoteKind kind);
    bool resolve_remote(const std::string& name, RemoteKind kind, uint32_t& out_id, std::string& error) const;
    bool check_rate(uint32_t peer_id, uint32_t remote_id, std::string& error);
    bool validate_name(const std::string& name, std::string& error) const;
    void fail_pending(uint32_t cid, const std::string& error);
    void send_remote_error_to_server(uint32_t cid, const std::string& error);
    void send_remote_error_to_client(uint32_t peer_id, uint32_t cid, const std::string& error);
    void send_remote_result_to_client(uint32_t peer_id, uint32_t cid, bool ok,
                                      const std::string& payload_json, const std::string& error);
    void send_remote_result_to_server(uint32_t cid, bool ok, const std::string& payload_json,
                                      const std::string& error);
    void handle_client_packet_inner(uint32_t peer_id, const std::string& json);
    void handle_server_packet_inner(const std::string& json);
    void handle_remote_result(const json::Value& root, bool from_client, uint32_t peer_id);
    void handle_remote_error(const json::Value& root, bool from_client, uint32_t peer_id);
    void handle_remote_fire(const json::Value& root);
    void handle_remote_invoke(const json::Value& root);
    void handle_remote_call(const json::Value& root, uint32_t peer_id);
    void notify_error(uint32_t cid, const std::string& error);
    void notify_result(uint32_t cid, bool ok, const std::string& payload_json, const std::string& error);

    RemoteSide side_;
    RemoteLimits limits_;
    RemoteStats stats_;
    RemoteHooks hooks_;
    double now_{0.0};
    uint32_t next_cid_{1};

    std::function<void(const std::string&, bool)> send_to_server_;
    std::function<void(uint32_t, const std::string&, bool)> send_to_client_;
    std::function<std::vector<uint32_t>()> peer_provider_;
    std::function<bool(uint32_t, math::Vec3&)> peer_position_;
    std::function<bool(const std::string&, RemoteKind, uint32_t&)> remote_resolver_;

    std::unordered_map<uint32_t, RemoteInfo> registry_by_id_;
    std::unordered_map<std::string, uint32_t> registry_by_key_;
    std::unordered_map<uint32_t, Bucket> player_buckets_;
    std::unordered_map<uint32_t, Bucket> entity_buckets_;
    std::unordered_map<uint32_t, Pending> pending_local_;
};

} // namespace crumblt::remotes
