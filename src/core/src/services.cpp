#include "crumblt/core/ecs/snapshot.hpp"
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
    return canonical_service == "Workspace";
}

bool service_allows_children(const std::string& canonical_service) {
    return canonical_service != "Lighting";
}

std::string validate_service_placement(const std::string& canonical_service,
                                       bool has_transform, bool has_mesh,
                                       bool has_avatar, bool has_script,
                                       const std::string& path) {
    const std::string where = path.empty() ? std::string("entity") : path;
    if (canonical_service == "Lighting") {
        return where + ".service: Lighting (Atmosphere) is a settings singleton; entities/components are not allowed here";
    }
    if (has_transform && !service_allows_transform(canonical_service)) {
        return where + ".transform: Transform is not allowed in " + canonical_service +
               " (storage/services have no Transform; Workspace leaves own theirs)";
    }
    if (has_mesh && canonical_service != "Workspace") {
        return where + ".mesh: Mesh is only allowed in Workspace, not " + canonical_service;
    }
    if (has_avatar && canonical_service != "Workspace") {
        return where + ".avatar: Avatar is only allowed in Workspace, not " + canonical_service;
    }
    // Script.context matrix is enforced separately via
    // validate_script_context_placement (slice 5); placement alone only proves
    // a Script exists here -- its context decides whether that is legal.
    (void)has_script;
    return "";
}

std::string script_context_name(ScriptContext context) {
    switch (context) {
        case ScriptContext::Server: return "Server";
        case ScriptContext::Client: return "Client";
        case ScriptContext::Replicated: return "Replicated";
        case ScriptContext::Editor: return "Editor";
    }
    return "Server";
}

bool script_context_from_name(const std::string& name, ScriptContext& out) {
    if (name == "Server") { out = ScriptContext::Server; return true; }
    if (name == "Client") { out = ScriptContext::Client; return true; }
    if (name == "Replicated") { out = ScriptContext::Replicated; return true; }
    if (name == "Editor") { out = ScriptContext::Editor; return true; }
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
    const bool is_player_storage = canon.rfind("PlayerStorage", 0) == 0;
    switch (context) {
        case ScriptContext::Server:
            // Allowed: SSS/ServerStorage/Workspace/ReplicatedStorage(module). Forbidden: PlayerStorage.
            if (is_player_storage) return fail("Server scripts never run in PlayerStorage");
            if (canon == "Lighting") return fail("Lighting is a settings singleton");
            return "";
        case ScriptContext::Client:
            // Allowed: PlayerStorage/ReplicatedStorage(module). Forbidden: Workspace/ServerStorage/SSS.
            if (canon == "Workspace" || canon == "ServerStorage" || canon == "ServerScriptStorage")
                return fail("Client scripts run on the client only; use PlayerStorage or a ReplicatedStorage module");
            if (canon == "Lighting") return fail("Lighting is a settings singleton");
            if (!is_player_storage && canon != "ReplicatedStorage")
                return fail("unknown service");
            return "";
        case ScriptContext::Replicated:
            // Allowed: ReplicatedStorage only (one independent instance per machine).
            if (canon != "ReplicatedStorage")
                return fail("Replicated scripts belong in ReplicatedStorage; no shared memory between instances");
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
    if (service == "PlayerStorage") return !owner_user_id.empty() && recipient_user_id == owner_user_id;
    return is_replicated_service(service);
}
} // namespace crumblt::ecs
