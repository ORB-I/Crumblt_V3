// Lit shader program state shared by client + studio renderers.
// Holds the camera-derived matrices (proj * view, proj * viewLight) and
// light uniforms for one frame; primitive draw functions consume it.
// Lives in core render_quality-adjacent header so both apps share it.
#pragma once
#include <algorithm>
#include <cmath>
#include "crumblt/core/render_quality.hpp"
namespace crumblt::render {
inline constexpr int kMaxLocalLights = 8;
struct LitFrame {
    // Local Light entities (studio/client): position, normalized emission
    // direction, colour*intensity, and params {range, cos_outer, cos_inner}.
    // Omnidirectional lights use cos_outer=-1.001, cos_inner=-1.0.
    int local_count{0};
    float local_pos[kMaxLocalLights][3]{};
    float local_dir[kMaxLocalLights][3]{};
    float local_color[kMaxLocalLights][3]{};
    float local_params[kMaxLocalLights][3]{};
    float view_inv[16]{};     // inverse(view), for deriving per-draw model matrix from GL_MODELVIEW
    float mvp[16]{};          // proj * view (model applied per-draw via u_model)
    float light_mvp[16]{};    // bias*ortho*viewLight * model (world->shadow UVW)
    float base_ambient[3]{};  // room ambient + key ambient (matches fixed path)
    float key_dir[3]{};       // toward key light, world space
    float fill_dir[3]{};      // toward fill light, world space
    float fill_color[3]{0.22f, 0.24f, 0.28f};
    float shadow_texel{1.0f / 2048.0f};
    bool use_shadow{false};
    bool valid{false};
    // Camera + post (filled by the app before lit_begin_frame).
    float cam_pos[3]{};
    float fog_density{0.0f}; float fog_color[3]{};
    float gray{0.0f}; float invert{0.0f};
    float grade{0.0f}; float grade_tint[3]{1.0f, 1.0f, 1.0f};
    float vignette{0.0f}; float viewport[2]{1.0f, 1.0f};
};
inline void mat4_perspective_fov(float fov_deg, float aspect, float near_z, float far_z, float m[16]) {
    mat4_identity(m);
    const float f = 1.0f / std::tan(fov_deg * 0.5f * 3.1415926535f / 180.0f);
    m[0] = f / aspect;
    m[5] = f;
    m[10] = (far_z + near_z) / (near_z - far_z);
    m[11] = -1.0f;
    m[14] = (2.0f * far_z * near_z) / (near_z - far_z);
    m[15] = 0.0f;
}
inline void mat4_look_at_glu(const crumblt::math::Vec3& eye, const crumblt::math::Vec3& target,
                             float m[16]) {
    crumblt::math::Vec3 fwd = target - eye;
    const float fl = fwd.length();
    fwd = fl > 1e-6f ? fwd * (1.0f / fl) : crumblt::math::Vec3(0.0f, 0.0f, -1.0f);
    crumblt::math::Vec3 right = vec_cross(fwd, crumblt::math::Vec3(0.0f, 1.0f, 0.0f));
    if (right.length() < 1e-5f) right = vec_cross(fwd, crumblt::math::Vec3(1.0f, 0.0f, 0.0f));
    right = right * (1.0f / right.length());
    const crumblt::math::Vec3 up = vec_cross(right, fwd);
    const crumblt::math::Vec3 back = vec_neg(fwd);
    mat4_look_at_view(right, up, back, eye, m);
}
// Build the per-frame lit uniforms. cam_eye/cam_target drive the view
// matrix and the fitted shadow half-extent (same heuristic as the depth
// pass); light_mvp is in WORLD space (model applied per-draw by caller
// multiplying model matrix on the right via mat4_multiply(mvp, model, out)).
inline void build_lit_frame(const crumblt::math::Vec3& cam_eye,
                            const crumblt::math::Vec3& cam_target,
                            float aspect, float fov_deg, float near_z, float far_z,
                            const crumblt::math::Vec3& light_dir,
                            const crumblt::math::Vec3& fill_dir_in,
                            const float ambient_rgb[3],
                            const float fill_rgb[3],
                            bool use_shadow, float shadow_map_size,
                            LitFrame& out) {
    float proj[16]; mat4_perspective_fov(fov_deg, aspect, near_z, far_z, proj);
    float view[16]; mat4_look_at_glu(cam_eye, cam_target, view);
    mat4_multiply(proj, view, out.mvp);
    mat4_inverse_rigid(view, out.view_inv);
    const float dist = (cam_eye - cam_target).length();
    const float he = shadow_half_extent_for_distance(dist);
    build_shadow_world_light_matrix(cam_target, light_dir, he, out.light_mvp);
    const crumblt::math::Vec3 kd = light_dir;
    out.key_dir[0] = kd.x; out.key_dir[1] = kd.y; out.key_dir[2] = kd.z;
    const float fl = fill_dir_in.length();
    const crumblt::math::Vec3 fd = fl > 1e-6f ? fill_dir_in * (1.0f / fl) : fill_dir_in;
    out.fill_dir[0] = fd.x; out.fill_dir[1] = fd.y; out.fill_dir[2] = fd.z;
    out.base_ambient[0] = ambient_rgb[0];
    out.base_ambient[1] = ambient_rgb[1];
    out.base_ambient[2] = ambient_rgb[2];
    out.fill_color[0] = fill_rgb[0];
    out.fill_color[1] = fill_rgb[1];
    out.fill_color[2] = fill_rgb[2];
    out.shadow_texel = shadow_map_size > 0 ? 1.0f / shadow_map_size : 1.0f / 2048.0f;
    out.use_shadow = use_shadow;
    out.valid = true;
}
} // namespace crumblt::render
