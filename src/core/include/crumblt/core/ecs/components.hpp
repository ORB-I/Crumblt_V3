#pragma once

#include <string>
#include <cstdint>
#include "crumblt/core/math.hpp"

namespace crumblt::ecs {

// 1. Transform Component: Spatial coordinates, orientation, and scale
struct Transform {
    math::Vec3 position{0.0f, 0.0f, 0.0f};
    math::Quat rotation{math::Quat::identity()};
    math::Vec3 scale{1.0f, 1.0f, 1.0f};

    Transform() = default;
    Transform(const math::Transform& tf)
        : position(tf.position), rotation(tf.rotation), scale(tf.scale) {}
    Transform(const math::Vec3& pos)
        : position(pos), rotation(math::Quat::identity()), scale(1.0f, 1.0f, 1.0f) {}
    Transform(const math::Vec3& pos, const math::Quat& rot, const math::Vec3& scl)
        : position(pos), rotation(rot), scale(scl) {}

    math::Transform to_math() const {
        return math::Transform(position, rotation, scale);
    }
};

// 2. Mesh Component: Visual representation, geometry asset, and material properties
struct Mesh {
    std::string mesh_asset{"models/primitive_cube.obj"};
    std::string material_id{"materials/default.mat"};
    math::Vec3 tint_color{1.0f, 1.0f, 1.0f};
    bool is_visible{true};
    bool cast_shadows{true};

    Mesh() = default;
    Mesh(std::string asset, std::string material = "materials/default.mat")
        : mesh_asset(std::move(asset)), material_id(std::move(material)) {}
};

// 3. Avatar Component: User identity, peer linkage, and avatar representation
struct Avatar {
    std::string user_id;
    std::string username{"Guest"};
    uint32_t peer_id{0};
    float eye_height{1.6f};
    bool is_grounded{true};

    Avatar() = default;
    Avatar(std::string uid, std::string uname, uint32_t peer = 0)
        : user_id(std::move(uid)), username(std::move(uname)), peer_id(peer) {}
};

// 4. Script Component: WebAssembly / sandboxed logic attached to entities
struct Script {
    std::string module_path;
    std::string script_source;
    uint64_t fuel_limit{10000};
    bool is_active{true};
    uint32_t tick_interval{1};

    Script() = default;
    Script(std::string path, uint64_t fuel = 10000)
        : module_path(std::move(path)), fuel_limit(fuel) {}
};

// 5. Space Component: World/zone context, boundaries, and environment rules
struct Space {
    std::string space_id{"default_space"};
    std::string name{"Default Room"};
    math::Vec3 gravity{0.0f, -9.81f, 0.0f};
    math::Vec3 bounds_min{-100.0f, -10.0f, -100.0f};
    math::Vec3 bounds_max{100.0f, 100.0f, 100.0f};
    uint32_t max_occupants{64};

    Space() = default;
    Space(std::string id, std::string space_name)
        : space_id(std::move(id)), name(std::move(space_name)) {}
};

} // namespace crumblt::ecs
