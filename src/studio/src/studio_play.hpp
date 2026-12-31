#pragma once
#include "studio_types.hpp"
namespace crumblt::studio_play {
using crumblt::studio_types::AssetCache;
using crumblt::studio_types::Camera;
using crumblt::studio_types::PlaySession;
using crumblt::studio_types::ProjectState;
using crumblt::studio_types::g_last_draw_calls;
bool play_debug_enabled();
void queue_play_script_reload(PlaySession& session, const crumblt::Registry& registry);
// Server-only entity ids to keep in the editor registry when Play Mode
// applies filtered wire snapshots (see snapshot.hpp). Captured at play
// start, before any authoritative snapshot can delete the originals.
std::unordered_set<uint32_t> collect_preserved_play_entity_ids(
    const crumblt::Registry& registry);
std::string resolve_script_path_studio(const std::string& raw);
void render_scene_3d(crumblt::Registry& registry, AssetCache& assets, const Camera& camera,
                     int framebuffer_width, int framebuffer_height,
                     int viewport_x, int viewport_y, int viewport_width, int viewport_height,
                     bool hide_local_avatar = false, uint32_t local_avatar_id = 0,
                     entt::entity selected_entity = entt::null,
                     entt::entity hovered_entity = entt::null,
                     PlaySession* play_session = nullptr,
                     ProjectState* project = nullptr);
void run_server_simulation(std::atomic<bool>& should_run, ENetHost* srv, uint32_t avatar_id, crumblt::WorldSnapshot initial_state, PlaySession& session);
uint32_t choose_avatar_entity_id(const crumblt::WorldSnapshot& initial_snap, uint32_t start_id = 888, uint32_t limit = 100000u);
// Link the local Play Mode avatar entity to the predicted player position:
// ensures the StudioPlayer entity (Avatar + client avatar_capsule mesh) exists
// in the edit registry and sits exactly at `pos` (camera.player position).
void sync_local_play_avatar(crumblt::Registry& registry, const PlaySession& session,
                            const crumblt::math::Vec3& pos);
void start_play_mode(PlaySession& session, const crumblt::Registry& current_reg, const std::unordered_set<std::string>& capabilities = {});
void stop_play_mode(PlaySession& session, crumblt::Registry* registry = nullptr);
// Studio Play host-side client scripts: sync with the applied authoritative
// snapshot (plus Editor-context scripts captured from the editor registry),
// tick each frame, and stop on leaving Play Mode.
void sync_play_client_scripts(PlaySession& session, crumblt::Registry& registry,
                              const crumblt::WorldSnapshot& applied_snapshot);
void tick_play_client_scripts(PlaySession& session, double dt_seconds);
void stop_play_client_scripts(PlaySession& session);

// M5 GUI: StarterGui authoring helpers shared by the edit-mode preview,
// Play Mode and the console. The authored StarterGui lives in
// ProjectState::starter_gui; Play Mode applies its JSON to the Play client's
// PlayerGui (room GUI clones), while the edit viewport previews the same
// document through a local PlayerGui runtime.
std::string serialize_starter_gui(const ProjectState& project);
// Parses/validates a StarterGui JSON document into project.starter_gui
// (empty text resets to an empty StarterGui). Invalid input leaves the
// current document untouched.
bool apply_starter_gui_json(ProjectState& project, const std::string& json, std::string& error);
void reset_starter_gui(ProjectState& project);
void invalidate_gui_preview(ProjectState& project);
// Rebuilds the edit-preview PlayerGui from ProjectState::starter_gui when
// dirty and returns the runtime (created on first use).
crumblt::gui::GuiRuntime& ensure_gui_preview_runtime(ProjectState& project);

// Play Mode GUI plumbing: applies session.starter_gui_json to the Play
// client's PlayerGui when it changed, converts device-pixel host input into
// virtual GUI coordinates, and forwards pointer/keyboard input. Return
// values report whether the GUI consumed the input (hit a MouseFilter Stop or
// captured the keyboard with a focused TextBox).
void sync_play_gui(PlaySession& session);
void play_set_gui_view(PlaySession& session, int width, int height);
bool play_gui_keyboard_captured(const PlaySession& session);
bool play_gui_pointer_move(PlaySession& session, float x, float y);
bool play_gui_pointer_down(PlaySession& session, int button, float x, float y);
void play_gui_pointer_up(PlaySession& session, int button, float x, float y);
void play_gui_pointer_wheel(PlaySession& session, float x, float y, float delta);
void play_gui_char(PlaySession& session, const std::string& utf8);
void play_gui_backspace(PlaySession& session);
void play_gui_submit(PlaySession& session);
void play_gui_escape(PlaySession& session);
void play_gui_tab_focus(PlaySession& session, bool reverse);
// Resolves a console path ("Screen/Frame/Button", "StarterGui.Screen...",
// numeric id or "#id") against a GUI document; 0 when not found.
uint32_t gui_resolve_path(const crumblt::gui::GuiDocument& doc, const std::string& path);
// Human-readable dotted path for a node ("StarterGui.Screen.Frame").
std::string gui_node_path(const crumblt::gui::GuiDocument& doc, uint32_t id);
// M2 remotes: route a remote_* packet from the embedded Play server to the
// Studio client RemoteRuntime. Returns true when consumed.
bool route_play_client_remote_packet(PlaySession& session, const std::string& payload);
// Studio Play camera reconciliation (mirrors the standalone client
// correct_local_toward_server): rewind the predicted camera to the
// authoritative avatar transform in the snapshot, replay still-unacked
// PlaySession inputs on top, and shift camera.target by the net
// correction so view orientation is preserved. Returns true when a
// correction was applied (rewind+replay or legacy blend). The embedded
// server writes server Y into the registry on apply, so without this the
// camera snaps to the authoritative arc every snapshot (jump rubber-band).
bool reconcile_play_camera(PlaySession& session, Camera& camera,
                           const crumblt::Registry& registry,
                           const crumblt::WorldSnapshot& snap);
// Push one authoritative transform sample for remote-entity interpolation
// (UI thread, on snapshot apply). Local avatar is skipped (predicted).
void push_play_interp_transform(PlaySession& session, const crumblt::WorldSnapshot& snap,
                                std::chrono::steady_clock::time_point when);
// Interpolated transform for an entity at render time (50 ms behind now),
// or false when no usable sample exists (caller uses the registry value).
bool play_interp_transform(PlaySession& session, uint32_t entity_id,
                           crumblt::ecs::Transform& out,
                           std::chrono::steady_clock::time_point now);
} // namespace crumblt::studio_play
