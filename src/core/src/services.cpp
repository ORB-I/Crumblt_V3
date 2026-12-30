#include "crumblt/core/ecs/snapshot.hpp"
#include <cctype>
namespace crumblt::ecs {

std::string canonical_service_name(const std::string& service) {
    if (service.empty()) return "Workspace";
    if (service.rfind("PlayerStorage", 0) == 0) return service;
    if (service == "World" || service == "Workspace") return "Workspace";
    if (service == "Atmosphere" || service == "Lighting") return "Lighting";
    if (service == "ServerModules" || service == "ServerScriptStorage") return "ServerScriptStorage";
    if (service == "ServerVault" || service == "ServerStorage") return "ServerStorage";
    if (service == "Shared" || service == "ReplicatedStorage") return "ReplicatedStorage";
    return service;
}

bool resolve_service_token(const std::string& token, std::string& out_canonical) {
    if (token.empty()) return false;
    std::string t;
    t.reserve(token.size());
    for (char ch : token) t.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    if (t == "sm" || t == "servermodules" || t == "serverscriptstorage" || t == "serverscripts") {
        out_canonical = "ServerScriptStorage"; return true;
    }
    if (t == "sv" || t == "ss" || t == "servervault" || t == "serverstorage") {
        out_canonical = "ServerStorage"; return true;
    }
    if (t == "shared" || t == "rs" || t == "rep" || t == "replicatedstorage") {
        out_canonical = "ReplicatedStorage"; return true;
    }
    if (t == "world" || t == "ws" || t == "workspace") {
        out_canonical = "Workspace"; return true;
    }
    if (t == "atmosphere" || t == "lighting" || t == "lt") {
        out_canonical = "Lighting"; return true;
    }
    return false;
}

std::string service_display_name(const std::string& canonical_service) {
    const std::string c = canonical_service_name(canonical_service);
    if (c == "Workspace") return "World";
    if (c == "Lighting") return "Atmosphere";
    if (c == "ServerScriptStorage") return "ServerModules";
    if (c == "ServerStorage") return "ServerVault";
    if (c == "ReplicatedStorage") return "Shared";
    if (c.rfind("PlayerStorage", 0) == 0) return c;
    return c;
}

bool is_known_service_name(const std::string& service) {
    const std::string c = canonical_service_name(service);
    return c == "Workspace" || c == "Lighting" || c == "ServerScriptStorage" ||
           c == "ServerStorage" || c == "ReplicatedStorage" ||
           c.rfind("PlayerStorage", 0) == 0;
}

bool service_allows_transform(const std::string& canonical_service) {
    // Open parenting: any service may carry Transform; only Lighting stays
    // a settings singleton (atmosphere effects there are non-physical and
    // carry no Transform). Creators may place clever hierarchies anywhere.
    return canonical_service != "Lighting";
}

bool service_allows_children(const std::string& canonical_service) {
    return canonical_service != "Lighting";
}

std::string validate_service_placement(const std::string& canonical_service,
                                       bool has_transform, bool has_mesh,
                                       bool has_avatar, bool has_script,
                                       const std::string& path,
                                       bool has_sun, bool has_post) {
    const std::string where = path.empty() ? std::string("entity") : path;
    // Open placement (user decision): entities/components may be reparented
    // to any service. Lighting (Atmosphere) holds the room settings plus
    // non-physical atmosphere effects (Sun / Post FX): those may live there
    // only without Transform, Mesh, Avatar or Script. Script.context
    // enforcement is separate (below).
    if (canonical_service == "Lighting") {
        const bool atmosphere_effect = (has_sun || has_post) &&
            !has_transform && !has_mesh && !has_avatar && !has_script;
        if (!atmosphere_effect) {
            return where + ".service: Lighting (Atmosphere) only accepts non-physical atmosphere effects (Sun, Post FX) with no Transform, Mesh, Avatar or Script";
        }
        return "";
    }
    (void)has_transform; (void)has_mesh; (void)has_avatar;
    // Script.context matrix is enforced separately via
    // validate_script_context_placement (slice 5); placement alone only proves
    // a Script exists here -- its context decides whether that is legal.
    (void)has_script; (void)has_sun; (void)has_post;
    return "";
}

std::string script_context_name(ScriptContext context) {
    switch (context) {
        case ScriptContext::Server: return "Server";
        case ScriptContext::Client: return "Client";
        case ScriptContext::Replicated: return "Replicated";
        case ScriptContext::Editor: return "Editor";
        case ScriptContext::Module: return "Module";
    }
    return "Server";
}

bool script_runtime_from_name(const std::string& name) {
    return name == "wasm" || name == "luau";
}

std::string validate_script_runtime_context(const std::string& runtime,
                                              ScriptContext context,
                                              const std::string& path) {
    // Luau supports every script context now (Server, Client, Replicated,
    // Editor in Studio Play Mode). Both runtimes keep the same matrix; the
    // context decides where a script runs, not which runtime it may use.
    (void)runtime; (void)context; (void)path;
    return "";
}

// Execution-side context matrix (amendment A-5 / run contexts):
//   Server     -> server process only (real server + Studio Play embedded server)
//   Client     -> client process only (real client + Studio Play host)
//   Replicated -> one independent instance per machine (server AND client)
//   Editor     -> Studio Play Mode only (host side); never ships in room JSON
bool script_context_runs_on_server(ScriptContext context) {
    return context == ScriptContext::Server || context == ScriptContext::Replicated;
}

bool script_context_runs_on_client(ScriptContext context, bool studio_play) {
    switch (context) {
        case ScriptContext::Client: return true;
        case ScriptContext::Replicated: return true;
        case ScriptContext::Editor: return studio_play;
        case ScriptContext::Module: return false; // never auto-runs; loaded via require()
        case ScriptContext::Server: return false;
    }
    return false;
}

bool script_context_from_name(const std::string& name, ScriptContext& out) {
    // Scripting API v2: contexts are lowercase "server"|"client"|"replicated"|
    // "module" (plus legacy "editor"). Capitals from earlier rooms keep parsing.
    std::string lower;
    lower.reserve(name.size());
    for (char ch : name) lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    if (lower == "server") { out = ScriptContext::Server; return true; }
    if (lower == "client") { out = ScriptContext::Client; return true; }
    if (lower == "replicated") { out = ScriptContext::Replicated; return true; }
    if (lower == "module") { out = ScriptContext::Module; return true; }
    if (lower == "editor") { out = ScriptContext::Editor; return true; }
    return false;
}

std::string validate_script_context_placement(ScriptContext context,
                                              const std::string& canonical_service,
                                              const std::string& path, bool studio_only) {
    const std::string canon = canonical_service_name(canonical_service);
    const std::string where = path.empty() ? std::string("entity") : path;
    const std::string cname = script_context_name(context);
    auto fail = [&](const char* reason) {
        return where + ".script.context: " + cname + " script is not allowed in " + canon + " (" + reason + ")";
    };
    // Open placement (user decision): Server/Client/Replicated scripts may
    // live in any non-Lighting service -- the context selects where/when it
    // runs (execution still stubbed), not where it may be stored. The one
    // hard rule kept: Editor never ships in room JSON (studio_only=false).
    const bool is_player_storage = canon.rfind("PlayerStorage", 0) == 0;
    (void)is_player_storage;
    switch (context) {
        case ScriptContext::Server:
        case ScriptContext::Client:
        case ScriptContext::Replicated:
        case ScriptContext::Module:
            if (canon == "Lighting") return fail("Lighting is a settings singleton");
            return "";
        case ScriptContext::Editor:
            if (!studio_only)
                return fail("Editor scripts run in Studio Play Mode only and never ship in room JSON");
            return "";
    }
    return fail("unknown context");
}

bool is_replicated_service(const std::string& service) {
    (void)service;
    return service == "Workspace" || service == "Lighting" || service == "ReplicatedStorage";
}
bool is_replicated_entity(const std::string& service, const std::string& recipient_user_id,
                          const std::string& owner_user_id) {
    if (service == "PlayerStorage" || service.rfind("PlayerStorage[", 0) == 0)
        return !owner_user_id.empty() && recipient_user_id == owner_user_id;
    return is_replicated_service(service);
}
} // namespace crumblt::ecs
