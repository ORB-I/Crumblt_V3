#pragma once
// M5 GUI scripting host: a sandbox-agnostic bridge between scripts (Luau /
// WASM) and a GuiRuntime. Handles are opaque i32 values carrying a slot index
// and a generation counter, so stale handles are rejected with
// ERR_INVALID_HANDLE instead of aliasing a recycled node. All mutations are
// ownership-checked (only nodes owned by this script instance) and
// capability-gated (gui_create / gui_read / gui_write / gui_events /
// gui_focus / gui_tween), with per-tick limits from GuiLimits.
#include "crumblt/core/gui.hpp"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace crumblt::gui {

enum class GuiScriptError : int32_t {
    Ok = 0,
    InvalidClass,
    InvalidParent,
    NotFound,
    Depth,
    Cycle,
    Protected,
    Limit,
    Type,
    UnknownProperty,
    NonFinite,
    Range,
    TextTotal,
    InvalidImage,
    Corrupt,
    UnknownClass,
    InvalidHandle,
    Capability,
    Ownership,
    RateLimit,
    InvalidArg,
    InvalidEvent,
    InvalidState,
};

const char* gui_script_error_name(GuiScriptError e);
// Maps an ERR_* string produced by GuiDocument / GuiRuntime to a code.
GuiScriptError gui_script_error_from_string(const std::string& err);

// Event delivered to a script after it was routed to a node the script has a
// listener on. handle is the script's handle for the node.
struct GuiScriptEvent {
    int32_t handle{0};
    std::string name;
    int32_t button{0};
    float x{0.0f};
    float y{0.0f};
    float scroll_delta{0.0f};
    std::string text;
    std::string property;
    int64_t tick{0};
};

enum class GuiScriptSlotKind : uint8_t { Free = 0, Node = 1, Connection = 2 };

class GuiScriptHost {
public:
    static constexpr int kSlotBits = 12;
    static constexpr uint32_t kSlotMask = (1u << kSlotBits) - 1u;
    static constexpr uint32_t kMaxSlots = kSlotMask; // slot 0 is reserved (invalid handle)

    GuiScriptHost() = default;
    GuiScriptHost(GuiRuntime* runtime, uint32_t owner_script,
                  const std::unordered_set<std::string>* capabilities = nullptr, GuiLimits limits = {});

    // Re-binds the host (called when the script's runtime or identity changes).
    // Clears handles, listeners, tweens and pending events; caps are kept.
    void bind(GuiRuntime* runtime, uint32_t owner_script,
              const std::unordered_set<std::string>* capabilities = nullptr);
    void set_limits(const GuiLimits& limits);

    GuiRuntime* runtime() const { return runtime_; }
    uint32_t owner_script() const { return owner_script_; }
    bool has_capability(const char* cap) const;
    GuiScriptError last_error_code() const { return last_error_code_; }
    const std::string& last_error() const { return last_error_; }

    // Tick lifecycle: resets per-tick mutation/event counters and advances
    // the tick stamp used for events. advance() must be called once per tick
    // with the elapsed time to drive tweens.
    void begin_tick(int64_t tick);
    int64_t tick() const { return tick_; }
    void advance(double dt_seconds);

    // Engine/host fan-out: call for each GuiEvent drained from the runtime.
    // Events are delivered only to listeners on that node and count toward
    // events_per_script_per_tick; events beyond the cap are dropped.
    void deliver_event(const GuiEvent& ev);
    bool pop_event(GuiScriptEvent& out);
    size_t pending_event_count() const { return pending_events_.size(); }
    size_t dropped_events() const { return dropped_events_; }

    // Counters / introspection.
    size_t live_handles() const;
    size_t live_listeners() const;
    size_t active_tweens() const;
    size_t mutations_this_tick() const { return mutations_this_tick_; }
    size_t events_this_tick() const { return events_this_tick_; }
    uint32_t node_of(int32_t handle) const; // 0 when invalid
    bool handle_alive(int32_t handle) const;
    // Drops every handle/listener/tween pointing at a destroyed node subtree
    // without touching the document. Called automatically by destroy().
    void forget_node(uint32_t node_id);

    // ---- Node operations -------------------------------------------------
    // Handle for the document root (PlayerGui / StarterGui). gui_read.
    int32_t root_handle();
    // Creates a node owned by this script under the parent handle. gui_create.
    int32_t create(const std::string& class_name, int32_t parent_handle);
    // Destroys an owned node subtree. gui_write.
    int32_t destroy(int32_t handle);
    // Deep-clones a readable node under its current parent, owned by this
    // script. gui_read + gui_create.
    int32_t clone(int32_t handle);
    // Reparents an owned node. gui_write. Cannot move the root.
    int32_t set_parent(int32_t handle, int32_t new_parent_handle);
    // Returns a handle for an existing node id (internal/host use), or 0.
    int32_t intern_node(uint32_t node_id);

    // ---- Properties -------------------------------------------------------
    int32_t set_value(int32_t handle, const std::string& prop, const GuiValue& value);
    int32_t set_number(int32_t handle, const std::string& prop, double v);
    int32_t set_bool(int32_t handle, const std::string& prop, bool v);
    int32_t set_int(int32_t handle, const std::string& prop, int32_t v);
    int32_t set_string(int32_t handle, const std::string& prop, const std::string& v);
    int32_t set_color(int32_t handle, const std::string& prop, GuiColor3 v);
    int32_t set_vec2(int32_t handle, const std::string& prop, GuiVec2 v);
    int32_t set_udim(int32_t handle, const std::string& prop, GuiUDim v);
    int32_t set_udim2(int32_t handle, const std::string& prop, GuiUDim2 v);

    int32_t get_value(int32_t handle, const std::string& prop, GuiValue* out);
    int32_t get_number(int32_t handle, const std::string& prop, double* out);
    int32_t get_bool(int32_t handle, const std::string& prop, bool* out);
    int32_t get_string(int32_t handle, const std::string& prop, std::string* out);
    int32_t get_color(int32_t handle, const std::string& prop, GuiColor3* out);
    int32_t get_vec2(int32_t handle, const std::string& prop, GuiVec2* out);
    int32_t get_udim2(int32_t handle, const std::string& prop, GuiUDim2* out);

    // ---- Queries ----------------------------------------------------------
    std::string class_name(int32_t handle);
    int32_t child_count(int32_t handle);
    int32_t child(int32_t handle, int32_t index);
    int32_t find_child(int32_t handle, const std::string& name);
    int32_t parent_handle(int32_t handle);

    // ---- Events -----------------------------------------------------------
    static bool is_valid_event_name(const std::string& name);
    // Connects a listener on (handle, event). Returns a connection handle.
    // gui_events. Limited to limits.max_listeners_per_script live listeners.
    int32_t connect(int32_t handle, const std::string& event);
    int32_t disconnect(int32_t conn_handle);

    // ---- Focus ------------------------------------------------------------
    // gui_focus; only TextBox nodes can take focus.
    int32_t capture_focus(int32_t handle);
    int32_t release_focus(int32_t handle);
    int32_t is_focused(int32_t handle, bool* out);

    // ---- Tweens -----------------------------------------------------------
    // Animates an owned node property from its current value to target over
    // duration seconds. Only Number / Color3 / Vector2 / UDim / UDim2
    // properties are tweenable. gui_tween. Limited to max_tweens_per_script.
    int32_t tween_value(int32_t handle, const std::string& prop, const GuiValue& target, double duration);
    int32_t tween_number(int32_t handle, const std::string& prop, double target, double duration);
    int32_t tween_color(int32_t handle, const std::string& prop, GuiColor3 target, double duration);

private:
    struct Slot {
        GuiScriptSlotKind kind{GuiScriptSlotKind::Free};
        uint32_t generation{1};
        uint32_t node_id{0};       // Node slots
        uint32_t conn_node{0};     // Connection slots: target node id
        std::string event;         // Connection slots: event name
    };
    struct Tween {
        uint32_t node_id{0};
        std::string prop;
        PropKind kind{PropKind::Number};
        GuiValue from;
        GuiValue to;
        double elapsed{0.0};
        double duration{0.0};
        bool active{true};
    };

    GuiScriptError fail(GuiScriptError e, const std::string& detail = {});
    GuiScriptError ok();
    bool check_cap(const char* cap);
    bool check_mutation();
    int32_t alloc_slot(GuiScriptSlotKind kind);
    Slot* resolve_slot(int32_t handle, GuiScriptSlotKind kind);
    const Slot* resolve_slot(int32_t handle, GuiScriptSlotKind kind) const;
    void release_slot(int32_t handle);
    int32_t alloc_node_handle(uint32_t node_id);
    // Validates handle + capability + ownership; returns node id (0 on error,
    // error already recorded).
    uint32_t resolve_owned(int32_t handle, const char* cap);
    uint32_t resolve_readable(int32_t handle, const char* cap);
    static GuiValue lerp_value(const GuiValue& a, const GuiValue& b, float t);
    void destroy_tweens_for(uint32_t node_id);

    mutable GuiScriptError last_error_code_{GuiScriptError::Ok};
    mutable std::string last_error_;
    GuiRuntime* runtime_{nullptr};
    uint32_t owner_script_{0};
    const std::unordered_set<std::string>* capabilities_{nullptr};
    GuiLimits limits_{};
    std::vector<Slot> slots_; // index 0 unused
    std::unordered_map<uint32_t, int32_t> node_handles_; // node id -> handle
    std::vector<Tween> tweens_;
    std::vector<GuiScriptEvent> pending_events_;
    size_t dropped_events_{0};
    size_t mutations_this_tick_{0};
    size_t events_this_tick_{0};
    int64_t tick_{0};
};

} // namespace crumblt::gui
