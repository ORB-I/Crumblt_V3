#include "crumblt/core/physics.hpp"
#include "crumblt/core/ecs/snapshot.hpp"

#include <Jolt/Jolt.h>
#include <Jolt/RegisterTypes.h>
#include <Jolt/Core/Factory.h>
#include <Jolt/Core/Memory.h>
#include <Jolt/Core/TempAllocator.h>
#include <Jolt/Physics/PhysicsSystem.h>
#include <Jolt/Physics/Body/BodyActivationListener.h>
#include <Jolt/Physics/Body/BodyCreationSettings.h>
#include <Jolt/Physics/Body/BodyInterface.h>
#include <Jolt/Physics/Character/CharacterVirtual.h>
#include <Jolt/Physics/Collision/BroadPhase/BroadPhaseLayer.h>
#include <Jolt/Physics/Collision/ObjectLayer.h>
#include <Jolt/Physics/Collision/Shape/BoxShape.h>
#include <Jolt/Physics/Collision/Shape/CapsuleShape.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

namespace crumblt::physics {

namespace {

constexpr JPH::ObjectLayer kObjectLayerStatic = 0;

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

// Jolt needs one allocator/factory registration per process. Intentionally
// process-lifetime: no Jolt objects may outlive the factory during shutdown.
void ensure_jolt_initialized() {
    static std::once_flag once;
    std::call_once(once, []() {
        JPH::RegisterDefaultAllocator();
        JPH::Factory::sInstance = new JPH::Factory();
        JPH::RegisterTypes();
    });
}

class StaticBroadPhaseLayerInterface final : public JPH::BroadPhaseLayerInterface {
public:
    JPH::uint GetNumBroadPhaseLayers() const override { return 1; }
    JPH::BroadPhaseLayer GetBroadPhaseLayer(JPH::ObjectLayer) const override {
        return JPH::BroadPhaseLayer(0);
    }
#if defined(JPH_EXTERNAL_PROFILE) || defined(JPH_PROFILE_ENABLED)
    const char* GetBroadPhaseLayerName(JPH::BroadPhaseLayer) const override { return "STATIC"; }
#endif
};

// Initializes Jolt before other members allocate through JPH::Allocate.
struct JoltRuntimeGuard {
    JoltRuntimeGuard() { ensure_jolt_initialized(); }
};

// Only static colliders exist in the player's world; all bodies share one layer.
class PhysicsWorld {
public:
    explicit PhysicsWorld(const std::vector<AABB>& colliders) : mTempAllocator(1024 * 1024) {
        const JPH::uint body_capacity = static_cast<JPH::uint>(
            std::max<std::size_t>(colliders.size(), 1));
        const JPH::uint body_pairs = std::max<JPH::uint>(1024, body_capacity * 2);
        const JPH::uint contact_constraints = std::max<JPH::uint>(256, body_capacity);
        mSystem.Init(body_capacity, 0, body_pairs, contact_constraints,
                     mBroadPhaseLayerInterface, mObjectVsBroadPhaseFilter,
                     mObjectLayerPairFilter);

        JPH::BodyInterface& bodies = mSystem.GetBodyInterface();
        mBodies.reserve(colliders.size());
        for (const AABB& box : colliders) {
            const float min_x = std::min(box.min.x, box.max.x);
            const float min_y = std::min(box.min.y, box.max.y);
            const float min_z = std::min(box.min.z, box.max.z);
            const float max_x = std::max(box.min.x, box.max.x);
            const float max_y = std::max(box.min.y, box.max.y);
            const float max_z = std::max(box.min.z, box.max.z);
            if (!std::isfinite(min_x) || !std::isfinite(min_y) || !std::isfinite(min_z) ||
                !std::isfinite(max_x) || !std::isfinite(max_y) || !std::isfinite(max_z)) {
                continue;
            }
            const math::Vec3 half(0.5f * (max_x - min_x),
                                  0.5f * (max_y - min_y),
                                  0.5f * (max_z - min_z));
            if (half.x <= 1e-6f || half.y <= 1e-6f || half.z <= 1e-6f) continue;

            // Zero convex radius keeps the collision volume exactly the AABB
            // authored by the ECS collider (Jolt's default rounds corners).
            auto* shape = new JPH::BoxShape(
                JPH::Vec3(half.x, half.y, half.z), 0.0f);
            const JPH::BodyCreationSettings settings(
                shape,
                JPH::RVec3(0.5f * (min_x + max_x),
                           0.5f * (min_y + max_y),
                           0.5f * (min_z + max_z)),
                JPH::Quat::sIdentity(),
                JPH::EMotionType::Static,
                kObjectLayerStatic);
            mBodies.push_back(bodies.CreateAndAddBody(settings, JPH::EActivation::DontActivate));
        }
        mSystem.OptimizeBroadPhase();
    }

    ~PhysicsWorld() {
        JPH::BodyInterface& bodies = mSystem.GetBodyInterface();
        for (const JPH::BodyID id : mBodies) {
            bodies.RemoveBody(id);
        }
    }

    PhysicsWorld(const PhysicsWorld&) = delete;
    PhysicsWorld& operator=(const PhysicsWorld&) = delete;

    JPH::PhysicsSystem& system() { return mSystem; }
    JPH::TempAllocator& temp_allocator() { return mTempAllocator; }

private:
    JoltRuntimeGuard mJoltRuntime;
    StaticBroadPhaseLayerInterface mBroadPhaseLayerInterface;
    JPH::ObjectVsBroadPhaseLayerFilter mObjectVsBroadPhaseFilter;
    JPH::ObjectLayerPairFilter mObjectLayerPairFilter;
    JPH::PhysicsSystem mSystem;
    JPH::TempAllocatorImpl mTempAllocator;
    std::vector<JPH::BodyID> mBodies;
};

bool same_colliders(const std::vector<AABB>& a, const std::vector<AABB>& b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (a[i].min.x != b[i].min.x || a[i].min.y != b[i].min.y || a[i].min.z != b[i].min.z ||
            a[i].max.x != b[i].max.x || a[i].max.y != b[i].max.y || a[i].max.z != b[i].max.z) {
            return false;
        }
    }
    return true;
}

// The public physics API passes the static collider set on every call. Keep one
// Jolt world per thread per distinct set so stationary rooms do not rebuild the
// broadphase every tick, while still honoring collider changes immediately.
PhysicsWorld& world_for(const std::vector<AABB>& colliders) {
    struct CachedWorld {
        std::vector<AABB> colliders;
        std::unique_ptr<PhysicsWorld> world;
    };
    thread_local CachedWorld cache;
    if (!cache.world || !same_colliders(cache.colliders, colliders)) {
        cache.world = std::make_unique<PhysicsWorld>(colliders);
        cache.colliders = colliders;
    }
    return *cache.world;
}

struct CharacterState {
    math::Vec3 linear_velocity{0.0f, 0.0f, 0.0f};
    bool grounded{false};
};

// Moves a Jolt CharacterVirtual capsule. position is the capsule center;
// velocity is the desired linear velocity for this step in m/s.
CharacterState move_character(PhysicsWorld& world, math::Vec3& position,
                              const math::Vec3& velocity, float dt,
                              float radius, float height,
                              const math::Vec3& gravity) {
    const float half_height = 0.5f * height;
    const float safe_radius = std::max(radius, 1e-3f);
    const float cylinder_half_height = std::max(1e-3f, half_height - safe_radius);

    JPH::Ref<JPH::CharacterVirtualSettings> settings = new JPH::CharacterVirtualSettings();
    settings->mShape = new JPH::CapsuleShape(cylinder_half_height, safe_radius);
    // CharacterVirtual's position is the shape origin. Offset the capsule so
    // that position is the capsule's center, matching PlayerBody semantics.
    settings->mShapeOffset = JPH::Vec3(0.0f, half_height, 0.0f);
    settings->mMaxSlopeAngle = JPH::DegreesToRadians(50.0f);
    // The player has no collision skin of its own; the capsule should touch
    // floors and walls exactly. Contacts behind the lower hemisphere support us.
    settings->mCharacterPadding = 0.0f;
    settings->mPredictiveContactDistance = 0.02f;
    settings->mSupportingVolume = JPH::Plane(JPH::Vec3::sAxisY(), -safe_radius);

    JPH::PhysicsSystem& system = world.system();
    JPH::CharacterVirtual character(
        settings,
        JPH::RVec3(position.x, position.y - half_height, position.z),
        JPH::Quat::sIdentity(),
        &system);
    character.SetLinearVelocity(JPH::Vec3(velocity.x, velocity.y, velocity.z));

    const auto broad_phase_filter = system.GetDefaultBroadPhaseLayerFilter(kObjectLayerStatic);
    const auto object_layer_filter = system.GetDefaultLayerFilter(kObjectLayerStatic);
    const JPH::BodyFilter body_filter;
    const JPH::ShapeFilter shape_filter;
    character.Update(dt, JPH::Vec3(gravity.x, gravity.y, gravity.z),
                     broad_phase_filter, object_layer_filter,
                     body_filter, shape_filter, world.temp_allocator());

    const JPH::RVec3 feet = character.GetPosition();
    const JPH::Vec3 post_velocity = character.GetLinearVelocity();
    position.x = static_cast<float>(feet.GetX());
    position.y = static_cast<float>(feet.GetY()) + half_height;
    position.z = static_cast<float>(feet.GetZ());

    CharacterState state;
    state.linear_velocity = math::Vec3(post_velocity.GetX(), post_velocity.GetY(),
                                       post_velocity.GetZ());
    state.grounded = character.GetGroundState() == JPH::CharacterVirtual::EGroundState::OnGround;
    return state;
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
    const float dx = horizontal_delta.x;
    const float dz = horizontal_delta.z;
    if (std::fabs(dx) < 1e-8f && std::fabs(dz) < 1e-8f) return;

    // Jolt's character solver resolves the capsule against the static boxes,
    // including rounded capsule-vs-corner contacts and penetration recovery.
    const float dt = 1.0f;
    PhysicsWorld& world = world_for(colliders);
    const math::Vec3 velocity(dx, 0.0f, dz);
    move_character(world, position, velocity, dt, radius, height,
                   math::Vec3(0.0f, 0.0f, 0.0f));
}

void step_player(PlayerBody& body, math::Vec3& position, const math::Vec3& gravity,
                 float dt, bool jump_pressed, const std::vector<AABB>& colliders,
                 const math::Vec3& horizontal_delta, float radius, float height,
                 float jump_speed) {
    if (!(dt > 0.0f)) return;

    float vertical_velocity = body.vertical_velocity;
    if (jump_pressed && body.grounded) {
        vertical_velocity = jump_speed;
        body.grounded = false;
    }
    vertical_velocity += gravity.y * dt;

    PhysicsWorld& world = world_for(colliders);
    const math::Vec3 velocity(horizontal_delta.x / dt, vertical_velocity,
                              horizontal_delta.z / dt);
    const CharacterState state = move_character(world, position, velocity, dt,
                                                radius, height, gravity);
    body.vertical_velocity = state.linear_velocity.y;
    body.grounded = state.grounded && gravity.y <= 0.0f;
    if (gravity.y == 0.0f && body.vertical_velocity == 0.0f) {
        body.grounded = state.grounded;
    }
}

} // namespace crumblt::physics
