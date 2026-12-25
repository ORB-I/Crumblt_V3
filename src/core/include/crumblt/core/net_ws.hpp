#pragma once

// ENet-compatible transport shim backed by WebSocket over TCP.
//
// The client and room server only need reliable, ordered messages, so the
// subset of the ENet API they use is implemented here on top of RFC 6455
// WebSocket frames. This lets the same snapshot/delta/join protocol travel
// through any ordinary TCP tunnel (one endpoint per room), while Studio Play
// Mode keeps using real ENet on loopback.

#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <vector>

namespace crumblt::tls { class Client; }

using enet_uint16 = uint16_t;
using enet_uint32 = uint32_t;

struct ENetAddress {
    uint32_t host{0};
    uint16_t port{0};
};

enum : uint32_t {
    ENET_HOST_ANY = 0,
};

enum : uint32_t {
    ENET_PACKET_FLAG_RELIABLE = 1,
    ENET_PACKET_FLAG_UNSEQUENCED = 2,
};

enum ENetPeerState {
    ENET_PEER_STATE_DISCONNECTED = 0,
    ENET_PEER_STATE_CONNECTING = 1,
    ENET_PEER_STATE_ACKNOWLEDGING_CONNECT = 2,
    ENET_PEER_STATE_CONNECTED = 3,
    ENET_PEER_STATE_DISCONNECTING = 4,
    ENET_PEER_STATE_ZOMBIE = 5,
};

enum ENetEventType {
    ENET_EVENT_TYPE_NONE = 0,
    ENET_EVENT_TYPE_CONNECT = 1,
    ENET_EVENT_TYPE_DISCONNECT = 2,
    ENET_EVENT_TYPE_RECEIVE = 3,
};

struct ENetPacket {
    uint8_t* data{nullptr};
    size_t dataLength{0};
    uint32_t flags{0};
};

struct ENetHost;

struct ENetPeer {
    ENetHost* host{nullptr};
    ENetAddress address{};
    uint32_t incomingPeerID{0};
    ENetPeerState state{ENET_PEER_STATE_DISCONNECTED};
    void* data{nullptr};

    // Internal transport state.
    uintptr_t socket{~static_cast<uintptr_t>(0)};
    std::shared_ptr<crumblt::tls::Client> tls;
    bool mask_frames{false};
    bool close_sent{false};
    std::string inbuf;
    std::string fragment;
    uint8_t fragment_opcode{0};
};

struct ENetEvent {
    ENetEventType type{ENET_EVENT_TYPE_NONE};
    ENetPeer* peer{nullptr};
    uint8_t channelID{0};
    ENetPacket* packet{nullptr};
};

struct ENetPendingHandshake {
    uintptr_t socket{~static_cast<uintptr_t>(0)};
    std::string input;
    int64_t deadline_ms{0};
    uint32_t address_host{0};
    uint16_t address_port{0};
};

struct ENetHost {
    ENetPeer* peers{nullptr};
    size_t peerCount{0};
    size_t connectedPeers{0};

    // Internal transport state.
    uintptr_t listen_socket{~static_cast<uintptr_t>(0)};
    std::vector<ENetPeer> peer_storage;
    std::deque<ENetEvent> events;
    std::vector<ENetPendingHandshake> pending_handshakes;
    std::string expected_ws_path;
    bool is_server{false};
};

int enet_initialize();
void enet_deinitialize();

ENetHost* enet_host_create(const ENetAddress* address,
                           size_t peerCount,
                           size_t channelLimit,
                           uint32_t incomingBandwidth,
                           uint32_t outgoingBandwidth);
void enet_host_destroy(ENetHost* host);

ENetPeer* enet_host_connect(ENetHost* host,
                            const ENetAddress* address,
                            size_t channelCount,
                            uint32_t data);

int enet_host_service(ENetHost* host, ENetEvent* event, uint32_t timeout);
void enet_host_flush(ENetHost* host);
void enet_host_broadcast(ENetHost* host, uint8_t channelID, ENetPacket* packet);

// Requires server-side WebSocket upgrade requests to target exactly `path`
// (for example "/room/<id>"). Empty restores the default "/" check.
void enet_host_set_expected_path(ENetHost* host, const std::string& path);

int enet_peer_send(ENetPeer* peer, uint8_t channelID, ENetPacket* packet);
void enet_peer_disconnect(ENetPeer* peer, uint32_t data);
void enet_peer_disconnect_now(ENetPeer* peer, uint32_t data);
void enet_peer_timeout(ENetPeer* peer, uint32_t timeoutLimit,
                       uint32_t timeoutMinimum, uint32_t timeoutMaximum);

int enet_address_set_host(ENetAddress* address, const char* name);

ENetPacket* enet_packet_create(const void* data, size_t dataLength, uint32_t flags);
void enet_packet_destroy(ENetPacket* packet);

// WebSocket request path used by the next client connect when connecting to a
// numeric ENetAddress. Defaults to "/".
void enet_ws_set_path(const std::string& path);

// Configures the next client connect from a ws:// or wss:// URL (including
// hostname for SNI/Host and TLS via SChannel for wss://). An explicit wss://
// URL never falls back to plaintext if the TLS handshake fails.
void enet_ws_set_url(const std::string& url);

// Optional bearer token sent as Authorization on the next WS handshake(s).
void enet_ws_set_bearer_token(const std::string& token);
