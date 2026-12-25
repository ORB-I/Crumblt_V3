#include "crumblt/core/ecs/snapshot.hpp"
namespace crumblt::ecs {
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
