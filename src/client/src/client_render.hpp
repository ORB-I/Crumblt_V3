#pragma once
#include <string>
#include <unordered_map>
#include <vector>
#include "crumblt/core/assets.hpp"
#include "crumblt/core/ecs.hpp"
#include "crumblt/core/physics.hpp"
#include "crumblt/core/render_quality.hpp"
#include "crumblt/core/lit_frame.hpp"
namespace crumblt::client_render {
struct ClientModelAsset { bool loaded{false}; crumblt::assets::ModelData data; std::vector<unsigned int> gl_textures; std::string error; };
void setup_perspective(float fov_deg, float aspect, float near_z, float far_z);
void setup_client_lighting(const crumblt::ecs::RoomSettings& rs = crumblt::ecs::RoomSettings{}, const crumblt::math::Vec3* cam_eye = nullptr, const crumblt::math::Vec3* cam_target = nullptr);
// Quality tiers (runtime-switchable, no restart). Default Standard to
// preserve today's model look; Primitive forces lighting/material shading off.
void set_quality_tier(crumblt::render::QualityTier tier);
crumblt::render::QualityTier quality_tier();
bool quality_is_standard();
// Depth shadow map (Standard tier): caster pass + receiver texgen state.
bool shadow_begin_depth_pass(const crumblt::math::Vec3& target_center, const crumblt::math::Vec3& cam_eye);
void shadow_end_depth_pass();
void shadow_apply_receiver(const crumblt::math::Vec3& cam_eye, const crumblt::math::Vec3& cam_target, const crumblt::math::Vec3& target_center);
void shadow_remove_receiver();
unsigned int shadow_depth_texture();
bool is_shadow_caster_entity();
// Shader lit path (phased migration): primitives drawn with PCF soft
// shadows when the program compiles; falls back to fixed-function.
bool lit_program_ready();
bool lit_frame_valid();
void lit_begin_frame(const crumblt::render::LitFrame& frame, unsigned int shadow_depth_tex);
crumblt::render::LitFrame lit_make_frame(const crumblt::math::Vec3& cam_eye, const crumblt::math::Vec3& cam_target, float aspect, const crumblt::ecs::RoomSettings& rs, bool use_shadow);
bool lit_begin_frame_with(unsigned int shadow_depth_tex, const crumblt::math::Vec3& cam_eye, const crumblt::math::Vec3& cam_target, float aspect, const crumblt::ecs::RoomSettings& rs, bool use_shadow);
void lit_end_frame();
// Unlit drawing escape hatch (sun disc, picker colors): while suspended, primitive draws use the fixed-function path even in Standard/lit frames.
void lit_suspend(bool on);
const crumblt::render::LitFrame& lit_current_frame();
float lit_shadow_texel_size();
// Sun object (SunField entity): direction/intensity/color for the frame.
// Call before shadow_begin_depth_pass each frame; empty snapshot = defaults.
void apply_sun_state(const crumblt::ecs::WorldSnapshot* snap);
// Post-processing (PostEffect entities + RoomSettings fog/vignette defaults).
// Returned by value; highest-priority enabled effect wins per kind.
struct PostState {
    bool has_vignette{false}; float vignette{0.0f};
    bool has_grade{false}; float grade{0.0f}; float grade_r{1.0f}, grade_g{1.0f}, grade_b{1.0f};
    bool has_gray{false}; float gray{0.0f};
    bool has_invert{false}; float invert{0.0f};
    bool has_fog{false}; float fog_density{0.0f}; float fog_r{0.55f}, fog_g{0.62f}, fog_b{0.75f};
};
PostState resolve_post_state(const crumblt::ecs::WorldSnapshot* snap);
void apply_post_state(const PostState& st);
const PostState& current_post_state();
// Local Light entities (no physical geometry; up to 8 enabled lights).
void apply_light_state(const crumblt::ecs::WorldSnapshot* snap);
// Atmospheric sun disc in the sky (far along the sun direction, depth-off,
// drawn before the scene). Returns false when intensity is ~0.
bool draw_sun_disc(const crumblt::math::Vec3& cam_pos);
// Screen-space post pass over the finished 3D viewport (all tiers, all geometry):
// applies fog, colour grade, grayscale, vignette and invert in one pass.
bool draw_post_process(int vp_x, int vp_y, int vp_w, int vp_h, float aspect);
// Software ray-traced pass (Ray Traced tier): traces the whole snapshot in a
// GLSL fragment shader into the viewport rect. Returns false if the shader
// is unavailable so callers can fall back to the raster path.
bool draw_raytraced_scene(const crumblt::ecs::WorldSnapshot& snap,
                          const crumblt::math::Vec3& cam_eye, const crumblt::math::Vec3& cam_target,
                          int vp_x, int vp_y, int vp_w, int vp_h, float aspect,
                          uint32_t local_avatar_id = 0, bool hide_local_avatar = false);
// Built-in primitives use the same Atmosphere ambient tint as Studio so the
// Baseplate/grid respond to lighting settings (mirrors studio_render).
void set_ambient_tint(const crumblt::ecs::RoomSettings& rs);
const crumblt::ecs::RoomSettings& ambient_tint();
ClientModelAsset* get_client_model(const std::string& path);
void draw_loaded_client_model(ClientModelAsset& asset, const crumblt::ecs::Mesh& mesh);
void draw_grid(float size = 15.0f, float step = 1.0f);
void draw_cube(float s = 1.0f, float r = 0.85f, float g = 0.55f, float b = 0.25f,
               float metallic = -1.0f, float roughness = -1.0f,
               float er = 0.0f, float eg = 0.0f, float eb = 0.0f);
void draw_capsule(float radius = crumblt::physics::kCapsuleRadius, float height = crumblt::physics::kCapsuleHeight, float r = 0.2f, float g = 0.85f, float b = 0.45f,
                  float metallic = -1.0f, float roughness = -1.0f,
                  float er = 0.0f, float eg = 0.0f, float eb = 0.0f);
void apply_rotation(const crumblt::math::Quat& q);
void draw_pyramid(float size = 1.0f, float r = 0.85f, float g = 0.25f, float b = 0.85f,
                  float metallic = -1.0f, float roughness = -1.0f,
                  float er = 0.0f, float eg = 0.0f, float eb = 0.0f);
void draw_orb(float radius = 0.45f, float r = 0.2f, float g = 0.75f, float b = 0.95f,
              float metallic = -1.0f, float roughness = -1.0f,
              float er = 0.0f, float eg = 0.0f, float eb = 0.0f);
// Ground slab for captures/Standard demos: a lit plane at y=0 (receives shadows).
void draw_ground_slab(float size = 12.0f, float r = 0.55f, float g = 0.57f, float b = 0.62f);
// Minimal RGB8 PNG writer (zlib stored blocks) for --capture-quality proof.
// `rgb_top_down` is width*height*3 bytes, first row on top.
bool write_rgb_png(const std::string& path, const std::vector<unsigned char>& rgb_top_down, int width, int height);
} // namespace crumblt::client_render
