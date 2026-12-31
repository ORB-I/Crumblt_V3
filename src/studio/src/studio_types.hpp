#pragma once
#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <enet/enet.h>
#include "crumblt/core/assets.hpp"
#include "crumblt/core/capabilities.hpp"
#include "crumblt/core/ecs.hpp"
#include "crumblt/core/physics.hpp"
#include "crumblt/core/room_state.hpp"
#include <GL/gl.h>
#ifdef CRUMBLT_UI_QT
// Qt builds use the same GizmoState values as the legacy ImGuizmo path, but
// do not compile or link Dear ImGui. The Qt viewport draws its own gizmo.
struct ImVec2 {
    float x{0.0f};
    float y{0.0f};
    ImVec2() = default;
    ImVec2(float x_, float y_) : x(x_), y(y_) {}
};
namespace ImGuizmo {
enum OPERATION { TRANSLATE = 0, ROTATE = 1, SCALE = 2 };
enum MODE { LOCAL = 0, WORLD = 1 };
} // namespace ImGuizmo
#else
#include "imgui.h"
#include "ImGuizmo.h"
#endif
#include "crumblt/core/wasm_sandbox.hpp"
#include "crumblt/core/luau_sandbox.hpp"
#include "crumblt/core/client_script_runtime.hpp"
#include "crumblt/core/gui.hpp"
#include "crumblt/core/gui_render.hpp"
namespace crumblt::studio_plugins {
class PluginManager;
}
namespace crumblt::studio_types {
std::string stable_script_id(const std::string& path);


inline std::atomic<bool> g_running{true};
inline bool g_enet_ready = false;
inline int g_last_draw_calls = 0;
struct Mat4 {
    float m[16]{};

    static Mat4 identity() {
        Mat4 result;
        result.m[0] = result.m[5] = result.m[10] = result.m[15] = 1.0f;
        return result;
    }
};
struct Camera {
    crumblt::math::Vec3 pos{0.0f, 7.0f, 14.0f};
    crumblt::math::Vec3 target{0.0f, 1.5f, 0.0f};
    float speed{8.0f};
};
struct ViewportRect {
    float x{0.0f};
    float y{0.0f};
    float width{0.0f};
    float height{0.0f};
    bool valid{false};
};
struct AssetCache {
    struct ModelEntry {
        bool loaded{false};
        crumblt::assets::ModelData data;
        std::vector<unsigned int> gl_textures;
        std::string error;
    };
    struct TextureEntry {
        bool loaded{false};
        crumblt::assets::TextureData data;
        unsigned int gl_texture{0};
        std::string error;
    };

    std::unordered_map<std::string, ModelEntry> models;
    std::unordered_map<std::string, TextureEntry> textures;

    ModelEntry* get_model(const std::string& path) {
        auto it = models.find(path);
        if (it != models.end()) return &it->second;
        ModelEntry entry;
        entry.loaded = crumblt::assets::load_gltf(path, entry.data, entry.error);
        if (entry.loaded) {
            entry.gl_textures.assign(entry.data.textures.size(), 0);
        } else {
            std::cerr << "[Studio] Failed to load model '" << path << "': " << entry.error << "\n";
        }
        auto result = models.emplace(path, std::move(entry));
        return &result.first->second;
    }

    TextureEntry* get_texture(const std::string& path) {
        auto it = textures.find(path);
        if (it != textures.end()) return &it->second;
        TextureEntry entry;
        entry.loaded = crumblt::assets::load_texture(path, entry.data, entry.error);
        if (!entry.loaded) {
            std::cerr << "[Studio] Failed to load texture '" << path << "': " << entry.error << "\n";
        }
        auto result = textures.emplace(path, std::move(entry));
        return &result.first->second;
    }

    void forget_model(const std::string& path) {
        auto it = models.find(path);
        if (it == models.end()) return;
        for (unsigned int id : it->second.gl_textures) {
            if (id != 0) glDeleteTextures(1, &id);
        }
        models.erase(it);
    }

    void forget_texture(const std::string& path) {
        auto it = textures.find(path);
        if (it == textures.end()) return;
        if (it->second.gl_texture != 0) glDeleteTextures(1, &it->second.gl_texture);
        textures.erase(it);
    }
};
struct Ray {
    crumblt::math::Vec3 origin;
    crumblt::math::Vec3 direction;
};
struct ProjectState;
struct Mat4;
// Studio edit-mode animated avatar preview state (inspector controls +
// viewport pinning for one selected/preview entity).
struct AvatarPreviewState {
    bool animated_preview{true}; // false = legacy capsule rendering in Studio
    entt::entity preview_entity{entt::null};
    std::string clip{"Idle"};
    float time{0.0f};
    float speed{1.0f};
    bool loop{true};
    bool playing{true};
    bool show_bones{false};
    entt::entity bones_entity{entt::null};
};
struct ProjectState {
    std::string current_path;
    std::string project_name{"Untitled Project"};



    std::string room_name{"Room-Alpha"};
    // Atmosphere/Lighting singleton (slice 4): mirrored into the registry
    // ctx on load/edit and read back on save, so the editor viewport is
    // lit by exactly what the room will ship with.
    crumblt::ecs::RoomSettings room_settings{};
    bool atmosphere_selected{false}; // Inspector shows Atmosphere singleton editor
    AvatarPreviewState avatar_preview{};
    // M5 GUI editing: StarterGui authored in Studio (persisted next to the
    // project file as <path>.ui.json and published in the room "ui" section).
    // The edit-mode viewport previews it through gui_preview_runtime.
    crumblt::gui::GuiDocument starter_gui{};
    std::shared_ptr<crumblt::gui::GuiRuntime> gui_preview_runtime;
    bool gui_preview_dirty{true};
    uint64_t gui_revision{1};
    uint32_t gui_selected_node{0};
    // Editor overlay: device preset frame + safe-area + selection guides.
    bool gui_show_guides{true};
    int gui_device_w{1600};
    int gui_device_h{900};
    std::string selected_service; // Hierarchy service selection (empty = none); services are structural nodes, not entities
    std::string status_message;
    bool dirty{false};

    // Modal request flags (consumed once per frame by render_ui).
    bool new_modal_requested{false};
    bool open_modal_requested{false};
    bool save_modal_requested{false};
    bool confirm_modal_requested{false};
    bool import_modal_requested{false};
    bool publish_modal_requested{false};
    bool login_modal_requested{false};
    int pending_after_confirm{0}; // 1 = New Project, 2 = Edit Existing Project

    char path_buffer[512]{};
    char save_name_buffer[128]{};
    char import_path_buffer[512]{};
    char save_dir_buffer[512]{};
    char supervisor_url_buffer[512]{};
    char publish_room_name_buffer[128]{};
    char bearer_buffer[512]{};
    char login_email_buffer[256]{};
    char login_password_buffer[256]{};
    std::string account_email;
    std::string account_display_name;
    std::string account_username;
    std::string account_user_id;
    bool account_signed_in{false};
    std::string login_message;
    bool publish_use_account{true};
    std::string publish_message;
    std::string modal_error;
    std::string import_error;
};
namespace studio_project_fwd { bool save_project_to_file(struct ProjectState& project, const crumblt::Registry& registry, const std::string& path, std::string& error); std::string resolve_relative_file(const std::string& relative); bool load_capability_manifest(const std::string& manifest_path, std::unordered_set<std::string>& caps); }
namespace studio_scene_fwd { std::string entity_display_name(const crumblt::Registry& registry, entt::entity entity); }
namespace studio_play_fwd { std::string resolve_script_path_studio(const std::string& raw); }






struct AssetListEntry {
    std::string path; // relative path from the working directory, e.g. assets/models/duck/duck.gltf
    std::string name; // creator-facing display name (file stem)
};
struct AssetListing {
    std::vector<AssetListEntry> models;
    std::vector<AssetListEntry> textures;
};
struct GizmoState {
    ImGuizmo::OPERATION operation{ImGuizmo::TRANSLATE};
    ImGuizmo::MODE mode{ImGuizmo::LOCAL};
    bool snap{false};
    bool enabled{true};
};
struct ScriptManifestInfo {
    uint32_t version{0};
    std::string script_path;
    std::unordered_set<std::string> capabilities;
    std::unordered_set<std::string> deny;
    std::unordered_map<std::string, crumblt::capabilities::CapabilityRule> scripts;
    crumblt::capabilities::ScriptLimits limits{};
    bool persist_across_reload{false};
    std::unordered_map<std::string, bool> persist_overrides;
    std::vector<std::string> trusted_native;
};
struct PlaySession {
    std::atomic<bool> is_playing{false};
    std::atomic<bool> server_should_run{false};
    std::thread server_thread;
    ENetHost* client_host{nullptr};
    ENetPeer* server_peer{nullptr};
    bool client_connected{false};
    uint16_t port{7778};
    uint32_t my_avatar_id{888};
    crumblt::WorldSnapshot edit_snapshot;
    // Entity ids the embedded server never replicates (server-only
    // services) but Studio must keep in its hierarchy during Play Mode;
    // filtered wire snapshots preserve these instead of deleting them
    // (see WorldSnapshot::apply_to_preserving_server_only). Captured at
    // play start; empty while not playing.
    std::unordered_set<uint32_t> preserved_play_entity_ids;
    // Host-side runtime for Client/Replicated/Editor scripts + ModuleScripts
    // during Studio Play Mode (created on first snapshot apply, stopped on
    // Stop Play).
    std::unique_ptr<crumblt::client_script::ClientScriptRuntime> client_scripts;
    bool has_edit_snapshot{false};

    // M5 GUI Play wiring: the room StarterGui JSON handed to the Play client
    // (synced from ProjectState.starter_gui on Play start / revision change)
    // and the JSON last applied to the client runtime's PlayerGui.
    std::string starter_gui_json;
    std::string applied_gui_json;
    bool has_applied_gui{false};
    uint64_t starter_gui_revision{0};
    std::unique_ptr<crumblt::gui::GuiRenderer> gui_renderer;
    int gui_view_w{1600};
    int gui_view_h{900};

    // Scripts launched in the embedded Play Mode server: active Script
    // components on entities in the room only (no folder autoload).
    struct PlayScriptSpec {
        std::string source_path;   // requested path or module_path from a component
        std::string resolved_path; // resolved file path for file-backed scripts
        std::string inline_source;
        std::string module_name;
        bool inline_script{false};
        uint32_t entity_id{0};
        uint64_t fuel_limit{50000};
        uint32_t tick_interval{1};
        bool persist_across_reload{false};
        std::string runtime{"wasm"}; // wasm | luau (Script.runtime / .luau extension)
        std::string context{"Server"}; // canonical script context name

        std::string script_id() const {
            return inline_script ? ("inline:" + std::to_string(entity_id))
                                 : stable_script_id(resolved_path);
        }
    };
    std::vector<PlayScriptSpec> script_specs;
    // Manifest snapshot captured at Play start; drives per-script effective
    // capabilities and runtime limits in the embedded server.
    ScriptManifestInfo manifest_info;
    crumblt::capabilities::ScriptLimits script_limits{};
    std::mutex inline_update_mutex;
    std::unordered_map<uint32_t, std::string> inline_source_updates;
    uint64_t script_fuel_limit{50000};
    std::unordered_set<std::string> script_capabilities;
    std::atomic<bool> script_reload_requested{false};
    std::atomic<uint32_t> server_tick{0};
    std::atomic<uint32_t> script_loaded_count{0};
    std::atomic<uint32_t> script_ticks{0};
    std::atomic<uint32_t> script_errors{0};
    std::atomic<uint32_t> script_spawns{0};
    crumblt::physics::PlayerBody player_body;
    // Native Jolt world for Studio-side prediction/reconciliation: static +
    // dynamic prop bodies synced from the Play registry, with the local
    // player capsule stepped against them. Owned separately from the embedded
    // server's authoritative world.
    crumblt::physics::PhysicsWorld play_world;
    // Studio Play prediction inputs (UI thread only): sequenced like the
    // standalone client so authoritative snapshots can ack + replay
    // instead of snapping the camera. actual_delta is the post-collision
    // horizontal displacement the server can reproduce; body_after is the
    // physics state that input produced (kept for parity/debug).
    struct PlayPendingInput {
        uint64_t seq{0};
        crumblt::math::Vec3 delta;
        bool jump{false};
        float dt{0.016f};
        crumblt::physics::PlayerBody body_after;
    };
    std::deque<PlayPendingInput> play_pending_inputs;
    uint64_t play_input_seq{0};
    uint64_t play_last_acked_seq{0};
    bool play_reconcile_active{false};
    // Display-only smoothing/interpolation (never feeds physics). Local
    // camera/avatar render toward the predicted position with
    // smooth_damp; remote entities buffer prev/curr authoritative
    // transforms and render 50 ms behind, like the standalone client.
    crumblt::math::Vec3 play_render_pos{};
    bool play_render_pos_init{false};
    struct PlayInterpSample {
        std::chrono::steady_clock::time_point time;
        crumblt::math::Vec3 position;
        crumblt::math::Quat rotation;
        crumblt::math::Vec3 scale;
    };
    struct PlayInterpState {
        PlayInterpSample prev;
        PlayInterpSample curr;
        bool has_prev{false};
    };
    std::unordered_map<uint32_t, PlayInterpState> play_entity_interp;
    // Luau output relayed from the Play Mode server thread: drained
    // into the Developer Console by the UI thread each frame
    // (receive() is not thread-safe, so the sim thread never touches it).
    std::mutex luau_output_mutex;
    std::vector<std::pair<std::string, crumblt::luau::LuauSandbox::OutputLine>> luau_output_queue;
};
enum class ConsoleLevel { Info, Output, Warn, Error };
struct ConsoleLine {
    ConsoleLevel level{ConsoleLevel::Info};
    std::string text;
};
struct ScriptModuleInfo {
    std::string name;
    std::string source_path; // path requested by the creator (portable in room snapshots)
    std::string path;        // resolved path used for file I/O
    std::string module_name;
    std::string error;
    bool validate_ok{false};
    bool loaded{false};
    bool has_init{false};
    bool has_on_tick{false};
    bool has_on_user_enter{false};
    bool has_on_user_leave{false};
    size_t byte_size{0};
    uint64_t fuel_limit{10000};
    size_t memory_limit{16 * 1024 * 1024};
    std::vector<std::string> exports;
    std::string runtime; // wasm | luau (from Script.runtime / extension)
    // Luau print/warn/error lines captured during validation, drained
    // into the console by the caller (see drain_luau_output).
    std::vector<crumblt::luau::LuauSandbox::OutputLine> luau_output;
};
struct DeveloperConsole {
    using CustomCommandFn = std::function<void(DeveloperConsole&, const std::vector<std::string>&)>;

    crumblt::Registry* registry{nullptr};
    AssetCache* assets{nullptr};
    entt::entity* selected_entity{nullptr};
    PlaySession* session{nullptr};
    Camera* camera{nullptr};
    ViewportRect* viewport{nullptr};
    ProjectState* project{nullptr};
    GizmoState* gizmo{nullptr};
    entt::entity* hovered_entity{nullptr};
    crumblt::studio_plugins::PluginManager* plugins{nullptr};

    bool open{false};
    bool focus_requested{false};
    char input_buffer[512]{};
    std::vector<ConsoleLine> lines;
    std::vector<std::string> history;
    int history_pos{-1};
    std::string pending_command;
    bool scroll_to_bottom{false};
    bool json_mode{false};
    std::string active_command;

    bool autosave_enabled{false};
    double autosave_timer{0.0};
    std::chrono::steady_clock::time_point start_time{std::chrono::steady_clock::now()};
    int frame_count{0};
    float fps{0.0f};
    float frame_ms{0.0f};
    int draw_calls{0};

    std::unordered_map<std::string, ScriptModuleInfo> script_modules;
    std::unordered_set<std::string> script_capabilities;
    std::string manifest_path;
    std::unordered_map<std::string, std::string> aliases;
    std::unordered_map<std::string, CustomCommandFn> custom_commands;
    std::unordered_map<std::string, std::string> custom_help;

    DeveloperConsole(crumblt::Registry& reg, AssetCache& asset_cache, entt::entity& sel,
                     PlaySession& play_session, Camera& cam, ViewportRect& vp,
                     ProjectState& proj, GizmoState& gizmo_state, entt::entity& hovered)
        : registry(&reg), assets(&asset_cache), selected_entity(&sel),
          session(&play_session), camera(&cam), viewport(&vp), project(&proj),
          gizmo(&gizmo_state), hovered_entity(&hovered) {
        aliases["ls"] = "entities";
        aliases["rm"] = "delete";
        aliases["del"] = "delete";
        aliases["cls"] = "clear";
        aliases["?"] = "help";
        reload_script_capabilities();
        start_time = std::chrono::steady_clock::now();
        emit_line(ConsoleLevel::Info, "Crumblt Studio Developer Console. Type 'help' for commands, '~' to hide.");
    }

    static const char* level_name(ConsoleLevel level) {
        switch (level) {
            case ConsoleLevel::Warn: return "warn";
            case ConsoleLevel::Error: return "error";
            case ConsoleLevel::Output: return "output";
            default: return "info";
        }
    }

    static std::string json_escape(const std::string& in) {
        std::string out;
        out.reserve(in.size() + 8);
        for (unsigned char c : in) {
            switch (c) {
                case '"': out += "\\\""; break;
                case '\\': out += "\\\\"; break;
                case '\n': out += "\\n"; break;
                case '\r': out += "\\r"; break;
                case '\t': out += "\\t"; break;
                default:
                    if (c < 0x20) {
                        char buf[8];
                        std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                        out += buf;
                    } else {
                        out += static_cast<char>(c);
                    }
                    break;
            }
        }
        return out;
    }

    static std::string trim_copy(const std::string& s) {
        const size_t begin = s.find_first_not_of(" \t\r\n");
        if (begin == std::string::npos) return {};
        const size_t end = s.find_last_not_of(" \t\r\n");
        return s.substr(begin, end - begin + 1);
    }

    static std::string lower_copy(std::string s) {
        std::transform(s.begin(), s.end(), s.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return s;
    }

    static std::vector<std::string> tokenize(const std::string& line) {
        std::vector<std::string> out;
        std::string cur;
        bool in_quotes = false;
        char quote = 0;
        for (size_t i = 0; i < line.size(); ++i) {
            char c = line[i];
            if (in_quotes) {
                if (c == quote) {
                    in_quotes = false;
                } else if (c == '\\' && i + 1 < line.size() && (line[i + 1] == quote || line[i + 1] == '\\')) {
                    cur += line[++i];
                } else {
                    cur += c;
                }
            } else if (c == '"' || c == '\'') {
                in_quotes = true;
                quote = c;
            } else if (std::isspace(static_cast<unsigned char>(c))) {
                if (!cur.empty()) {
                    out.push_back(cur);
                    cur.clear();
                }
            } else {
                cur += c;
            }
        }
        if (!cur.empty()) out.push_back(cur);
        return out;
    }

    static std::string fmt_float(float value, int precision = 3) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%.*f", precision, value);
        return buf;
    }

    static std::string fmt_vec(const crumblt::math::Vec3& v) {
        return "(" + fmt_float(v.x) + ", " + fmt_float(v.y) + ", " + fmt_float(v.z) + ")";
    }

    static bool parse_float_token(const std::string& token, float& out) {
        try {
            size_t used = 0;
            const float value = std::stof(token, &used);
            if (used != token.size()) return false;
            out = value;
            return true;
        } catch (...) {
            return false;
        }
    }

    static bool parse_vec3_tokens(const std::vector<std::string>& tokens, size_t start,
                                  crumblt::math::Vec3& out, size_t& consumed) {
        consumed = 0;
        if (start >= tokens.size()) return false;
        const std::string& first = tokens[start];
        if (first.find(',') != std::string::npos) {
            std::string normalized = first;
            for (char& c : normalized) {
                if (c == '(' || c == ')' || c == '[' || c == ']' || c == ',') c = ' ';
            }
            std::istringstream ss(normalized);
            float x = 0.0f, y = 0.0f, z = 0.0f;
            std::string extra;
            if (!(ss >> x >> y >> z) || (ss >> extra)) return false;
            out = crumblt::math::Vec3(x, y, z);
            consumed = 1;
            return true;
        }
        if (start + 2 < tokens.size()) {
            float x = 0.0f, y = 0.0f, z = 0.0f;
            if (parse_float_token(tokens[start], x) &&
                parse_float_token(tokens[start + 1], y) &&
                parse_float_token(tokens[start + 2], z)) {
                out = crumblt::math::Vec3(x, y, z);
                consumed = 3;
                return true;
            }
        }
        return false;
    }

    static bool is_finite_vec(const crumblt::math::Vec3& v) {
        return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
    }

    static bool is_finite_quat(const crumblt::math::Quat& q) {
        return std::isfinite(q.x) && std::isfinite(q.y) && std::isfinite(q.z) && std::isfinite(q.w);
    }

    void receive(ConsoleLevel level, const std::string& text) {
        if (json_mode) {
            lines.push_back({level, std::string("{\"command\":\"") + json_escape(active_command) +
                "\",\"level\":\"" + level_name(level) + "\",\"message\":\"" + json_escape(text) + "\"}"});
        } else {
            lines.push_back({level, text});
        }
        if (lines.size() > 1000) {
            lines.erase(lines.begin(), lines.begin() + 200);
        }
        scroll_to_bottom = true;
    }
    void emit_line(ConsoleLevel level, const std::string& text) { receive(level, text); }
    void info(const std::string& text) { receive(ConsoleLevel::Info, text); }
    void output(const std::string& text) { receive(ConsoleLevel::Output, text); }
    void warn(const std::string& text) { receive(ConsoleLevel::Warn, text); }
    void error(const std::string& text) { receive(ConsoleLevel::Error, text); }

    // Surface queued Luau script output (print/warn/error) in the console:
    // print -> output level, warn -> warn, error -> error. Prefix ties
    // every line back to its script.
    void drain_luau_output(const crumblt::luau::LuauSandbox& sb, const std::string& script_label) {
        std::vector<crumblt::luau::LuauSandbox::OutputLine> lines;
        const_cast<crumblt::luau::LuauSandbox&>(sb).drain_output(lines);
        for (const auto& line : lines) {
            const std::string text = "[luau:" + script_label + "] " + line.text;
            if (line.level == 2) error(text);
            else if (line.level == 1) warn(text);
            else output(text);
        }
    }
    // Play Mode server thread -> UI thread relay (see PlaySession).
    void drain_play_luau_output() {
        if (!session) return;
        std::vector<std::pair<std::string, crumblt::luau::LuauSandbox::OutputLine>> queued;
        {
            std::lock_guard<std::mutex> lock(session->luau_output_mutex);
            queued = std::move(session->luau_output_queue);
            session->luau_output_queue.clear();
        }
        for (const auto& [label, line] : queued) {
            const std::string text = "[luau:" + label + "] " + line.text;
            if (line.level == 2) error(text);
            else if (line.level == 1) warn(text);
            else output(text);
        }
    }
    void drain_luau_output(const ScriptModuleInfo& info) {
        for (const auto& line : info.luau_output) {
            const std::string text = "[luau:" + info.name + "] " + line.text;
            if (line.level == 2) error(text);
            else if (line.level == 1) warn(text);
            else output(text);
        }
    }

    void update_frame(float dt, int frames, int draws) {
        frame_count = frames;
        draw_calls = draws;
        frame_ms = dt * 1000.0f;
        fps = (dt > 1e-6f) ? (1.0f / dt) : 0.0f;
        if (autosave_enabled && project && !(session && session->is_playing) && project->dirty &&
            !project->current_path.empty()) {
            autosave_timer += dt;
            if (autosave_timer >= 60.0) {
                autosave_timer = 0.0;
                std::string err;
                if (studio_project_fwd::save_project_to_file(*project, *registry, project->current_path, err)) {
                    info("Autosaved " + project->current_path);
                } else {
                    warn("Autosave failed: " + err);
                }
            }
        }
    }

    void toggle() {
        open = !open;
        if (open) focus_requested = true;
    }

    void submit(const std::string& raw_line) {
        const std::string command = trim_copy(raw_line);
        if (command.empty()) return;
        if (history.empty() || history.back() != command) {
            history.push_back(command);
            if (history.size() > 200) history.erase(history.begin());
        }
        history_pos = -1;
        execute(command);
    }

    entt::entity find_entity(const std::string& raw_token) const {
        if (raw_token.empty() || !registry) return entt::null;
        std::string token = raw_token;
        if (!token.empty() && token[0] == '#') token.erase(token.begin());
        bool numeric = !token.empty();
        for (char c : token) {
            if (!std::isdigit(static_cast<unsigned char>(c))) { numeric = false; break; }
        }
        if (numeric) {
            try {
                const unsigned long id = std::stoul(token);
                const auto entity = static_cast<entt::entity>(static_cast<uint32_t>(id));
                if (registry->valid(entity)) return entity;
            } catch (...) {}
        }
        std::string lower = lower_copy(raw_token);
        auto view = registry->view<const crumblt::ecs::Transform>();
        entt::entity case_insensitive_match = entt::null;
        for (auto entity : view) {
            if (!registry->valid(entity)) continue;
            const std::string display = studio_scene_fwd::entity_display_name(*registry, entity);
            if (display == raw_token) return entity;
            if (lower_copy(display) == lower && case_insensitive_match == entt::null) {
                case_insensitive_match = entity;
            }
        }
        // Also match entities that have a Name/Script but no Transform.
        for (auto entity : registry->view<const crumblt::ecs::Name>()) {
            if (!registry->valid(entity)) continue;
            const std::string display = studio_scene_fwd::entity_display_name(*registry, entity);
            if (display == raw_token) return entity;
            if (lower_copy(display) == lower && case_insensitive_match == entt::null) {
                case_insensitive_match = entity;
            }
        }
        return case_insensitive_match;
    }

    static std::vector<std::string> components_of(const crumblt::Registry& reg, entt::entity entity) {
        std::vector<std::string> out;
        if (reg.try_get<crumblt::ecs::Name>(entity)) out.push_back("Name");
        if (reg.try_get<crumblt::ecs::Transform>(entity)) out.push_back("Transform");
        if (reg.try_get<crumblt::ecs::Mesh>(entity)) out.push_back("Mesh");
        if (reg.try_get<crumblt::ecs::Avatar>(entity)) out.push_back("Avatar");
        if (reg.try_get<crumblt::ecs::Script>(entity)) out.push_back("Script");
        if (reg.try_get<crumblt::ecs::Space>(entity)) out.push_back("Space");
        return out;
    }

    static std::string join_strings(const std::vector<std::string>& values, const std::string& sep = ", ") {
        std::string out;
        for (size_t i = 0; i < values.size(); ++i) {
            if (i > 0) out += sep;
            out += values[i];
        }
        return out;
    }

    void reload_script_capabilities() {
        manifest_path = studio_project_fwd::resolve_relative_file("scripts/script_manifest.json");
        if (!studio_project_fwd::load_capability_manifest(manifest_path, script_capabilities)) {
            // Built-in Phase 2a allowlist fallback if a standalone binary has no scripts folder.
            script_capabilities = {"spawn_prop", "set_transform", "identity", "read_transform",
                                   "hierarchy_read", "hierarchy_write", "call_scripts"};
        }
    }

    bool validate_script_file(const std::string& request_path, ScriptModuleInfo& info, bool mark_loaded = false,
                              const std::string& runtime_hint = "") {
        // runtime_hint (Script.runtime) wins over the file extension so a
        // Luau script validates as Luau even before it is saved as .luau.
        info = ScriptModuleInfo{};
        info.source_path = request_path;
        info.path = studio_play_fwd::resolve_script_path_studio(request_path);
        const std::filesystem::path fs_path(info.path);
        info.name = fs_path.stem().string();
        if (info.name.empty()) info.name = fs_path.filename().string();
        if (info.name.empty()) info.name = "module";
        info.module_name = info.name;
        info.fuel_limit = 10000;
        info.memory_limit = 16 * 1024 * 1024;
        info.loaded = mark_loaded;
        std::error_code ec;
        if (!std::filesystem::exists(info.path, ec) || !std::filesystem::is_regular_file(info.path, ec)) {
            info.error = "Script not found: " + info.path;
            return false;
        }
        info.byte_size = static_cast<size_t>(std::filesystem::file_size(info.path, ec));
        const bool luau = runtime_hint == "luau" || runtime_hint == "wasm"
            ? runtime_hint == "luau"
            : fs_path.extension() == ".luau";
        info.runtime = luau ? "luau" : "wasm";
        crumblt::Registry dummy_registry;
        std::unordered_map<uint32_t, entt::entity> id_map;
        uint32_t next_id = 500;
        std::vector<uint32_t> online;
        if (luau) {
            crumblt::luau::LuauSandbox sandbox;
            // Validation runs with the GUI capabilities so GUI scripts that
            // call gui.get_player_gui() / Instance.new at top level validate
            // the same way they run in a real client.
            std::unordered_set<std::string> luau_caps = script_capabilities;
            for (const char* c : {"gui_create", "gui_read", "gui_write",
                                  "gui_events", "gui_focus", "gui_tween"}) {
                luau_caps.insert(c);
            }
            if (!sandbox.init(nullptr, crumblt::luau::kDefaultInstructionBudget,
                              crumblt::luau::kDefaultMemoryLimitBytes, &dummy_registry,
                              &id_map, &next_id, &luau_caps, &online)) {
                info.error = sandbox.last_error.empty() ? "Luau sandbox init failed" : sandbox.last_error;
                sandbox.cleanup();
                return false;
            }
            crumblt::gui::GuiRuntime scratch_gui;
            scratch_gui.document().reset(crumblt::gui::GuiClass::PlayerGui);
            if (project) {
                std::string gerr;
                crumblt::gui::gui_apply_starter_gui(project->starter_gui, scratch_gui.document(),
                                                   false, &gerr);
            }
            sandbox.host_ctx.local_user_entity_id = 1;
            sandbox.bind_gui(&scratch_gui, 1);
            if (!sandbox.load_file(info.path, info.name, false)) {
                info.error = sandbox.last_error.empty() ? "Luau validation failed" : sandbox.last_error;
                sandbox.drain_output(info.luau_output);
                sandbox.cleanup();
                return false;
            }
            sandbox.drain_output(info.luau_output);
            info.validate_ok = true;
            info.loaded = mark_loaded;
            info.has_init = sandbox.has_init;
            info.has_on_tick = sandbox.has_on_tick;
            info.has_on_user_enter = sandbox.has_on_user_enter;
            info.has_on_user_leave = sandbox.has_on_user_leave;
            if (sandbox.has_on_serialize) info.exports.push_back("on_serialize");
            if (sandbox.has_on_deserialize) info.exports.push_back("on_deserialize");
            sandbox.cleanup();
            return true;
        }
        crumblt::wasm::WasmSandbox sandbox;
        if (!sandbox.init(nullptr, info.fuel_limit, info.memory_limit, &dummy_registry,
                          &id_map, &next_id, &script_capabilities, &online)) {
            info.error = sandbox.last_error.empty() ? "Wasm sandbox init failed" : sandbox.last_error;
            sandbox.cleanup();
            return false;
        }
        if (!sandbox.load_file(info.path, info.name, false)) {
            info.error = sandbox.last_error.empty() ? "Script validation failed" : sandbox.last_error;
            sandbox.cleanup();
            return false;
        }
        info.validate_ok = true;
        info.loaded = mark_loaded;
        info.has_init = sandbox.has_init;
        info.has_on_tick = sandbox.has_on_tick;
        info.has_on_user_enter = sandbox.has_on_user_enter;
        info.has_on_user_leave = sandbox.has_on_user_leave;
        info.exports = sandbox.export_names();
        sandbox.cleanup();
        return true;
    }

    void register_command(const std::string& name, const std::string& help,
                          CustomCommandFn fn) {
        const std::string key = lower_copy(name);
        custom_commands[key] = std::move(fn);
        custom_help[key] = help;
    }

    // Defined below: execute() dispatch, command implementations, and ImGui rendering.
    void execute(const std::string& raw_line);
#ifndef CRUMBLT_UI_QT
    void render();
    static int input_callback(ImGuiInputTextCallbackData* data);
#endif
    std::string complete(const std::string& line) const;
    void emit_help(const std::string& topic);
    void cmd_script(const std::vector<std::string>& args, bool force, const std::string& raw_line);
    void cmd_tick(const std::vector<std::string>& args);
    void cmd_validate();
    void cmd_nancheck(const std::vector<std::string>& args);
    void cmd_gui(const std::vector<std::string>& args, const std::string& raw_line);
    void cmd_plugins(const std::string& raw_line);
};
} // namespace crumblt::studio_types
