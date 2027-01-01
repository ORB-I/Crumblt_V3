#pragma once

// M8 Studio plugins: package/manifest, deterministic package archives,
// per-plugin Luau sandbox with consent, settings, UI registration records,
// scene access (undo-grouped), lifecycle, error quarantine and hot reload.
// Editor-only: never part of rooms, snapshots or room packages.

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "crumblt/core/ecs.hpp"
#include "crumblt/core/json.hpp"

struct lua_State;
namespace crumblt::luau { struct LuauSandbox; }

namespace crumblt::studio_plugins {

inline constexpr uint32_t kStudioApiMajor = 1;
inline constexpr size_t kMaxPackageBytes = 2u * 1024u * 1024u;
inline constexpr size_t kMaxPackageFiles = 500;
inline constexpr size_t kMaxPathLength = 240;
inline constexpr size_t kMaxIconBytes = 512u * 1024u;
inline constexpr size_t kMaxSettingBytes = 16u * 1024u;
inline constexpr uint32_t kQuarantineErrors = 5;
inline constexpr int kQuarantineWindowSeconds = 60;

struct PluginLimits {
    uint64_t instruction_budget{200000};
    uint64_t memory_bytes{32ull * 1024ull * 1024ull};
    uint32_t max_coroutines{64};
    uint32_t log_lines_per_sec{64};
    uint32_t callback_warn_ms{50};
    uint32_t callback_limit_ms{200};
};

struct PluginManifest {
    bool valid{false};
    std::string id;
    std::string name;
    std::string version;
    std::string studio_api;
    std::string entry;
    std::string description;
    std::string author;
    std::string icon;
    std::set<std::string> capabilities;
    std::set<std::string> deny;
    PluginLimits limits;
};

const std::vector<std::string>& plugin_capability_names();
bool is_plugin_capability(const std::string& name);
bool is_valid_relative_path(const std::string& path, std::string* error = nullptr);
bool parse_plugin_manifest(const std::string& text, PluginManifest& out, std::string& error);
bool validate_plugin_directory(const std::filesystem::path& dir, PluginManifest& out,
                               std::string& hash, std::string& error,
                               std::vector<std::string>* files = nullptr);
// SHA-256 over sorted relative paths + file bytes (canonical package listing).
std::string compute_package_hash(const std::filesystem::path& dir,
                                 const std::vector<std::string>& files,
                                 std::string& error);
bool write_plugin_package(const std::filesystem::path& dir,
                          const std::filesystem::path& out_zip, std::string& hash,
                          std::string& error);
bool extract_plugin_package(const std::filesystem::path& zip,
                            const std::filesystem::path& dest_dir, std::string& error);

struct PluginPanel {
    std::string handle;
    std::string title;
    std::string dock{"right"};
    std::string content_json{"{}"};
    int on_event_ref{0};
};
struct PluginToolbarItem { std::string handle, text, tooltip; int on_click_ref{0}; };
struct PluginMenuItem { std::string handle, menu, label; int on_click_ref{0}; };

struct PluginManager;

struct PluginInstance {
    PluginManager* manager{nullptr};
    PluginManifest manifest;
    std::string scope;              // "user" or "project"
    std::string state_key;
    std::string package_dir;
    std::string content_hash;
    std::string status{"disabled"}; // enabled|disabled|quarantined|error|duplicate|consent_required
    std::string last_error;
    std::set<std::string> declared;
    std::set<std::string> granted;
    std::unordered_set<std::string> sandbox_caps;
    std::unordered_set<std::string> denied_once;
    bool needs_consent{false};
    bool dev{false};
    bool enabled{false};
    bool play_blocked{false};
    bool package_ok{true}; // false when manifest/record/hash validation failed
    std::map<std::string, crumblt::json::Value> settings;
    std::unordered_map<std::string, std::vector<int>> signal_waiters;
    uint64_t ui_revision{1};
    std::unique_ptr<crumblt::luau::LuauSandbox> sandbox;
    std::vector<PluginPanel> panels;
    std::vector<PluginToolbarItem> toolbar;
    std::vector<PluginMenuItem> menus;
    std::vector<std::string> log_lines;
    std::vector<int64_t> error_times;
    std::vector<std::string> pending_notifications;
    // Signal registry: signal name -> (lua registry ref, once).
    std::unordered_map<std::string, std::vector<std::pair<int, bool>>> signal_listeners;
    // Widget callback refs keyed "panelHandle|widgetId|event".
    std::unordered_map<std::string, int> ui_callbacks;
    // Paths chosen through the host file dialog (the only filesystem paths a
    // plugin may read/write via studio_files_read/studio_files_write).
    std::set<std::string> picked_read;
    std::set<std::string> picked_write;
    // Rolling log rate window timestamps (steady clock ms).
    std::vector<int64_t> log_times;
    // Last-good source snapshot for failed-reload fallback diagnostics.
    std::vector<std::string> source_files;
};

struct PluginNotification { std::string plugin_id, text, level; };

class PluginManager {
public:
    PluginManager();
    ~PluginManager();

    // config_dir holds plugin_state.json; user_plugins defaults to
    // config_dir/plugins. project_root adds <project_root>/plugins and
    // project-scoped records keyed by project path hash. Empty project_root
    // disables project scope.
    bool configure(const std::string& config_dir, const std::string& project_root,
                   std::string& error);
    void set_scene(crumblt::Registry* registry,
                   std::unordered_map<uint32_t, entt::entity>* id_to_entity,
                   uint32_t* next_id, entt::entity* selected, bool* play_active);
    void set_ui_available(bool available) { ui_available_ = available; }
    void set_asset_dir(const std::string& dir) { asset_dir_ = dir; }

    // Discovery + state load. Does not run plugin code; call startup().
    void scan();
    // Enables plugins saved as enabled (sorted by id), then applies pending
    // dev reload checks. Safe to call when there are no plugins.
    void startup();
    void shutdown();

    const std::vector<std::shared_ptr<PluginInstance>>& instances() const { return instances_; }
    PluginInstance* find(const std::string& id);

    // status_before_consent reports whether declared capabilities exceed the
    // previously granted set (re-consent needed before the plugin may run).
    bool consent_required(const std::string& id);
    bool grant_consent(const std::string& id, std::string& error);

    bool enable_plugin(const std::string& id, std::string& error);
    bool disable_plugin(const std::string& id, std::string& error);
    bool reload_plugin(const std::string& id, std::string& error);
    bool install_plugin(const std::filesystem::path& source, bool project_scope,
                        std::string& error);
    bool remove_plugin(const std::string& id, std::string& error, bool remove_settings = true);
    bool package_plugin(const std::filesystem::path& dir, const std::filesystem::path& out_zip,
                        std::string& error);
    // Copies project assets for studio.Assets:Import (host-side, requires the
    // plugin to hold studio_project_write).
    bool import_asset(const std::string& plugin_id, const std::string& source_path,
                      const std::string& name_hint, std::string& out_name, std::string& error);
    std::vector<std::string> list_assets(const std::string& plugin_id, const std::string& filter);

    // Manager-driven events (called by Studio on editor transitions).
    void tick(double dt);
    void notify_room_opened(const std::string& room_json);
    void notify_room_closed();
    void notify_selection_changed();
    void notify_play_started(const std::string& mode);
    void notify_play_stopped();
    void mark_play_active(bool active);
    bool trigger_panel_event(const std::string& id, const std::string& handle,
                             const std::string& event_name, const std::string& value_json);
    bool trigger_widget_event(const std::string& id, const std::string& panel_handle,
                              const std::string& widget_id, const std::string& event_name,
                              const std::string& value_json);
    bool trigger_ui_click(const std::string& id, const std::string& handle);

    // Undo support: hooks/callbacks run inside a scene transaction; a
    // successful edit is pushed as one undo entry, an error rolls back.
    bool undo_last(std::string& error);
    void begin_undo(const std::string& label, const std::string& owner = {});
    void end_undo(const std::string& owner = {});
    size_t undo_depth() const { return undo_stack_.size(); }

    // Capability helpers used by the Luau plugin API layer.
    bool has_effective_capability(const PluginInstance& inst, const std::string& cap) const;
    bool check_capability(PluginInstance& inst, const std::string& cap, const std::string& action,
                          std::string& error);
    std::string alloc_handle(const char* prefix);
    void touch_ui();

    // Host-provided integrations. Studio's Qt shell wires these to Qt dialogs,
    // clipboard and networking; headless hosts leave them empty and the
    // corresponding API calls fail cleanly instead of blocking.
    std::function<bool(const std::string& url, std::string& body, std::string& error)> network_hook;
    std::function<void(const std::string&)> clipboard_set_hook;
    std::function<bool(std::string&)> clipboard_get_hook;
    std::function<bool(const std::string& mode, const std::string& title,
                       const std::string& filter, std::string& out_path)> file_pick_hook;
    std::function<bool(const std::string& title, const std::string& message,
                       std::string& out_text)> prompt_hook;
    std::function<int(const std::string& title, const std::string& message)> confirm_hook;

    // Console/headless command surface: list|enable|disable|reload|install|
    // package|remove|undo|notifications. Returns text lines joined by '\n'.
    std::string handle_command(const std::string& line);

    // API hooks (also used by headless tests without a UI).
    bool fire_signal(PluginInstance& inst, const std::string& signal, const std::string& json_arg = "");
    bool call_hook(PluginInstance& inst, const std::string& hook, const std::string& json_arg = "",
                   bool has_arg = false);
    void record_error(PluginInstance& inst, const std::string& message, bool quarantine_check = true);
    void persist_state();
    // Persists one setting for a plugin (nullptr removes it); enforces the
    // 16 KiB per-plugin serialized settings cap.
    bool set_plugin_setting(PluginInstance& inst, const std::string& key,
                            const crumblt::json::Value* value, std::string& error);
    void add_log(PluginInstance& inst, const std::string& level, const std::string& text);
    void push_notification(const std::string& plugin_id, const std::string& text,
                           const std::string& level);
    crumblt::Registry* registry() const { return registry_; }
    std::unordered_map<uint32_t, entt::entity>* id_to_entity() const { return id_to_entity_; }
    uint32_t* next_entity_id() const { return next_entity_id_; }
    entt::entity* selected_entity() const { return selected_entity_; }
    bool play_active() const { return play_active_manual_ || (play_active_ && *play_active_); }
    const std::string& project_root() const { return project_root_; }
    const std::string& asset_dir() const { return asset_dir_; }
    std::vector<PluginNotification> notifications;
    uint64_t ui_revision() const { return ui_revision_; }

private:
    struct StateEntry {
        bool enabled{false};
        bool dev{false};
        std::set<std::string> granted;
        std::map<std::string, crumblt::json::Value> settings;
    };
    struct UndoEntry { std::string label; std::string snapshot_json; };

    bool create_runtime(PluginInstance& inst, bool call_enable, std::string& error);
    bool run_callback(PluginInstance& inst, const std::string& label, const char* name, int ref,
                      const std::string& json_arg, bool has_arg);
    bool raw_call(PluginInstance& inst, const char* hook, const std::string& json_arg, bool has_arg,
                  std::string& error);
    void apply_play_state(bool active);
    void clear_runtime_ui(PluginInstance& inst, lua_State* L);
    std::unique_ptr<crumblt::luau::LuauSandbox> create_sandbox(PluginInstance& inst,
                                                              std::string& error);
    std::unordered_set<std::string> sandbox_capabilities(const PluginInstance& inst) const;
    void unload_instance(PluginInstance& inst, bool call_hooks);
    void fire_instance_event(PluginInstance& inst, const std::string& signal,
                             const std::string& json_arg = "");
    std::string snapshot_scene();
    bool restore_scene(const std::string& snapshot_json, std::string& error);
    std::string state_key_for(bool project_scope, const std::string& id) const;
    StateEntry& state_for(const std::string& key);
    std::filesystem::path scope_dir(bool project_scope) const;
    std::string project_hash() const;
    void load_state();
    void save_state();

    std::string config_dir_;
    std::string project_root_;
    std::string asset_dir_;
    bool ui_available_{true};
    bool configured_{false};
    bool play_active_manual_{false};
    std::map<std::string, StateEntry> state_;
    std::vector<std::shared_ptr<PluginInstance>> instances_;
    std::vector<UndoEntry> undo_stack_;
    bool in_undo_scope_{false};
    std::string undo_scope_before_;
    std::string manual_undo_label_;
    std::string manual_undo_owner_;
    std::string last_installed_id_;
    uint64_t ui_revision_{1};
    std::unordered_map<uint32_t, entt::entity> internal_idmap_;
    uint32_t internal_next_id_{500};
    std::map<std::string, uint64_t> dev_mtimes_;
    std::map<std::string, std::chrono::steady_clock::time_point> dev_changed_at_;
    std::chrono::steady_clock::time_point last_dev_poll_{};
    uint64_t generation_counter_{0};
    uint64_t handle_counter_{0};
    int hook_depth_{0};
    bool play_applied_{false};
    std::vector<std::string> undo_labels_;

    crumblt::Registry* registry_{nullptr};
    std::unordered_map<uint32_t, entt::entity>* id_to_entity_{nullptr};
    uint32_t* next_entity_id_{nullptr};
    entt::entity* selected_entity_{nullptr};
    bool* play_active_{nullptr};
};

// Installs the `studio` and `plugin` globals into a sandbox whose
// host_ctx.plugin_instance points at inst. Called by the manager after init.
void install_studio_plugin_api(lua_State* L, crumblt::luau::LuauSandbox* sb);

} // namespace crumblt::studio_plugins

