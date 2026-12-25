#pragma once

#include <cmath>
#include <iostream>

namespace crumblt::math {

struct Vec3 {
    float x{0.0f};
    float y{0.0f};
    float z{0.0f};

    constexpr Vec3() = default;
    constexpr Vec3(float x_, float y_, float z_) : x(x_), y(y_), z(z_) {}

    Vec3 operator+(const Vec3& other) const {
        return Vec3(x + other.x, y + other.y, z + other.z);
    }

    Vec3 operator-(const Vec3& other) const {
        return Vec3(x - other.x, y - other.y, z - other.z);
    }

    Vec3 operator*(float scalar) const {
        return Vec3(x * scalar, y * scalar, z * scalar);
    }

    float dot(const Vec3& other) const {
        return x * other.x + y * other.y + z * other.z;
    }

    float length() const {
        return std::sqrt(dot(*this));
    }

    Vec3 normalized() const {
        float len = length();
        if (len > 0.0f) {
            return *this * (1.0f / len);
        }
        return *this;
    }
};

struct Quat {
    float x{0.0f};
    float y{0.0f};
    float z{0.0f};
    float w{1.0f};

    constexpr Quat() = default;
    constexpr Quat(float x_, float y_, float z_, float w_) : x(x_), y(y_), z(z_), w(w_) {}

    static Quat identity() {
        return Quat(0.0f, 0.0f, 0.0f, 1.0f);
    }
};

struct Transform {
    Vec3 position{0.0f, 0.0f, 0.0f};
    Quat rotation{Quat::identity()};
    Vec3 scale{1.0f, 1.0f, 1.0f};

    Transform() = default;
    Transform(const Vec3& pos, const Quat& rot, const Vec3& scl)
        : position(pos), rotation(rot), scale(scl) {}
};

void print_transform(const Transform& transform);

// Quaternion product a*b applies b first, then a (matches world = parent * local).
Quat quat_multiply(const Quat& a, const Quat& b);
Vec3 quat_rotate(const Quat& q, const Vec3& v);
// world = parent o (T*R*S): position = parent.pos + parent.rot*(parent.scale .* child.pos);
// rotation = parent.rot * child.rot; scale = parent.scale .* child.scale.
Transform compose_transforms(const Transform& parent, const Transform& child);

} // namespace crumblt::math
