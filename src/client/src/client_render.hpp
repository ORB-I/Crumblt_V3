#pragma once
#include <string>
#include <unordered_map>
#include <vector>
#include "crumblt/core/assets.hpp"
#include "crumblt/core/ecs.hpp"
#include "crumblt/core/physics.hpp"
namespace crumblt::client_render {
struct ClientModelAsset { bool loaded{false}; crumblt::assets::ModelData data; std::vector<unsigned int> gl_textures; std::string error; };
void setup_perspective(float fov_deg, float aspect, float near_z, float far_z);
void setup_client_lighting(const crumblt::ecs::RoomSettings& rs = crumblt::ecs::RoomSettings{});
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
} // namespace crumblt::client_render
