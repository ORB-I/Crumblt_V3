#pragma once
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>
#include <SDL3/SDL.h>
#include "crumblt/core/net_ws.hpp"
#include "crumblt/core/ecs.hpp"
#include "crumblt/core/ecs/snapshot.hpp"
#include "client_session.hpp"
namespace crumblt::gui { class GuiRuntime; }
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

// Per-frame input supplied by the host (SDL/ImGui or Qt).
struct WorldInput {
    bool forward{false};
    bool backward{false};
    bool left{false};
    bool right{false};
    bool jump_held{false};
    float orbit_dx{0.0f};
    float orbit_dy{0.0f};
};

struct WorldChatMessage {
    std::string sender;
    std::string text;
};

struct WorldOverlayState {
    std::string room_label;
    std::string face_label;
    uint32_t entity_id{0};
    std::size_t entity_count{0};
    int avatar_count{0};
    double since_join_seconds{0.0};
};

// Stepwise world runtime shared by the Qt client and the legacy/headless
// SDL+ImGui loop. Call step() each frame; call render() with a current GL
// context (Qt paintGL, or after SDL_GL_MakeCurrent) to draw the 3D scene.
class WorldRuntime {
public:
    WorldRuntime(crumblt::client_session::SessionState& session, const WorldParams& params);
    ~WorldRuntime();

    // Advance one frame: input, local physics, network events, client
    // scripts. Returns false once the session should end.
    bool step(const WorldInput& input, bool allow_gameplay_input);
    // Diagnostics and (optional) 60 Hz pacing; call after render().
    void finish_frame(bool pace);
    // Draw the world into the current GL context. No UI overlay.
    void render(int width, int height);
    // Send a chat message as the local player and record it locally.
    void send_chat(const std::string& text);

    // M5 GUI: PlayerGui input, in the same pixel space passed to render()
    // (device pixels; the runtime maps it into the 1600x900 virtual canvas).
    // Hosts call these from their raw input handlers and must check
    // gui_keyboard_captured() before treating Esc/Enter/Slash as host
    // shortcuts or forwarding WASD as gameplay input.
    void gui_set_view_size(int width, int height);
    void gui_pointer_move(float x, float y);
    void gui_pointer_down(int button, float x, float y);
    void gui_pointer_up(int button, float x, float y);
    void gui_pointer_wheel(float x, float y, float delta);
    void gui_char(const std::string& utf8);
    void gui_backspace();
    void gui_submit();
    void gui_escape();
    bool gui_tab_focus(bool reverse = false);
    bool gui_keyboard_captured() const;
    bool gui_pointer_over() const;
    uint32_t gui_focused_node() const;
    const crumblt::gui::GuiRuntime* gui_runtime() const;
    // Print the summary and release client scripts once. Returns exit reason.
    WorldExit stop_and_exit();

    const WorldOverlayState& overlay() const;
    const std::vector<WorldChatMessage>& chat_log() const;
    bool running() const;
    void request_quit();
    void request_leave();
    bool quit_requested() const;
    bool leave_requested() const;
    WorldExit exit_reason() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

WorldExit run_world_loop(crumblt::client_session::SessionState& session, WorldParams& params);
}