#include "server_peer.hpp"
#include "crumblt/core/physics.hpp"
#include "crumblt/core/io.hpp"
#include <algorithm>
#include <cctype>
namespace crumblt::server_peer {
bool is_valid_room_id_value(const std::string& id) {
    if (id.empty() || id.size() > 64) return false;
    if (id == "." || id == "..") return false;
    for (unsigned char c : id) {
        if (!(std::isalnum(c) || c == '_' || c == '-')) return false;
    }
    return true;
}


uint32_t world_max_occupants(const crumblt::Registry& registry) {
    // Workspace space settings are authoritative; keep the legacy Space scan
    // for registries without room_settings.
    if (const auto* rs = crumblt::ecs::room_settings_ctx_or_null(registry)) {
        if (rs->max_occupants > 0) return rs->max_occupants;
    }
    auto view = registry.view<const crumblt::ecs::Space>();
    for (auto entity : view) {
        const auto& space = view.get<const crumblt::ecs::Space>(entity);
        if (space.max_occupants > 0) return space.max_occupants;
    }
    return 64;
}

crumblt::math::Vec3 world_spawn_position(const crumblt::Registry& registry, size_t index) {
    crumblt::math::Vec3 base(0.0f, crumblt::physics::kPlayerGroundY, 4.0f);
    auto view = registry.view<const crumblt::ecs::Name, const crumblt::ecs::Transform>();
    for (auto entity : view) {
        const auto& name = view.get<const crumblt::ecs::Name>(entity);
        const std::string lower = crumblt::io::ascii_lower(name.value);
        if (lower.find("spawn") != std::string::npos) {
            base = view.get<const crumblt::ecs::Transform>(entity).position;
            break;
        }
    }
    if (base.y < crumblt::physics::kCapsuleHalfHeight) {
        base.y = crumblt::physics::kCapsuleHalfHeight;
    }
    base.x += static_cast<float>(index) * 1.0f;
    return base;
}

crumblt::ecs::WorldSnapshot capture_persistent_snapshot(
    const crumblt::Registry& registry,
    uint64_t tick,
    const std::string& room_name
) {
    auto snap = crumblt::ecs::WorldSnapshot::capture(registry, tick, room_name);
    snap.entities.erase(
        std::remove_if(snap.entities.begin(), snap.entities.end(),
            [](const crumblt::ecs::EntitySnapshot& e) { return e.has_avatar; }),
        snap.entities.end()
    );
    return snap;
}


} // namespace crumblt::server_peer
