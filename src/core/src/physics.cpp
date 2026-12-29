#include "crumblt/core/physics.hpp"
#include "crumblt/core/ecs/snapshot.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace crumblt::physics {

namespace {

constexpr float kSkin = 1e-4f;
constexpr float kGroundTolerance = 0.01f;

void quat_to_mat3(const math::Quat& q_in, float m[3][3]) {
    math::Quat q = q_in;
    const float len = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    if (len > 1e-8f) {
        q.x /= len;
        q.y /= len;
        q.z /= len;
        q.w /= len;
    } else {
        q = math::Quat::identity();
    }
    const float xx = q.x * q.x, yy = q.y * q.y, zz = q.z * q.z;
    const float xy = q.x * q.y, xz = q.x * q.z, yz = q.y * q.z;
    const float wx = q.w * q.x, wy = q.w * q.y, wz = q.w * q.z;
    m[0][0] = 1.0f - 2.0f * (yy + zz);
    m[0][1] = 2.0f * (xy - wz);
    m[0][2] = 2.0f * (xz + wy);
    m[1][0] = 2.0f * (xy + wz);
    m[1][1] = 1.0f - 2.0f * (xx + zz);
    m[1][2] = 2.0f * (yz - wx);
    m[2][0] = 2.0f * (xz - wy);
    m[2][1] = 2.0f * (yz + wx);
    m[2][2] = 1.0f - 2.0f * (xx + yy);
}

bool vertical_overlap(const math::Vec3& position, float half_height, const AABB& box) {
    return box.max.y > position.y - half_height + kSkin &&
           box.min.y < position.y + half_height - kSkin;
}

bool horizontal_circle_overlap(const math::Vec3& position, float radius, const AABB& box) {
    float dx = 0.0f;
    if (position.x < box.min.x) dx = box.min.x - position.x;
    else if (position.x > box.max.x) dx = position.x - box.max.x;
    float dz = 0.0f;
    if (position.z < box.min.z) dz = box.min.z - position.z;
    else if (position.z > box.max.z) dz = position.z - box.max.z;
    return dx * dx + dz * dz < radius * radius - kSkin;
}

float axis_distance_outside(float value, float box_min, float box_max) {
    if (value < box_min) return box_min - value;
    if (value > box_max) return value - box_max;
    return 0.0f;
}

void move_axis_x(math::Vec3& position, float delta_x,
                 const std::vector<AABB>& colliders,
                 float half_height, float radius) {
    if (std::fabs(delta_x) < 1e-8f) return;
    const float prev_x = position.x;
    position.x += delta_x;
    for (const auto& box : colliders) {
        if (!vertical_overlap(position, half_height, box)) continue;
        const float dz = axis_distance_outside(position.z, box.min.z, box.max.z);
        if (dz >= radius) continue;
        const float allowance = std::sqrt(std::max(0.0f, radius * radius - dz * dz));
        if (delta_x > 0.0f) {
            const float boundary = box.min.x - allowance;
            if (prev_x <= boundary + kSkin && position.x > boundary) position.x = boundary;
        } else {
            const float boundary = box.max.x + allowance;
            if (prev_x >= boundary - kSkin && position.x < boundary) position.x = boundary;
        }
    }
}

void move_axis_z(math::Vec3& position, float delta_z,
                 const std::vector<AABB>& colliders,
                 float half_height, float radius) {
    if (std::fabs(delta_z) < 1e-8f) return;
    const float prev_z = position.z;
    position.z += delta_z;
    for (const auto& box : colliders) {
        if (!vertical_overlap(position, half_height, box)) continue;
        const float dx = axis_distance_outside(position.x, box.min.x, box.max.x);
        if (dx >= radius) continue;
        const float allowance = std::sqrt(std::max(0.0f, radius * radius - dx * dx));
        if (delta_z > 0.0f) {
            const float boundary = box.min.z - allowance;
            if (prev_z <= boundary + kSkin && position.z > boundary) position.z = boundary;
        } else {
            const float boundary = box.max.z + allowance;
            if (prev_z >= boundary - kSkin && position.z < boundary) position.z = boundary;
        }
    }
}

void depenetrate_horizontal(math::Vec3& position, const std::vector<AABB>& colliders,
                            float half_height, float radius) {
    for (int iteration = 0; iteration < 4; ++iteration) {
        bool changed = false;
        for (const auto& box : colliders) {
            if (!vertical_overlap(position, half_height, box)) continue;
            // If the capsule center is above or below the box's vertical span,
            // vertical landing/ceiling resolution owns that contact. Pushing
            // horizontally here would eject a capsule standing on a floor or
            // bumping a ceiling out to the nearest box edge.
            if (position.y >= box.max.y || position.y <= box.min.y) continue;
            const float closest_x = std::max(box.min.x, std::min(position.x, box.max.x));
            const float closest_z = std::max(box.min.z, std::min(position.z, box.max.z));
            const float dx = position.x - closest_x;
            const float dz = position.z - closest_z;
            const float dist_sq = dx * dx + dz * dz;
            if (dist_sq >= radius * radius - kSkin) continue;

            if (dist_sq > 1e-10f) {
                const float dist = std::sqrt(dist_sq);
                const float push = radius - dist;
                position.x += (dx / dist) * push;
                position.z += (dz / dist) * push;
            } else {
                // Capsule center is inside the box footprint: exit through the
                // nearest expanded face.
                const float left = (position.x - box.min.x) + radius;
                const float right = (box.max.x - position.x) + radius;
                const float near_z = (position.z - box.min.z) + radius;
                const float far_z = (box.max.z - position.z) + radius;
                const float best = std::min(std::min(left, right), std::min(near_z, far_z));
                if (best == left) position.x = box.min.x - radius;
                else if (best == right) position.x = box.max.x + radius;
                else if (best == near_z) position.z = box.min.z - radius;
                else position.z = box.max.z + radius;
            }
            changed = true;
        }
        if (!changed) break;
    }
}

bool is_supported(const math::Vec3& position, float half_height, float radius,
                  const std::vector<AABB>& colliders) {
    const float bottom = position.y - half_height;
    for (const auto& box : colliders) {
        if (!horizontal_circle_overlap(position, radius, box)) continue;
        if (std::fabs(bottom - box.max.y) <= kGroundTolerance) return true;
    }
    return false;
}

} // namespace

math::Vec3 world_gravity(const entt::registry& registry) {
    // Workspace space settings are authoritative; the legacy Space scan
    // remains only for registries built without room_settings.
    if (const auto* rs = ecs::room_settings_ctx_or_null(registry)) {
        if (std::isfinite(rs->gravity.x) && std::isfinite(rs->gravity.y) &&
            std::isfinite(rs->gravity.z)) {
            return rs->gravity;
        }
    }
    auto view = registry.view<const ecs::Space>();
    for (auto entity : view) {
        const auto& space = view.get<const ecs::Space>(entity);
        if (std::isfinite(space.gravity.x) && std::isfinite(space.gravity.y) &&
            std::isfinite(space.gravity.z)) {
            return space.gravity;
        }
    }
    return kDefaultGravity;
}

bool static_collider_aabb(const entt::registry& registry, entt::entity entity, AABB& out) {
    const auto* tf = registry.try_get<ecs::Transform>(entity);
    if (!tf) return false;
    // Player avatars are dynamic capsules, never static boxes.
    if (registry.try_get<ecs::Avatar>(entity) != nullptr) return false;
    // Baseplates and placed/UGC props carry a Mesh component. Space markers
    // without geometry do not collide.
    const auto* mesh = registry.try_get<ecs::Mesh>(entity);
    if (!mesh || !mesh->is_visible) return false;

    ecs::BoxCollider collider;
    if (const auto* explicit_collider = registry.try_get<ecs::BoxCollider>(entity)) {
        collider = *explicit_collider;
    }
    if (!collider.is_static) return false;

    const math::Vec3 scale(std::fabs(tf->scale.x), std::fabs(tf->scale.y), std::fabs(tf->scale.z));
    const math::Vec3 local_center(
        collider.center.x * tf->scale.x,
        collider.center.y * tf->scale.y,
        collider.center.z * tf->scale.z);
    const math::Vec3 local_half(
        std::fabs(collider.half_extents.x) * scale.x,
        std::fabs(collider.half_extents.y) * scale.y,
        std::fabs(collider.half_extents.z) * scale.z);

    float m[3][3];
    quat_to_mat3(tf->rotation, m);
    const math::Vec3 world_center = tf->position + math::Vec3(
        m[0][0] * local_center.x + m[0][1] * local_center.y + m[0][2] * local_center.z,
        m[1][0] * local_center.x + m[1][1] * local_center.y + m[1][2] * local_center.z,
        m[2][0] * local_center.x + m[2][1] * local_center.y + m[2][2] * local_center.z);
    const math::Vec3 world_half(
        std::fabs(m[0][0]) * local_half.x + std::fabs(m[0][1]) * local_half.y + std::fabs(m[0][2]) * local_half.z,
        std::fabs(m[1][0]) * local_half.x + std::fabs(m[1][1]) * local_half.y + std::fabs(m[1][2]) * local_half.z,
        std::fabs(m[2][0]) * local_half.x + std::fabs(m[2][1]) * local_half.y + std::fabs(m[2][2]) * local_half.z);
    if (!std::isfinite(world_center.x) || !std::isfinite(world_center.y) || !std::isfinite(world_center.z) ||
        !std::isfinite(world_half.x) || !std::isfinite(world_half.y) || !std::isfinite(world_half.z)) {
        return false;
    }
    out.min = world_center - world_half;
    out.max = world_center + world_half;
    return true;
}

std::vector<AABB> collect_static_colliders(const entt::registry& registry) {
    std::vector<AABB> colliders;
    auto view = registry.view<const ecs::Transform>();
    colliders.reserve(view.size());
    for (auto entity : view) {
        AABB box;
        if (static_collider_aabb(registry, entity, box)) {
            colliders.push_back(box);
        }
    }
    return colliders;
}

void move_player_horizontal(math::Vec3& position, const math::Vec3& horizontal_delta,
                            const std::vector<AABB>& colliders,
                            float radius, float height) {
    const float half_height = 0.5f * height;
    const float dx = horizontal_delta.x;
    const float dz = horizontal_delta.z;
    depenetrate_horizontal(position, colliders, half_height, radius);

    const float distance = std::sqrt(dx * dx + dz * dz);
    if (distance < 1e-8f) return;

    const float max_substep = std::max(0.05f, radius * 0.5f);
    int steps = static_cast<int>(std::ceil(distance / max_substep));
    steps = std::max(1, std::min(steps, 256));
    const float step_x = dx / static_cast<float>(steps);
    const float step_z = dz / static_cast<float>(steps);
    for (int i = 0; i < steps; ++i) {
        move_axis_x(position, step_x, colliders, half_height, radius);
        move_axis_z(position, step_z, colliders, half_height, radius);
    }
    depenetrate_horizontal(position, colliders, half_height, radius);
}

void step_player(PlayerBody& body, math::Vec3& position, const math::Vec3& gravity,
                 float dt, bool jump_pressed, const std::vector<AABB>& colliders,
                 const math::Vec3& horizontal_delta, float radius, float height,
                 float jump_speed) {
    if (dt <= 0.0f) return;
    const float half_height = 0.5f * height;

    if (std::fabs(horizontal_delta.x) > 1e-8f || std::fabs(horizontal_delta.z) > 1e-8f) {
        move_player_horizontal(position, horizontal_delta, colliders, radius, height);
    }

    if (jump_pressed && body.grounded) {
        body.vertical_velocity = jump_speed;
        body.grounded = false;
    }

    body.vertical_velocity += gravity.y * dt;
    float remaining_dy = body.vertical_velocity * dt;
    const float max_vertical_substep = std::max(0.05f, radius * 0.5f);
    int vsteps = static_cast<int>(std::ceil(std::fabs(remaining_dy) / max_vertical_substep));
    vsteps = std::max(1, std::min(vsteps, 256));
    const float step_dy = remaining_dy / static_cast<float>(vsteps);

    bool landed = false;
    bool hit_ceiling = false;
    for (int i = 0; i < vsteps; ++i) {
        const float prev_y = position.y;
        const float next_y = prev_y + step_dy;
        if (step_dy < 0.0f) {
            const float prev_bottom = prev_y - half_height;
            const float next_bottom = next_y - half_height;
            bool hit = false;
            float land_y = -std::numeric_limits<float>::infinity();
            for (const auto& box : colliders) {
                if (!horizontal_circle_overlap(position, radius, box)) continue;
                const bool crossing = prev_bottom >= box.max.y - kGroundTolerance &&
                                      next_bottom <= box.max.y + kSkin;
                // Recover small pre-existing penetration when the capsule
                // center is at/above the top surface (e.g. world colliders
                // arriving just after spawn): snap up onto the static box
                // instead of falling through it.
                const bool recovering = prev_bottom <= box.max.y + kSkin &&
                                        prev_bottom > box.min.y &&
                                        prev_y >= box.max.y;
                if (crossing || recovering) {
                    const float candidate = box.max.y + half_height;
                    if (!hit || candidate > land_y) land_y = candidate;
                    hit = true;
                }
            }
            if (hit) {
                position.y = land_y;
                body.vertical_velocity = 0.0f;
                body.grounded = true;
                landed = true;
                remaining_dy = 0.0f;
                break;
            }
            position.y = next_y;
        } else if (step_dy > 0.0f) {
            const float prev_top = prev_y + half_height;
            const float next_top = next_y + half_height;
            bool hit = false;
            float ceiling_y = std::numeric_limits<float>::infinity();
            for (const auto& box : colliders) {
                if (!horizontal_circle_overlap(position, radius, box)) continue;
                const bool crossing = prev_top <= box.min.y + kGroundTolerance &&
                                      next_top >= box.min.y - kSkin;
                const bool recovering = prev_top >= box.min.y - kSkin &&
                                        prev_top < box.max.y &&
                                        prev_y <= box.min.y;
                if (crossing || recovering) {
                    const float candidate = box.min.y - half_height;
                    if (!hit || candidate < ceiling_y) ceiling_y = candidate;
                    hit = true;
                }
            }
            if (hit) {
                position.y = ceiling_y;
                body.vertical_velocity = 0.0f;
                body.grounded = false;
                hit_ceiling = true;
                break;
            }
            position.y = next_y;
        }
    }

    if (!landed && !hit_ceiling) {
        if (gravity.y < 0.0f) {
            if (body.vertical_velocity <= 0.0f &&
                is_supported(position, half_height, radius, colliders)) {
                body.grounded = true;
            } else if (body.vertical_velocity < 0.0f) {
                body.grounded = false;
            }
        } else if (gravity.y > 0.0f) {
            body.grounded = false;
        } else {
            body.grounded = body.vertical_velocity == 0.0f &&
                            is_supported(position, half_height, radius, colliders);
        }
    }
    (void)remaining_dy;
}

} // namespace crumblt::physics
