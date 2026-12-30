#pragma once
#include <atomic>
#include <cstdint>
#include <string>
#include <SDL3/SDL.h>
#include "crumblt/core/net_ws.hpp"
#include "crumblt/core/ecs.hpp"
#include "crumblt/core/ecs/snapshot.hpp"
#include "client_session.hpp"
namespace crumblt::client_world {
extern std::atomic<bool> g_running;
struct WorldParams {
    bool headless{true};
    SDL_Window* window{nullptr};
    SDL_GLContext gl_context{nullptr};
    int win_width{1024};
    int win_height{768};
    std::string client_name;
    std::string face_name; // profile display name for UI labels (never an identity)
    std::string initial_chat;
    bool simulate_wasd{false};
    int duration_seconds{-1};
    int max_packets{-1};
    float simulated_loss_rate{0.0f};
    bool verbose_network{false};
    bool latency_probe{false};
};
enum class WorldExit {
    Quit,
    LeaveToMenu
};
WorldExit run_world_loop(crumblt::client_session::SessionState& session, WorldParams& params);
} // namespace crumblt::client_world
