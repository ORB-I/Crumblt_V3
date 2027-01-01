#include "crumblt/core/api_reference.hpp"
#include "crumblt/core/capabilities.hpp"

#include <algorithm>
#include <sstream>

namespace crumblt::api_reference {

namespace {

bool allowed_in(const capabilities::CapabilityInfo& info, uint32_t bit) {
    return (info.allowed_contexts & bit) != 0;
}

std::string contexts_text(const capabilities::CapabilityInfo& info) {
    if (info.allowed_contexts == capabilities::kCtxAny) return "any";
    std::vector<std::string> names;
    if (allowed_in(info, capabilities::kCtxServer)) names.push_back("Server");
    if (allowed_in(info, capabilities::kCtxClient)) names.push_back("Client");
    if (allowed_in(info, capabilities::kCtxReplicated)) names.push_back("Replicated");
    if (allowed_in(info, capabilities::kCtxEditor)) names.push_back("Editor");
    if (allowed_in(info, capabilities::kCtxModule)) names.push_back("Module");
    if (allowed_in(info, capabilities::kCtxStudio)) names.push_back("Studio");
    std::string out;
    for (size_t i = 0; i < names.size(); ++i) {
        if (i) out += ", ";
        out += names[i];
    }
    return out;
}

std::string scope_text(capabilities::Scope scope) {
    switch (scope) {
        case capabilities::Scope::Any: return "any machine";
        case capabilities::Scope::ClientMachine: return "client machine only";
        case capabilities::Scope::ServerMachine: return "server machine only";
    }
    return "any machine";
}

} // namespace

const std::vector<ApiEntry>& api_entries() {
    // Mirrors Specifications/Scripting_API.md. Keep signatures compact and
    // free of '|' characters so they fit Markdown table cells.
    static const std::vector<ApiEntry> entries = {
        // ---- Lifecycle ------------------------------------------------------
        {"Lifecycle", "init()", "export init", "-", "Called once after load"},
        {"Lifecycle", "on_tick(dt)", "export on_tick (no args)", "-", "Every tick; dt is 0.05 s on the server / embedded server and frame dt on the client"},
        {"Lifecycle", "on_user_enter(user_id)", "export on_user_enter(i32)", "-", "A user joins"},
        {"Lifecycle", "on_user_leave(user_id)", "export on_user_leave(i32)", "-", "A user leaves"},
        {"Lifecycle", "on_serialize() -> string", "export on_serialize() -> (i32 ptr, i32 len)", "-", "Persistent hot-reload state (manifest persist_across_reload)"},
        {"Lifecycle", "on_deserialize(blob)", "export on_deserialize(i32 ptr, i32 len)", "-", "Restores the blob before init on reload"},
        {"Lifecycle", "abi_version() -> 1..2", "export abi_version() -> i32", "-", "Optional ABI check; values outside 1..2 fail with ERR_LOAD"},

        // ---- env.* host functions ------------------------------------------
        {"env.* host functions", "env.spawn_prop(type, x, y, z [, rx, ry, rz]) -> id", "env.spawn_prop(i32, f32, f32, f32) -> i32", "spawn_prop", "Spawn a prop owned by this script; 0 at the spawn limit; Luau rotation in degrees"},
        {"env.* host functions", "env.set_transform(id, x, y, z [, rx, ry, rz])", "env.set_transform(i32, f32, f32, f32)", "set_transform", "Move/rotate an owned entity"},
        {"env.* host functions", "env.get_owned_count() / env.get_owned_entity(i)", "env.get_owned_count() / env.get_owned_entity(i32)", "spawn_prop", "Enumerate entities owned by this script instance"},
        {"env.* host functions", "env.get_local_user() / env.get_users()", "env.get_local_user() / env.get_users()", "identity", "Current user entity id and online user count"},
        {"env.* host functions", "env.get_entity_x/y/z(id)", "env.get_entity_x/y/z(i32)", "read_transform", "Read an entity's transform position (0 when absent)"},
        {"env.* host functions", "env.log(level, message)", "env.log(i32 level, i32 ptr, i32 len)", "log", "Structured host log line (0 debug, 1 info, 2 warn, 3 error)"},
        {"env.* host functions", "env.api_version", "env.api_version() -> i32", "-", "Host ABI version (2)"},
        {"env.* host functions", "env.has_capability(name) / env.can(name) / env.list_capabilities()", "-", "-", "Effective capability grants of the running script"},
        {"env.* host functions", "env.raycast(origin, direction [, max_distance]) -> hit or nil", "env.raycast(origin_ptr, dir_ptr, max_distance, ignore_entity, out_ptr) -> i32", "raycast", "Ray query against the shared Jolt world; max distance 1000"},

        // ---- Luau runtime library ------------------------------------------
        {"Luau runtime library", "Vector3, Vector2, Color3, CFrame, UDim, UDim2", "-", "-", "Immutable math value types with constructors, operators and Lerp helpers"},
        {"Luau runtime library", "Enum.<Type>.<Item>", "-", "-", "EasingStyle/Direction, RaycastFilterType, Material, KeyCode, UserInputType, Font, HumanoidStateType, NormalId, Face, SizingMode"},
        {"Luau runtime library", "TweenInfo.new(...) / RaycastParams.new() / Random.new([seed])", "-", "-", "Tween configuration, ray filter configuration, deterministic RNG"},
        {"Luau runtime library", "Instance.new(\"BindableEvent\" or \"BindableFunction\")", "-", "-", "In-memory bindables (other classes use CreateChild or the GUI/class APIs)"},
        {"Luau runtime library", "JSONEncode(v) / JSONDecode(s)", "env.json_encode / env.json_decode", "-", "Compact canonical JSON, 64 KiB and depth 32 limits; errors use ERR_SERIALIZE"},
        {"Luau runtime library", "time() / tick() / os.clock() / math.random", "env.clock_ms / env.clock_seconds", "-", "Deterministic host clock (seconds) and per-script seeded randomness"},
        {"Luau runtime library", "task.wait / task.spawn / task.delay / task.defer", "-", "-", "Coroutine scheduler; max 64 resumes per tick and 128 suspended tasks per script"},
        {"Luau runtime library", "Signal:Connect / Once / Wait / Fire (Connection:Disconnect)", "-", "instance_events, call_scripts", "Instance events, Shared.Events hub, bindables and Tween.Completed signals"},
        {"Luau runtime library", "services.* / game:GetService(name)", "-", "scene_query", "Canonical service nodes (Workspace, Lighting, ReplicatedStorage, ServerStorage, ServerScriptStorage, Players, StarterGui, StarterPlayer, PlayerGui)"},
        {"Luau runtime library", "node:FindFirstChild / WaitForChild / GetChildren / GetDescendants / IsA / GetFullName", "-", "hierarchy_read", "Scene hierarchy traversal on service and instance nodes"},
        {"Luau runtime library", "node:CreateChild(class, props) / node:Destroy()", "-", "hierarchy_write", "Create or destroy scene nodes (ownership checked); RemoteEvent/RemoteFunction and GUI classes are gated by their own capabilities"},
        {"Luau runtime library", "node:GetAttribute / SetAttribute / GetPropertyChangedSignal", "-", "attributes", "Instance attributes and property change notifications"},
        {"Luau runtime library", "node:Raycast(origin, direction, params)", "-", "raycast", "Workspace ray query with RaycastParams filtering"},
        {"Luau runtime library", "TweenService:Create(target, info, goals) -> Tween", "-", "call_scripts", "Property tweens with Play/Pause/Cancel/Destroy and Completed"},
        {"Luau runtime library", "ModuleScript require via module_require", "-", "module_require", "Load modules from module storage (scripts/ is module storage only)"},

        // ---- Remotes --------------------------------------------------------
        {"Remotes (M2)", "rs:CreateChild(\"RemoteEvent\" or \"RemoteFunction\", {Name=...})", "env.connect / env.disconnect", "remotes", "Create or resolve a replicated remote entity"},
        {"Remotes (M2)", "remote.OnServerEvent / OnClientEvent:Connect(fn)", "env.fire + on_remote_event export", "remotes", "Remote event listeners and delivery"},
        {"Remotes (M2)", "FireAllClients / FireClient / FireClientsInRadius / FireServer", "env.fire(handle, payload, target_kind, target_id, center, radius, reliable)", "remotes", "Fire events to all, one, radius-selected or the server"},
        {"Remotes (M2)", "OnServerInvoke / OnClientInvoke / InvokeServer / InvokeClient", "env.invoke / env.invoke_server / env.invoke_client + on_remote_result", "remotes", "Correlated request/response calls (max 64 pending per script)"},
        {"Remotes (M2)", "on_remote_event / on_remote_invoke global fallbacks", "on_remote_event / on_remote_invoke exports", "remotes", "Global fallback handlers when no per-remote handler is registered"},

        // ---- Avatars --------------------------------------------------------
        {"Animated avatars (M3/M4)", "avatar:GetClips / HasClip / GetJointNames / GetJointPosition", "env.avatar_exists / avatar_get_* imports", "avatar_read", "Read clip and skeleton data of an AvatarAppearance entity"},
        {"Animated avatars (M3/M4)", "AvatarAppearance component reads/writes (ModelAsset, ModelHash, Scale, colors)", "env.avatar_get_* / avatar_set_model / avatar_set_scale / avatar_set_color", "avatar_read, avatar_write", "Appearance access; client writes are limited to the local or owned avatar"},
        {"Animated avatars (M3/M4)", "avatar:PlayAnimation / StopAnimation / QueueAnimation / SetLocomotionClip", "env.avatar_play_clip / avatar_queue_clip / avatar_stop_clip / avatar_set_locomotion_clip", "avatar_animate", "Animation control; 10 calls per second per entity"},
        {"Animated avatars (M3/M4)", "AvatarAnimator component reads/writes", "env.avatar_set_clip_time / speed / crossfade / paused / loop / authority + getters", "avatar_read, avatar_animate", "Direct animator state access"},
        {"Animated avatars (M3/M4)", "Shared.Events.animation_started / animation_finished / animation_looped", "-", "avatar_events, call_scripts", "Animation lifecycle event hub payloads { entity_id, clip }"},

        // ---- GUI (M5) -------------------------------------------------------
        {"GUI (M5)", "Instance.new(guiClass [, parent])", "env.gui_class_id / env.gui_create", "gui_create", "Create PlayerGui/StarterGui root access, ScreenGui, elements, layouts and constraints"},
        {"GUI (M5)", "gui instance properties, GetAttribute/SetAttribute, FindFirstChild/GetChildren/Clone", "env.gui_get_* / env.gui_set_* / env.gui_prop_id / env.gui_find_child / env.gui_clone", "gui_read, gui_write", "Property and tree access with ERR_UNKNOWN_PROPERTY and ERR_NON_FINITE validation"},
        {"GUI (M5)", "Parent / Destroy / IsA / GetFullName / GetDescendants", "env.gui_set_parent / env.gui_destroy / env.gui_get_parent / env.gui_get_class_name", "gui_create, gui_read, gui_write", "Tree mutation with ownership checks"},
        {"GUI (M5)", "Shared.Events, instance signals (Activated, MouseEnter, TextChanged, Changed, ...)", "env.gui_connect_event / env.gui_disconnect_event / env.gui_poll_event", "gui_events", "Queued GUI event delivery and JSON polling"},
        {"GUI (M5)", "TextBox:CaptureFocus / ReleaseFocus / IsFocused", "env.gui_capture_focus / env.gui_release_focus / env.gui_is_focused", "gui_focus", "Text input focus capture"},
        {"GUI (M5)", "TweenService:Create(guiInstance, TweenInfo, goals) (GUI Tween object)", "env.gui_tween_f32 / gui_tween_color / gui_tween_udim2", "gui_tween, gui_read, gui_write", "GUI property tweens with Completed signal and PlaybackState"},
        {"GUI (M5)", "gui.get_player_gui() / Players.LocalPlayer.PlayerGui", "env.gui_root()", "gui_read", "Bound PlayerGui or StarterGui root"},

        // ---- World GUI (M6) -------------------------------------------------
        {"World GUI (M6)", "Instance.new(\"BillboardGui\" [, parent]) / Instance.new(\"SurfaceGui\" [, parent])", "gui_create with class ids", "gui_create", "World-space LayerCollector containers, defaulting to PlayerGui when no parent is given"},
        {"World GUI (M6)", "BillboardGui properties (Adornee, AdorneeBone, AlwaysOnTop, MaxDistance, StudsOffset, Size, ...)", "env.gui_set_* / env.gui_get_*", "gui_read, gui_write", "Nameplate-style billboards anchored to an entity or joint"},
        {"World GUI (M6)", "SurfaceGui properties (Adornee, Face, SizingMode, CanvasSize, PixelsPerStud, Active)", "env.gui_set_* / env.gui_get_*", "gui_read, gui_write", "Face-anchored panels sized in pixels or pixels-per-stud"},
        {"World GUI (M6)", "Enum.Face / Enum.SizingMode", "class/property ids", "-", "Face selection (Front/Back/... ) and FixedSize/PixelsPerStud sizing"},

        // ---- DataStore (M7) -------------------------------------------------
        {"DataStore (M7)", "datastore.get(namespace, key) -> value or nil", "-", "datastore", "Read a JSON-decoded value from the room-scoped persistent store"},
        {"DataStore (M7)", "datastore.set(namespace, key, value) -> true", "-", "datastore", "Write a JSON-serializable value (64 KiB max) and save atomically"},
        {"DataStore (M7)", "datastore.remove(namespace, key) -> bool", "-", "datastore", "Remove a key; true when one existed"},
        {"DataStore (M7)", "datastore.increment(namespace, key, delta) -> number", "-", "datastore", "Atomic numeric increment; a missing key starts at 0"},
        {"DataStore (M7)", "datastore.list(namespace) -> { keys }", "-", "datastore", "Sorted key names in a namespace (1024 keys and 64 namespaces max)"},
        {"DataStore (M7)", "datastore.bytes_used() -> number", "-", "datastore", "Approximate bytes used by the room store (1 MiB room cap)"},
    };
    return entries;
}

std::string render_api_reference() {
    const auto& entries = api_entries();
    std::ostringstream out;
    out << "# Crumblt Scripting API reference\n\n";
    out << "<!-- Generated by crumblt::api_reference::render_api_reference() from the curated table in\n";
    out << "     src/core/src/api_reference.cpp. Do not edit by hand; run crumblt-tests with\n";
    out << "     CRUMBLT_UPDATE_API_DOCS=1 to regenerate. Host ABI version: "
        << capabilities::kScriptAbiVersion << "; manifest schema version: "
        << capabilities::kCapabilityManifestVersion << ". -->\n\n";
    out << "This is the compact, generated lookup companion to "
           "[Specifications/Scripting_API.md](../Specifications/Scripting_API.md). "
           "A `-` in the WASM column means the surface is Luau-only (or has no dedicated WASM import); "
           "a `-` in the capability column means the entry needs no capability beyond the host's "
           "structural checks. Capability rules are listed in [CAPABILITY_MATRIX.md](CAPABILITY_MATRIX.md).\n\n";
    out << "Every denial uses `ERR_CAPABILITY capability denied: <cap>`; other error codes are "
           "`ERR_PARSE`, `ERR_LOAD`, `ERR_INVALID_ARG`, `ERR_INVALID_HANDLE`, `ERR_OWNERSHIP`, "
           "`ERR_LIMIT_*`, `ERR_SERIALIZE`, `ERR_NO_HANDLER`, `ERR_DISCONNECT`, `ERR_NOT_CONNECTED`, "
           "`ERR_NOT_FOUND`, `ERR_CYCLE`, `ERR_TIMEOUT`, `ERR_TRAP`, `ERR_INTERNAL`.\n\n";

    std::vector<std::string> groups;
    for (const auto& e : entries) {
        bool seen = false;
        for (const auto& g : groups) if (g == e.group) { seen = true; break; }
        if (!seen) groups.push_back(e.group);
    }
    out << "## Sections\n\n";
    for (const auto& g : groups) {
        out << "- " << g << "\n";
    }
    out << "\n";
    for (const auto& g : groups) {
        out << "## " << g << "\n\n";
        out << "| Luau | WASM | Capability | Notes |\n|---|---|---|---|\n";
        for (const auto& e : entries) {
            if (g != e.group) continue;
            out << "| `" << e.luau << "` | " << (std::string(e.wasm) == "-" ? "-" : "`" + std::string(e.wasm) + "`")
                << " | " << (std::string(e.capability) == "-" ? "-" : "`" + std::string(e.capability) + "`")
                << " | " << e.description << " |\n";
        }
        out << "\n";
    }
    return out.str();
}

std::string render_capability_matrix() {
    const auto& caps = capabilities::all_capabilities();
    std::ostringstream out;
    out << "# Crumblt scripting capability matrix\n\n";
    out << "<!-- Generated by crumblt::api_reference::render_capability_matrix() from\n";
    out << "     capabilities::all_capabilities() in src/core/src/capabilities.cpp. Do not edit by\n";
    out << "     hand; run crumblt-tests with CRUMBLT_UPDATE_API_DOCS=1 to regenerate.\n";
    out << "     Manifest schema version: " << capabilities::kCapabilityManifestVersion << ". -->\n\n";
    out << "Capabilities are the only way a script reaches host surfaces. Unknown capability names are "
           "always denied; grants are filtered by the script's context and by the machine the script "
           "runs on (client runtime vs authoritative server).\n\n";
    out << "## Context and scope rules\n\n";
    out << "- `any` means Server, Client, Replicated, Editor and Module contexts.\n";
    out << "- Client-machine capabilities (`gui_*`, `input`, `camera`) require a client-capable context: "
           "`Client` always, `Editor` when running on a client machine, and `Replicated`/`Module` only "
           "when executed by the client runtime. They are dropped on a server machine.\n";
    out << "- `datastore` requires a server-machine context: `Server` always, `Editor` when running on "
           "the server, and `Replicated`/`Module` only when executed by the server runtime. It is "
           "dropped on a client machine.\n";
    out << "- Deny lists win over grants (manifest `deny` and per-script `deny`). Per-script "
           "`capabilities` replaces the manifest defaults; `untrusted: true` uses the restrictive "
           "baseline.\n";
    out << "- Legacy manifests (no `version`, including v1.5.0) keep lenient parsing and the seven "
           "legacy defaults; version 1 manifests are strict and reject unknown keys or capabilities.\n";
    out << "- Legacy full object-model trust is an explicit flag: it applies only to a version 0 "
           "manifest that declares no top-level `capabilities` or `deny`, and to a script whose "
           "rule (if any) has no allow list, deny list or `untrusted` marker. Version 1 manifests and "
           "every explicit capability/deny list never gain object-model capabilities implicitly.\n\n";
    out << "## Capability matrix (" << caps.size() << " capabilities)\n\n";
    out << "| Capability | Allowed contexts | Machine scope | Purpose |\n|---|---|---|---|\n";
    for (const auto& info : caps) {
        out << "| `" << info.name << "` | " << contexts_text(info) << " | " << scope_text(info.scope)
            << " | " << info.description << " |\n";
    }
    out << "\n## Defaults\n\n";
    const auto legacy = capabilities::legacy_default_capabilities();
    out << "**v1.5.0 legacy defaults (" << legacy.size() << "):** ";
    {
        std::vector<std::string> names(legacy.begin(), legacy.end());
        std::sort(names.begin(), names.end());
        for (size_t i = 0; i < names.size(); ++i) {
            if (i) out << ", ";
            out << "`" << names[i] << "`";
        }
        out << "\n\n";
    }
    const auto untrusted = capabilities::untrusted_default_capabilities();
    out << "**Untrusted baseline (" << untrusted.size() << "):** ";
    {
        std::vector<std::string> names(untrusted.begin(), untrusted.end());
        std::sort(names.begin(), names.end());
        for (size_t i = 0; i < names.size(); ++i) {
            if (i) out << ", ";
            out << "`" << names[i] << "`";
        }
        out << "\n\n";
    }
    out << "`remotes` is opt-in in both sets and must be granted explicitly (the built-in "
           "`ClientScriptRuntime` default options do include it). `datastore` is opt-in as well, "
           "including for legacy manifests: scripts that do not request it are denied.\n";
    return out.str();
}

const char* api_reference_doc_path() { return "docs/API_REFERENCE.md"; }
const char* capability_matrix_doc_path() { return "docs/CAPABILITY_MATRIX.md"; }

} // namespace crumblt::api_reference