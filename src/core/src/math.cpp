#include "crumblt/core/math.hpp"

namespace crumblt::math {

Quat quat_multiply(const Quat& a, const Quat& b) {
    return Quat(
        a.w*b.x + a.x*b.w + a.y*b.z - a.z*b.y,
        a.w*b.y - a.x*b.z + a.y*b.w + a.z*b.x,
        a.w*b.z + a.x*b.y - a.y*b.x + a.z*b.w,
        a.w*b.w - a.x*b.x - a.y*b.y - a.z*b.z);
}

Vec3 quat_rotate(const Quat& q, const Vec3& v) {
    const Vec3 u{q.x, q.y, q.z};
    // v' = v + w*t + u x t, t = 2*(u x v), u = q.xyz
    Vec3 t = Vec3(u.y*v.z - u.z*v.y, u.z*v.x - u.x*v.z, u.x*v.y - u.y*v.x) * 2.0f;
    return Vec3(v.x + q.w*t.x + (u.y*t.z - u.z*t.y), v.y + q.w*t.y + (u.z*t.x - u.x*t.z), v.z + q.w*t.z + (u.x*t.y - u.y*t.x));
}

Transform compose_transforms(const Transform& parent, const Transform& child) {
    Vec3 scaled(child.position.x * parent.scale.x, child.position.y * parent.scale.y, child.position.z * parent.scale.z);
    Vec3 pos = parent.position + quat_rotate(parent.rotation, scaled);
    Vec3 scl(child.scale.x * parent.scale.x, child.scale.y * parent.scale.y, child.scale.z * parent.scale.z);
    return Transform(pos, quat_multiply(parent.rotation, child.rotation), scl);
}

void print_transform(const Transform& transform) {
    std::cout << "Transform(pos: ["
              << transform.position.x << ", "
              << transform.position.y << ", "
              << transform.position.z << "], scale: ["
              << transform.scale.x << ", "
              << transform.scale.y << ", "
              << transform.scale.z << "])\n";
}

} // namespace crumblt::math
