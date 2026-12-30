#include "studio_all.hpp"
#include "crumblt/core/shadow_gl.hpp"
#include "crumblt/core/shader_gl.hpp"
#include "crumblt/core/post_gl.hpp"
#include "crumblt/core/raytrace_gl.hpp"
#include <GL/gl.h>
#include <algorithm>
#include <cmath>
namespace crumblt::studio_render {
struct LitVert { float x, y, z, nx, ny, nz; };
bool lit_push_triangles(const LitVert* verts, size_t count, float r, float g, float b,
                        float metallic = 0.0f, float roughness = 0.7f,
                        float er = 0.0f, float eg = 0.0f, float eb = 0.0f);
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
    // Dynamic AA: shift the projection by -jitter (NDC) so each jittered frame
    // samples a different sub-pixel offset; the post pass accumulates them.
    // Patch clip-space x/y directly (J * P) so the offset is exact pixels
    // rather than being scaled by the projection terms.
    if (crumblt::render::aa_jitter_ndc_x() != 0.0f || crumblt::render::aa_jitter_ndc_y() != 0.0f) {
        GLfloat m[16];
        glGetFloatv(GL_PROJECTION_MATRIX, m);
        crumblt::render::aa_apply_jitter_to_mvp(m);
        glLoadMatrixf(m);
    }
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
}

namespace {
void specular_from_material(float metallic, float roughness, float r = 1.0f, float g = 1.0f, float b = 1.0f);
void fixed_emission(float er, float eg, float eb) {
    const GLfloat em[4] = {er, eg, eb, 1.0f};
    glMaterialfv(GL_FRONT_AND_BACK, GL_EMISSION, em);
}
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

namespace {
crumblt::render::LitProgram g_lit_prog;
bool g_lit_suspend{false};
} // namespace
namespace {
// --- Shader lit helpers (phased migration step 1) ---
// Pushes a primitive's worth of triangles through the lit program in
// WORLD space: u_model = inverse(view) * MODELVIEW, parsed from the
// current GL matrices so callers keep using glTranslate/glRotate/glScale
// exactly as before. Returns false when the program/frame is unavailable
// so callers fall back to the fixed-function immediate-mode draw.
void lit_model_matrix(float out_model[16]) {
    float mv[16]; glGetFloatv(GL_MODELVIEW_MATRIX, mv);
    const auto& fr = lit_current_frame();
    crumblt::render::mat4_multiply(fr.view_inv, mv, out_model);
}
} // namespace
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

void draw_cube(float s, float r, float g, float b, float metallic, float roughness, float er, float eg, float eb) {
    if (metallic < 0.0f) metallic = 0.0f;
    if (roughness < 0.0f) roughness = 0.7f;
    const bool std_light = quality_is_standard();
    if (std_light && lit_frame_valid() && !g_lit_suspend) {
        const float h = s * 0.5f;
        struct F { float n[3]; float v[12]; float mul; };
        const F faces[6] = {
            {{0,0,1},  {-h,-h,h,  h,-h,h,  h,h,h,  -h,h,h}, 1.0f},
            {{0,0,-1}, {-h,-h,-h, -h,h,-h, h,h,-h, h,-h,-h}, 0.7f},
            {{0,1,0},  {-h,h,-h, -h,h,h, h,h,h, h,h,-h}, 1.15f},
            {{0,-1,0}, {-h,-h,-h, h,-h,-h, h,-h,h, -h,-h,h}, 0.5f},
            {{1,0,0},  {h,-h,-h, h,h,-h, h,h,h, h,-h,h}, 0.9f},
            {{-1,0,0}, {-h,-h,-h, -h,-h,h, -h,h,h, -h,h,-h}, 0.8f},
        };
        LitVert verts[36]; int n = 0;
        for (const F& f : faces) {
            const int idx[6] = {0, 1, 2, 0, 2, 3};
            for (int k = 0; k < 6; ++k) {
                const int vi = idx[k];
                const float mm = f.mul;
                verts[n++] = {f.v[vi*3], f.v[vi*3+1], f.v[vi*3+2], f.n[0], f.n[1], f.n[2]};
                (void)mm;
            }
            (void)f.mul;
        }
        if (lit_push_triangles(verts, n, r, g, b, metallic, roughness, er, eg, eb)) return;
    }
    if (std_light) { glEnable(GL_LIGHTING); glEnable(GL_COLOR_MATERIAL); specular_from_material(metallic, roughness, r, g, b); fixed_emission(er, eg, eb); }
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
    if (std_light) { fixed_emission(0.0f, 0.0f, 0.0f); glDisable(GL_COLOR_MATERIAL); glDisable(GL_LIGHTING); }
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
void draw_capsule(float radius, float height, float r, float g, float b, float metallic, float roughness, float er, float eg, float eb) {
    if (metallic < 0.0f) metallic = 0.0f;
    if (roughness < 0.0f) roughness = 0.75f;
    const bool std_light = quality_is_standard();
    if (std_light && lit_frame_valid() && !g_lit_suspend) {
        const float half_h = std::max(0.0f, height * 0.5f - radius);
        const int segments = 16;
        LitVert verts[256]; int n = 0;
        auto push = [&](float x, float y, float z, float nx, float ny, float nz) { if (n < 256) verts[n++] = {x, y, z, nx, ny, nz}; };
        for (int i = 0; i < segments; ++i) {
            const float t0 = static_cast<float>(i) * 2.0f * 3.14159265f / segments;
            const float t1 = static_cast<float>(i + 1) * 2.0f * 3.14159265f / segments;
            const float c0 = std::cos(t0), s0 = std::sin(t0), c1 = std::cos(t1), s1 = std::sin(t1);
            push(c0*radius, half_h, s0*radius, c0, 0, s0);
            push(c1*radius, half_h, s1*radius, c1, 0, s1);
            push(c1*radius, -half_h, s1*radius, c1, 0, s1);
            push(c0*radius, half_h, s0*radius, c0, 0, s0);
            push(c1*radius, -half_h, s1*radius, c1, 0, s1);
            push(c0*radius, -half_h, s0*radius, c0, 0, s0);
            push(0, half_h + radius, 0, 0, 1, 0);
            push(c1*radius, half_h, s1*radius, 0, 1, 0);
            push(c0*radius, half_h, s0*radius, 0, 1, 0);
            push(0, -half_h - radius, 0, 0, -1, 0);
            push(c0*radius, -half_h, s0*radius, 0, -1, 0);
            push(c1*radius, -half_h, s1*radius, 0, -1, 0);
        }
        if (lit_push_triangles(verts, n, r, g, b, metallic, roughness, er, eg, eb)) return;
    }
    if (std_light) { glEnable(GL_LIGHTING); glEnable(GL_COLOR_MATERIAL); specular_from_material(metallic, roughness, r, g, b); fixed_emission(er, eg, eb); }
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
    if (std_light) { fixed_emission(0.0f, 0.0f, 0.0f); glDisable(GL_COLOR_MATERIAL); glDisable(GL_LIGHTING); }
}

void draw_orb(float radius, float r, float g, float b, float metallic, float roughness, float er, float eg, float eb) {
    if (metallic < 0.0f) metallic = 0.0f;
    if (roughness < 0.0f) roughness = 0.45f;
    const bool std_light = quality_is_standard();
    if (std_light && lit_frame_valid() && !g_lit_suspend) {
        const int slices = 12, stacks = 8;
        LitVert verts[12 * 8 * 6]; int n = 0;
        auto pv = [&](int i, int j, float& x, float& y, float& z, float& nx, float& ny, float& nz) {
            const float lat = 3.14159265f * (-0.5f + static_cast<float>(i) / stacks);
            const float zc = std::sin(lat), zr = std::cos(lat);
            const float lng = 2.0f * 3.14159265f * static_cast<float>(j) / slices;
            const float cx = std::cos(lng), cy = std::sin(lng);
            x = radius * cx * zr; y = radius * cy * zr; z = radius * zc;
            nx = cx * zr; ny = cy * zr; nz = zc;
        };
        for (int i = 0; i < stacks; ++i) for (int j = 0; j < slices; ++j) {
            float x0,y0,z0,nx0,ny0,nz0,x1,y1,z1,nx1,ny1,nz1,x2,y2,z2,nx2,ny2,nz2,x3,y3,z3,nx3,ny3,nz3;
            pv(i, j, x0,y0,z0,nx0,ny0,nz0); pv(i, j+1, x1,y1,z1,nx1,ny1,nz1);
            pv(i+1, j+1, x2,y2,z2,nx2,ny2,nz2); pv(i+1, j, x3,y3,z3,nx3,ny3,nz3);
            verts[n++] = {x0,y0,z0,nx0,ny0,nz0}; verts[n++] = {x1,y1,z1,nx1,ny1,nz1}; verts[n++] = {x2,y2,z2,nx2,ny2,nz2};
            verts[n++] = {x0,y0,z0,nx0,ny0,nz0}; verts[n++] = {x2,y2,z2,nx2,ny2,nz2}; verts[n++] = {x3,y3,z3,nx3,ny3,nz3};
        }
        if (lit_push_triangles(verts, n, r, g, b, metallic, roughness, er, eg, eb)) return;
    }
    if (std_light) { glEnable(GL_LIGHTING); glEnable(GL_COLOR_MATERIAL); specular_from_material(metallic, roughness, r, g, b); fixed_emission(er, eg, eb); }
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
    if (std_light) { fixed_emission(0.0f, 0.0f, 0.0f); glDisable(GL_COLOR_MATERIAL); glDisable(GL_LIGHTING); }
}

void draw_pyramid(float size, float r, float g, float b, float metallic, float roughness, float er, float eg, float eb) {
    if (metallic < 0.0f) metallic = 0.0f;
    if (roughness < 0.0f) roughness = 0.75f;
    const bool std_light = quality_is_standard();
    if (std_light && lit_frame_valid() && !g_lit_suspend) {
        const float h = size * 0.5f;
        const float top_y = size * 0.7f;
        auto fn = [](float az, float n[3]) { const float s = std::sin(az), c = std::cos(az); const float il = 1.0f / std::sqrt(1.0f + 1.96f); n[0] = s * 1.4f * il; n[1] = 1.4f * il; n[2] = c * 1.4f * il; };
        float n0[3], n1[3], n2[3], n3[3]; fn(0.0f, n0); fn(1.5707963f, n1); fn(3.14159265f, n2); fn(-1.5707963f, n3);
        const LitVert verts[12] = {
            {0, top_y, 0, n0[0], n0[1], n0[2]}, {-h, -h, h, n0[0], n0[1], n0[2]}, {h, -h, h, n0[0], n0[1], n0[2]},
            {0, top_y, 0, n1[0], n1[1], n1[2]}, {h, -h, h, n1[0], n1[1], n1[2]}, {h, -h, -h, n1[0], n1[1], n1[2]},
            {0, top_y, 0, n2[0], n2[1], n2[2]}, {h, -h, -h, n2[0], n2[1], n2[2]}, {-h, -h, -h, n2[0], n2[1], n2[2]},
            {0, top_y, 0, n3[0], n3[1], n3[2]}, {-h, -h, -h, n3[0], n3[1], n3[2]}, {-h, -h, h, n3[0], n3[1], n3[2]},
        };
        if (lit_push_triangles(verts, 12, r, g, b, metallic, roughness, er, eg, eb)) return;
    }
    if (std_light) { glEnable(GL_LIGHTING); glEnable(GL_COLOR_MATERIAL); specular_from_material(metallic, roughness, r, g, b); fixed_emission(er, eg, eb); }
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
    if (std_light) { fixed_emission(0.0f, 0.0f, 0.0f); glDisable(GL_COLOR_MATERIAL); glDisable(GL_LIGHTING); }
}

// Fixed-function lights for imported glTF/GLB meshes. Positions are given
// in eye space while modelview is identity, so the lighting keeps visible
// faces readable while the camera looks around.
namespace {
crumblt::render::QualityTier g_quality_tier{crumblt::render::QualityTier::Standard};
void specular_from_material(float metallic, float roughness, float r, float g, float b) {
    // PBR metallic workflow approximation for the fixed-function fallback:
    // F0 = mix(0.04, baseColor, metallic), roughness drives Blinn-Phong
    // shininess. Lights carry non-zero specular so this is visible.
    roughness = std::max(0.03f, std::min(1.0f, roughness));
    metallic = std::max(0.0f, std::min(1.0f, metallic));
    const float f0[3] = {
        0.04f * (1.0f - metallic) + r * metallic,
        0.04f * (1.0f - metallic) + g * metallic,
        0.04f * (1.0f - metallic) + b * metallic,
    };
    const float atten = 1.0f - roughness * 0.65f;
    const GLfloat spec[4] = {f0[0] * atten, f0[1] * atten, f0[2] * atten, 1.0f};
    glMaterialfv(GL_FRONT_AND_BACK, GL_SPECULAR, spec);
    const float shin = 2.0f + 126.0f * (1.0f - roughness) * (1.0f - roughness);
    glMaterialf(GL_FRONT_AND_BACK, GL_SHININESS, shin);
}
} // namespace
void apply_sun_state(const crumblt::ecs::WorldSnapshot* snap) {
    crumblt::render::reset_sun_state();
    if (!snap) return;
    for (const auto& e : snap->entities) {
        if (!e.has_sun) continue;
        // Atmosphere Sun effects are non-physical (no Transform) and carry
        // their direction directly. Legacy rooms with a Transform keep using
        // its position (target is room origin) so they render unchanged.
        const crumblt::math::Vec3 dir = e.has_transform ? e.transform.position : e.sun.direction;
        crumblt::render::set_sun_state(dir, e.sun.intensity, e.sun.color.x, e.sun.color.y, e.sun.color.z, e.sun.cast_shadows);
        break;
    }
}
namespace {
PostState g_post_state;
struct LocalLightState {
    int count{0};
    float pos[crumblt::render::kMaxLocalLights][3]{};
    float dir[crumblt::render::kMaxLocalLights][3]{};
    float color[crumblt::render::kMaxLocalLights][3]{};
    float params[crumblt::render::kMaxLocalLights][3]{};
};
LocalLightState g_local_lights;
} // namespace
void apply_post_state(const PostState& st) { g_post_state = st; }
void apply_light_state(const crumblt::ecs::WorldSnapshot* snap) {
    g_local_lights = LocalLightState{};
    if (!snap) return;
    for (const auto& e : snap->entities) {
        if (!e.has_light || !e.light.enabled || !e.has_transform) continue;
        if (g_local_lights.count >= crumblt::render::kMaxLocalLights) break;
        const int i = g_local_lights.count++;
        const crumblt::math::Vec3 p = e.transform.position;
        crumblt::math::Vec3 d = crumblt::math::quat_rotate(e.transform.rotation, crumblt::math::Vec3{0.0f, 0.0f, -1.0f});
        const float dl = d.length();
        if (dl > 1e-5f) d = d * (1.0f / dl); else d = crumblt::math::Vec3{0.0f, 0.0f, -1.0f};
        g_local_lights.pos[i][0] = p.x; g_local_lights.pos[i][1] = p.y; g_local_lights.pos[i][2] = p.z;
        g_local_lights.dir[i][0] = d.x; g_local_lights.dir[i][1] = d.y; g_local_lights.dir[i][2] = d.z;
        const float inten = std::max(0.0f, e.light.intensity);
        g_local_lights.color[i][0] = std::max(0.0f, e.light.color.x) * inten;
        g_local_lights.color[i][1] = std::max(0.0f, e.light.color.y) * inten;
        g_local_lights.color[i][2] = std::max(0.0f, e.light.color.z) * inten;
        const float range = std::max(0.1f, e.light.range);
        const float cone = std::max(1.0f, std::min(180.0f, e.light.cone_angle));
        float cos_outer = -1.001f, cos_inner = -1.0f;
        if (cone < 179.5f) {
            const float half_rad = cone * 0.5f * 0.0174532925f;
            cos_outer = std::cos(half_rad);
            cos_inner = std::cos(std::max(0.0f, half_rad * 0.8f));
        }
        g_local_lights.params[i][0] = range;
        g_local_lights.params[i][1] = cos_outer;
        g_local_lights.params[i][2] = cos_inner;
    }
}
// Atmospheric sun in the sky: a bright disc (plus soft halo) placed far
// along the sun direction from the camera, drawn with depth testing off
// before the scene so geometry occludes it naturally. Billboarded to
// face the camera. Direction/colour/intensity come from the resolved
// sun state (SunField entity or default), so moving the Sun in Studio
// moves the sky disc.
bool draw_sun_disc(const crumblt::math::Vec3& cam_pos) {
    const crumblt::math::Vec3 dir = crumblt::render::key_light_direction();
    if (crumblt::render::g_sun_intensity <= 0.001f) return false;
    const float inten = crumblt::render::g_sun_intensity;
    const float cr = std::min(1.0f, crumblt::render::g_sun_color_r * inten);
    const float cg = std::min(1.0f, crumblt::render::g_sun_color_g * inten);
    const float cb = std::min(1.0f, crumblt::render::g_sun_color_b * inten);
    const crumblt::math::Vec3 center = cam_pos + dir * 450.0f;
    crumblt::math::Vec3 right = crumblt::render::vec_cross(dir, crumblt::math::Vec3{0.0f, 1.0f, 0.0f});
    if (right.length() < 1e-4f) right = crumblt::math::Vec3{1.0f, 0.0f, 0.0f};
    right = right * (1.0f / right.length());
    const crumblt::math::Vec3 up2 = crumblt::render::vec_cross(right, dir);
    auto circle = [&](float radius, float a) {
        glColor4f(cr, cg, cb, a);
        glBegin(GL_TRIANGLE_FAN);
        glVertex3f(center.x, center.y, center.z);
        const int kSegs = 28;
        for (int i = 0; i <= kSegs; ++i) {
            const float t = static_cast<float>(i) / static_cast<float>(kSegs) * 6.2831853f;
            const float ct = std::cos(t), st = std::sin(t);
            glVertex3f(center.x + (right.x * ct + up2.x * st) * radius,
                       center.y + (right.y * ct + up2.y * st) * radius,
                       center.z + (right.z * ct + up2.z * st) * radius);
        }
        glEnd();
    };
    glPushAttrib(GL_ENABLE_BIT | GL_CURRENT_BIT);
    glDisable(GL_LIGHTING);
    glDisable(GL_DEPTH_TEST);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glDepthMask(GL_FALSE);
    circle(34.0f, 0.20f);
    circle(16.0f, 0.95f);
    glDepthMask(GL_TRUE);
    glPopAttrib();
    return true;
}
// Screen-space post pass: applies every active PostEffect (fog via
// linearized depth, colour grade, grayscale, vignette, invert) over the
// finished viewport through one fullscreen shader - all tiers, all
// geometry. Call after the scene (and outlines), before UI.
bool draw_post_process(int vp_x, int vp_y, int vp_w, int vp_h, float aspect) {
    static crumblt::render::ScreenPostRenderer renderer;
    crumblt::render::ScreenPostParams p;
    p.has_vignette = g_post_state.has_vignette; p.vignette = g_post_state.vignette;
    p.has_grade = g_post_state.has_grade; p.grade = g_post_state.grade;
    p.grade_r = g_post_state.grade_r; p.grade_g = g_post_state.grade_g; p.grade_b = g_post_state.grade_b;
    p.has_gray = g_post_state.has_gray; p.gray = g_post_state.gray;
    p.has_invert = g_post_state.has_invert; p.invert = g_post_state.invert;
    p.has_fog = g_post_state.has_fog; p.fog_density = g_post_state.fog_density;
    p.fog_r = g_post_state.fog_r; p.fog_g = g_post_state.fog_g; p.fog_b = g_post_state.fog_b;
    return renderer.draw(p, vp_x, vp_y, vp_w, vp_h, aspect);
}

const crumblt::assets::ModelData* (*g_rt_resolve_model)(const std::string&, void*) = nullptr;
void* g_rt_resolve_user = nullptr;
void set_raytrace_model_resolver(const crumblt::assets::ModelData* (*fn)(const std::string&, void*), void* user) {
    g_rt_resolve_model = fn;
    g_rt_resolve_user = user;
}
bool draw_raytraced_scene(const crumblt::ecs::WorldSnapshot& snap,
                          const crumblt::math::Vec3& cam_eye, const crumblt::math::Vec3& cam_target,
                          int vp_x, int vp_y, int vp_w, int vp_h, float aspect,
                          uint32_t local_avatar_id, bool hide_local_avatar) {
    crumblt::render::RayTraceCamera cam;
    cam.pos = cam_eye;
    cam.target = cam_target;
    cam.vp_x = vp_x; cam.vp_y = vp_y; cam.vp_w = vp_w; cam.vp_h = vp_h;
    cam.aspect = aspect;
    crumblt::render::RayTraceOptions opts;
    opts.local_avatar_id = local_avatar_id;
    opts.hide_local_avatar = hide_local_avatar;
    opts.bare_as_cube = true;
    opts.resolve_model = g_rt_resolve_model;
    opts.resolve_model_user = g_rt_resolve_user;
    return crumblt::render::render_raytraced_scene(snap, cam, opts);
}
const PostState& current_post_state() { return g_post_state; }
PostState resolve_post_state(const crumblt::ecs::WorldSnapshot* snap) {
    PostState st;
    if (!snap) return st;
    const crumblt::ecs::RoomSettings& rs = snap->room_settings;
    st.has_fog = rs.fog_density > 0.0f; st.fog_density = rs.fog_density;
    st.fog_r = rs.fog_color.x; st.fog_g = rs.fog_color.y; st.fog_b = rs.fog_color.z;
    st.has_vignette = rs.vignette_strength > 0.0f; st.vignette = rs.vignette_strength;
    int best_prio = -2000000000;
    for (const auto& e : snap->entities) {
        if (!e.has_post || !e.post.enabled) continue;
        if (e.post.priority < best_prio) continue;
        const std::string& k = e.post.kind;
        if (k == "vignette") { st.has_vignette = true; st.vignette = e.post.strength; best_prio = e.post.priority; }
        else if (k == "colorgrade") { st.has_grade = true; st.grade = e.post.strength; st.grade_r = e.post.color.x; st.grade_g = e.post.color.y; st.grade_b = e.post.color.z; best_prio = e.post.priority; }
        else if (k == "grayscale") { st.has_gray = true; st.gray = e.post.strength; best_prio = e.post.priority; }
        else if (k == "invert") { st.has_invert = true; st.invert = e.post.strength; best_prio = e.post.priority; }
        else if (k == "fog") { st.has_fog = true; st.fog_density = e.post.strength; st.fog_r = e.post.color.x; st.fog_g = e.post.color.y; st.fog_b = e.post.color.z; best_prio = e.post.priority; }
    }
    return st;
}
bool shadow_begin_depth_pass(const crumblt::math::Vec3& target_center, const crumblt::math::Vec3& cam_eye) {
    if (!quality_is_standard()) return false;
    const float dist = (cam_eye - target_center).length();
    if (!crumblt::render::g_sun_cast_shadows) return false;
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
unsigned int shadow_depth_texture() { return g_shadow_map.ok ? g_shadow_map.depth_tex : 0; }
namespace {
crumblt::render::LitFrame g_lit_frame;
bool g_lit_active = false;
unsigned int g_lit_shadow_tex = 0;
unsigned int lit_unit();
void lit_set_frame_uniforms() {
    if (!g_lit_prog.ok || !g_lit_active) return;
    g_lit_prog.set_m4(g_lit_prog.u_light_mvp, g_lit_frame.light_mvp);
    g_lit_prog.set_3(g_lit_prog.u_light_dir, g_lit_frame.key_dir[0], g_lit_frame.key_dir[1], g_lit_frame.key_dir[2]);
    g_lit_prog.set_3(g_lit_prog.u_light_amb, g_lit_frame.base_ambient[0], g_lit_frame.base_ambient[1], g_lit_frame.base_ambient[2]);
    g_lit_prog.set_3(g_lit_prog.u_fill_dir, g_lit_frame.fill_dir[0], g_lit_frame.fill_dir[1], g_lit_frame.fill_dir[2]);
    g_lit_prog.set_3(g_lit_prog.u_fill_color, g_lit_frame.fill_color[0], g_lit_frame.fill_color[1], g_lit_frame.fill_color[2]);
    g_lit_prog.set_1i(g_lit_prog.u_local_count, g_lit_frame.local_count);
    if (g_lit_frame.local_count > 0) {
        g_lit_prog.set_3v(g_lit_prog.u_local_pos, g_lit_frame.local_count, &g_lit_frame.local_pos[0][0]);
        g_lit_prog.set_3v(g_lit_prog.u_local_dir, g_lit_frame.local_count, &g_lit_frame.local_dir[0][0]);
        g_lit_prog.set_3v(g_lit_prog.u_local_color, g_lit_frame.local_count, &g_lit_frame.local_color[0][0]);
        g_lit_prog.set_3v(g_lit_prog.u_local_params, g_lit_frame.local_count, &g_lit_frame.local_params[0][0]);
    }
    g_lit_prog.set_1f(g_lit_prog.u_texel, g_lit_frame.shadow_texel);
    g_lit_prog.set_1f(g_lit_prog.u_use, g_lit_frame.use_shadow ? 1.0f : 0.0f);
    g_lit_prog.set_1i(g_lit_prog.u_shadow, static_cast<int>(lit_unit()));
    g_lit_prog.set_3(g_lit_prog.u_key_color,
        crumblt::render::g_sun_color_r * crumblt::render::g_sun_intensity,
        crumblt::render::g_sun_color_g * crumblt::render::g_sun_intensity,
        crumblt::render::g_sun_color_b * crumblt::render::g_sun_intensity);
    g_lit_prog.set_3(g_lit_prog.u_cam, g_lit_frame.cam_pos[0], g_lit_frame.cam_pos[1], g_lit_frame.cam_pos[2]);
    g_lit_prog.set_1f(g_lit_prog.u_fogd, g_lit_frame.fog_density);
    g_lit_prog.set_3(g_lit_prog.u_fogc, g_lit_frame.fog_color[0], g_lit_frame.fog_color[1], g_lit_frame.fog_color[2]);
    g_lit_prog.set_1f(g_lit_prog.u_gray, g_lit_frame.gray);
    g_lit_prog.set_1f(g_lit_prog.u_inv, g_lit_frame.invert);
    g_lit_prog.set_1f(g_lit_prog.u_grade, g_lit_frame.grade);
    g_lit_prog.set_3(g_lit_prog.u_gtint, g_lit_frame.grade_tint[0], g_lit_frame.grade_tint[1], g_lit_frame.grade_tint[2]);
    g_lit_prog.set_1f(g_lit_prog.u_vig, g_lit_frame.vignette);
    { GLint vp[4] = {0,0,1,1}; glGetIntegerv(GL_VIEWPORT, vp); g_lit_prog.set_2f(g_lit_prog.u_vport, static_cast<float>(vp[2] > 0 ? vp[2] : 1), static_cast<float>(vp[3] > 0 ? vp[3] : 1)); }
}
unsigned int lit_unit() {
    GLint units = 0; glGetIntegerv(GL_MAX_TEXTURE_UNITS, &units);
    return units >= 2 ? static_cast<unsigned int>(units - 1) : 1;
}
} // namespace
bool lit_program_ready() { return g_lit_prog.ensure(); }
bool lit_frame_valid() { return g_lit_frame.valid && g_lit_prog.ok; }
// Temporarily drop lit routing (unlit sun disc, outlines): draws fall back to fixed-function until cleared.
void lit_suspend(bool on) { g_lit_suspend = on; }
const crumblt::render::LitFrame& lit_current_frame() { return g_lit_frame; }
float lit_shadow_texel_size() { return g_lit_frame.shadow_texel; }
void lit_begin_frame(const crumblt::render::LitFrame& frame, unsigned int shadow_depth_tex) {
    g_lit_frame = frame;
    g_lit_shadow_tex = shadow_depth_tex;
    if (!g_lit_prog.ensure()) { g_lit_active = false; g_lit_frame.valid = false; return; }
    g_lit_active = true;
    // NOTE: the program is bound per-draw inside lit_push_triangles, not
    // here: models/textures/grid drawn between primitives stay on the
    // fixed-function path (incl. the texgen shadow receiver on unit 1),
    // so lit_begin must not glUseProgram or disable fixed lighting.
    // Compare mode is toggled per-draw by lit_push_triangles (OFF for
    // raw-depth PCF sampling, restored to hardware compare afterwards),
    // so fixed-function receivers/models between primitives are unaffected.
    (void)g_lit_shadow_tex;
}
crumblt::render::LitFrame lit_make_frame(const crumblt::math::Vec3& cam_eye, const crumblt::math::Vec3& cam_target, float aspect, const crumblt::ecs::RoomSettings& rs, bool use_shadow) {
    crumblt::render::LitFrame frame;
    const float ambient[3] = {rs.lighting_ambient.x + rs.lighting_key_ambient.x,
                              rs.lighting_ambient.y + rs.lighting_key_ambient.y,
                              rs.lighting_ambient.z + rs.lighting_key_ambient.z};
    const float fill_rgb[3] = {0.22f, 0.24f, 0.28f};
    const float map_size = g_shadow_map.size > 0 ? static_cast<float>(g_shadow_map.size) : crumblt::render::kShadowMapSize;
    crumblt::render::build_lit_frame(cam_eye, cam_target, aspect, 60.0f, 0.1f, 1000.0f,
                                     crumblt::render::key_light_direction(),
                                     crumblt::math::Vec3{0.75f, -0.10f, 0.45f},
                                     ambient, fill_rgb, use_shadow, map_size, frame);
    frame.cam_pos[0] = cam_eye.x; frame.cam_pos[1] = cam_eye.y; frame.cam_pos[2] = cam_eye.z;
    crumblt::render::aa_apply_jitter_to_mvp(frame.mvp);
    frame.local_count = g_local_lights.count;
    for (int i = 0; i < g_local_lights.count; ++i) {
        for (int k = 0; k < 3; ++k) {
            frame.local_pos[i][k] = g_local_lights.pos[i][k];
            frame.local_dir[i][k] = g_local_lights.dir[i][k];
            frame.local_color[i][k] = g_local_lights.color[i][k];
            frame.local_params[i][k] = g_local_lights.params[i][k];
        }
    }
    // Post effects are applied as a screen-space pass after the scene
    // (draw_post_process); keep the lit shader post inputs at zero so they
    // are not applied twice to lit primitives.
    return frame;
}
bool lit_begin_frame_with(unsigned int shadow_depth_tex, const crumblt::math::Vec3& cam_eye, const crumblt::math::Vec3& cam_target, float aspect, const crumblt::ecs::RoomSettings& rs, bool use_shadow) {
    lit_begin_frame(lit_make_frame(cam_eye, cam_target, aspect, rs, use_shadow), shadow_depth_tex);
    return lit_frame_valid();
}
void lit_end_frame() {
    if (!g_lit_active) return;
    g_lit_prog.unbind();
    crumblt::render::shadow_active_texture(GL_TEXTURE0 + lit_unit());
    glDisable(GL_TEXTURE_2D);
    glBindTexture(GL_TEXTURE_2D, 0);
    crumblt::render::shadow_active_texture(GL_TEXTURE0);
    g_lit_active = false;
    g_lit_frame.valid = false;
}

namespace {
unsigned int png_crc32(const unsigned char* data, std::size_t len) {
    unsigned int crc = 0xFFFFFFFFu;
    for (std::size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int k = 0; k < 8; ++k) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    crc ^= 0xFFFFFFFFu;
    return crc;
}
void png_put_u32(std::vector<unsigned char>& out, unsigned int v) {
    out.push_back(static_cast<unsigned char>((v >> 24) & 0xFF));
    out.push_back(static_cast<unsigned char>((v >> 16) & 0xFF));
    out.push_back(static_cast<unsigned char>((v >> 8) & 0xFF));
    out.push_back(static_cast<unsigned char>(v & 0xFF));
}
void png_put_chunk(std::vector<unsigned char>& out, const char type[4], const unsigned char* data, std::size_t len) {
    png_put_u32(out, static_cast<unsigned int>(len));
    const std::size_t crc_start = out.size();
    out.insert(out.end(), type, type + 4);
    if (data && len) out.insert(out.end(), data, data + len);
    png_put_u32(out, png_crc32(&out[crc_start], out.size() - crc_start));
}
} // namespace

bool write_rgb_png(const std::string& path, const std::vector<unsigned char>& rgb_top_down, int width, int height) {
    if (width <= 0 || height <= 0) return false;
    const std::size_t stride = static_cast<std::size_t>(width) * 3;
    if (rgb_top_down.size() < stride * static_cast<std::size_t>(height)) return false;
    std::vector<unsigned char> raw;
    raw.reserve(stride * static_cast<std::size_t>(height) + static_cast<std::size_t>(height));
    for (int y = 0; y < height; ++y) {
        raw.push_back(0);
        const unsigned char* row = &rgb_top_down[static_cast<std::size_t>(y) * stride];
        raw.insert(raw.end(), row, row + stride);
    }
    std::vector<unsigned char> zlib;
    zlib.push_back(0x78); zlib.push_back(0x01);
    std::size_t off = 0;
    do {
        const std::size_t chunk = std::min<std::size_t>(raw.size() - off, 65535);
        const bool last = (off + chunk >= raw.size());
        zlib.push_back(last ? 1 : 0);
        const unsigned int len = static_cast<unsigned int>(chunk);
        const unsigned int nlen = ~len & 0xFFFFu;
        zlib.push_back(static_cast<unsigned char>(len & 0xFF));
        zlib.push_back(static_cast<unsigned char>((len >> 8) & 0xFF));
        zlib.push_back(static_cast<unsigned char>(nlen & 0xFF));
        zlib.push_back(static_cast<unsigned char>((nlen >> 8) & 0xFF));
        if (chunk) zlib.insert(zlib.end(), raw.begin() + static_cast<long>(off), raw.begin() + static_cast<long>(off + chunk));
        off += chunk;
    } while (off < raw.size());
    unsigned int adler = 1;
    {
        unsigned int a = 1, b = 0;
        for (unsigned char byte : raw) { a = (a + byte) % 65521u; b = (b + a) % 65521u; }
        adler = (b << 16) | a;
    }
    png_put_u32(zlib, adler);
    std::vector<unsigned char> png = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
    unsigned char ihdr[13] = {0,0,0,0, 0,0,0,0, 8, 2, 0, 0, 0};
    ihdr[0] = static_cast<unsigned char>((static_cast<unsigned int>(width) >> 24) & 0xFF);
    ihdr[1] = static_cast<unsigned char>((static_cast<unsigned int>(width) >> 16) & 0xFF);
    ihdr[2] = static_cast<unsigned char>((static_cast<unsigned int>(width) >> 8) & 0xFF);
    ihdr[3] = static_cast<unsigned char>(static_cast<unsigned int>(width) & 0xFF);
    ihdr[4] = static_cast<unsigned char>((static_cast<unsigned int>(height) >> 24) & 0xFF);
    ihdr[5] = static_cast<unsigned char>((static_cast<unsigned int>(height) >> 16) & 0xFF);
    ihdr[6] = static_cast<unsigned char>((static_cast<unsigned int>(height) >> 8) & 0xFF);
    ihdr[7] = static_cast<unsigned char>(height & 0xFF);
    png_put_chunk(png, "IHDR", ihdr, 13);
    png_put_chunk(png, "IDAT", zlib.data(), zlib.size());
    png_put_chunk(png, "IEND", nullptr, 0);
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    const std::size_t wrote = std::fwrite(png.data(), 1, png.size(), f);
    std::fclose(f);
    return wrote == png.size();
}
bool is_shadow_caster_entity() { return quality_is_standard(); }
void set_quality_tier(crumblt::render::QualityTier tier) { g_quality_tier = tier; }
crumblt::render::QualityTier quality_tier() { return g_quality_tier; }
bool quality_is_standard() { return g_quality_tier == crumblt::render::QualityTier::Standard; }
void draw_ground_slab(float size, float r, float g, float b) {
    if (quality_is_standard() && lit_frame_valid()) {
        const float h = size * 0.5f;
        const LitVert verts[6] = {
            {-h, 0.0f, -h, 0.0f, 1.0f, 0.0f}, {h, 0.0f, -h, 0.0f, 1.0f, 0.0f}, {h, 0.0f, h, 0.0f, 1.0f, 0.0f},
            {-h, 0.0f, -h, 0.0f, 1.0f, 0.0f}, {h, 0.0f, h, 0.0f, 1.0f, 0.0f}, {-h, 0.0f, h, 0.0f, 1.0f, 0.0f},
        };
        if (lit_push_triangles(verts, 6, r, g, b, 0.0f, 0.55f, 0.0f, 0.0f, 0.0f)) return;
    }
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
    const GLfloat key_diffuse[4] = {crumblt::render::g_sun_color_r * crumblt::render::g_sun_intensity,
                              crumblt::render::g_sun_color_g * crumblt::render::g_sun_intensity,
                              crumblt::render::g_sun_color_b * crumblt::render::g_sun_intensity, 1.0f};
    glLightfv(GL_LIGHT0, GL_POSITION, key_pos);
    glLightfv(GL_LIGHT0, GL_AMBIENT, key_ambient);
    glLightfv(GL_LIGHT0, GL_DIFFUSE, key_diffuse);
    glLightfv(GL_LIGHT0, GL_SPECULAR, key_diffuse);

    const GLfloat fill_diffuse[4] = {0.22f, 0.24f, 0.28f, 1.0f};
    glLightfv(GL_LIGHT1, GL_POSITION, fill_pos);
    glLightfv(GL_LIGHT1, GL_AMBIENT, zero);
    glLightfv(GL_LIGHT1, GL_DIFFUSE, fill_diffuse);
    glLightfv(GL_LIGHT1, GL_SPECULAR, fill_diffuse);

    glEnable(GL_LIGHT0);
    glEnable(GL_LIGHT1);
    // Local Light entities: fixed-function fallback uses GL_LIGHT2..7 (6 max).
    for (int i = 0; i < 6; ++i) {
        const GLenum lid = static_cast<GLenum>(GL_LIGHT2 + i);
        if (i >= g_local_lights.count) { glDisable(lid); continue; }
        const GLfloat lpos[4] = {g_local_lights.pos[i][0], g_local_lights.pos[i][1], g_local_lights.pos[i][2], 1.0f};
        const GLfloat ldiff[4] = {g_local_lights.color[i][0], g_local_lights.color[i][1], g_local_lights.color[i][2], 1.0f};
        const float range = std::max(0.1f, g_local_lights.params[i][0]);
        const float cos_outer = g_local_lights.params[i][1];
        glLightfv(lid, GL_POSITION, lpos);
        glLightfv(lid, GL_AMBIENT, zero);
        glLightfv(lid, GL_DIFFUSE, ldiff);
        glLightfv(lid, GL_SPECULAR, ldiff);
        glLightf(lid, GL_CONSTANT_ATTENUATION, 1.0f);
        glLightf(lid, GL_LINEAR_ATTENUATION, 0.0f);
        glLightf(lid, GL_QUADRATIC_ATTENUATION, 1.0f / (range * range));
        if (cos_outer <= -1.0f) {
            glLightf(lid, GL_SPOT_CUTOFF, 180.0f);
            glLightf(lid, GL_SPOT_EXPONENT, 0.0f);
        } else {
            const float half_deg = std::acos(std::max(-1.0f, std::min(1.0f, cos_outer))) * 57.2957795f;
            const GLfloat sdir[3] = {g_local_lights.dir[i][0], g_local_lights.dir[i][1], g_local_lights.dir[i][2]};
            glLightfv(lid, GL_SPOT_DIRECTION, sdir);
            glLightf(lid, GL_SPOT_CUTOFF, std::max(1.0f, std::min(90.0f, half_deg)));
            glLightf(lid, GL_SPOT_EXPONENT, 6.0f);
        }
        glEnable(lid);
    }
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


bool lit_push_triangles(const LitVert* verts, size_t count, float r, float g, float b,
                        float metallic, float roughness, float er, float eg, float eb) {
    if (!g_lit_active || !g_lit_frame.valid || !g_lit_prog.ok) return false;
    g_lit_prog.bind();
    lit_set_frame_uniforms();
    float model[16]; lit_model_matrix(model);
    g_lit_prog.set_m4(g_lit_prog.u_model, model);
    g_lit_prog.set_m4(g_lit_prog.u_mvp, g_lit_frame.mvp);
    g_lit_prog.set_3(g_lit_prog.u_base, r, g, b);
    g_lit_prog.set_1f(g_lit_prog.u_metallic, metallic);
    g_lit_prog.set_1f(g_lit_prog.u_roughness, roughness);
    g_lit_prog.set_3(g_lit_prog.u_emissive, er, eg, eb);
    if (g_lit_shadow_tex != 0) {
        crumblt::render::shadow_active_texture(GL_TEXTURE0 + lit_unit());
        glEnable(GL_TEXTURE_2D);
        glBindTexture(GL_TEXTURE_2D, g_lit_shadow_tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE, 0);
        glTexParameteri(GL_TEXTURE_2D, 0x884B /*GL_DEPTH_TEXTURE_MODE*/, 0x1909 /*GL_LUMINANCE*/);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_BORDER);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_BORDER);
        { const GLfloat border[4] = {1.0f, 1.0f, 1.0f, 1.0f}; glTexParameterfv(GL_TEXTURE_2D, 0x1004 /*GL_TEXTURE_BORDER_COLOR*/, border); }
        crumblt::render::shadow_active_texture(GL_TEXTURE0);
    }
    g_lit_prog.draw_interleaved(reinterpret_cast<const float*>(verts), static_cast<int>(count),
                               static_cast<int>(sizeof(LitVert)), 0, 12);
    if (g_lit_shadow_tex != 0) {
        crumblt::render::shadow_active_texture(GL_TEXTURE0 + lit_unit());
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE, 0x884E /*GL_COMPARE_R_TO_TEXTURE*/);
        glDisable(GL_TEXTURE_2D);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_FUNC, GL_LEQUAL);
        crumblt::render::shadow_active_texture(GL_TEXTURE0);
    }
    g_lit_prog.unbind();
    return true;
}
} // namespace crumblt::studio_render
