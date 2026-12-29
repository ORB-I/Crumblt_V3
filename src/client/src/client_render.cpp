#include "client_render.hpp"
#include "crumblt/core/shadow_gl.hpp"
#include <GL/gl.h>
#include <cmath>
#include <iostream>
#include <cstdio>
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
namespace {
crumblt::render::QualityTier g_quality_tier{crumblt::render::QualityTier::Standard};
void specular_from_material(float metallic, float roughness) {
    const float s = metallic * (1.0f - roughness * 0.75f);
    const GLfloat spec[4] = {s, s, s, 1.0f};
    glMaterialfv(GL_FRONT_AND_BACK, GL_SPECULAR, spec);
    glMaterialf(GL_FRONT_AND_BACK, GL_SHININESS, 8.0f + 64.0f * (1.0f - roughness));
}
crumblt::render::ShadowMap g_shadow_map;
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
    // Scanlines with filter byte 0, wrapped in zlib stored DEFLATE blocks.
    std::vector<unsigned char> raw;
    raw.reserve(stride * static_cast<std::size_t>(height) + static_cast<std::size_t>(height));
    for (int y = 0; y < height; ++y) {
        raw.push_back(0);
        const unsigned char* row = &rgb_top_down[static_cast<std::size_t>(y) * stride];
        raw.insert(raw.end(), row, row + stride);
    }
    std::vector<unsigned char> zlib;
    zlib.push_back(0x78); zlib.push_back(0x01); // zlib header: deflate, no/low compression, check bits ok
    std::size_t off = 0;
    do {
        const std::size_t chunk = std::min<std::size_t>(raw.size() - off, 65535);
        const bool last = (off + chunk >= raw.size());
        zlib.push_back(last ? 1 : 0); // BFINAL in low bit, BTYPE=00 (stored), byte-aligned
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

void draw_ground_slab(float size, float r, float g, float b) {
    const float h = size * 0.5f;
    glBegin(GL_QUADS);
    if (quality_is_standard()) { glNormal3f(0.0f, 1.0f, 0.0f); glColor3f(r, g, b); }
    else { /* primitive: color_tinted defined below via ambient */ glColor3f(r, g, b); }
    glVertex3f(-h, 0.0f, -h); glVertex3f(h, 0.0f, -h); glVertex3f(h, 0.0f, h); glVertex3f(-h, 0.0f, h);
    glEnd();
}

void setup_client_lighting(const crumblt::ecs::RoomSettings& rs, const crumblt::math::Vec3* cam_eye, const crumblt::math::Vec3* cam_target) {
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
    // Standard: lit models (specular per-primitive). Primitive: flat colors - deliberately NOT identical to Standard so the tier toggle is visible on models too.
    const bool standard = quality_is_standard();
    if (standard) { glEnable(GL_LIGHTING); glEnable(GL_COLOR_MATERIAL); } else { glDisable(GL_LIGHTING); }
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
        if (standard) specular_from_material(effective.metallic, effective.roughness);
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
    if (standard) { glDisable(GL_COLOR_MATERIAL); glDisable(GL_LIGHTING); }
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
    const bool std_light = quality_is_standard();
    if (std_light) { glEnable(GL_LIGHTING); glEnable(GL_COLOR_MATERIAL); specular_from_material(0.25f, 0.7f); }
    float h = s * 0.5f;
    glBegin(GL_QUADS);
    if (std_light) glNormal3f(0.0f, 0.0f, 1.0f);
    // Front face
    color_tinted(r, g, b);
    glVertex3f(-h, -h,  h);
    glVertex3f( h, -h,  h);
    glVertex3f( h,  h,  h);
    glVertex3f(-h,  h,  h);

    if (std_light) glNormal3f(0.0f, 0.0f, -1.0f);
    // Back face
    color_tinted(r * 0.7f, g * 0.7f, b * 0.7f);
    glVertex3f(-h, -h, -h);
    glVertex3f(-h,  h, -h);
    glVertex3f( h,  h, -h);
    glVertex3f( h, -h, -h);

    if (std_light) glNormal3f(0.0f, 1.0f, 0.0f);
    // Top face
    color_tinted(r * 1.15f, g * 1.15f, b * 1.15f);
    glVertex3f(-h,  h, -h);
    glVertex3f(-h,  h,  h);
    glVertex3f( h,  h,  h);
    glVertex3f( h,  h, -h);

    if (std_light) glNormal3f(0.0f, -1.0f, 0.0f);
    // Bottom face
    color_tinted(r * 0.5f, g * 0.5f, b * 0.5f);
    glVertex3f(-h, -h, -h);
    glVertex3f( h, -h, -h);
    glVertex3f( h, -h,  h);
    glVertex3f(-h, -h,  h);

    if (std_light) glNormal3f(1.0f, 0.0f, 0.0f);
    // Right face
    color_tinted(r * 0.9f, g * 0.9f, b * 0.9f);
    glVertex3f( h, -h, -h);
    glVertex3f( h,  h, -h);
    glVertex3f( h,  h,  h);
    glVertex3f( h, -h,  h);

    if (std_light) glNormal3f(-1.0f, 0.0f, 0.0f);
    // Left face
    color_tinted(r * 0.8f, g * 0.8f, b * 0.8f);
    glVertex3f(-h, -h, -h);
    glVertex3f(-h, -h,  h);
    glVertex3f(-h,  h,  h);
    glVertex3f(-h,  h, -h);
    glEnd();
    if (std_light) { glDisable(GL_COLOR_MATERIAL); glDisable(GL_LIGHTING); }
}

// Draws a vertical capsule centered on the entity transform. The height is
// tip-to-tip (capsule total height), matching crumblt::physics::kCapsuleHeight.
void draw_capsule(float radius, float height, float r, float g, float b) {
    const bool std_light = quality_is_standard();
    if (std_light) { glEnable(GL_LIGHTING); glEnable(GL_COLOR_MATERIAL); specular_from_material(0.2f, 0.8f); }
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
        if (std_light) glNormal3f(std::cos(theta), 0.0f, std::sin(theta));
        glVertex3f(cx, half_h, cz);
        glVertex3f(cx, -half_h, cz);
    }
    glEnd();

    // Top cap
    glBegin(GL_TRIANGLE_FAN);
    color_tinted(r * 1.15f, g * 1.15f, b * 1.15f);
    if (std_light) glNormal3f(0.0f, 1.0f, 0.0f);
    glVertex3f(0.0f, half_h + radius, 0.0f);
    for (int i = 0; i <= segments; ++i) {
        float theta = static_cast<float>(i) * 2.0f * 3.14159265f / static_cast<float>(segments);
        glVertex3f(std::cos(theta) * radius, half_h, std::sin(theta) * radius);
    }
    glEnd();

    // Bottom cap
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
    const bool std_light = quality_is_standard();
    if (std_light) { glEnable(GL_LIGHTING); glEnable(GL_COLOR_MATERIAL); specular_from_material(0.2f, 0.8f); }
    float h = size * 0.5f;
    float top_y = size * 0.7f;
    auto face_n = [](float az) { const float s = std::sin(az), c = std::cos(az); const float il = 1.0f / std::sqrt(1.0f + 1.96f); glNormal3f(s * 1.4f * il, 1.4f * il, c * 1.4f * il); };
    glBegin(GL_TRIANGLES);
    // Front
    if (std_light) face_n(0.0f);
    color_tinted(r, g, b);
    glVertex3f(0.0f, top_y, 0.0f);
    glVertex3f(-h, -h, h);
    glVertex3f(h, -h, h);
    // Right
    if (std_light) face_n(1.5707963f);
    color_tinted(r * 0.85f, g * 0.85f, b * 0.85f);
    glVertex3f(0.0f, top_y, 0.0f);
    glVertex3f(h, -h, h);
    glVertex3f(h, -h, -h);
    // Back
    if (std_light) face_n(3.14159265f);
    color_tinted(r * 0.7f, g * 0.7f, b * 0.7f);
    glVertex3f(0.0f, top_y, 0.0f);
    glVertex3f(h, -h, -h);
    glVertex3f(-h, -h, -h);
    // Left
    if (std_light) face_n(-1.5707963f);
    color_tinted(r * 0.9f, g * 0.9f, b * 0.9f);
    glVertex3f(0.0f, top_y, 0.0f);
    glVertex3f(-h, -h, -h);
    glVertex3f(-h, -h, h);
    glEnd();
    if (std_light) { glDisable(GL_COLOR_MATERIAL); glDisable(GL_LIGHTING); }
}

void draw_orb(float radius, float r, float g, float b) {
    const bool std_light = quality_is_standard();
    if (std_light) { glEnable(GL_LIGHTING); glEnable(GL_COLOR_MATERIAL); specular_from_material(0.3f, 0.6f); }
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
            if (std_light) glNormal3f(x * zr0, y * zr0, z0);
            glVertex3f(radius * x * zr0, radius * y * zr0, radius * z0);
            if (std_light) glNormal3f(x * zr1, y * zr1, z1);
            glVertex3f(radius * x * zr1, radius * y * zr1, radius * z1);
        }
        glEnd();
    }
    if (std_light) { glDisable(GL_COLOR_MATERIAL); glDisable(GL_LIGHTING); }
}


} // namespace crumblt::client_render
