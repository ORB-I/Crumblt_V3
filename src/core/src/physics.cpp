#include "crumblt/core/physics.hpp"
#include "crumblt/core/ecs/snapshot.hpp"

#include <Jolt/Jolt.h>
#include <Jolt/RegisterTypes.h>
#include <Jolt/Core/Factory.h>
#include <Jolt/Core/Memory.h>
#include <Jolt/Core/TempAllocator.h>
#include <Jolt/Core/JobSystemSingleThreaded.h>
#include <Jolt/Physics/PhysicsSystem.h>
#include <Jolt/Physics/Body/BodyActivationListener.h>
#include <Jolt/Physics/Body/BodyCreationSettings.h>
#include <Jolt/Physics/Body/BodyInterface.h>
#include <Jolt/Physics/Body/BodyFilter.h>
#include <Jolt/Physics/Body/BodyLock.h>
#include <Jolt/Physics/Collision/RayCast.h>
#include <Jolt/Physics/Collision/CastResult.h>
#include <Jolt/Physics/Collision/NarrowPhaseQuery.h>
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
#include <unordered_map>
#include <vector>

namespace crumblt::physics {

namespace {

// All bodies and player characters share one layer; the character's default
// filters collide with every body in the world.
constexpr JPH::ObjectLayer kObjectLayerDefault = 0;

struct AABB {
    math::Vec3 min{0.0f, 0.0f, 0.0f};
    math::Vec3 max{0.0f, 0.0f, 0.0f};
};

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

math::Quat normalize_quat(const math::Quat& q_in) {
    const float len = std::sqrt(q_in.x * q_in.x + q_in.y * q_in.y +
                                q_in.z * q_in.z + q_in.w * q_in.w);
    if (len > 1e-8f) {
        return math::Quat(q_in.x / len, q_in.y / len, q_in.z / len, q_in.w / len);
    }
    return math::Quat::identity();
}

bool finite_vec3(const math::Vec3& v) {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}

bool same_box(const AABB& a, const AABB& b) {
    return a.min.x == b.min.x && a.min.y == b.min.y && a.min.z == b.min.z &&
           a.max.x == b.max.x && a.max.y == b.max.y && a.max.z == b.max.z;
}

// Builds the world-space AABB for a box collider on a visible, non-avatar
// entity, honoring Transform scale and rotation.
bool build_collider_aabb(const ecs::BoxCollider& collider, const ecs::Transform& tf, AABB& out) {
    const math::Vec3 scale(std::fabs(tf.scale.x), std::fabs(tf.scale.y), std::fabs(tf.scale.z));
    const math::Vec3 local_center(
        collider.center.x * tf.scale.x,
        collider.center.y * tf.scale.y,
        collider.center.z * tf.scale.z);
    const math::Vec3 local_half(
        std::fabs(collider.half_extents.x) * scale.x,
        std::fabs(collider.half_extents.y) * scale.y,
        std::fabs(collider.half_extents.z) * scale.z);

    float m[3][3];
    quat_to_mat3(tf.rotation, m);
    const math::Vec3 world_center = tf.position + math::Vec3(
        m[0][0] * local_center.x + m[0][1] * local_center.y + m[0][2] * local_center.z,
        m[1][0] * local_center.x + m[1][1] * local_center.y + m[1][2] * local_center.z,
        m[2][0] * local_center.x + m[2][1] * local_center.y + m[2][2] * local_center.z);
    const math::Vec3 world_half(
        std::fabs(m[0][0]) * local_half.x + std::fabs(m[0][1]) * local_half.y + std::fabs(m[0][2]) * local_half.z,
        std::fabs(m[1][0]) * local_half.x + std::fabs(m[1][1]) * local_half.y + std::fabs(m[1][2]) * local_half.z,
        std::fabs(m[2][0]) * local_half.x + std::fabs(m[2][1]) * local_half.y + std::fabs(m[2][2]) * local_half.z);
    if (!finite_vec3(world_center) || !finite_vec3(world_half)) return false;
    out.min = world_center - world_half;
    out.max = world_center + world_half;
    return true;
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

class DefaultBroadPhaseLayerInterface final : public JPH::BroadPhaseLayerInterface {
public:
    JPH::uint GetNumBroadPhaseLayers() const override { return 1; }
    JPH::BroadPhaseLayer GetBroadPhaseLayer(JPH::ObjectLayer) const override {
        return JPH::BroadPhaseLayer(0);
    }
#if defined(JPH_EXTERNAL_PROFILE) || defined(JPH_PROFILE_ENABLED)
    const char* GetBroadPhaseLayerName(JPH::BroadPhaseLayer) const override { return "DEFAULT"; }
#endif
};

// Initializes Jolt before other members allocate through JPH::Allocate.
struct JoltRuntimeGuard {
    JoltRuntimeGuard() { ensure_jolt_initialized(); }
};

// A static BoxCollider entity as the physics world sees it.
struct StaticBox {
    entt::entity entity{entt::null};
    AABB box;
};

// A non-static BoxCollider entity as the physics world sees it.
struct DynamicPart {
    entt::entity entity{entt::null};
    math::Vec3 entity_position{0.0f, 0.0f, 0.0f};
    math::Vec3 world_center{0.0f, 0.0f, 0.0f};
    math::Quat rotation{math::Quat::identity()};
    math::Vec3 local_center{0.0f, 0.0f, 0.0f};
    math::Vec3 half{0.5f, 0.5f, 0.5f};
    float mass{1.0f};
};

// Returns true when the entity is a static collider: a visible Mesh part with
// no Avatar whose BoxCollider is static (or which has no BoxCollider and uses
// the default 1 m static box). Space markers without geometry do not collide.
bool static_box_for(const entt::registry& registry, entt::entity entity, AABB& out) {
    if (registry.try_get<ecs::Avatar>(entity) != nullptr) return false;
    const auto* tf = registry.try_get<ecs::Transform>(entity);
    if (!tf) return false;
    const auto* mesh = registry.try_get<ecs::Mesh>(entity);
    if (!mesh || !mesh->is_visible) return false;

    ecs::BoxCollider collider;
    if (const auto* explicit_collider = registry.try_get<ecs::BoxCollider>(entity)) {
        collider = *explicit_collider;
    }
    if (!collider.is_static) return false;
    return build_collider_aabb(collider, *tf, out);
}

bool dynamic_part_for(const entt::registry& registry, entt::entity entity, DynamicPart& out) {
    if (registry.try_get<ecs::Avatar>(entity) != nullptr) return false;
    const auto* tf = registry.try_get<ecs::Transform>(entity);
    if (!tf) return false;
    const auto* mesh = registry.try_get<ecs::Mesh>(entity);
    if (!mesh || !mesh->is_visible) return false;
    const auto* collider = registry.try_get<ecs::BoxCollider>(entity);
    if (!collider || collider->is_static) return false;

    const math::Vec3 abs_scale(std::fabs(tf->scale.x), std::fabs(tf->scale.y), std::fabs(tf->scale.z));
    const math::Vec3 local_center(collider->center.x * tf->scale.x,
                                  collider->center.y * tf->scale.y,
                                  collider->center.z * tf->scale.z);
    const math::Vec3 half(std::fabs(collider->half_extents.x) * abs_scale.x,
                          std::fabs(collider->half_extents.y) * abs_scale.y,
                          std::fabs(collider->half_extents.z) * abs_scale.z);
    if (!finite_vec3(half) || half.x <= 1e-6f || half.y <= 1e-6f || half.z <= 1e-6f) return false;
    if (!finite_vec3(local_center)) return false;

    const math::Quat rotation = normalize_quat(tf->rotation);
    const math::Vec3 center = tf->position + math::quat_rotate(rotation, local_center);
    if (!finite_vec3(tf->position) || !finite_vec3(center)) return false;

    out.entity = entity;
    out.entity_position = tf->position;
    out.world_center = center;
    out.rotation = rotation;
    out.local_center = local_center;
    out.half = half;
    // Mass scales with volume so large parts are heavier to push; a 1 m cube
    // is ~400 kg (heavy enough to feel substantial, light enough to shove).
    const float volume = 8.0f * half.x * half.y * half.z;
    out.mass = std::clamp(volume * 400.0f, 1.0f, 5000.0f);
    return true;
}

} // namespace

struct PhysicsWorld::Impl {
    static constexpr JPH::uint kMaxBodies = 2048;

    JoltRuntimeGuard jolt_runtime;
    DefaultBroadPhaseLayerInterface broad_phase;
    JPH::ObjectVsBroadPhaseLayerFilter object_vs_broad_phase;
    JPH::ObjectLayerPairFilter object_pair;
    JPH::PhysicsSystem system;
    // The world reserves contact constraints up front; give Jolt enough
    // scratch memory for the full constraint buffer.
    JPH::TempAllocatorImpl temp_allocator{16 * 1024 * 1024};
    JPH::JobSystemSingleThreaded job_system{4096};

    struct StaticRec {
        entt::entity entity{entt::null};
        AABB box;
        JPH::BodyID id;
    };
    struct BodyRec {
        entt::entity entity{entt::null};
        JPH::BodyID id;
        math::Vec3 local_center{0.0f, 0.0f, 0.0f};
        math::Vec3 half_extents{0.5f, 0.5f, 0.5f};
        math::Vec3 last_position{0.0f, 0.0f, 0.0f};
        math::Quat last_rotation{math::Quat::identity()};
        float mass{1.0f};
    };

    std::vector<StaticRec> static_cache;
    std::vector<JPH::BodyID> static_bodies;
    std::vector<BodyRec> bodies;
    std::unordered_map<uint32_t, size_t> body_index;

    Impl() {
        system.Init(kMaxBodies, 0, 8192, 2048,
                    broad_phase, object_vs_broad_phase, object_pair);
    }

    ~Impl() {
        clear_all();
    }

    static JPH::BodyID create_static_body(const AABB& box, JPH::BodyInterface& bi) {
        const float min_x = std::min(box.min.x, box.max.x);
        const float min_y = std::min(box.min.y, box.max.y);
        const float min_z = std::min(box.min.z, box.max.z);
        const float max_x = std::max(box.min.x, box.max.x);
        const float max_y = std::max(box.min.y, box.max.y);
        const float max_z = std::max(box.min.z, box.max.z);
        const math::Vec3 half(0.5f * (max_x - min_x),
                              0.5f * (max_y - min_y),
                              0.5f * (max_z - min_z));
        if (!finite_vec3(half) || half.x <= 1e-6f || half.y <= 1e-6f || half.z <= 1e-6f) {
            return JPH::BodyID();
        }
        // Zero convex radius keeps the collision volume exactly the AABB
        // authored by the ECS collider (Jolt's default rounds corners).
        auto* shape = new JPH::BoxShape(JPH::Vec3(half.x, half.y, half.z), 0.0f);
        const JPH::BodyCreationSettings settings(
            shape,
            JPH::RVec3(0.5f * (min_x + max_x), 0.5f * (min_y + max_y), 0.5f * (min_z + max_z)),
            JPH::Quat::sIdentity(),
            JPH::EMotionType::Static,
            kObjectLayerDefault);
        return bi.CreateAndAddBody(settings, JPH::EActivation::DontActivate);
    }

    static JPH::BodyID create_dynamic_body(const DynamicPart& part, JPH::BodyInterface& bi) {
        auto* shape = new JPH::BoxShape(
            JPH::Vec3(part.half.x, part.half.y, part.half.z), 0.0f);
        JPH::BodyCreationSettings settings(
            shape,
            JPH::RVec3(part.world_center.x, part.world_center.y, part.world_center.z),
            JPH::Quat(part.rotation.x, part.rotation.y, part.rotation.z, part.rotation.w),
            JPH::EMotionType::Dynamic,
            kObjectLayerDefault);
        settings.mFriction = 0.5f;
        settings.mRestitution = 0.05f;
        settings.mLinearDamping = 0.05f;
        settings.mAngularDamping = 0.25f;
        settings.mAllowSleeping = true;
        settings.mGravityFactor = 1.0f;
        settings.mOverrideMassProperties = JPH::EOverrideMassProperties::CalculateInertia;
        settings.mMassPropertiesOverride.mMass = part.mass;
        return bi.CreateAndAddBody(settings, JPH::EActivation::Activate);
    }

    void clear_all() {
        JPH::BodyInterface& bi = system.GetBodyInterface();
        for (BodyRec& rec : bodies) {
            if (!rec.id.IsInvalid()) {
                bi.RemoveBody(rec.id);
                bi.DestroyBody(rec.id);
            }
        }
        bodies.clear();
        body_index.clear();
        for (const JPH::BodyID id : static_bodies) {
            if (!id.IsInvalid()) {
                bi.RemoveBody(id);
                bi.DestroyBody(id);
            }
        }
        static_bodies.clear();
        static_cache.clear();
    }

    // True when both boxes describe the same half extents (only the center
    // moved), so the existing body can be teleported instead of recreated.
    static bool same_extents(const AABB& a, const AABB& b) {
        const float ah[3] = {0.5f * (a.max.x - a.min.x), 0.5f * (a.max.y - a.min.y), 0.5f * (a.max.z - a.min.z)};
        const float bh[3] = {0.5f * (b.max.x - b.min.x), 0.5f * (b.max.y - b.min.y), 0.5f * (b.max.z - b.min.z)};
        for (int i = 0; i < 3; ++i) {
            if (std::fabs(ah[i] - bh[i]) > 1e-5f * std::max(1.0f, std::fabs(ah[i]))) return false;
        }
        return true;
    }

    // Reconciles static bodies incrementally. Returns true when the body set
    // was structurally changed (body added/removed/recreated) so the caller
    // can ask Jolt to rebuild its broadphase tree and recycle nodes. Moving
    // a body without changing its box shape only needs a teleport: doing a
    // full remove/re-add every tick (as script-animated static props used to)
    // grows the quadtree without bound when PhysicsSystem::Update is not
    // called, eventually aborting with "QuadTree: Out of nodes!".
    bool reconcile_statics(const entt::registry& registry, JPH::BodyInterface& bi) {
        std::vector<StaticRec> desired;
        auto view = registry.view<const ecs::Transform>();
        desired.reserve(view.size());
        for (auto entity : view) {
            AABB box;
            if (static_box_for(registry, entity, box)) {
                desired.push_back(StaticRec{entity, box, JPH::BodyID()});
            }
        }

        // Index existing bodies by entity so matching does not depend on
        // registry iteration order (EnTT swaps entities in its dense arrays).
        std::unordered_map<uint32_t, size_t> old_index;
        old_index.reserve(static_cache.size());
        for (size_t i = 0; i < static_cache.size(); ++i) {
            old_index[static_cast<uint32_t>(static_cache[i].entity)] = i;
        }
        std::vector<char> old_used(static_cache.size(), 0);
        std::vector<StaticRec> next;
        next.reserve(desired.size());
        bool structural = false;

        for (StaticRec& rec : desired) {
            auto it = old_index.find(static_cast<uint32_t>(rec.entity));
            const bool has_old = it != old_index.end() && !old_used[it->second];
            if (has_old && !static_cache[it->second].id.IsInvalid()) {
                const StaticRec& old = static_cache[it->second];
                old_used[it->second] = 1;
                if (same_box(rec.box, old.box)) {
                    rec.id = old.id;
                    next.push_back(rec);
                    continue;
                }
                if (same_extents(rec.box, old.box)) {
                    const float cx = 0.5f * (std::min(rec.box.min.x, rec.box.max.x) + std::max(rec.box.min.x, rec.box.max.x));
                    const float cy = 0.5f * (std::min(rec.box.min.y, rec.box.max.y) + std::max(rec.box.min.y, rec.box.max.y));
                    const float cz = 0.5f * (std::min(rec.box.min.z, rec.box.max.z) + std::max(rec.box.min.z, rec.box.max.z));
                    if (std::isfinite(cx) && std::isfinite(cy) && std::isfinite(cz)) {
                        bi.SetPositionAndRotation(
                            old.id, JPH::RVec3(cx, cy, cz), JPH::Quat::sIdentity(),
                            JPH::EActivation::DontActivate);
                        rec.id = old.id;
                        next.push_back(rec);
                        continue;
                    }
                }
                // Shape changed: recreate just this body.
                bi.RemoveBody(old.id);
                bi.DestroyBody(old.id);
                structural = true;
            } else {
                if (it != old_index.end() && !old_used[it->second]) {
                    // Old body had already been invalidated.
                    old_used[it->second] = 1;
                    const JPH::BodyID old_id = static_cache[it->second].id;
                    if (!old_id.IsInvalid()) {
                        bi.RemoveBody(old_id);
                        bi.DestroyBody(old_id);
                    }
                    structural = true;
                }
            }
            if (bodies.size() + next.size() >= kMaxBodies) continue;
            const JPH::BodyID id = create_static_body(rec.box, bi);
            if (!id.IsInvalid()) {
                rec.id = id;
                next.push_back(rec);
                structural = true;
            }
        }

        for (size_t i = 0; i < static_cache.size(); ++i) {
            if (old_used[i]) continue;
            if (!static_cache[i].id.IsInvalid()) {
                bi.RemoveBody(static_cache[i].id);
                bi.DestroyBody(static_cache[i].id);
                structural = true;
            }
        }

        if (structural) {
            static_cache = std::move(next);
            static_bodies.clear();
            static_bodies.reserve(static_cache.size());
            for (const StaticRec& rec : static_cache) {
                if (!rec.id.IsInvalid()) static_bodies.push_back(rec.id);
            }
        } else if (static_cache.size() != next.size()) {
            // Ordering-only differences: keep the same bodies but store the
            // canonical cache for raycast lookup; nothing to rebuild.
            static_cache = std::move(next);
        }
        return structural;
    }

    void reconcile_dynamics(const entt::registry& registry, JPH::BodyInterface& bi) {
        std::vector<DynamicPart> desired;
        auto view = registry.view<const ecs::Transform>();
        desired.reserve(view.size());
        for (auto entity : view) {
            DynamicPart part;
            if (dynamic_part_for(registry, entity, part)) desired.push_back(part);
        }

        std::unordered_map<uint32_t, size_t> desired_index;
        desired_index.reserve(desired.size());
        for (size_t i = 0; i < desired.size(); ++i) {
            desired_index[static_cast<uint32_t>(desired[i].entity)] = i;
        }

        std::vector<bool> kept(desired.size(), false);

        auto remove_body_at = [&](size_t i) {
            const JPH::BodyID id = bodies[i].id;
            body_index.erase(static_cast<uint32_t>(bodies[i].entity));
            if (!id.IsInvalid()) {
                bi.RemoveBody(id);
                bi.DestroyBody(id);
            }
            if (i + 1 != bodies.size()) {
                bodies[i] = bodies.back();
                body_index[static_cast<uint32_t>(bodies[i].entity)] = i;
            }
            bodies.pop_back();
        };

        for (size_t i = 0; i < bodies.size();) {
            const uint32_t raw = static_cast<uint32_t>(bodies[i].entity);
            auto dit = desired_index.find(raw);
            if (dit == desired_index.end()) {
                remove_body_at(i);
                continue;
            }
            const DynamicPart& part = desired[dit->second];
            const math::Vec3 dhalf = part.half - bodies[i].half_extents;
            if (dhalf.dot(dhalf) > 1e-8f) {
                // Shape changed in the editor: recreate at the authored pose.
                remove_body_at(i);
                continue;
            }
            BodyRec& rec = bodies[i];
            const auto* tf = registry.try_get<ecs::Transform>(rec.entity);
            if (tf) {
                const math::Quat q = normalize_quat(tf->rotation);
                const math::Vec3 dpos = tf->position - rec.last_position;
                const float qdot = std::fabs(q.x * rec.last_rotation.x +
                                             q.y * rec.last_rotation.y +
                                             q.z * rec.last_rotation.z +
                                             q.w * rec.last_rotation.w);
                const bool external_move = dpos.dot(dpos) > 1e-8f || qdot < 0.999999f;
                if (external_move) {
                    // A script, editor edit, or snapshot moved the part:
                    // teleport its body there and drop old velocity.
                    const math::Vec3 new_center =
                        tf->position + math::quat_rotate(q, part.local_center);
                    bi.SetPositionAndRotation(
                        rec.id,
                        JPH::RVec3(new_center.x, new_center.y, new_center.z),
                        JPH::Quat(q.x, q.y, q.z, q.w),
                        JPH::EActivation::Activate);
                    bi.SetLinearVelocity(rec.id, JPH::Vec3::sZero());
                    bi.SetAngularVelocity(rec.id, JPH::Vec3::sZero());
                    rec.local_center = part.local_center;
                    rec.last_position = tf->position;
                    rec.last_rotation = q;
                }
            }
            kept[dit->second] = true;
            ++i;
        }

        for (size_t di = 0; di < desired.size(); ++di) {
            if (kept[di]) continue;
            if (bodies.size() + static_bodies.size() >= kMaxBodies) break;
            const DynamicPart& part = desired[di];
            BodyRec rec;
            rec.entity = part.entity;
            rec.id = create_dynamic_body(part, bi);
            if (rec.id.IsInvalid()) continue;
            rec.local_center = part.local_center;
            rec.half_extents = part.half;
            rec.last_position = part.entity_position;
            rec.last_rotation = part.rotation;
            rec.mass = part.mass;
            body_index[static_cast<uint32_t>(part.entity)] = bodies.size();
            bodies.push_back(rec);
        }
    }

    void sync(const entt::registry& registry) {
        JPH::BodyInterface& bi = system.GetBodyInterface();
        reconcile_dynamics(registry, bi);
        if (reconcile_statics(registry, bi)) {
            // Structural static changes allocate quadtree nodes. Rebuild the
            // broadphase tree now so freed nodes are recycled even on ticks
            // where PhysicsSystem::Update is skipped (no dynamic bodies).
            system.OptimizeBroadPhase();
        }
    }

    void step_dynamics(entt::registry& registry, float dt) {
        sync(registry);
        if (bodies.empty() || !(dt > 0.0f)) return;

        const math::Vec3 gravity = world_gravity(registry);
        system.SetGravity(JPH::Vec3(gravity.x, gravity.y, gravity.z));
        system.Update(dt, 1, &temp_allocator, &job_system);

        JPH::BodyInterface& bi = system.GetBodyInterface();
        for (BodyRec& rec : bodies) {
            JPH::RVec3 pos;
            JPH::Quat rot;
            bi.GetPositionAndRotation(rec.id, pos, rot);
            const math::Vec3 center(static_cast<float>(pos.GetX()),
                                    static_cast<float>(pos.GetY()),
                                    static_cast<float>(pos.GetZ()));
            const math::Quat q = normalize_quat(
                math::Quat(rot.GetX(), rot.GetY(), rot.GetZ(), rot.GetW()));
            if (!finite_vec3(center)) continue;
            auto* tf = registry.try_get<ecs::Transform>(rec.entity);
            if (!tf) continue;
            // The body origin is the collider center; the ECS Transform origin
            // is the mesh origin offset by the rotated scaled collider center.
            const math::Vec3 new_position = center - math::quat_rotate(q, rec.local_center);
            tf->position = new_position;
            tf->rotation = q;
            rec.last_position = new_position;
            rec.last_rotation = q;
        }
    }

    void step_capsule(PlayerBody& body, math::Vec3& position,
                      const math::Vec3& gravity, float dt, bool jump_pressed,
                      const math::Vec3& horizontal_delta,
                      float radius, float height, float jump_speed) {
        if (!(dt > 0.0f)) return;

        float vertical_velocity = body.vertical_velocity;
        if (jump_pressed && body.grounded) {
            vertical_velocity = jump_speed;
            body.grounded = false;
        }
        vertical_velocity += gravity.y * dt;
        const math::Vec3 velocity(horizontal_delta.x / dt, vertical_velocity,
                                  horizontal_delta.z / dt);

        const float half_height = 0.5f * height;
        const float safe_radius = std::max(radius, 1e-3f);
        const float cylinder_half_height = std::max(1e-3f, half_height - safe_radius);

        JPH::Ref<JPH::CharacterVirtualSettings> settings = new JPH::CharacterVirtualSettings();
        settings->mShape = new JPH::CapsuleShape(cylinder_half_height, safe_radius);
        // CharacterVirtual's position is the shape origin. Offset the capsule
        // so the origin sits at the feet; position is the capsule center.
        settings->mShapeOffset = JPH::Vec3(0.0f, half_height, 0.0f);
        settings->mMaxSlopeAngle = JPH::DegreesToRadians(50.0f);
        settings->mCharacterPadding = 0.0f;
        settings->mPredictiveContactDistance = 0.02f;
        settings->mSupportingVolume = JPH::Plane(JPH::Vec3::sAxisY(), -safe_radius);

        JPH::CharacterVirtual character(
            settings,
            JPH::RVec3(position.x, position.y - half_height, position.z),
            JPH::Quat::sIdentity(),
            &system);
        character.SetLinearVelocity(JPH::Vec3(velocity.x, velocity.y, velocity.z));

        const auto broad_phase_filter = system.GetDefaultBroadPhaseLayerFilter(kObjectLayerDefault);
        const auto object_layer_filter = system.GetDefaultLayerFilter(kObjectLayerDefault);
        const JPH::BodyFilter body_filter;
        const JPH::ShapeFilter shape_filter;
        character.Update(dt, JPH::Vec3(gravity.x, gravity.y, gravity.z),
                         broad_phase_filter, object_layer_filter,
                         body_filter, shape_filter, temp_allocator);

        const JPH::RVec3 feet = character.GetPosition();
        const JPH::Vec3 post_velocity = character.GetLinearVelocity();
        position.x = static_cast<float>(feet.GetX());
        position.y = static_cast<float>(feet.GetY()) + half_height;
        position.z = static_cast<float>(feet.GetZ());
        const bool on_ground =
            character.GetGroundState() == JPH::CharacterVirtual::EGroundState::OnGround;
        body.vertical_velocity = post_velocity.GetY();
        body.grounded = on_ground && gravity.y <= 0.0f;
        if (gravity.y == 0.0f && body.vertical_velocity == 0.0f) {
            body.grounded = on_ground;
        }
    }

    void push_from_capsule(const math::Vec3& player_position,
                           const math::Vec3& player_delta,
                           float dt, float radius, float height) {
        const float len = std::sqrt(player_delta.x * player_delta.x +
                                    player_delta.z * player_delta.z);
        if (len < 1e-6f || bodies.empty()) return;
        const float nx = player_delta.x / len;
        const float nz = player_delta.z / len;
        const float safe_dt = dt > 1e-4f ? dt : 0.05f;
        const float target_speed = std::min(len / safe_dt, 4.0f) * 0.85f;
        const float r = radius + 0.10f; // contact margin around the box
        const float half_h = 0.5f * height;
        JPH::BodyInterface& bi = system.GetBodyInterface();

        for (const BodyRec& rec : bodies) {
            const math::Vec3 center =
                rec.last_position + math::quat_rotate(rec.last_rotation, rec.local_center);
            float m[3][3];
            quat_to_mat3(rec.last_rotation, m);
            const math::Vec3 wh(
                std::fabs(m[0][0]) * rec.half_extents.x + std::fabs(m[0][1]) * rec.half_extents.y +
                    std::fabs(m[0][2]) * rec.half_extents.z,
                std::fabs(m[1][0]) * rec.half_extents.x + std::fabs(m[1][1]) * rec.half_extents.y +
                    std::fabs(m[1][2]) * rec.half_extents.z,
                std::fabs(m[2][0]) * rec.half_extents.x + std::fabs(m[2][1]) * rec.half_extents.y +
                    std::fabs(m[2][2]) * rec.half_extents.z);
            const bool overlap_x = player_position.x >= center.x - wh.x - r &&
                                   player_position.x <= center.x + wh.x + r;
            const bool overlap_z = player_position.z >= center.z - wh.z - r &&
                                   player_position.z <= center.z + wh.z + r;
            const bool overlap_y = player_position.y + half_h > center.y - wh.y &&
                                   player_position.y - half_h < center.y + wh.y;
            if (!(overlap_x && overlap_z && overlap_y)) continue;

            const JPH::Vec3 v = bi.GetLinearVelocity(rec.id);
            const float v_along = v.GetX() * nx + v.GetZ() * nz;
            if (v_along >= target_speed) continue;
            const float impulse = rec.mass * (target_speed - v_along) * 0.6f;
            if (!std::isfinite(impulse) || impulse <= 0.0f) continue;
            bi.AddImpulse(rec.id, JPH::Vec3(nx * impulse, 0.0f, nz * impulse));
            if (!bi.IsActive(rec.id)) bi.ActivateBody(rec.id);
        }
    }

    std::optional<RaycastHit> raycast(const math::Vec3& origin,
                                      const math::Vec3& direction,
                                      float max_distance,
                                      const std::vector<entt::entity>& ignore_entities) const {
        if (!std::isfinite(origin.x) || !std::isfinite(origin.y) || !std::isfinite(origin.z)) return std::nullopt;
        if (!std::isfinite(direction.x) || !std::isfinite(direction.y) || !std::isfinite(direction.z)) return std::nullopt;
        if (!std::isfinite(max_distance)) return std::nullopt;
        const float dir_len = std::sqrt(direction.x * direction.x + direction.y * direction.y + direction.z * direction.z);
        if (!(dir_len > 1e-8f)) return std::nullopt;
        const float capped = std::clamp(max_distance, 0.0f, 1000.0f);
        if (!(capped > 0.0f)) return std::nullopt;

        JPH::IgnoreMultipleBodiesFilter filter;
        filter.Reserve(static_cast<JPH::uint>(static_cache.size() + bodies.size()));
        auto ignored = [&](entt::entity e) {
            return std::find(ignore_entities.begin(), ignore_entities.end(), e) != ignore_entities.end();
        };
        for (const StaticRec& rec : static_cache) {
            if (!rec.id.IsInvalid() && ignored(rec.entity)) filter.IgnoreBody(rec.id);
        }
        for (const BodyRec& rec : bodies) {
            if (!rec.id.IsInvalid() && ignored(rec.entity)) filter.IgnoreBody(rec.id);
        }

        const float scale = capped / dir_len;
        const JPH::RRayCast ray(
            JPH::RVec3(origin.x, origin.y, origin.z),
            JPH::Vec3(direction.x * scale, direction.y * scale, direction.z * scale));
        JPH::RayCastResult hit;
        if (!system.GetNarrowPhaseQuery().CastRay(ray, hit, JPH::BroadPhaseLayerFilter{}, JPH::ObjectLayerFilter{}, filter)) {
            return std::nullopt;
        }
        if (!(hit.mFraction >= 0.0f && hit.mFraction <= 1.0f)) return std::nullopt;

        entt::entity hit_entity = entt::null;
        for (const StaticRec& rec : static_cache) {
            if (!rec.id.IsInvalid() && rec.id == hit.mBodyID) { hit_entity = rec.entity; break; }
        }
        if (hit_entity == entt::null) {
            for (const BodyRec& rec : bodies) {
                if (!rec.id.IsInvalid() && rec.id == hit.mBodyID) { hit_entity = rec.entity; break; }
            }
        }
        if (hit_entity == entt::null) return std::nullopt;

        const JPH::RVec3 point = ray.GetPointOnRay(hit.mFraction);
        math::Vec3 normal(0.0f, 1.0f, 0.0f);
        {
            JPH::BodyLockRead lock(system.GetBodyLockInterface(), hit.mBodyID);
            if (lock.Succeeded()) {
                const JPH::Vec3 n = lock.GetBody().GetWorldSpaceSurfaceNormal(hit.mSubShapeID2, point);
                const float nl = std::sqrt(n.GetX() * n.GetX() + n.GetY() * n.GetY() + n.GetZ() * n.GetZ());
                if (nl > 1e-8f) normal = math::Vec3(n.GetX() / nl, n.GetY() / nl, n.GetZ() / nl);
            }
        }

        RaycastHit out;
        out.entity = hit_entity;
        out.position = math::Vec3(static_cast<float>(point.GetX()),
                                  static_cast<float>(point.GetY()),
                                  static_cast<float>(point.GetZ()));
        out.normal = normal;
        out.distance = hit.mFraction * capped;
        return out;
    }
};

PhysicsWorld::PhysicsWorld() : impl_(std::make_unique<Impl>()) {}
PhysicsWorld::~PhysicsWorld() = default;

void PhysicsWorld::sync(const entt::registry& registry) {
    impl_->sync(registry);
}

void PhysicsWorld::step_dynamics(entt::registry& registry, float dt) {
    impl_->step_dynamics(registry, dt);
}

void PhysicsWorld::step_capsule(PlayerBody& body, math::Vec3& position,
                                const math::Vec3& gravity, float dt, bool jump_pressed,
                                const math::Vec3& horizontal_delta,
                                float radius, float height, float jump_speed) {
    impl_->step_capsule(body, position, gravity, dt, jump_pressed,
                        horizontal_delta, radius, height, jump_speed);
}

void PhysicsWorld::push_from_capsule(const math::Vec3& player_position,
                                     const math::Vec3& player_delta,
                                     float dt, float radius, float height) {
    impl_->push_from_capsule(player_position, player_delta, dt, radius, height);
}

std::optional<RaycastHit> PhysicsWorld::raycast(const math::Vec3& origin,
                                                   const math::Vec3& direction,
                                                   float max_distance,
                                                   const std::vector<entt::entity>& ignore_entities) const {
    return impl_->raycast(origin, direction, max_distance, ignore_entities);
}

void PhysicsWorld::reset() {
    impl_->clear_all();
}

std::size_t PhysicsWorld::body_count() const {
    return impl_->bodies.size();
}

std::size_t PhysicsWorld::static_body_count() const {
    return impl_->static_bodies.size();
}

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

} // namespace crumblt::physics
