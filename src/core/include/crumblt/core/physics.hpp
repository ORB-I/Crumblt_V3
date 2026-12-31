#pragma once

#include <memory>
#include <vector>
#include <cmath>
#include <entt/entt.hpp>
#include "crumblt/core/ecs/components.hpp"
#include "crumblt/core/math.hpp"

namespace crumblt::physics {

// One shared gravity value and one shared player capsule shape for the server,
// Studio Play Mode, and the client.
constexpr math::Vec3 kDefaultGravity{0.0f, -9.81f, 0.0f};
constexpr float kCapsuleRadius = 0.4f;
constexpr float kCapsuleHeight = 2.0f; // tip-to-tip, including both caps
constexpr float kCapsuleHalfHeight = 0.5f * kCapsuleHeight;
constexpr float kPlayerGroundY = kCapsuleHalfHeight;
constexpr float kDefaultJumpSpeed = 6.5f;

struct AABB {
    math::Vec3 min{0.0f, 0.0f, 0.0f};
    math::Vec3 max{0.0f, 0.0f, 0.0f};
};

// Returns the gravity vector from the world's first Space component, or the
// shared default (-9.81 on Y) when no Space component exists.
math::Vec3 world_gravity(const entt::registry& registry);

// Builds the world-space AABB for a static collider entity. Entities with an
// Avatar component are dynamic player capsules and never static colliders.
bool static_collider_aabb(const entt::registry& registry, entt::entity entity, AABB& out);

// Builds the world-space AABB for a non-static ("unanchored") BoxCollider
// entity: a part with BoxCollider::is_static == false. Avatar entities are
// never props.
bool dynamic_collider_aabb(const entt::registry& registry, entt::entity entity, AABB& out);

// Collects all static colliders (baseplate and placed props/UGC props).
std::vector<AABB> collect_static_colliders(const entt::registry& registry);

// Collects every solid collider for the player capsule: static colliders plus
// non-static (dynamic) BoxCollider parts at their current ECS transforms.
// Used by client and Studio prediction so predicted movement is blocked by
// unanchored props as well as static geometry.
std::vector<AABB> collect_solid_colliders(const entt::registry& registry);

// The player capsule is the only player body. position is the capsule center.
struct PlayerBody {
    float vertical_velocity{0.0f};
    bool grounded{false};
};

// Persistent Jolt simulation for non-static ("unanchored") BoxCollider parts.
// A part with BoxCollider::is_static == false becomes a dynamic rigid body:
// it falls under gravity, collides with static colliders and other dynamic
// parts, and can be pushed by the player capsule. Each step() reconciles the
// bodies with the registry, advances the simulation, and writes the simulated
// position/rotation back onto the ECS Transform so snapshots replicate it.
//
// One instance is owned per authoritative simulation (a server room or the
// Studio Play Mode embedded server). Not thread-safe; call from one thread.
class DynamicSimulation {
public:
    DynamicSimulation();
    ~DynamicSimulation();
    DynamicSimulation(const DynamicSimulation&) = delete;
    DynamicSimulation& operator=(const DynamicSimulation&) = delete;

    // Reconciles bodies with the registry (adds new unanchored parts, removes
    // parts that were deleted or re-anchored, picks up external transform moves
    // such as script teleports), advances dynamic bodies by dt seconds using
    // the registry's gravity, and writes transforms back.
    void step(entt::registry& registry, float dt);

    // Pushes dynamic bodies touched by a moving player capsule. Call after the
    // player step for the same tick with the player's capsule center, the
    // horizontal displacement applied this tick, and the tick dt.
    void push_from_capsule(const math::Vec3& player_position,
                           const math::Vec3& player_delta,
                           float dt,
                           float radius = kCapsuleRadius,
                           float height = kCapsuleHeight);

    // Removes all bodies (e.g., when leaving Play Mode or switching rooms).
    void reset();

    // Number of active dynamic bodies (for diagnostics/tests).
    std::size_t body_count() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// --- Render interpolation helpers (display only; never feed physics) ------
// Shared by client (remote entities) and Studio Play (remote entities) so
// 20 Hz authoritative transforms render smoothly at display rate.

// Frame-rate independent exponential smoothing toward a target position.
// lambda ~ 18/s: converges in roughly 3 frames at 60 Hz, still fast enough
// to track a jump arc without lag-feel. dt is clamped defensively.
inline math::Vec3 smooth_damp_position(const math::Vec3& current,
                                       const math::Vec3& target, float dt,
                                       float lambda = 18.0f) {
    if (!(dt > 0.0f) || lambda <= 0.0f) return current;
    if (dt > 0.1f) dt = 0.1f;
    const float a = 1.0f - std::exp(-lambda * dt);
    return current + (target - current) * a;
}

// Normalized lerp between two quaternions (shortest path).
inline math::Quat nlerp_rotation(const math::Quat& a, const math::Quat& b, float t);

// Resolves horizontal capsule movement against colliders, including rounded
// capsule footprint at box corners. Mutates position.x/z only.
void move_player_horizontal(math::Vec3& position, const math::Vec3& horizontal_delta,
                            const std::vector<AABB>& colliders,
                            float radius = kCapsuleRadius,
                            float height = kCapsuleHeight);

// Advances the dynamic player capsule by one physics step: horizontal blocking,
// jump when grounded, gravity, vertical landing/ceiling resolution, and the
// grounded flag. Same constants and logic on server and client.
void step_player(PlayerBody& body, math::Vec3& position, const math::Vec3& gravity,
                 float dt, bool jump_pressed, const std::vector<AABB>& colliders,
                 const math::Vec3& horizontal_delta = math::Vec3(0.0f, 0.0f, 0.0f),
                 float radius = kCapsuleRadius,
                 float height = kCapsuleHeight,
                 float jump_speed = kDefaultJumpSpeed);

inline math::Quat nlerp_rotation(const math::Quat& a, const math::Quat& b, float t) {
    math::Quat bb = b;
    const float dot = a.x * bb.x + a.y * bb.y + a.z * bb.z + a.w * bb.w;
    if (dot < 0.0f) { bb.x = -bb.x; bb.y = -bb.y; bb.z = -bb.z; bb.w = -bb.w; }
    math::Quat out(a.x + (bb.x - a.x) * t, a.y + (bb.y - a.y) * t,
                   a.z + (bb.z - a.z) * t, a.w + (bb.w - a.w) * t);
    const float len = std::sqrt(out.x * out.x + out.y * out.y + out.z * out.z + out.w * out.w);
    if (len > 1e-8f) { out.x /= len; out.y /= len; out.z /= len; out.w /= len; }
    else { out = math::Quat::identity(); }
    return out;
}

} // namespace crumblt::physics
