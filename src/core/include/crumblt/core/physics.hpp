#pragma once

#include <memory>
#include <optional>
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

// Returns the gravity vector from the world's first Space component, or the
// shared default (-9.81 on Y) when no Space component exists.
math::Vec3 world_gravity(const entt::registry& registry);

// Player capsule state. The position passed to PhysicsWorld::step_capsule is
// the capsule center.
struct PlayerBody {
    float vertical_velocity{0.0f};
    bool grounded{false};
};

// Result of a ray cast against the shared Jolt physics world.
struct RaycastHit {
    entt::entity entity{entt::null};
    math::Vec3 position{0.0f, 0.0f, 0.0f};
    math::Vec3 normal{0.0f, 1.0f, 0.0f};
    float distance{0.0f};
};

// Native Jolt physics world for a room, Studio Play Mode session, or client
// prediction. Owns one persistent JPH::PhysicsSystem whose bodies are
// reconciled from the ECS registry:
//   * Static bodies for visible Mesh entities whose BoxCollider is static
//     (an entity with no BoxCollider uses the default 1 m static box).
//   * Dynamic bodies for visible Mesh entities with BoxCollider::is_static
//     off: they fall under gravity, collide with static and other dynamic
//     parts, and are shoved by the player capsule.
//   * Avatar entities are not bodies; players are Jolt CharacterVirtual
//     capsules stepped against the same world.
// One instance is owned per authoritative simulation (a server room, the
// Studio Play Mode embedded server, or a client prediction world). Not
// thread-safe; call from one thread.
class PhysicsWorld {
public:
    PhysicsWorld();
    ~PhysicsWorld();
    PhysicsWorld(const PhysicsWorld&) = delete;
    PhysicsWorld& operator=(const PhysicsWorld&) = delete;

    // Reconciles Jolt bodies with the registry: adds/removes bodies as
    // entities change, honors BoxCollider Static toggles, recreates bodies
    // when a collider shape changes, and teleports bodies whose ECS Transform
    // was moved externally (scripts, editor, snapshots). Does not simulate.
    void sync(const entt::registry& registry);

    // sync(), then advances dynamic (unanchored) bodies by dt using the
    // registry's gravity and writes their simulated position/rotation back
    // onto the ECS Transform components.
    void step_dynamics(entt::registry& registry, float dt);

    // Advances a player capsule against every static and dynamic body in the
    // world using a native Jolt CharacterVirtual. position is the capsule
    // center. Call sync() first when the registry changed since the last call.
    void step_capsule(PlayerBody& body, math::Vec3& position,
                      const math::Vec3& gravity, float dt, bool jump_pressed,
                      const math::Vec3& horizontal_delta = math::Vec3(0.0f, 0.0f, 0.0f),
                      float radius = kCapsuleRadius,
                      float height = kCapsuleHeight,
                      float jump_speed = kDefaultJumpSpeed);

    // Applies a horizontal impulse to dynamic bodies touched by a moving
    // player capsule. Call after stepping the capsule for the same tick.
    void push_from_capsule(const math::Vec3& player_position,
                           const math::Vec3& player_delta,
                           float dt,
                           float radius = kCapsuleRadius,
                           float height = kCapsuleHeight);

    // Casts a ray from origin along direction up to max_distance (clamped to
    // 1000). Returns the closest hit among static and dynamic bodies, skipping
    // entities in ignore_entities. Call sync() first so the world matches the
    // registry. Rays do not hit avatar capsules.
    std::optional<RaycastHit> raycast(const math::Vec3& origin,
                                      const math::Vec3& direction,
                                      float max_distance = 1000.0f,
                                      const std::vector<entt::entity>& ignore_entities = {}) const;

    // Removes all static and dynamic bodies (e.g., when leaving Play Mode or
    // switching rooms). The next sync() rebuilds static bodies from the
    // registry.
    void reset();

    // Number of active dynamic / static bodies (for diagnostics and tests).
    std::size_t body_count() const;
    std::size_t static_body_count() const;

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
