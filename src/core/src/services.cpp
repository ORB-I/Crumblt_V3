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
    // Placement only (slice 5 owns the Script.context enum/matrix). A Script
    // component here must never be treated as silently movable elsewhere.
    (void)has_script;
    return "";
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
