#pragma once
#include <chrono>
#include <cstdint>
#include <string>
#include "crumblt/core/net_ws.hpp"
#include "crumblt/core/ecs.hpp"
#include "crumblt/core/ecs/snapshot.hpp"
namespace crumblt::client_session {
struct SessionState {
    ENetHost* host = nullptr; ENetPeer* peer = nullptr; std::string ip; uint16_t port = 0; std::string ws_url; std::string room_id; std::string resolved_room_id; std::string username; std::string face_name; std::string token; std::string user_id; uint32_t entity_id = 0; int players = 0; int max_occupants = 0;
    enum class Phase { Connecting, AwaitingAccept, AwaitingSnapshot, Joined, Failed }; Phase phase = Phase::Connecting; std::string error; std::chrono::steady_clock::time_point phase_start{std::chrono::steady_clock::now()}; bool connected = false; bool accepted = false; bool rejected = false; bool disconnected = false; bool has_snapshot = false; std::string starter_gui_json; bool has_starter_gui = false; crumblt::Registry registry; crumblt::WorldSnapshot snapshot; int received_count = 0; int dropped_count = 0; int processed_count = 0;
};
extern std::string g_join_bearer;
void fail_session(SessionState& session, const std::string& error);
void teardown_connection(SessionState& session, bool graceful);
bool begin_connection(SessionState& session, const std::string& ip, uint16_t port, const std::string& token, const std::string& username, const std::string& requested_room, const std::string& ws_url, std::string& error);
void send_join_request(ENetPeer* peer, ENetHost* host, const std::string& token, const std::string& username);
void handle_handshake_event(SessionState& session, const ENetEvent& event, const std::string& log_name);
void update_handshake_timeout(SessionState& session);
bool blocking_connect_and_join(SessionState& session, const std::string& ip, uint16_t port, const std::string& token, const std::string& username, const std::string& requested_room, const std::string& ws_url, const std::string& log_name, std::string& error);
} // namespace crumblt::client_session
