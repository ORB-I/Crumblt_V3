#pragma once
#include <string>
#include <unordered_map>
#include <vector>
#include "crumblt/core/assets.hpp"
#include "crumblt/core/ecs.hpp"
#include "crumblt/core/physics.hpp"
#include "crumblt/core/render_quality.hpp"
namespace crumblt::client_render {
struct ClientModelAsset { bool loaded{false}; crumblt::assets::ModelData data; std::vector<unsigned int> gl_textures; std::string error; };
void setup_perspective(float fov_deg, float aspect, float near_z, float far_z);
void setup_client_lighting(const crumblt::ecs::RoomSettings& rs = crumblt::ecs::RoomSettings{});
// Quality tiers (runtime-switchable, no restart). Default Standard to
// preserve today's model look; Primitive forces lighting/material shading off.
void set_quality_tier(crumblt::render::QualityTier tier);
crumblt::render::QualityTier quality_tier();
bool quality_is_standard();
// Standard-only: ellipse blob shadows on y=plane_y for casters (already
// world-transformed centers). Call after the scene, in world space.
void draw_shadow_blobs(const std::vector<crumblt::render::ShadowBlob>& blobs);
// Builds a blob for one caster from its world (possibly scaled, non-uniform
// ignored) bounds sphere. Alloc-free; renderers append then draw once.
void append_shadow_blob(std::vector<crumblt::render::ShadowBlob>& blobs,
                        const crumblt::math::Vec3& world_center, float world_radius);
// Built-in primitives use the same Atmosphere ambient tint as Studio so the
// Baseplate/grid respond to lighting settings (mirrors studio_render).
void set_ambient_tint(const crumblt::ecs::RoomSettings& rs);
const crumblt::ecs::RoomSettings& ambient_tint();
ClientModelAsset* get_client_model(const std::string& path);
void draw_loaded_client_model(ClientModelAsset& asset, const crumblt::ecs::Mesh& mesh);
void draw_grid(float size = 15.0f, float step = 1.0f);
void draw_cube(float s = 1.0f, float r = 0.85f, float g = 0.55f, float b = 0.25f);
void draw_capsule(float radius = crumblt::physics::kCapsuleRadius, float height = crumblt::physics::kCapsuleHeight, float r = 0.2f, float g = 0.85f, float b = 0.45f);
void apply_rotation(const crumblt::math::Quat& q);
void draw_pyramid(float size = 1.0f, float r = 0.85f, float g = 0.25f, float b = 0.85f);
void draw_orb(float radius = 0.45f, float r = 0.2f, float g = 0.75f, float b = 0.95f);
// Ground slab for captures/Standard demos: a lit plane at y=0 (receives blobs).
void draw_ground_slab(float size = 12.0f, float r = 0.55f, float g = 0.57f, float b = 0.62f);
// Minimal RGB8 PNG writer (zlib stored blocks) for --capture-quality proof.
// `rgb_top_down` is width*height*3 bytes, first row on top.
bool write_rgb_png(const std::string& path, const std::vector<unsigned char>& rgb_top_down, int width, int height);
} // namespace crumblt::client_render
