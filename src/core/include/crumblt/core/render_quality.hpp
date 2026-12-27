#pragma once
#include <algorithm>
#include <cmath>
#include <string>
#include "crumblt/core/math.hpp"
namespace crumblt::render {
enum class QualityTier { Primitive = 0, Standard = 1 };
inline const char* quality_tier_name(QualityTier t) { return t == QualityTier::Standard ? "Standard" : "Primitive"; }
inline bool parse_quality_tier(const std::string& text, QualityTier& out) {
    std::string s; s.reserve(text.size());
    for (char c : text) s += (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
    if (s == "primitive" || s == "0") { out = QualityTier::Primitive; return true; }
    if (s == "standard" || s == "1") { out = QualityTier::Standard; return true; }
    return false; }
// World-space direction TOWARD the key light.
inline crumblt::math::Vec3 key_light_direction() {
    const crumblt::math::Vec3 d{-0.45f, 0.65f, 1.0f};
    const float len = d.length();
    return len > 1e-6f ? d * (1.0f / len) : crumblt::math::Vec3(0.0f, 1.0f, 0.0f); }
inline crumblt::math::Vec3 vec_cross(const crumblt::math::Vec3& a, const crumblt::math::Vec3& b) {
    return crumblt::math::Vec3(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x);
}
inline crumblt::math::Vec3 vec_neg(const crumblt::math::Vec3& a) { return crumblt::math::Vec3(-a.x, -a.y, -a.z); }
inline void mat4_identity(float m[16]) { for (int i = 0; i < 16; ++i) m[i] = (i % 5 == 0) ? 1.0f : 0.0f; }
inline void mat4_multiply(const float a[16], const float b[16], float out[16]) {
    for (int col = 0; col < 4; ++col) for (int row = 0; row < 4; ++row) {
        float s = 0.0f;
        for (int k = 0; k < 4; ++k) s += a[k * 4 + row] * b[col * 4 + k];
        out[col * 4 + row] = s;
    }
}
inline void mat4_ortho(float l, float r, float b, float t, float n, float f, float m[16]) {
    mat4_identity(m);
    m[0] = 2.0f / (r - l); m[5] = 2.0f / (t - b); m[10] = -2.0f / (f - n);
    m[12] = -(r + l) / (r - l); m[13] = -(t + b) / (t - b); m[14] = -(f + n) / (f - n);
}
// Column-major rigid view matrix for basis (right,up,back) at eye.
inline void mat4_look_at_view(const crumblt::math::Vec3& right, const crumblt::math::Vec3& up,
                              const crumblt::math::Vec3& back, const crumblt::math::Vec3& eye, float m[16]) {
    mat4_identity(m);
    m[0] = right.x; m[1] = up.x; m[2] = back.x;
    m[4] = right.y; m[5] = up.y; m[6] = back.y;
    m[8] = right.z; m[9] = up.z; m[10] = back.z;
    m[12] = -(right.x * eye.x + right.y * eye.y + right.z * eye.z);
    m[13] = -(up.x * eye.x + up.y * eye.y + up.z * eye.z);
    m[14] = -(back.x * eye.x + back.y * eye.y + back.z * eye.z);
}
inline void mat4_inverse_rigid(const float m[16], float out[16]) {
    mat4_identity(out);
    out[0] = m[0]; out[1] = m[4]; out[2] = m[8];
    out[4] = m[1]; out[5] = m[5]; out[6] = m[9];
    out[8] = m[2]; out[9] = m[6]; out[10] = m[10];
    const float tx = m[12], ty = m[13], tz = m[14];
    out[12] = -(out[0] * tx + out[4] * ty + out[8] * tz);
    out[13] = -(out[1] * tx + out[5] * ty + out[9] * tz);
    out[14] = -(out[2] * tx + out[6] * ty + out[10] * tz);
}
struct ShadowBasis { crumblt::math::Vec3 right, up, back, forward; };
inline ShadowBasis shadow_light_basis(const crumblt::math::Vec3& light_dir) {
    ShadowBasis b;
    // light_dir points TOWARD the light; the shadow camera sits at the light
    // and looks down at the scene, so its look direction is -light_dir.
    b.forward = vec_neg(light_dir);
    // Match gluLookAt: s = f x up0, u = s x f (right-handed, back = -f).
    crumblt::math::Vec3 r = vec_cross(b.forward, crumblt::math::Vec3(0.0f, 1.0f, 0.0f));
    if (r.length() < 1e-5f) r = vec_cross(b.forward, crumblt::math::Vec3(1.0f, 0.0f, 0.0f));
    r = r * (1.0f / r.length());
    b.right = r;
    b.up = vec_cross(b.right, b.forward);
    b.back = vec_neg(b.forward);
    return b;
}
inline constexpr float kShadowMapSize = 2048.0f;
// Constant depth bias applied to receiver texgen R (in [0,1] shadow depth
// units, ~3 texels over the 140-unit depth range) to suppress shadow acne.
inline constexpr float kShadowDepthBias = 0.0015f;
inline constexpr float kShadowHalfExtent = 30.0f;
inline crumblt::math::Vec3 build_shadow_light_matrix(const crumblt::math::Vec3& target_center,
                                                      const crumblt::math::Vec3& light_dir,
                                                      float out_bias_ortho_view[16]) {
    const ShadowBasis b = shadow_light_basis(light_dir);
    const float texel = (2.0f * kShadowHalfExtent) / kShadowMapSize;
    crumblt::math::Vec3 center = target_center;
    {
        const float lx = b.right.x * center.x + b.right.y * center.y + b.right.z * center.z;
        const float ly = b.up.x * center.x + b.up.y * center.y + b.up.z * center.z;
        const float sz = texel > 0 ? texel : 1.0f;
        const float slx = std::round(lx / sz) * sz;
        const float sly = std::round(ly / sz) * sz;
        center = center + b.right * (slx - lx) + b.up * (sly - ly);
    }
    const crumblt::math::Vec3 eye = center + light_dir * 80.0f;
    float view[16]; mat4_look_at_view(b.right, b.up, b.back, eye, view);
    float ortho[16]; mat4_ortho(-kShadowHalfExtent, kShadowHalfExtent,
                                 -kShadowHalfExtent, kShadowHalfExtent, 20.0f, 160.0f, ortho);
    float bias[16]; mat4_identity(bias);
    bias[0] = 0.5f; bias[5] = 0.5f; bias[10] = 0.5f;
    bias[12] = 0.5f; bias[13] = 0.5f; bias[14] = 0.5f;
    float tmp[16]; mat4_multiply(ortho, view, tmp);
    mat4_multiply(bias, tmp, out_bias_ortho_view);
    return eye;
}
inline void build_shadow_texgen_matrix(const crumblt::math::Vec3& target_center,
                                       const crumblt::math::Vec3& light_dir,
                                       const crumblt::math::Vec3& cam_eye,
                                       const crumblt::math::Vec3& cam_target,
                                       float out_texgen[16]) {
    float bov[16]; build_shadow_light_matrix(target_center, light_dir, bov);
    crumblt::math::Vec3 fwd = cam_target - cam_eye;
    const float fl = fwd.length();
    fwd = fl > 1e-6f ? fwd * (1.0f / fl) : crumblt::math::Vec3(0.0f, 0.0f, -1.0f);
    const crumblt::math::Vec3 back = vec_neg(fwd);
    // gluLookAt basis: s = f x up0, u = s x f.
    crumblt::math::Vec3 right = vec_cross(fwd, crumblt::math::Vec3(0.0f, 1.0f, 0.0f));
    if (right.length() < 1e-5f) right = vec_cross(fwd, crumblt::math::Vec3(1.0f, 0.0f, 0.0f));
    right = right * (1.0f / right.length());
    const crumblt::math::Vec3 up = vec_cross(right, fwd);
    float camview[16]; mat4_look_at_view(right, up, back, cam_eye, camview);
    float inv[16]; mat4_inverse_rigid(camview, inv);
    mat4_multiply(bov, inv, out_texgen);
    out_texgen[14] -= kShadowDepthBias;
}
inline void apply_mat4(const float m[16], const crumblt::math::Vec3& p, float out_xyzw[4]) {
    out_xyzw[0] = m[0] * p.x + m[4] * p.y + m[8] * p.z + m[12];
    out_xyzw[1] = m[1] * p.x + m[5] * p.y + m[9] * p.z + m[13];
    out_xyzw[2] = m[2] * p.x + m[6] * p.y + m[10] * p.z + m[14];
    out_xyzw[3] = m[3] * p.x + m[7] * p.y + m[11] * p.z + m[15];
}
} // namespace crumblt::render
