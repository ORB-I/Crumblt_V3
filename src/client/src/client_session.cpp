#include "client_session.hpp"
#include "crumblt/core/http_client.hpp"
#include "crumblt/core/io.hpp"
#include "crumblt/core/json.hpp"
#include "crumblt/core/gui.hpp"
#include "crumblt/core/net_ws.hpp"
#include <iostream>
namespace crumblt::client_session {
// ============================================================================
// Join protocol / session lifecycle helpers
// ============================================================================


void fail_session(SessionState& session, const std::string& error) {
    if (session.phase == SessionState::Phase::Joined ||
        session.phase == SessionState::Phase::Failed) {
        return;
    }
    session.phase = SessionState::Phase::Failed;
    session.error = error;
}

void teardown_connection(SessionState& session, bool graceful) {
    if (session.host) {
        ENetPeer* peer = session.peer;
        if (peer && graceful &&
            (peer->state == ENET_PEER_STATE_CONNECTED ||
             peer->state == ENET_PEER_STATE_DISCONNECTING)) {
            enet_peer_disconnect(peer, 0);
            const auto deadline = std::chrono::steady_clock::now() +
                                  std::chrono::milliseconds(250);
            while (peer->state != ENET_PEER_STATE_DISCONNECTED &&
                   peer->state != ENET_PEER_STATE_ZOMBIE &&
                   std::chrono::steady_clock::now() < deadline) {
                ENetEvent event;
                const int rc = enet_host_service(session.host, &event, 10);
                if (rc > 0) {
                    if (event.type == ENET_EVENT_TYPE_RECEIVE) {
                        enet_packet_destroy(event.packet);
                    } else if (event.type == ENET_EVENT_TYPE_DISCONNECT) {
                        break;
                    }
                }
            }
        }
        if (peer) enet_peer_disconnect_now(peer, 0);
        enet_host_flush(session.host);
        enet_host_destroy(session.host);
    }
    session.host = nullptr;
    session.peer = nullptr;
    session.connected = false;
}

std::string g_join_bearer;

bool begin_connection(SessionState& session,
                             const std::string& ip,
                             uint16_t port,
                             const std::string& token,
                             const std::string& username,
                             const std::string& requested_room,
                             const std::string& ws_url,
                             std::string& error) {
    teardown_connection(session, false);
    session = SessionState{};
    std::string target_url = ws_url;
    if (target_url.empty()) {
        target_url = "ws://" + (ip.empty() ? std::string(crumblt::io::kLoopbackHost) : ip) + ":" +
                     std::to_string(port) + "/";
    }
    const bool ws_scheme = target_url.rfind("ws://", 0) == 0;
    const bool wss_scheme = target_url.rfind("wss://", 0) == 0;
    {
        std::string url_error;
        crumblt::http::SecureUrlPolicy policy;
#ifdef CRUMBLT_ALLOW_PLAINTEXT_REMOTE
        policy.allow_plaintext_remote = true;
#endif
        if (ws_scheme && !crumblt::http::validate_secure_url(target_url, false, policy, url_error)) {
            error = url_error;
            return false;
        }
    }
    if (!ws_scheme && !wss_scheme) {
        error = "invalid WebSocket join URL: " + target_url;
        return false;
    }
    ENetHost* host = enet_host_create(nullptr, 1, 2, 0, 0);
    if (!host) {
        error = "failed to create network client host";
        return false;
    }
    ENetAddress address{};
    // net_ws dials the hostname/SNI and TLS mode from the configured URL, so
    // the legacy numeric address only needs to be a non-zero placeholder.
    address.host = 0x7f000001u;
    address.port = port;
    enet_ws_set_url(target_url);
    enet_ws_set_bearer_token(g_join_bearer.empty() ? token : g_join_bearer);
    ENetPeer* peer = enet_host_connect(host, &address, 2, 0);
    if (!peer) {
        enet_host_destroy(host);
        error = std::string(wss_scheme ? "could not open secure WebSocket (wss) connection to "
                                       : "could not open WebSocket connection to ") + target_url;
        return false;
    }
    session.host = host;
    session.peer = peer;
    session.ip = ip;
    session.port = port;
    session.ws_url = target_url;
    session.room_id = requested_room;
    session.token = token;
    session.username = username;
    session.phase = SessionState::Phase::Connecting;
    session.phase_start = std::chrono::steady_clock::now();
    return true;
}

void send_join_request(ENetPeer* peer, ENetHost* host,
                              const std::string& token, const std::string& username) {
    using crumblt::json::Value;
    Value req = Value::make_object();
    req["type"] = Value::make_string("join_request");
    req["token"] = Value::make_string(token);
    if (!g_join_bearer.empty()) req["bearer_token"] = Value::make_string(g_join_bearer);
    req["username"] = Value::make_string(username);
    req["binary_wire"] = Value::make_integer(1);
    req["remotes"] = Value::make_integer(1);
    // M4/M5 capability advertisement (Addendum B10). Servers that predate
    // these fields ignore them; older clients never send them.
    req["avatar_anim_v1"] = Value::make_integer(1);
    req["gui_v1"] = Value::make_integer(1);
    const std::string out = req.dump();
    ENetPacket* packet = enet_packet_create(out.data(), out.size() + 1, ENET_PACKET_FLAG_RELIABLE);
    enet_peer_send(peer, 0, packet);
    enet_host_flush(host);
}

void handle_handshake_event(SessionState& session, const ENetEvent& event,
                                   const std::string& log_name) {
    using crumblt::json::Value;
    if (event.type == ENET_EVENT_TYPE_CONNECT) {
        session.connected = true;
        session.phase = SessionState::Phase::AwaitingAccept;
        session.phase_start = std::chrono::steady_clock::now();
        std::cout << "[" << log_name << "] Join state: connected to "
                  << (session.ws_url.empty() ? (session.ip + ":" + std::to_string(session.port))
                                             : session.ws_url)
                  << "; waiting for join acceptance\n";
        send_join_request(session.peer, session.host, session.token, session.username);
    } else if (event.type == ENET_EVENT_TYPE_RECEIVE) {
        std::string payload(reinterpret_cast<char*>(event.packet->data), event.packet->dataLength);
        if (!crumblt::ecs::is_binary_snapshot_payload(payload)) {
            while (!payload.empty() && payload.back() == '\0') payload.pop_back();
        }
        enet_packet_destroy(event.packet);
        // Binary wire snapshot (item 2) has no JSON envelope: decode directly
        // when accepted+awaiting; JSON control messages fall through below.
        if (crumblt::ecs::is_binary_snapshot_payload(payload)) {
            if (session.accepted && session.phase == SessionState::Phase::AwaitingSnapshot) {
                crumblt::WorldSnapshot incoming;
                if (crumblt::WorldSnapshot::from_binary(payload, incoming)) {
                    session.snapshot = incoming;
                    session.snapshot.apply_to(session.registry);
                    session.has_snapshot = true;
                    session.processed_count = 1;
                    if (session.resolved_room_id.empty()) session.resolved_room_id = session.snapshot.room_name;
                    session.phase = SessionState::Phase::Joined;
                    session.phase_start = std::chrono::steady_clock::now();
                    std::cout << "[" << log_name << "] Join state: joined space room="
                              << session.resolved_room_id << " user_id=" << session.user_id
                              << " entity_id=" << session.entity_id
                              << " entities=" << session.snapshot.entities.size() << "\n";
                }
            }
            return;
        }
        Value root;
        std::string parse_error;
        if (!Value::parse(payload, root, parse_error) || !root.is_object()) return;
        const std::string type = root["type"].as_string();
        if (type == "join_accepted") {
            if (session.phase == SessionState::Phase::AwaitingAccept) {
                session.accepted = true;
                session.user_id = root["user_id"].as_string();
                const int64_t eid = root["entity_id"].as_int64(0);
                session.entity_id = (eid > 0 && eid <= 0xffffffffLL)
                    ? static_cast<uint32_t>(eid) : 0;
                session.players = static_cast<int>(root["players"].as_int64(0));
                session.max_occupants = static_cast<int>(root["max_occupants"].as_int64(0));
                session.resolved_room_id = root["room_id"].as_string();
                const std::string accepted_name = root["username"].as_string();
                if (!accepted_name.empty()) session.username = accepted_name;
                session.phase = SessionState::Phase::AwaitingSnapshot;
                session.phase_start = std::chrono::steady_clock::now();
                std::cout << "[" << log_name << "] Join state: accepted as "
                          << session.user_id << " (entity " << session.entity_id
                          << ", room " << session.resolved_room_id
                          << ", players " << session.players << "/" << session.max_occupants
                          << "); waiting for snapshot\n";
            }
        } else if (type == "ui_sync") {
            // M5: room StarterGui document from a gui-capable server. Sent
            // only to peers that advertised gui_v1; may arrive before the
            // initial snapshot (handshake) or later (world step).
            if (root["version"].as_int64(0) == 1) {
                const std::string doc_text = root["document"].as_string();
                const bool present = root["present"].as_bool(!doc_text.empty());
                if (present && !doc_text.empty()) {
                    crumblt::gui::GuiDocument doc;
                    std::string derr;
                    if (crumblt::gui::GuiDocument::from_json(doc_text, doc, &derr) &&
                        doc.root_class() == crumblt::gui::GuiClass::StarterGui) {
                        session.starter_gui_json = doc_text;
                        session.has_starter_gui = true;
                    } else {
                        std::cerr << "[" << log_name << "] Ignored invalid ui_sync document: "
                                  << derr << "\n";
                    }
                } else {
                    session.starter_gui_json.clear();
                    session.has_starter_gui = false;
                }
            }
        } else if (type == "join_rejected") {
            session.rejected = true;
            const std::string reason = root["reason"].as_string();
            fail_session(session, "join rejected: " + reason);
            std::cerr << "[" << log_name << "] Join rejected: " << reason << "\n";
        } else if (type == "snapshot") {
            if (session.accepted && session.phase == SessionState::Phase::AwaitingSnapshot) {
                crumblt::WorldSnapshot incoming;
                if (crumblt::WorldSnapshot::from_json(payload, incoming)) {
                    session.snapshot = incoming;
                    session.snapshot.apply_to(session.registry);
                    session.has_snapshot = true;
                    session.processed_count = 1;
                    if (session.resolved_room_id.empty()) {
                        session.resolved_room_id = session.snapshot.room_name;
                    }
                    session.phase = SessionState::Phase::Joined;
                    session.phase_start = std::chrono::steady_clock::now();
                    std::cout << "[" << log_name << "] Join state: joined space room="
                              << session.resolved_room_id << " user_id=" << session.user_id
                              << " entity_id=" << session.entity_id
                              << " entities=" << session.snapshot.entities.size() << "\n";
                }
            }
        }
    } else if (event.type == ENET_EVENT_TYPE_DISCONNECT) {
        session.disconnected = true;
        fail_session(session, "connection closed before join completed");
        std::cerr << "[" << log_name << "] Disconnected before join completed.\n";
    }
}

void update_handshake_timeout(SessionState& session) {
    if (session.phase == SessionState::Phase::Joined ||
        session.phase == SessionState::Phase::Failed) {
        return;
    }
    const double elapsed = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - session.phase_start).count();
    if (session.phase == SessionState::Phase::Connecting && elapsed > 5.0) {
        fail_session(session, "connection timed out (" + (session.ws_url.empty()
            ? (session.ip + ":" + std::to_string(session.port)) : session.ws_url) + ")");
    } else if (session.phase == SessionState::Phase::AwaitingAccept && elapsed > 5.0) {
        fail_session(session, "timed out waiting for join acceptance");
    } else if (session.phase == SessionState::Phase::AwaitingSnapshot && elapsed > 6.0) {
        fail_session(session, "timed out waiting for initial snapshot");
    }
}

bool blocking_connect_and_join(SessionState& session,
                                      const std::string& ip,
                                      uint16_t port,
                                      const std::string& token,
                                      const std::string& username,
                                      const std::string& requested_room,
                                      const std::string& ws_url,
                                      const std::string& log_name,
                                      std::string& error) {
    if (!begin_connection(session, ip, port, token, username, requested_room, ws_url, error)) {
        return false;
    }
    std::cout << "[" << log_name << "] Join state: connecting to "
              << (session.ws_url.empty() ? (ip + ":" + std::to_string(port)) : session.ws_url)
              << "\n";
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (session.phase != SessionState::Phase::Joined &&
           session.phase != SessionState::Phase::Failed &&
           std::chrono::steady_clock::now() < deadline) {
        ENetEvent event;
        const int rc = enet_host_service(session.host, &event, 15);
        if (rc > 0) {
            handle_handshake_event(session, event, log_name);
        } else if (rc < 0) {
            fail_session(session, "network error during join");
        }
        update_handshake_timeout(session);
    }
    if (session.phase != SessionState::Phase::Joined) {
        error = session.error.empty() ? "join failed" : session.error;
        teardown_connection(session, false);
        return false;
    }
    return true;
}


} // namespace crumblt::client_session
