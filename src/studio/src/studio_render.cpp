#include "studio_all.hpp"
#include "crumblt/core/shadow_gl.hpp"
#include <GL/gl.h>
#include <algorithm>
#include <cmath>
namespace crumblt::studio_render {
using crumblt::studio_types::Mat4;
void setup_perspective(float fov_deg, float aspect, float near_z, float far_z) {
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    float fov_rad = fov_deg * (3.1415926535f / 180.0f);
    float top = near_z * std::tan(fov_rad * 0.5f);
    float bottom = -top;
    float right = top * aspect;
    float left = -right;
    glFrustum(left, right, bottom, top, near_z, far_z);
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
}

namespace {
void specular_from_material(float metallic, float roughness);
crumblt::render::ShadowMap g_shadow_map;
crumblt::ecs::RoomSettings g_ambient_tint{};
crumblt::math::Vec3 ambient_color() {
    // Normalize against the locked defaults (ambient+key = 0.30/0.32/0.36) so
    // the default look is unchanged, while e.g. a saturated blue ambient (0,
    // 0.33, 1.0) visibly tints primitives blue instead of just darkening.
    const crumblt::math::Vec3 sum = g_ambient_tint.lighting_ambient + g_ambient_tint.lighting_key_ambient;
    auto ratio = [](float v, float d) {
        const float r = v / d;
        return r < 0.0f ? 0.0f : (r > 4.0f ? 4.0f : r);
    };
    return crumblt::math::Vec3(ratio(sum.x, 0.30f), ratio(sum.y, 0.32f), ratio(sum.z, 0.36f));
}
void apply_tint(float& r, float& g, float& b) {
    const crumblt::math::Vec3 a = ambient_color();
    r = r * a.x; g = g * a.y; b = b * a.z;
}
void color_tinted(float r, float g, float b) {
    apply_tint(r, g, b);
    glColor3f(r, g, b);
}
} // namespace

void set_ambient_tint(const crumblt::ecs::RoomSettings& rs) { g_ambient_tint = rs; }
const crumblt::ecs::RoomSettings& ambient_tint() { return g_ambient_tint; }

void draw_grid(float size, float step) {
    glBegin(GL_LINES);
    color_tinted(0.22f, 0.25f, 0.32f);
    for (float i = -size; i <= size; i += step) {
        glVertex3f(i, 0.0f, -size);
        glVertex3f(i, 0.0f, size);
        glVertex3f(-size, 0.0f, i);
        glVertex3f(size, 0.0f, i);
    }
    glEnd();
}

// --- Transform math helpers (column-major, OpenGL convention) -----------

;


// Mirrors setup_perspective() so gizmos line up with the fixed-function render.
Mat4 mat4_perspective(float fov_deg, float aspect, float near_z, float far_z) {
    Mat4 out;
    const float fov_rad = fov_deg * (3.1415926535f / 180.0f);
    const float top = near_z * std::tan(fov_rad * 0.5f);
    const float bottom = -top;
    const float right = top * aspect;
    const float left = -right;

    out.m[0] = 2.0f * near_z / (right - left);
    out.m[5] = 2.0f * near_z / (top - bottom);
    out.m[8] = (right + left) / (right - left);
    out.m[9] = (top + bottom) / (top - bottom);
    out.m[10] = -(far_z + near_z) / (far_z - near_z);
    out.m[11] = -1.0f;
    out.m[14] = -(2.0f * far_z * near_z) / (far_z - near_z);
    return out;
}

// Mirrors gluLookAt() used by render_scene_3d().
Mat4 mat4_look_at(const crumblt::math::Vec3& eye, const crumblt::math::Vec3& target,
                  const crumblt::math::Vec3& up) {
    const crumblt::math::Vec3 forward = (target - eye).normalized();
    const crumblt::math::Vec3 side(
        forward.y * up.z - forward.z * up.y,
        forward.z * up.x - forward.x * up.z,
        forward.x * up.y - forward.y * up.x);
    const crumblt::math::Vec3 s = side.normalized();
    const crumblt::math::Vec3 u(
        s.y * forward.z - s.z * forward.y,
        s.z * forward.x - s.x * forward.z,
        s.x * forward.y - s.y * forward.x);

    Mat4 out = Mat4::identity();
    out.m[0] = s.x;        out.m[4] = s.y;        out.m[8] = s.z;        out.m[12] = -s.dot(eye);
    out.m[1] = u.x;        out.m[5] = u.y;        out.m[9] = u.z;        out.m[13] = -u.dot(eye);
    out.m[2] = -forward.x; out.m[6] = -forward.y; out.m[10] = -forward.z; out.m[14] = forward.dot(eye);
    return out;
}

Mat4 mat4_from_trs(const crumblt::math::Vec3& position, const crumblt::math::Quat& rotation,
                   const crumblt::math::Vec3& scale) {
    const float x = rotation.x, y = rotation.y, z = rotation.z, w = rotation.w;
    Mat4 out;
    out.m[0] = (1.0f - 2.0f * (y * y + z * z)) * scale.x;
    out.m[1] = (2.0f * (x * y + w * z)) * scale.x;
    out.m[2] = (2.0f * (x * z - w * y)) * scale.x;
    out.m[4] = (2.0f * (x * y - w * z)) * scale.y;
    out.m[5] = (1.0f - 2.0f * (x * x + z * z)) * scale.y;
    out.m[6] = (2.0f * (y * z + w * x)) * scale.y;
    out.m[8] = (2.0f * (x * z + w * y)) * scale.z;
    out.m[9] = (2.0f * (y * z - w * x)) * scale.z;
    out.m[10] = (1.0f - 2.0f * (x * x + y * y)) * scale.z;
    out.m[12] = position.x;
    out.m[13] = position.y;
    out.m[14] = position.z;
    out.m[15] = 1.0f;
    return out;
}

crumblt::math::Quat quat_from_matrix(const Mat4& matrix) {
    // Rows of the (possibly scaled) rotation basis, column-major storage.
    const float r00 = matrix.m[0], r10 = matrix.m[1], r20 = matrix.m[2];
    const float r01 = matrix.m[4], r11 = matrix.m[5], r21 = matrix.m[6];
    const float r02 = matrix.m[8], r12 = matrix.m[9], r22 = matrix.m[10];

    crumblt::math::Quat q;
    const float trace = r00 + r11 + r22;
    if (trace > 0.0f) {
        const float s = std::sqrt(trace + 1.0f) * 2.0f;
        q.w = 0.25f * s;
        q.x = (r21 - r12) / s;
        q.y = (r02 - r20) / s;
        q.z = (r10 - r01) / s;
    } else if (r00 > r11 && r00 > r22) {
        const float s = std::sqrt(1.0f + r00 - r11 - r22) * 2.0f;
        q.w = (r21 - r12) / s;
        q.x = 0.25f * s;
        q.y = (r01 + r10) / s;
        q.z = (r02 + r20) / s;
    } else if (r11 > r22) {
        const float s = std::sqrt(1.0f + r11 - r00 - r22) * 2.0f;
        q.w = (r02 - r20) / s;
        q.x = (r01 + r10) / s;
        q.y = 0.25f * s;
        q.z = (r12 + r21) / s;
    } else {
        const float s = std::sqrt(1.0f + r22 - r00 - r11) * 2.0f;
        q.w = (r10 - r01) / s;
        q.x = (r02 + r20) / s;
        q.y = (r12 + r21) / s;
        q.z = 0.25f * s;
    }

    const float len = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    if (len > 0.00001f) {
        q.x /= len; q.y /= len; q.z /= len; q.w /= len;
    } else {
        q = crumblt::math::Quat::identity();
    }
    return q;
}

void mat4_to_trs(const Mat4& matrix, crumblt::math::Vec3& position,
                 crumblt::math::Quat& rotation, crumblt::math::Vec3& scale) {
    position = crumblt::math::Vec3(matrix.m[12], matrix.m[13], matrix.m[14]);

    scale.x = std::sqrt(matrix.m[0] * matrix.m[0] + matrix.m[1] * matrix.m[1] + matrix.m[2] * matrix.m[2]);
    scale.y = std::sqrt(matrix.m[4] * matrix.m[4] + matrix.m[5] * matrix.m[5] + matrix.m[6] * matrix.m[6]);
    scale.z = std::sqrt(matrix.m[8] * matrix.m[8] + matrix.m[9] * matrix.m[9] + matrix.m[10] * matrix.m[10]);

    Mat4 rotation_only = matrix;
    rotation_only.m[12] = rotation_only.m[13] = rotation_only.m[14] = 0.0f;
    rotation_only.m[15] = 1.0f;

    // Detect mirrored bases (negative determinant) and fold the flip into X scale.
    const float det =
        matrix.m[0] * (matrix.m[5] * matrix.m[10] - matrix.m[6] * matrix.m[9]) -
        matrix.m[4] * (matrix.m[1] * matrix.m[10] - matrix.m[2] * matrix.m[9]) +
        matrix.m[8] * (matrix.m[1] * matrix.m[6] - matrix.m[2] * matrix.m[5]);
    if (det < 0.0f) {
        scale.x = -scale.x;
    }

    const float ix = (std::fabs(scale.x) > 0.00001f) ? 1.0f / std::fabs(scale.x) : 0.0f;
    const float iy = (std::fabs(scale.y) > 0.00001f) ? 1.0f / std::fabs(scale.y) : 0.0f;
    const float iz = (std::fabs(scale.z) > 0.00001f) ? 1.0f / std::fabs(scale.z) : 0.0f;
    for (int row = 0; row < 3; ++row) {
        rotation_only.m[0 * 4 + row] *= ix;
        rotation_only.m[1 * 4 + row] *= iy;
        rotation_only.m[2 * 4 + row] *= iz;
    }

    rotation = quat_from_matrix(rotation_only);
}

// Intrinsic Z-Y-X (yaw, pitch, roll) Euler angles in degrees.
crumblt::math::Vec3 quat_to_euler_deg(const crumblt::math::Quat& q) {
    const float sin_pitch = std::max(-1.0f, std::min(1.0f, 2.0f * (q.w * q.y - q.z * q.x)));
    const float pitch = std::asin(sin_pitch);
    const float roll = std::atan2(2.0f * (q.w * q.x + q.y * q.z),
                                  1.0f - 2.0f * (q.x * q.x + q.y * q.y));
    const float yaw = std::atan2(2.0f * (q.w * q.z + q.x * q.y),
                                 1.0f - 2.0f * (q.y * q.y + q.z * q.z));
    constexpr float kRadToDeg = 57.29577951308232f;
    return crumblt::math::Vec3(roll * kRadToDeg, pitch * kRadToDeg, yaw * kRadToDeg);
}

crumblt::math::Quat euler_deg_to_quat(const crumblt::math::Vec3& euler_deg) {
    constexpr float kDegToRad = 0.017453292519943295f;
    const float cr = std::cos(euler_deg.x * 0.5f * kDegToRad);
    const float sr = std::sin(euler_deg.x * 0.5f * kDegToRad);
    const float cp = std::cos(euler_deg.y * 0.5f * kDegToRad);
    const float sp = std::sin(euler_deg.y * 0.5f * kDegToRad);
    const float cy = std::cos(euler_deg.z * 0.5f * kDegToRad);
    const float sy = std::sin(euler_deg.z * 0.5f * kDegToRad);

    crumblt::math::Quat q;
    q.w = cr * cp * cy + sr * sp * sy;
    q.x = sr * cp * cy - cr * sp * sy;
    q.y = cr * sp * cy + sr * cp * sy;
    q.z = cr * cp * sy - sr * sp * cy;
    return q;
}

void draw_cube(float s, float r, float g, float b) {
    const bool std_light = quality_is_standard();
    if (std_light) { glEnable(GL_LIGHTING); glEnable(GL_COLOR_MATERIAL); specular_from_material(0.25f, 0.7f); }
    float h = s * 0.5f;
    glBegin(GL_QUADS);
    if (std_light) glNormal3f(0.0f, 0.0f, 1.0f);
    color_tinted(r, g, b);
    glVertex3f(-h, -h,  h); glVertex3f( h, -h,  h); glVertex3f( h,  h,  h); glVertex3f(-h,  h,  h);
    if (std_light) glNormal3f(0.0f, 0.0f, -1.0f);
    color_tinted(r * 0.7f, g * 0.7f, b * 0.7f);
    glVertex3f(-h, -h, -h); glVertex3f(-h,  h, -h); glVertex3f( h,  h, -h); glVertex3f( h, -h, -h);
    if (std_light) glNormal3f(0.0f, 1.0f, 0.0f);
    color_tinted(r * 1.15f, g * 1.15f, b * 1.15f);
    glVertex3f(-h,  h, -h); glVertex3f(-h,  h,  h); glVertex3f( h,  h,  h); glVertex3f( h,  h, -h);
    if (std_light) glNormal3f(0.0f, -1.0f, 0.0f);
    color_tinted(r * 0.5f, g * 0.5f, b * 0.5f);
    glVertex3f(-h, -h, -h); glVertex3f( h, -h, -h); glVertex3f( h, -h,  h); glVertex3f(-h, -h,  h);
    if (std_light) glNormal3f(1.0f, 0.0f, 0.0f);
    color_tinted(r * 0.9f, g * 0.9f, b * 0.9f);
    glVertex3f( h, -h, -h); glVertex3f( h,  h, -h); glVertex3f( h,  h,  h); glVertex3f( h, -h,  h);
    if (std_light) glNormal3f(-1.0f, 0.0f, 0.0f);
    color_tinted(r * 0.8f, g * 0.8f, b * 0.8f);
    glVertex3f(-h, -h, -h); glVertex3f(-h, -h,  h); glVertex3f(-h,  h,  h); glVertex3f(-h,  h, -h);
    glEnd();
    if (std_light) { glDisable(GL_COLOR_MATERIAL); glDisable(GL_LIGHTING); }
}

// Unit cube with per-face UVs, used when a creator assigns an imported
// texture to a primitive entity.
void draw_textured_cube(float s, float r, float g, float b) {
    const float h = s * 0.5f;
    glColor3f(r, g, b);
    glBegin(GL_QUADS);
    // +Z
    glNormal3f(0.0f, 0.0f, 1.0f);
    glTexCoord2f(0.0f, 1.0f); glVertex3f(-h, -h, h);
    glTexCoord2f(1.0f, 1.0f); glVertex3f(h, -h, h);
    glTexCoord2f(1.0f, 0.0f); glVertex3f(h, h, h);
    glTexCoord2f(0.0f, 0.0f); glVertex3f(-h, h, h);
    // -Z
    glNormal3f(0.0f, 0.0f, -1.0f);
    glTexCoord2f(1.0f, 1.0f); glVertex3f(-h, -h, -h);
    glTexCoord2f(0.0f, 1.0f); glVertex3f(-h, h, -h);
    glTexCoord2f(0.0f, 0.0f); glVertex3f(h, h, -h);
    glTexCoord2f(1.0f, 0.0f); glVertex3f(h, -h, -h);
    // +Y
    glNormal3f(0.0f, 1.0f, 0.0f);
    glTexCoord2f(0.0f, 0.0f); glVertex3f(-h, h, -h);
    glTexCoord2f(0.0f, 1.0f); glVertex3f(-h, h, h);
    glTexCoord2f(1.0f, 1.0f); glVertex3f(h, h, h);
    glTexCoord2f(1.0f, 0.0f); glVertex3f(h, h, -h);
    // -Y
    glNormal3f(0.0f, -1.0f, 0.0f);
    glTexCoord2f(0.0f, 1.0f); glVertex3f(-h, -h, -h);
    glTexCoord2f(1.0f, 1.0f); glVertex3f(h, -h, -h);
    glTexCoord2f(1.0f, 0.0f); glVertex3f(h, -h, h);
    glTexCoord2f(0.0f, 0.0f); glVertex3f(-h, -h, h);
    // +X
    glNormal3f(1.0f, 0.0f, 0.0f);
    glTexCoord2f(0.0f, 1.0f); glVertex3f(h, -h, -h);
    glTexCoord2f(1.0f, 1.0f); glVertex3f(h, h, -h);
    glTexCoord2f(1.0f, 0.0f); glVertex3f(h, h, h);
    glTexCoord2f(0.0f, 0.0f); glVertex3f(h, -h, h);
    // -X
    glNormal3f(-1.0f, 0.0f, 0.0f);
    glTexCoord2f(1.0f, 1.0f); glVertex3f(-h, -h, -h);
    glTexCoord2f(0.0f, 1.0f); glVertex3f(-h, -h, h);
    glTexCoord2f(0.0f, 0.0f); glVertex3f(-h, h, h);
    glTexCoord2f(1.0f, 0.0f); glVertex3f(-h, h, -h);
    glEnd();
}

// Draws a vertical capsule centered on the entity transform. The height is
// tip-to-tip (capsule total height), matching crumblt::physics::kCapsuleHeight.
void draw_capsule(float radius, float height, float r, float g, float b) {
    const bool std_light = quality_is_standard();
    if (std_light) { glEnable(GL_LIGHTING); glEnable(GL_COLOR_MATERIAL); specular_from_material(0.2f, 0.8f); }
    int segments = 16;
    const float half_h = std::max(0.0f, height * 0.5f - radius);
    glBegin(GL_QUAD_STRIP);
    for (int i = 0; i <= segments; ++i) {
        float theta = static_cast<float>(i) * 2.0f * 3.14159265f / static_cast<float>(segments);
        float cx = std::cos(theta) * radius;
        float cz = std::sin(theta) * radius;
        float shade = 0.7f + 0.3f * std::cos(theta);
        color_tinted(r * shade, g * shade, b * shade);
        if (std_light) glNormal3f(std::cos(theta), 0.0f, std::sin(theta));
        glVertex3f(cx, half_h, cz);
        glVertex3f(cx, -half_h, cz);
    }
    glEnd();

    glBegin(GL_TRIANGLE_FAN);
    color_tinted(r * 1.15f, g * 1.15f, b * 1.15f);
    if (std_light) glNormal3f(0.0f, 1.0f, 0.0f);
    glVertex3f(0.0f, half_h + radius, 0.0f);
    for (int i = 0; i <= segments; ++i) {
        float theta = static_cast<float>(i) * 2.0f * 3.14159265f / static_cast<float>(segments);
        glVertex3f(std::cos(theta) * radius, half_h, std::sin(theta) * radius);
    }
    glEnd();

    glBegin(GL_TRIANGLE_FAN);
    color_tinted(r * 0.5f, g * 0.5f, b * 0.5f);
    if (std_light) glNormal3f(0.0f, -1.0f, 0.0f);
    glVertex3f(0.0f, -half_h - radius, 0.0f);
    for (int i = segments; i >= 0; --i) {
        float theta = static_cast<float>(i) * 2.0f * 3.14159265f / static_cast<float>(segments);
        glVertex3f(std::cos(theta) * radius, -half_h, std::sin(theta) * radius);
    }
    glEnd();
    if (std_light) { glDisable(GL_COLOR_MATERIAL); glDisable(GL_LIGHTING); }
}

void draw_orb(float radius, float r, float g, float b) {
    const bool std_light = quality_is_standard();
    if (std_light) { glEnable(GL_LIGHTING); glEnable(GL_COLOR_MATERIAL); specular_from_material(0.3f, 0.6f); }
    int slices = 12, stacks = 8;
    for (int i = 0; i < stacks; ++i) {
        float lat0 = 3.14159265f * (-0.5f + static_cast<float>(i) / stacks);
        float z0 = std::sin(lat0), zr0 = std::cos(lat0);
        float lat1 = 3.14159265f * (-0.5f + static_cast<float>(i + 1) / stacks);
        float z1 = std::sin(lat1), zr1 = std::cos(lat1);
        glBegin(GL_QUAD_STRIP);
        for (int j = 0; j <= slices; ++j) {
            float lng = 2.0f * 3.14159265f * static_cast<float>(j) / slices;
            float x = std::cos(lng), y = std::sin(lng);
            float shade = 0.7f + 0.3f * x;
            color_tinted(r * shade, g * shade, b * shade);
            if (std_light) glNormal3f(x * zr0, y * zr0, z0);
            glVertex3f(radius * x * zr0, radius * y * zr0, radius * z0);
            if (std_light) glNormal3f(x * zr1, y * zr1, z1);
            glVertex3f(radius * x * zr1, radius * y * zr1, radius * z1);
        }
        glEnd();
    }
}

void draw_pyramid(float size, float r, float g, float b) {
    const bool std_light = quality_is_standard();
    if (std_light) { glEnable(GL_LIGHTING); glEnable(GL_COLOR_MATERIAL); specular_from_material(0.2f, 0.8f); }
    float h = size * 0.5f;
    float top_y = size * 0.7f;
    glBegin(GL_TRIANGLES);
    auto face_n = [](float az) { const float s = std::sin(az), c = std::cos(az); const float il = 1.0f / std::sqrt(1.0f + 1.96f); glNormal3f(s * 1.4f * il, 1.4f * il, c * 1.4f * il); };
    if (std_light) face_n(0.0f);
    color_tinted(r, g, b); glVertex3f(0.0f, top_y, 0.0f); glVertex3f(-h, -h, h); glVertex3f(h, -h, h);
    if (std_light) face_n(1.5707963f);
    color_tinted(r * 0.85f, g * 0.85f, b * 0.85f); glVertex3f(0.0f, top_y, 0.0f); glVertex3f(h, -h, h); glVertex3f(h, -h, -h);
    if (std_light) face_n(3.14159265f);
    color_tinted(r * 0.7f, g * 0.7f, b * 0.7f); glVertex3f(0.0f, top_y, 0.0f); glVertex3f(h, -h, -h); glVertex3f(-h, -h, -h);
    if (std_light) face_n(-1.5707963f);
    color_tinted(r * 0.9f, g * 0.9f, b * 0.9f); glVertex3f(0.0f, top_y, 0.0f); glVertex3f(-h, -h, -h); glVertex3f(-h, -h, h);
    glEnd();
    if (std_light) { glDisable(GL_COLOR_MATERIAL); glDisable(GL_LIGHTING); }
}

// Fixed-function lights for imported glTF/GLB meshes. Positions are given
// in eye space while modelview is identity, so the lighting keeps visible
// faces readable while the camera looks around.
namespace {
crumblt::render::QualityTier g_quality_tier{crumblt::render::QualityTier::Standard};
void specular_from_material(float metallic, float roughness) {
    const float s = metallic * (1.0f - roughness * 0.75f);
    const GLfloat spec[4] = {s, s, s, 1.0f};
    glMaterialfv(GL_FRONT_AND_BACK, GL_SPECULAR, spec);
    glMaterialf(GL_FRONT_AND_BACK, GL_SHININESS, 8.0f + 64.0f * (1.0f - roughness));
}
} // namespace
bool shadow_begin_depth_pass(const crumblt::math::Vec3& target_center, const crumblt::math::Vec3& cam_eye) {
    if (!quality_is_standard()) return false;
    const float dist = (cam_eye - target_center).length();
    return g_shadow_map.begin_depth_pass(target_center, crumblt::render::key_light_direction(),
                                         crumblt::render::shadow_half_extent_for_distance(dist));
}
void shadow_end_depth_pass() { g_shadow_map.end_depth_pass(); }
void shadow_apply_receiver(const crumblt::math::Vec3& cam_eye, const crumblt::math::Vec3& cam_target, const crumblt::math::Vec3& target_center) {
    if (!quality_is_standard() || !g_shadow_map.ok) return;
    float tg[16];
    crumblt::render::build_shadow_texgen_matrix(target_center, crumblt::render::key_light_direction(), cam_eye, cam_target, tg, g_shadow_map.half_extent);
    g_shadow_map.apply_receiver(tg);
}
void shadow_remove_receiver() { if (g_shadow_map.ok) g_shadow_map.remove_receiver(); }
bool is_shadow_caster_entity() { return quality_is_standard(); }
void set_quality_tier(crumblt::render::QualityTier tier) { g_quality_tier = tier; }
crumblt::render::QualityTier quality_tier() { return g_quality_tier; }
bool quality_is_standard() { return g_quality_tier == crumblt::render::QualityTier::Standard; }
void draw_ground_slab(float size, float r, float g, float b) {
    const float h = size * 0.5f;
    glBegin(GL_QUADS);
    if (quality_is_standard()) { glNormal3f(0.0f, 1.0f, 0.0f); glColor3f(r, g, b); } else { glColor3f(r, g, b); }
    glVertex3f(-h, 0.0f, -h); glVertex3f(h, 0.0f, -h); glVertex3f(h, 0.0f, h); glVertex3f(-h, 0.0f, h);
    glEnd();
}

void setup_model_lighting(const crumblt::ecs::RoomSettings& rs, const crumblt::math::Vec3* cam_eye, const crumblt::math::Vec3* cam_target) {
    (void)cam_eye; (void)cam_target;
    set_ambient_tint(rs);
    const GLfloat model_ambient[4] = {rs.lighting_ambient.x, rs.lighting_ambient.y, rs.lighting_ambient.z, 1.0f};
    glLightModelfv(GL_LIGHT_MODEL_AMBIENT, model_ambient);

    const GLfloat zero[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    // World-fixed directional lights: glLightfv(GL_POSITION) multiplies the
    // position by the modelview matrix in effect at the call, so pass the
    // WORLD-space direction and let GL apply the current camera view. (Call
    // this after gluLookAt; do NOT pre-rotate, or the view is applied twice.)
    const crumblt::math::Vec3 kd = crumblt::render::key_light_direction();
    const crumblt::math::Vec3 fill_world{0.75f, -0.10f, 0.45f};
    const float fl = fill_world.length();
    const crumblt::math::Vec3 fd = fl > 1e-6f ? fill_world * (1.0f / fl) : fill_world;
    const GLfloat key_pos[4] = {kd.x, kd.y, kd.z, 0.0f};
    const GLfloat fill_pos[4] = {fd.x, fd.y, fd.z, 0.0f};

    const GLfloat key_ambient[4] = {rs.lighting_key_ambient.x, rs.lighting_key_ambient.y, rs.lighting_key_ambient.z, 1.0f};
    const GLfloat key_diffuse[4] = {0.82f, 0.82f, 0.80f, 1.0f};
    glLightfv(GL_LIGHT0, GL_POSITION, key_pos);
    glLightfv(GL_LIGHT0, GL_AMBIENT, key_ambient);
    glLightfv(GL_LIGHT0, GL_DIFFUSE, key_diffuse);
    glLightfv(GL_LIGHT0, GL_SPECULAR, zero);

    const GLfloat fill_diffuse[4] = {0.22f, 0.24f, 0.28f, 1.0f};
    glLightfv(GL_LIGHT1, GL_POSITION, fill_pos);
    glLightfv(GL_LIGHT1, GL_AMBIENT, zero);
    glLightfv(GL_LIGHT1, GL_DIFFUSE, fill_diffuse);
    glLightfv(GL_LIGHT1, GL_SPECULAR, zero);

    glEnable(GL_LIGHT0);
    glEnable(GL_LIGHT1);
    glEnable(GL_NORMALIZE);
    glColorMaterial(GL_FRONT_AND_BACK, GL_AMBIENT_AND_DIFFUSE);
    glShadeModel(GL_SMOOTH);
}

void apply_rotation(const crumblt::math::Quat& q) {
    float w = std::max(-1.0f, std::min(1.0f, q.w));
    float angle_rad = 2.0f * std::acos(w);
    float s = std::sqrt(std::max(0.0f, 1.0f - w * w));
    if (s > 0.0001f && angle_rad > 0.0001f) {
        glRotatef(angle_rad * (180.0f / 3.1415926535f), q.x / s, q.y / s, q.z / s);
    }
}


} // namespace crumblt::studio_render
