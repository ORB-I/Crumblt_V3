#include "client_render.hpp"
#include <GL/gl.h>
#include <cmath>
#include <iostream>
namespace crumblt::client_render {
// OpenGL 3D Render Helpers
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

// Imported glTF/GLB models referenced by room entities (mesh_asset paths).
static std::unordered_map<std::string, ClientModelAsset> g_client_models;

unsigned int client_upload_texture(const crumblt::assets::TextureData& texture) {
    if (texture.width <= 0 || texture.height <= 0 || texture.rgba.empty()) return 0;
    GLuint id = 0;
    glGenTextures(1, &id);
    glBindTexture(GL_TEXTURE_2D, id);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, texture.width, texture.height, 0,
                 GL_RGBA, GL_UNSIGNED_BYTE, texture.rgba.data());
    glBindTexture(GL_TEXTURE_2D, 0);
    return static_cast<unsigned int>(id);
}

// Fixed-function lights for imported glTF/GLB meshes, defined in eye space so
// the shading rig follows the camera. Call while modelview is identity.
void setup_client_lighting(const crumblt::ecs::RoomSettings& rs) {
    set_ambient_tint(rs);
    const GLfloat model_ambient[4] = {rs.lighting_ambient.x, rs.lighting_ambient.y, rs.lighting_ambient.z, 1.0f};
    glLightModelfv(GL_LIGHT_MODEL_AMBIENT, model_ambient);

    const GLfloat zero[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    const GLfloat key_pos[4] = {-0.45f, 0.65f, 1.0f, 0.0f};
    const GLfloat key_ambient[4] = {rs.lighting_key_ambient.x, rs.lighting_key_ambient.y, rs.lighting_key_ambient.z, 1.0f};
    const GLfloat key_diffuse[4] = {0.82f, 0.82f, 0.80f, 1.0f};
    glLightfv(GL_LIGHT0, GL_POSITION, key_pos);
    glLightfv(GL_LIGHT0, GL_AMBIENT, key_ambient);
    glLightfv(GL_LIGHT0, GL_DIFFUSE, key_diffuse);
    glLightfv(GL_LIGHT0, GL_SPECULAR, zero);

    const GLfloat fill_pos[4] = {0.75f, -0.10f, 0.45f, 0.0f};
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

ClientModelAsset* get_client_model(const std::string& path) {
    auto it = g_client_models.find(path);
    if (it != g_client_models.end()) return &it->second;
    ClientModelAsset asset;
    asset.loaded = crumblt::assets::load_gltf(path, asset.data, asset.error);
    if (!asset.loaded) {
        std::cerr << "[Client] Could not load model asset '" << path << "': " << asset.error << "\n";
    } else {
        asset.gl_textures.assign(asset.data.textures.size(), 0);
    }
    auto inserted = g_client_models.emplace(path, std::move(asset));
    return &inserted.first->second;
}

void draw_loaded_client_model(ClientModelAsset& asset, const crumblt::ecs::Mesh& mesh) {
    // Light imported meshes with their glTF vertex normals; built-in
    // primitives keep their hand-painted per-face colors without lighting.
    glEnable(GL_LIGHTING);
    glEnable(GL_COLOR_MATERIAL);
    // A standalone texture assigned in Studio (material_id = assets/textures/...) overrides the glTF material.
    static std::unordered_map<std::string, unsigned int> override_textures;
    unsigned int override_texture_id = 0;
    if (!mesh.material_id.empty() && crumblt::assets::is_texture_path(mesh.material_id)) {
        auto it = override_textures.find(mesh.material_id);
        if (it == override_textures.end()) {
            crumblt::assets::TextureData texture;
            std::string error;
            unsigned int id = 0;
            if (crumblt::assets::load_texture(mesh.material_id, texture, error)) {
                id = client_upload_texture(texture);
            } else {
                std::cerr << "[Client] Could not load texture '" << mesh.material_id << "': " << error << "\n";
            }
            it = override_textures.emplace(mesh.material_id, id).first;
        }
        override_texture_id = it->second;
    }
    for (const auto& part : asset.data.meshes) {
        // Item 6: material_id resolution (built-in/named overrides replace the
        // glTF material coloring; texture override still wins for its texture).
        const crumblt::assets::ResolvedMaterial resolved =
            crumblt::assets::resolve_material(mesh.material_id, &asset.data, part.material_index);
        const crumblt::assets::MaterialData& effective =
            resolved.is_builtin_override ? resolved.builtin :
            (resolved.has_named_override ? resolved.named : resolved.gltf);
        crumblt::math::Vec3 base_color = effective.base_color;
        int texture_index = -1;
        if (!resolved.is_builtin_override && !resolved.has_named_override) texture_index = effective.texture_index;
        if (resolved.has_named_override) texture_index = resolved.named.texture_index;
        // Alpha: honor parsed alpha (BLEND) without changing opaque defaults.
        float alpha_use = effective.alpha;
        if (effective.alpha_mode == "BLEND" || alpha_use < 0.999f) {
            glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        }
        unsigned int texture_id = override_texture_id;
        if (texture_id == 0 && texture_index >= 0 &&
            static_cast<size_t>(texture_index) < asset.data.textures.size() &&
            static_cast<size_t>(texture_index) < asset.gl_textures.size()) {
            if (asset.gl_textures[static_cast<size_t>(texture_index)] == 0) {
                asset.gl_textures[static_cast<size_t>(texture_index)] =
                    client_upload_texture(asset.data.textures[static_cast<size_t>(texture_index)]);
            }
            texture_id = asset.gl_textures[static_cast<size_t>(texture_index)];
        }
        if (texture_id != 0) {
            glEnable(GL_TEXTURE_2D);
            glBindTexture(GL_TEXTURE_2D, texture_id);
        } else {
            glDisable(GL_TEXTURE_2D);
        }
        glColor4f(base_color.x * mesh.tint_color.x,
                  base_color.y * mesh.tint_color.y,
                  base_color.z * mesh.tint_color.z, alpha_use);
        if (effective.double_sided) glDisable(GL_CULL_FACE);
        glBegin(GL_TRIANGLES);
        for (uint32_t index : part.indices) {
            if (index >= part.vertices.size()) continue;
            const auto& vertex = part.vertices[index];
            glNormal3f(vertex.normal.x, vertex.normal.y, vertex.normal.z);
            if (texture_id != 0) glTexCoord2f(vertex.u, vertex.v);
            glVertex3f(vertex.position.x, vertex.position.y, vertex.position.z);
        }
        glEnd();
        if (effective.double_sided) glEnable(GL_CULL_FACE);
        if (effective.alpha_mode == "BLEND" || alpha_use < 0.999f) glDisable(GL_BLEND);
        if (texture_id != 0) {
            glBindTexture(GL_TEXTURE_2D, 0);
            glDisable(GL_TEXTURE_2D);
        }
    }
    glDisable(GL_COLOR_MATERIAL);
    glDisable(GL_LIGHTING);
}

namespace {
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
void color_tinted(float r, float g, float b) {
    const crumblt::math::Vec3 a = ambient_color();
    glColor3f(r * a.x, g * a.y, b * a.z);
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

void draw_cube(float s, float r, float g, float b) {
    float h = s * 0.5f;
    glBegin(GL_QUADS);
    // Front face
    color_tinted(r, g, b);
    glVertex3f(-h, -h,  h);
    glVertex3f( h, -h,  h);
    glVertex3f( h,  h,  h);
    glVertex3f(-h,  h,  h);

    // Back face
    color_tinted(r * 0.7f, g * 0.7f, b * 0.7f);
    glVertex3f(-h, -h, -h);
    glVertex3f(-h,  h, -h);
    glVertex3f( h,  h, -h);
    glVertex3f( h, -h, -h);

    // Top face
    color_tinted(r * 1.15f, g * 1.15f, b * 1.15f);
    glVertex3f(-h,  h, -h);
    glVertex3f(-h,  h,  h);
    glVertex3f( h,  h,  h);
    glVertex3f( h,  h, -h);

    // Bottom face
    color_tinted(r * 0.5f, g * 0.5f, b * 0.5f);
    glVertex3f(-h, -h, -h);
    glVertex3f( h, -h, -h);
    glVertex3f( h, -h,  h);
    glVertex3f(-h, -h,  h);

    // Right face
    color_tinted(r * 0.9f, g * 0.9f, b * 0.9f);
    glVertex3f( h, -h, -h);
    glVertex3f( h,  h, -h);
    glVertex3f( h,  h,  h);
    glVertex3f( h, -h,  h);

    // Left face
    color_tinted(r * 0.8f, g * 0.8f, b * 0.8f);
    glVertex3f(-h, -h, -h);
    glVertex3f(-h, -h,  h);
    glVertex3f(-h,  h,  h);
    glVertex3f(-h,  h, -h);
    glEnd();
}

// Draws a vertical capsule centered on the entity transform. The height is
// tip-to-tip (capsule total height), matching crumblt::physics::kCapsuleHeight.
void draw_capsule(float radius, float height, float r, float g, float b) {
    int segments = 16;
    const float half_h = std::max(0.0f, height * 0.5f - radius);

    // Body cylinder
    glBegin(GL_QUAD_STRIP);
    for (int i = 0; i <= segments; ++i) {
        float theta = static_cast<float>(i) * 2.0f * 3.14159265f / static_cast<float>(segments);
        float cx = std::cos(theta) * radius;
        float cz = std::sin(theta) * radius;
        float shade = 0.7f + 0.3f * std::cos(theta);
        color_tinted(r * shade, g * shade, b * shade);
        glVertex3f(cx, half_h, cz);
        glVertex3f(cx, -half_h, cz);
    }
    glEnd();

    // Top cap
    glBegin(GL_TRIANGLE_FAN);
    color_tinted(r * 1.15f, g * 1.15f, b * 1.15f);
    glVertex3f(0.0f, half_h + radius, 0.0f);
    for (int i = 0; i <= segments; ++i) {
        float theta = static_cast<float>(i) * 2.0f * 3.14159265f / static_cast<float>(segments);
        glVertex3f(std::cos(theta) * radius, half_h, std::sin(theta) * radius);
    }
    glEnd();

    // Bottom cap
    glBegin(GL_TRIANGLE_FAN);
    color_tinted(r * 0.5f, g * 0.5f, b * 0.5f);
    glVertex3f(0.0f, -half_h - radius, 0.0f);
    for (int i = segments; i >= 0; --i) {
        float theta = static_cast<float>(i) * 2.0f * 3.14159265f / static_cast<float>(segments);
        glVertex3f(std::cos(theta) * radius, -half_h, std::sin(theta) * radius);
    }
    glEnd();
}

void apply_rotation(const crumblt::math::Quat& q) {
    float w = std::max(-1.0f, std::min(1.0f, q.w));
    float angle_rad = 2.0f * std::acos(w);
    float s = std::sqrt(std::max(0.0f, 1.0f - w * w));
    if (s > 0.0001f && angle_rad > 0.0001f) {
        float angle_deg = angle_rad * (180.0f / 3.1415926535f);
        glRotatef(angle_deg, q.x / s, q.y / s, q.z / s);
    }
}

void draw_pyramid(float size, float r, float g, float b) {
    float h = size * 0.5f;
    float top_y = size * 0.7f;
    glBegin(GL_TRIANGLES);
    // Front
    color_tinted(r, g, b);
    glVertex3f(0.0f, top_y, 0.0f);
    glVertex3f(-h, -h, h);
    glVertex3f(h, -h, h);
    // Right
    color_tinted(r * 0.85f, g * 0.85f, b * 0.85f);
    glVertex3f(0.0f, top_y, 0.0f);
    glVertex3f(h, -h, h);
    glVertex3f(h, -h, -h);
    // Back
    color_tinted(r * 0.7f, g * 0.7f, b * 0.7f);
    glVertex3f(0.0f, top_y, 0.0f);
    glVertex3f(h, -h, -h);
    glVertex3f(-h, -h, -h);
    // Left
    color_tinted(r * 0.9f, g * 0.9f, b * 0.9f);
    glVertex3f(0.0f, top_y, 0.0f);
    glVertex3f(-h, -h, -h);
    glVertex3f(-h, -h, h);
    glEnd();
}

void draw_orb(float radius, float r, float g, float b) {
    int slices = 12;
    int stacks = 8;
    for (int i = 0; i < stacks; ++i) {
        float lat0 = 3.14159265f * (-0.5f + static_cast<float>(i) / stacks);
        float z0 = std::sin(lat0);
        float zr0 = std::cos(lat0);

        float lat1 = 3.14159265f * (-0.5f + static_cast<float>(i + 1) / stacks);
        float z1 = std::sin(lat1);
        float zr1 = std::cos(lat1);

        glBegin(GL_QUAD_STRIP);
        for (int j = 0; j <= slices; ++j) {
            float lng = 2.0f * 3.14159265f * static_cast<float>(j) / slices;
            float x = std::cos(lng);
            float y = std::sin(lng);
            float shade = 0.7f + 0.3f * x;
            color_tinted(r * shade, g * shade, b * shade);
            glVertex3f(radius * x * zr0, radius * y * zr0, radius * z0);
            glVertex3f(radius * x * zr1, radius * y * zr1, radius * z1);
        }
        glEnd();
    }
}


} // namespace crumblt::client_render
