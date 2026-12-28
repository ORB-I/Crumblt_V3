#pragma once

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

// Collects all static colliders (baseplate and placed props/UGC props).
std::vector<AABB> collect_static_colliders(const entt::registry& registry);

// The player capsule is the only dynamic body. position is the capsule center.
struct PlayerBody {
    float vertical_velocity{0.0f};
    bool grounded{false};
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

// Resolves horizontal capsule movement against static AABBs, including rounded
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
