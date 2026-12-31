// Software ray-traced scene renderer (quality tier "Ray Traced").
// Runs entirely in a GLSL 130 fragment shader (no hardware RT cores,
// no compute shaders): the world snapshot is packed into RGBA32F data
// textures (6 texels per primitive, 2 texels per BVH node) and each
// viewport pixel traces primary, shadow, AO and (one-bounce) reflection
// rays against a CPU-built BVH. Analytic intersections cover the engine
// primitives (box, sphere, capsule, pyramid) plus imported glTF model
// triangle meshes (type 4); unresolved models / primitives fall back to a
// box. gl_FragDepth is
// written on hit so the screen-space post pass's depth fog still works.
#pragma once
#include "crumblt/core/render_quality.hpp"
#include "crumblt/core/lit_frame.hpp"
#include "crumblt/core/shader_gl.hpp"
#include "crumblt/core/aa_gl.hpp"
#include "crumblt/core/assets.hpp"
#include "crumblt/core/avatar_render.hpp"
#include "crumblt/core/ecs/snapshot.hpp"
#include "crumblt/core/physics.hpp"
#include <GL/gl.h>
#ifndef GL_CLAMP_TO_EDGE
#define GL_CLAMP_TO_EDGE 0x812F
#endif
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace crumblt::render {

struct RayTraceCamera {
    crumblt::math::Vec3 pos{0.0f, 7.0f, 14.0f};
    crumblt::math::Vec3 target{0.0f, 1.5f, 0.0f};
    float fov_y_deg{60.0f};
    float near_z{0.1f};
    float far_z{1000.0f};
    int vp_x{0}, vp_y{0};
    int vp_w{1}, vp_h{1};
    float aspect{1.0f};
};
struct RayTraceOptions {
    uint32_t local_avatar_id{0};
    bool hide_local_avatar{false};
    bool bare_as_cube{false}; // Studio shows placeholder cubes for bare Transform entities
    // Resolves an entity's mesh_asset path to a loaded glTF model so the tracer
    // can emit real triangle geometry instead of a bounding-box fallback.
    // Null resolver (or a null/empty result) keeps the old box fallback.
    const crumblt::assets::ModelData* (*resolve_model)(const std::string&, void*){nullptr};
    void* resolve_model_user{nullptr};
};

namespace raytrace_detail {

inline float q_absf(float v) { return v < 0.0f ? -v : v; }
inline float q_safe_scale(float v) { const float a = q_absf(v); return a < 1e-3f ? 1e-3f : a; }

struct Prim {
    float center[3]{0.0f, 0.0f, 0.0f};
    float half[3]{0.5f, 0.5f, 0.5f};
    float color[3]{1.0f, 1.0f, 1.0f};
    // glTF metallic-roughness PBR factors (resolved from Mesh.material_id;
    // built-in/named overrides replace color too, otherwise the tint_color
    // is used with the shape's default look).
    float metallic{0.0f};
    float roughness{0.7f};
    float emissive[3]{0.0f, 0.0f, 0.0f};
    float q[4]{0.0f, 0.0f, 0.0f, 1.0f};
    float v1[3]{0.0f, 0.0f, 0.0f}; // type 4 (triangle): vertex 1 (center = vertex 0)
    float v2[3]{0.0f, 0.0f, 0.0f}; // type 4 (triangle): vertex 2
    float type{0.0f};   // 0 box, 1 sphere, 2 capsule (Y axis), 3 pyramid, 4 triangle
    float flags{0.0f};  // 1 = baseplate grid top
};
struct Node {
    float bmin[3]{0.0f, 0.0f, 0.0f};
    float bmax[3]{0.0f, 0.0f, 0.0f};
    int left{0}, right{0}, first{0}, count{0};
};

inline void quat_normalize(const crumblt::math::Quat& in, float out[4]) {
    float x = in.x, y = in.y, z = in.z, w = in.w;
    float len = std::sqrt(x * x + y * y + z * z + w * w);
    if (len < 1e-6f) { out[0] = 0.0f; out[1] = 0.0f; out[2] = 0.0f; out[3] = 1.0f; return; }
    const float inv = 1.0f / len;
    out[0] = x * inv; out[1] = y * inv; out[2] = z * inv; out[3] = w * inv;
}
inline void quat_rows(const float q[4], float r[3][3]) {
    const float x = q[0], y = q[1], z = q[2], w = q[3];
    r[0][0] = 1.0f - 2.0f * (y * y + z * z); r[0][1] = 2.0f * (x * y - w * z); r[0][2] = 2.0f * (x * z + w * y);
    r[1][0] = 2.0f * (x * y + w * z); r[1][1] = 1.0f - 2.0f * (x * x + z * z); r[1][2] = 2.0f * (y * z - w * x);
    r[2][0] = 2.0f * (x * z - w * y); r[2][1] = 2.0f * (y * z + w * x); r[2][2] = 1.0f - 2.0f * (x * x + y * y);
}
inline void prim_bounds(const Prim& p, float out_min[3], float out_max[3]) {
    if (p.type == 4.0f) {
        for (int k = 0; k < 3; ++k) {
            out_min[k] = std::min(p.center[k], std::min(p.v1[k], p.v2[k]));
            out_max[k] = std::max(p.center[k], std::max(p.v1[k], p.v2[k]));
        }
        return;
    }
    float r[3][3];
    quat_rows(p.q, r);
    float lc[3] = {0.0f, 0.0f, 0.0f};
    float lh[3] = {p.half[0], p.half[1], p.half[2]};
    if (p.type == 3.0f) { // pyramid: base at -hy, apex at +1.4*hy
        lc[1] = 0.2f * p.half[1];
        lh[1] = 1.2f * p.half[1];
    }
    for (int i = 0; i < 3; ++i) {
        const float wc = p.center[i] + r[i][0] * lc[0] + r[i][1] * lc[1] + r[i][2] * lc[2];
        const float e = q_absf(r[i][0]) * lh[0] + q_absf(r[i][1]) * lh[1] + q_absf(r[i][2]) * lh[2];
        out_min[i] = wc - e;
        out_max[i] = wc + e;
    }
}
inline void prim_centroid(const Prim& p, float out[3]) {
    if (p.type == 4.0f) {
        for (int k = 0; k < 3; ++k) out[k] = (p.center[k] + p.v1[k] + p.v2[k]) * (1.0f / 3.0f);
        return;
    }
    if (p.type != 3.0f) { out[0] = p.center[0]; out[1] = p.center[1]; out[2] = p.center[2]; return; }
    float r[3][3];
    quat_rows(p.q, r);
    const float ly = 0.2f * p.half[1];
    out[0] = p.center[0] + r[0][1] * ly;
    out[1] = p.center[1] + r[1][1] * ly;
    out[2] = p.center[2] + r[2][1] * ly;
}

inline int build_node(std::vector<Prim>& prims, int start, int end, std::vector<Node>& nodes, int depth) {
    const int idx = static_cast<int>(nodes.size());
    nodes.emplace_back();
    float bmin[3] = {1e30f, 1e30f, 1e30f}, bmax[3] = {-1e30f, -1e30f, -1e30f};
    for (int i = start; i < end; ++i) {
        float mn[3], mx[3];
        prim_bounds(prims[static_cast<size_t>(i)], mn, mx);
        for (int k = 0; k < 3; ++k) { bmin[k] = std::min(bmin[k], mn[k]); bmax[k] = std::max(bmax[k], mx[k]); }
    }
    for (int k = 0; k < 3; ++k) { nodes[static_cast<size_t>(idx)].bmin[k] = bmin[k]; nodes[static_cast<size_t>(idx)].bmax[k] = bmax[k]; }
    const int n = end - start;
    if (n <= 4 || depth >= 28) {
        nodes[static_cast<size_t>(idx)].first = start;
        nodes[static_cast<size_t>(idx)].count = n;
        return idx;
    }
    float cmin[3] = {1e30f, 1e30f, 1e30f}, cmax[3] = {-1e30f, -1e30f, -1e30f};
    for (int i = start; i < end; ++i) {
        float c[3];
        prim_centroid(prims[static_cast<size_t>(i)], c);
        for (int k = 0; k < 3; ++k) { cmin[k] = std::min(cmin[k], c[k]); cmax[k] = std::max(cmax[k], c[k]); }
    }
    int axis = 0;
    float ext = cmax[0] - cmin[0];
    if (cmax[1] - cmin[1] > ext) { axis = 1; ext = cmax[1] - cmin[1]; }
    if (cmax[2] - cmin[2] > ext) { axis = 2; ext = cmax[2] - cmin[2]; }
    if (ext < 1e-6f) {
        nodes[static_cast<size_t>(idx)].first = start;
        nodes[static_cast<size_t>(idx)].count = n;
        return idx;
    }
    const int mid = start + n / 2;
    std::nth_element(prims.begin() + start, prims.begin() + mid, prims.begin() + end,
        [axis](const Prim& a, const Prim& b) {
            float ca[3], cb[3];
            prim_centroid(a, ca); prim_centroid(b, cb);
            return ca[axis] < cb[axis];
        });
    const int l = build_node(prims, start, mid, nodes, depth + 1);
    const int r = build_node(prims, mid, end, nodes, depth + 1);
    nodes[static_cast<size_t>(idx)].left = l;
    nodes[static_cast<size_t>(idx)].right = r;
    nodes[static_cast<size_t>(idx)].count = 0;
    return idx;
}

struct RtLight {
    float pos[3]{0.0f, 0.0f, 0.0f};
    float dir[3]{0.0f, 0.0f, -1.0f};
    float color[3]{1.0f, 1.0f, 1.0f};  // colour * intensity
    float params[3]{12.0f, -1.001f, -1.0f}; // range, cos_outer, cos_inner
};

struct Scene {
    std::vector<Prim> prims;
    std::vector<Node> nodes;
    std::vector<RtLight> lights;
    int root{-1};
    static Scene from_prims(std::vector<Prim> in) {
        Scene s;
        s.prims = std::move(in);
        if (!s.prims.empty()) s.root = build_node(s.prims, 0, static_cast<int>(s.prims.size()), s.nodes, 0);
        return s;
    }
    static Scene build(const crumblt::ecs::WorldSnapshot& snap, const RayTraceOptions& opts) {
        std::vector<Prim> out;
        out.reserve(snap.entities.size());
        std::vector<RtLight> lights;
        for (const auto& e : snap.entities) {
            // Light entities have no geometry: collect enabled ones as local
            // lights (position/aim from Transform) and never emit a placeholder.
            if (e.has_transform && e.has_light) {
                if (!e.light.enabled) continue;
                if (lights.size() >= static_cast<size_t>(kMaxLocalLights)) continue;
                RtLight l;
                float lq[4];
                quat_normalize(e.transform.rotation, lq);
                float lr[3][3];
                quat_rows(lq, lr);
                l.pos[0] = e.transform.position.x;
                l.pos[1] = e.transform.position.y;
                l.pos[2] = e.transform.position.z;
                // Emission direction = rotation * (0,0,-1).
                crumblt::math::Vec3 d{-lr[0][2], -lr[1][2], -lr[2][2]};
                const float dl = d.length();
                if (dl > 1e-5f) d = d * (1.0f / dl); else d = crumblt::math::Vec3{0.0f, 0.0f, -1.0f};
                l.dir[0] = d.x; l.dir[1] = d.y; l.dir[2] = d.z;
                const float inten = std::max(0.0f, e.light.intensity);
                l.color[0] = std::max(0.0f, e.light.color.x) * inten;
                l.color[1] = std::max(0.0f, e.light.color.y) * inten;
                l.color[2] = std::max(0.0f, e.light.color.z) * inten;
                const float range = std::max(0.1f, e.light.range);
                const float cone = std::max(1.0f, std::min(180.0f, e.light.cone_angle));
                float cos_outer = -1.001f, cos_inner = -1.0f;
                if (cone < 179.5f) {
                    const float half_rad = cone * 0.5f * 0.0174532925f;
                    cos_outer = std::cos(half_rad);
                    cos_inner = std::cos(std::max(0.0f, half_rad * 0.8f));
                }
                l.params[0] = range;
                l.params[1] = cos_outer;
                l.params[2] = cos_inner;
                lights.push_back(l);
                continue;
            }
            if (!e.has_transform || e.has_sun) continue;
            const auto& tf = e.transform;
            const float sx = q_safe_scale(tf.scale.x);
            const float sy = q_safe_scale(tf.scale.y);
            const float sz = q_safe_scale(tf.scale.z);
            const bool is_local_avatar = opts.local_avatar_id != 0 && e.id == opts.local_avatar_id;
            const bool is_avatar = e.has_avatar || is_local_avatar || e.has_appearance ||
                (e.has_mesh && crumblt::avatar::is_legacy_avatar_capsule_asset(e.mesh.mesh_asset));
            if (is_avatar && opts.hide_local_avatar && is_local_avatar) continue;
            Prim p;
            p.center[0] = tf.position.x; p.center[1] = tf.position.y; p.center[2] = tf.position.z;
            quat_normalize(tf.rotation, p.q);
            bool has = false;
            if (is_avatar) {
                float r = crumblt::physics::kCapsuleRadius * 0.5f * (sx + sz);
                const float hy = 0.5f * crumblt::physics::kCapsuleHeight * sy;
                r = std::min(std::max(r, 0.01f), hy);
                p.type = 2.0f;
                p.half[0] = r; p.half[1] = hy; p.half[2] = r;
                if (is_local_avatar) { p.color[0] = 0.1f; p.color[1] = 0.9f; p.color[2] = 0.8f; }
                else { p.color[0] = 0.2f; p.color[1] = 0.85f; p.color[2] = 0.4f; }
                p.metallic = 0.0f; p.roughness = 0.6f;
                has = true;
            } else if (e.has_mesh && e.mesh.is_visible) {
                const std::string& asset = e.mesh.mesh_asset;
                p.color[0] = e.mesh.tint_color.x; p.color[1] = e.mesh.tint_color.y; p.color[2] = e.mesh.tint_color.z;
                // glTF PBR material from material_id: built-in / named overrides
                // (metal, gold, neon, wood, ...) replace the color and drive
                // metallic/roughness/emissive; models without an override keep
                // the tint and the shape's default dielectric roughness.
                const auto pres = crumblt::assets::resolve_material(e.mesh.material_id, nullptr, -1);
                const bool have_mat = pres.is_builtin_override || pres.has_named_override;
                crumblt::assets::MaterialData eff;
                if (have_mat) eff = crumblt::assets::effective_material(pres);
                const bool is_orb_asset = asset.find("orb") != std::string::npos;
                const bool is_pyramid_asset = asset.find("pyramid") != std::string::npos;
                // Imported glTF/GLB model: emit one triangle primitive per mesh
                // triangle (world space, per-part PBR material) so the tracer
                // draws the real model instead of a bounding box.
                if (!is_orb_asset && !is_pyramid_asset && opts.resolve_model) {
                    const crumblt::assets::ModelData* model = opts.resolve_model(asset, opts.resolve_model_user);
                    if (model && model->has_geometry && !model->meshes.empty()) {
                        float r[3][3];
                        quat_rows(p.q, r);
                        const float tx = tf.position.x, ty = tf.position.y, tz = tf.position.z;
                        const float tint_r = e.mesh.tint_color.x, tint_g = e.mesh.tint_color.y, tint_b = e.mesh.tint_color.z;
                        auto xform = [&](const crumblt::assets::MeshVertex& v, float o[3]) {
                            const float lx = v.position.x * sx, ly = v.position.y * sy, lz = v.position.z * sz;
                            o[0] = tx + r[0][0] * lx + r[0][1] * ly + r[0][2] * lz;
                            o[1] = ty + r[1][0] * lx + r[1][1] * ly + r[1][2] * lz;
                            o[2] = tz + r[2][0] * lx + r[2][1] * ly + r[2][2] * lz;
                        };
                        size_t emitted = 0;
                        for (const auto& part : model->meshes) {
                            if (part.indices.size() < 3 || part.vertices.empty()) continue;
                            const crumblt::assets::MaterialData em = crumblt::assets::pbr_sanitize(
                                crumblt::assets::effective_material(
                                    crumblt::assets::resolve_material(e.mesh.material_id, model, part.material_index)));
                            for (size_t i = 0; i + 2 < part.indices.size(); i += 3) {
                                const uint32_t i0 = part.indices[i];
                                const uint32_t i1 = part.indices[i + 1];
                                const uint32_t i2 = part.indices[i + 2];
                                if (i0 >= part.vertices.size() || i1 >= part.vertices.size() || i2 >= part.vertices.size()) continue;
                                Prim t;
                                t.type = 4.0f;
                                xform(part.vertices[i0], t.center);
                                xform(part.vertices[i1], t.v1);
                                xform(part.vertices[i2], t.v2);
                                t.color[0] = em.base_color.x * tint_r;
                                t.color[1] = em.base_color.y * tint_g;
                                t.color[2] = em.base_color.z * tint_b;
                                t.metallic = em.metallic;
                                t.roughness = em.roughness;
                                t.emissive[0] = em.emissive.x;
                                t.emissive[1] = em.emissive.y;
                                t.emissive[2] = em.emissive.z;
                                out.push_back(t);
                                ++emitted;
                            }
                        }
                        if (emitted > 0) continue;
                    }
                }
                if (is_orb_asset) {
                    const float r = 0.5f * (sx + sy + sz) / 3.0f;
                    p.type = 1.0f;
                    p.half[0] = r; p.half[1] = r; p.half[2] = r;
                    p.roughness = 0.35f;
                } else if (is_pyramid_asset) {
                    p.type = 3.0f;
                    p.half[0] = 0.5f * sx; p.half[1] = 0.5f * sy; p.half[2] = 0.5f * sz;
                    p.roughness = 0.75f;
                } else {
                    // Cubes, unresolved imported models (box fallback) and the
                    // default baseplate.
                    p.type = 0.0f;
                    p.half[0] = 0.5f * sx; p.half[1] = 0.5f * sy; p.half[2] = 0.5f * sz;
                    const bool baseplate = e.id == 0 || (e.has_name && e.name.value == "Baseplate");
                    p.flags = baseplate ? 1.0f : 0.0f;
                    p.roughness = baseplate ? 0.55f : 0.7f;
                }
                if (have_mat) {
                    p.color[0] = eff.base_color.x * e.mesh.tint_color.x;
                    p.color[1] = eff.base_color.y * e.mesh.tint_color.y;
                    p.color[2] = eff.base_color.z * e.mesh.tint_color.z;
                    p.metallic = eff.metallic;
                    p.roughness = eff.roughness;
                    p.emissive[0] = eff.emissive.x;
                    p.emissive[1] = eff.emissive.y;
                    p.emissive[2] = eff.emissive.z;
                }
                has = true;
            }
            if (!has) {
                if (opts.bare_as_cube && !e.has_post && !e.has_sun && !e.has_light) {
                    // Studio draws a placeholder cube for bare Transform entities.
                    p.type = 0.0f;
                    p.half[0] = 0.5f * sx; p.half[1] = 0.5f * sy; p.half[2] = 0.5f * sz;
                    p.color[0] = 0.85f; p.color[1] = 0.55f; p.color[2] = 0.25f;
                    p.roughness = 0.7f;
                    has = true;
                } else {
                    continue;
                }
            }
            for (int k = 0; k < 3; ++k) p.half[k] = std::max(p.half[k], 1e-3f);
            out.push_back(p);
        }
        Scene s = from_prims(std::move(out));
        s.lights = std::move(lights);
        return s;
    }
};

inline const char* kRayVertexShader =
    "#version 130\n"
    "in vec2 a_pos;\n"
    "void main() { gl_Position = vec4(a_pos, 0.0, 1.0); }\n";

inline const char* kRayFragmentShader = R"GLSL(#version 130
uniform sampler2D u_prims;
uniform sampler2D u_nodes;
uniform int u_root_node;
uniform vec4 u_vp;
uniform vec2 u_jitter;
uniform vec3 u_cam_pos;
uniform vec3 u_cam_forward;
uniform vec3 u_cam_right;
uniform vec3 u_cam_up;
uniform float u_tan_half;
uniform float u_aspect;
uniform float u_near;
uniform float u_far;
uniform vec3 u_sun_dir;
uniform vec3 u_sun_color;
uniform float u_sun_on;
uniform float u_sun_cast;
uniform vec3 u_ambient;
uniform vec3 u_sky;
uniform vec3 u_fill_dir;
uniform vec3 u_fill_color;
uniform int u_local_count;
uniform vec3 u_local_pos[8];
uniform vec3 u_local_dir[8];
uniform vec3 u_local_color[8];
uniform vec3 u_local_params[8];
out vec4 frag_color;

struct Hit {
    float t;
    vec3 pos;
    vec3 normal;
    vec3 color;
    float metallic;
    float roughness;
    vec3 emissive;
    float grid;
    int prim;
};

const float RT_PI = 3.14159265359;
float d_ggx(float NoH, float a) {
    float a2 = a * a;
    float d = NoH * NoH * (a2 - 1.0) + 1.0;
    return a2 / max(RT_PI * d * d, 1e-7);
}
float g_smith(float NoV, float NoL, float r) {
    float k = (r + 1.0);
    k = k * k / 8.0;
    return (NoV / (NoV * (1.0 - k) + k)) * (NoL / (NoL * (1.0 - k) + k));
}
vec3 f_schlick(float ct, vec3 F0) {
    return F0 + (vec3(1.0) - F0) * pow(clamp(1.0 - ct, 0.0, 1.0), 5.0);
}
vec3 pbr_brdf(vec3 N, vec3 V, vec3 L, vec3 albedo, float metallic, float roughness, vec3 F0) {
    float NoL = max(dot(N, L), 0.0);
    if (NoL <= 0.0) return vec3(0.0);
    vec3 H = normalize(V + L);
    float NoV = max(dot(N, V), 0.001);
    float NoH = max(dot(N, H), 0.0);
    float VoH = max(dot(V, H), 0.0);
    float a = max(roughness * roughness, 0.002);
    float D = d_ggx(NoH, a);
    float G = g_smith(NoV, NoL, roughness);
    vec3 F = f_schlick(VoH, F0);
    vec3 spec = (D * G * F) / max(4.0 * NoV * NoL, 1e-4);
    vec3 kd = (vec3(1.0) - F) * (1.0 - metallic);
    return (kd * albedo + spec) * NoL;
}

vec4 fetchPrim(int i) { return texelFetch(u_prims, ivec2(i % 1024, i / 1024), 0); }
vec4 fetchNode(int i) { return texelFetch(u_nodes, ivec2(i % 1024, i / 1024), 0); }

vec3 qrot(vec4 q, vec3 v) {
    vec3 u = q.xyz;
    float s = q.w;
    return 2.0 * dot(u, v) * u + (s * s - dot(u, u)) * v + 2.0 * s * cross(u, v);
}
float hash12(vec2 p) {
    vec3 p3 = fract(vec3(p.xyx) * 0.1031);
    p3 += dot(p3, p3.yzx + 33.33);
    return fract((p3.x + p3.y) * p3.z);
}
vec2 hash22(vec2 p) {
    vec3 p3 = fract(vec3(p.xyx) * vec3(0.1031, 0.1030, 0.0973));
    p3 += dot(p3, p3.yzx + 33.33);
    return fract((p3.xx + p3.yz) * p3.zy);
}
float ign(vec2 p) {
    return fract(52.9829189 * fract(dot(p, vec2(0.06711056, 0.00583715))));
}

bool aabb_intersect(vec3 ro, vec3 rd, vec3 bmin, vec3 bmax, float tmax, out float tnear) {
    vec3 s = vec3(rd.x >= 0.0 ? 1.0 : -1.0, rd.y >= 0.0 ? 1.0 : -1.0, rd.z >= 0.0 ? 1.0 : -1.0);
    vec3 inv = 1.0 / (s * max(abs(rd), vec3(1e-8)));
    vec3 t0 = (bmin - ro) * inv;
    vec3 t1 = (bmax - ro) * inv;
    vec3 tsm = min(t0, t1);
    vec3 tbg = max(t0, t1);
    float tmin = max(max(tsm.x, tsm.y), tsm.z);
    float tfar = min(min(tbg.x, tbg.y), tbg.z);
    tnear = tmin;
    return tfar >= max(tmin, 0.0) && tmin < tmax && tfar > 0.0;
}

bool hit_prim(int pi, vec3 ro, vec3 rd, float tmax, out Hit h) {
    int base = pi * 6;
    vec4 p0 = fetchPrim(base);
    vec4 p1 = fetchPrim(base + 1);
    vec4 p2 = fetchPrim(base + 2);
    vec4 p3 = fetchPrim(base + 3);
    vec4 p4 = fetchPrim(base + 4);
    vec4 p5 = fetchPrim(base + 5);
    vec3 center = p0.xyz;
    int type = int(p0.w + 0.5);
    vec3 col = p1.rgb;
    // Type 4 (triangle) reuses the material slots: p1.w = metallic,
    // p2.w = roughness, p3.xyz = vertex 1, p4.xyz = vertex 2.
    float metallic = clamp(type == 4 ? p1.w : p4.x, 0.0, 1.0);
    float roughness = clamp(type == 4 ? p2.w : p4.y, 0.03, 1.0);
    vec3 emissive = p5.rgb;
    vec3 halfv = p2.xyz;
    float grid = (type == 4) ? 0.0 : p2.w;
    vec4 q = p3;
    vec4 qc = vec4(-q.xyz, q.w);
    vec3 lo = qrot(qc, ro - center);
    vec3 ld = qrot(qc, rd);
    float best = tmax;
    vec3 ln = vec3(0.0, 1.0, 0.0);
    bool any = false;
    if (type == 4) {
        // Two-sided ray/triangle (Moller-Trumbore) in world space.
        vec3 v0 = center;
        vec3 v1 = p3.xyz;
        vec3 v2 = p4.xyz;
        vec3 e1 = v1 - v0;
        vec3 e2 = v2 - v0;
        vec3 pv = cross(rd, e2);
        float det = dot(e1, pv);
        if (abs(det) > 1e-12) {
            float inv_det = 1.0 / det;
            vec3 tv = ro - v0;
            float u = dot(tv, pv) * inv_det;
            if (u >= 0.0 && u <= 1.0) {
                vec3 qv = cross(tv, e1);
                float v = dot(rd, qv) * inv_det;
                if (v >= 0.0 && u + v <= 1.0) {
                    float t = dot(e2, qv) * inv_det;
                    if (t > 1e-4 && t < best) {
                        best = t;
                        vec3 fn = cross(e1, e2);
                        float fl = length(fn);
                        ln = fl > 1e-12 ? fn / fl : vec3(0.0, 1.0, 0.0);
                        any = true;
                    }
                }
            }
        }
    } else if (type == 0) {
        vec3 s = vec3(ld.x >= 0.0 ? 1.0 : -1.0, ld.y >= 0.0 ? 1.0 : -1.0, ld.z >= 0.0 ? 1.0 : -1.0);
        vec3 inv = 1.0 / (s * max(abs(ld), vec3(1e-8)));
        vec3 ta = (-halfv - lo) * inv;
        vec3 tb = (halfv - lo) * inv;
        vec3 tsm = min(ta, tb);
        vec3 tbg = max(ta, tb);
        float tn = max(max(tsm.x, tsm.y), tsm.z);
        float tf = min(min(tbg.x, tbg.y), tbg.z);
        if (tf >= max(tn, 0.0) && tn > 1e-4 && tn < best) {
            if (tn == tsm.x) ln = vec3(ld.x > 0.0 ? -1.0 : 1.0, 0.0, 0.0);
            else if (tn == tsm.y) ln = vec3(0.0, ld.y > 0.0 ? -1.0 : 1.0, 0.0);
            else ln = vec3(0.0, 0.0, ld.z > 0.0 ? -1.0 : 1.0);
            best = tn; any = true;
        }
    } else if (type == 1) {
        float r = halfv.x;
        float b = dot(lo, ld);
        float c = dot(lo, lo) - r * r;
        float disc = b * b - c;
        if (disc > 0.0) {
            float t = -b - sqrt(disc);
            if (t > 1e-4 && t < best) { best = t; ln = normalize(lo + ld * t); any = true; }
        }
    } else if (type == 2) {
        float r = halfv.x;
        float seg = max(0.0, halfv.y - r);
        float a = ld.x * ld.x + ld.z * ld.z;
        if (a > 1e-8) {
            float b = lo.x * ld.x + lo.z * ld.z;
            float c = lo.x * lo.x + lo.z * lo.z - r * r;
            float disc = b * b - a * c;
            if (disc >= 0.0) {
                float t = (-b - sqrt(disc)) / a;
                if (t > 1e-4 && t < best) {
                    float y = lo.y + ld.y * t;
                    if (y >= -seg && y <= seg) {
                        vec3 pp = lo + ld * t;
                        best = t; ln = normalize(vec3(pp.x, 0.0, pp.z)); any = true;
                    }
                }
            }
        }
        for (int k = 0; k < 2; ++k) {
            float cy = (k == 0) ? seg : -seg;
            vec3 co = lo - vec3(0.0, cy, 0.0);
            float b2 = dot(co, ld);
            float c2 = dot(co, co) - r * r;
            float d2 = b2 * b2 - c2;
            if (d2 > 0.0) {
                float t2 = -b2 - sqrt(d2);
                if (t2 > 1e-4 && t2 < best) { best = t2; ln = normalize(co + ld * t2); any = true; }
            }
        }
    } else {
        float hx = halfv.x, hy = halfv.y, hz = halfv.z;
        float T = 1.4 * hy;
        float tmin = -1e9;
        float tmaxp = best;
        vec3 nEnter = vec3(0.0, 1.0, 0.0);
        for (int k = 0; k < 5; ++k) {
            vec3 n;
            float c;
            if (k == 0) { n = vec3(T + hy, hx, 0.0); c = -hx * T; }
            else if (k == 1) { n = vec3(-(T + hy), hx, 0.0); c = -hx * T; }
            else if (k == 2) { n = vec3(0.0, hz, T + hy); c = -hz * T; }
            else if (k == 3) { n = vec3(0.0, hz, -(T + hy)); c = -hz * T; }
            else { n = vec3(0.0, -1.0, 0.0); c = -hy; }
            float a = dot(n, ld);
            float b = dot(n, lo) + c;
            if (abs(a) < 1e-9) {
                if (b > 0.0) { tmin = 1e9; tmaxp = -1e9; break; }
            } else {
                float t = -b / a;
                if (a < 0.0) { if (t > tmin) { tmin = t; nEnter = n; } }
                else { if (t < tmaxp) tmaxp = t; }
            }
        }
        if (tmaxp >= max(tmin, 0.0) && tmin > 1e-4 && tmin < best) {
            best = tmin; ln = normalize(nEnter); any = true;
        }
    }
    if (!any) return false;
    h.t = best;
    h.pos = ro + rd * best;
    h.normal = (type == 4) ? normalize(ln) : normalize(qrot(q, ln));
    h.color = col;
    h.metallic = metallic;
    h.roughness = roughness;
    h.emissive = emissive;
    h.grid = grid;
    h.prim = pi;
    return true;
}

bool hit_scene(vec3 ro, vec3 rd, float tmax, out Hit h) {
    h.t = tmax;
    h.prim = -1;
    if (u_root_node < 0) return false;
    int stack[40];
    int sp = 0;
    stack[sp++] = u_root_node;
    bool found = false;
    while (sp > 0) {
        int ni = stack[--sp];
        vec4 n0 = fetchNode(ni * 2);
        vec4 n1 = fetchNode(ni * 2 + 1);
        float tn;
        if (!aabb_intersect(ro, rd, n0.xyz, n1.xyz, h.t, tn)) continue;
        // Leaf nodes store count (> 0) in n1.w; internal nodes store
        // -(right + 1) so the two cases can never be confused.
        if (n1.w > 0.0) {
            int count = int(n1.w + 0.5);
            int first = int(n0.w + 0.5);
            for (int i = 0; i < count; ++i) {
                Hit ph;
                if (hit_prim(first + i, ro, rd, h.t, ph)) {
                    h = ph;
                    found = true;
                }
            }
        } else {
            int left = int(n0.w + 0.5);
            int right = int(-n1.w + 0.5) - 1;
            if (sp < 38) {
                stack[sp++] = right;
                stack[sp++] = left;
            }
        }
    }
    return found;
}

vec3 cosine_hemisphere(vec3 n, vec2 u) {
    float r = sqrt(u.x);
    float phi = 6.2831853 * u.y;
    vec3 a = abs(n.y) < 0.99 ? vec3(0.0, 1.0, 0.0) : vec3(1.0, 0.0, 0.0);
    vec3 tu = normalize(cross(a, n));
    vec3 tv = cross(n, tu);
    return normalize(tu * (r * cos(phi)) + tv * (r * sin(phi)) + n * sqrt(max(0.0, 1.0 - u.x)));
}
vec3 jitter_cone(vec3 dir, float cos_max, vec2 u) {
    float phi = 6.2831853 * u.x;
    float ct = mix(cos_max, 1.0, u.y);
    float st = sqrt(max(0.0, 1.0 - ct * ct));
    vec3 a = abs(dir.y) < 0.99 ? vec3(0.0, 1.0, 0.0) : vec3(1.0, 0.0, 0.0);
    vec3 tu = normalize(cross(a, dir));
    vec3 tv = cross(dir, tu);
    return normalize(tu * (st * cos(phi)) + tv * (st * sin(phi)) + dir * ct);
}

vec3 sky_color(vec3 rd) {
    vec3 col = u_sky;
    if (u_sun_on > 0.5) {
        float ct = dot(rd, u_sun_dir);
        float ang = acos(clamp(ct, -1.0, 1.0));
        const float core_r = 0.0355;
        const float halo_r = 0.0755;
        float halo = 1.0 - smoothstep(halo_r * 0.45, halo_r, ang);
        col = mix(col, u_sun_color, clamp(halo * 0.20, 0.0, 1.0));
        float core = 1.0 - smoothstep(core_r * 0.92, core_r, ang);
        col = mix(col, u_sun_color, clamp(core * 0.95, 0.0, 1.0));
        col += u_sun_color * 0.08 * exp(-ang * 6.0);
    }
    return col;
}

vec3 grid_albedo(vec3 albedo, Hit h) {
    if (h.grid < 0.5 || h.normal.y < 0.5) return albedo;
    if (abs(h.pos.x) > 20.0 || abs(h.pos.z) > 20.0) return albedo;
    vec2 fr = abs(fract(h.pos.xz + 0.5) - 0.5);
    float hw = max(0.012, h.t * 2.0 * u_tan_half / max(u_vp.w, 1.0) * 0.8);
    float lx = 1.0 - smoothstep(hw * 0.5, hw, fr.x);
    float lz = 1.0 - smoothstep(hw * 0.5, hw, fr.y);
    return mix(albedo, vec3(0.22, 0.25, 0.32), max(lx, lz) * 0.9);
}

vec3 shade_direct(Hit h, vec3 N, vec3 V, vec3 albedo, bool with_ao) {
    float ndl = max(dot(N, u_sun_dir), 0.0);
    float vis = 0.0;
    if (ndl > 0.0 && u_sun_on > 0.5) {
        if (u_sun_cast > 0.5) {
            const int NS = 4;
            float seed = ign(gl_FragCoord.xy);
            vec3 origin = h.pos + N * 0.002;
            for (int i = 0; i < NS; ++i) {
                vec2 u = hash22(vec2(float(i) * 1.37 + seed * 19.1, float(i) * 2.71 + seed * 7.3));
                vec3 sd = jitter_cone(u_sun_dir, 0.9990, u);
                Hit sh;
                if (!hit_scene(origin, sd, 90.0, sh)) vis += 1.0;
            }
            vis /= float(NS);
        } else {
            vis = 1.0;
        }
    }
    float ao = 1.0;
    if (with_ao) {
        const int NA = 2;
        float seed = ign(gl_FragCoord.yx + vec2(13.0, 7.0));
        float occ = 0.0;
        for (int i = 0; i < NA; ++i) {
            vec2 u = hash22(vec2(float(i) * 5.13 + seed * 31.7, seed * 17.3 + float(i) * 2.1));
            vec3 d = cosine_hemisphere(N, u);
            Hit ah;
            if (hit_scene(h.pos + N * 0.004, d, 4.0, ah)) {
                occ += 1.0 - smoothstep(0.15, 4.0, ah.t) * 0.75;
            }
        }
        ao = 1.0 - occ / float(NA) * 0.8;
    }
    // PBR metallic-roughness: GGX direct key(fill) + diffuse/spec ambient + emissive.
    vec3 F0 = mix(vec3(0.04), albedo, h.metallic);
    vec3 col = vec3(0.0);
    col += pbr_brdf(N, V, u_sun_dir, albedo, h.metallic, h.roughness, F0) * u_sun_color * vis;
    col += pbr_brdf(N, V, u_fill_dir, albedo, h.metallic, h.roughness, F0) * u_fill_color;
    for (int li = 0; li < 8; ++li) {
        if (li >= u_local_count) break;
        vec3 ld = u_local_pos[li] - h.pos;
        float ldist = length(ld);
        vec3 L = ld / max(ldist, 1e-4);
        float lr = max(u_local_params[li].x, 1e-4);
        float att = clamp(1.0 - pow(ldist / lr, 4.0), 0.0, 1.0);
        att = att * att / (ldist * ldist + 1.0);
        float spot = 1.0;
        if (u_local_params[li].y > -1.0) spot = smoothstep(u_local_params[li].y, u_local_params[li].z, dot(-L, u_local_dir[li]));
        col += pbr_brdf(N, V, L, albedo, h.metallic, h.roughness, F0) * u_local_color[li] * att * spot;
    }
    vec3 amb = u_ambient * (0.6 + 0.4 * ao) + u_sky * (0.28 * ao) * (0.5 + 0.5 * N.y);
    col += albedo * (1.0 - h.metallic) * amb;
    col += F0 * amb * (1.0 - h.roughness * 0.75);
    col += h.emissive;
    return col;
}

vec3 shade_primary(vec3 ro, vec3 rd, Hit h) {
    vec3 N = h.normal;
    if (dot(N, rd) > 0.0) N = -N;
    vec3 V = -rd;
    vec3 albedo = grid_albedo(h.color, h);
    vec3 col = shade_direct(h, N, V, albedo, true);
    // Fresnel-weighted environment reflection: metals reflect strongly and
    // tint the reflection with F0; rough surfaces blur the bounce cone.
    float NoV = max(dot(N, V), 0.0);
    vec3 F0 = mix(vec3(0.04), albedo, h.metallic);
    vec3 F = f_schlick(NoV, F0);
    vec3 Fw = clamp(F * (1.0 - h.roughness * 0.8) * 1.5, 0.0, 0.9);
    if (max(Fw.r, max(Fw.g, Fw.b)) > 0.004) {
        vec3 R = reflect(rd, N);
        float seed = ign(gl_FragCoord.xy + vec2(3.7, 9.1));
        vec2 u = hash22(vec2(seed * 23.1 + float(h.prim) * 3.3, seed * 11.7));
        float blur = h.grid > 0.5 ? 0.06 : clamp(h.roughness * 1.1, 0.02, 1.2);
        vec3 rdir = jitter_cone(R, cos(blur), u);
        if (dot(rdir, N) < 0.01) rdir = R;
        vec3 rori = h.pos + N * 0.004;
        vec3 rcol;
        Hit rh;
        if (hit_scene(rori, rdir, 60.0, rh)) {
            vec3 rN = rh.normal;
            if (dot(rN, rdir) > 0.0) rN = -rN;
            rcol = shade_direct(rh, rN, -rdir, grid_albedo(rh.color, rh), false);
        } else {
            rcol = sky_color(rdir);
        }
        col = col * (vec3(1.0) - Fw) + rcol * Fw;
    }
    return col;
}

void main() {
    vec2 ndc = (gl_FragCoord.xy + u_jitter - u_vp.xy) / max(u_vp.zw, vec2(1.0)) * 2.0 - 1.0;
    vec3 rd = normalize(u_cam_forward + u_cam_right * (ndc.x * u_aspect * u_tan_half) + u_cam_up * (ndc.y * u_tan_half));
    vec3 ro = u_cam_pos;
    Hit h;
    vec3 col;
    float depth = 1.0;
    if (hit_scene(ro, rd, u_far, h)) {
        col = shade_primary(ro, rd, h);
        float viewz = max(h.t * dot(rd, u_cam_forward), u_near);
        float ndcz = (u_far + u_near) / (u_far - u_near) - (2.0 * u_far * u_near) / ((u_far - u_near) * viewz);
        depth = clamp(ndcz * 0.5 + 0.5, 0.0, 1.0);
    } else {
        col = sky_color(rd);
    }
    frag_color = vec4(clamp(col, 0.0, 1.0), 1.0);
    gl_FragDepth = depth;
}
)GLSL";

#ifdef _WIN32
typedef void (APIENTRY *PFNRAYUNIFORM4F)(int, float, float, float, float);
typedef void (APIENTRY *PFNRAYUNIFORM2F)(int, float, float);
typedef void (APIENTRY *PFNRAYUNIFORM3FV)(int, int, const float*);
typedef void (APIENTRY *PFNRAYACTIVETEXTURE)(unsigned int);
typedef int (APIENTRY *PFNRAYGETATTRIBLOCATION)(unsigned int, const char*);
#endif

struct RayProgram {
    unsigned int program{0};
    bool ok{false}, tried{false};
    int u_prims{-1}, u_nodes{-1}, u_root{-1}, u_vp{-1}, u_jitter{-1};
    int u_cam_pos{-1}, u_cam_fwd{-1}, u_cam_right{-1}, u_cam_up{-1};
    int u_tan{-1}, u_aspect{-1}, u_near{-1}, u_far{-1};
    int u_sun_dir{-1}, u_sun_color{-1}, u_sun_on{-1}, u_sun_cast{-1};
    int u_ambient{-1}, u_sky{-1}, u_fill_dir{-1}, u_fill_color{-1};
    int u_local_count{-1}, u_local_pos{-1}, u_local_dir{-1}, u_local_color{-1}, u_local_params{-1};
    int a_pos{-1};
#ifdef _WIN32
    PFNGLCREATEPROGRAM pCreate{nullptr};
    PFNGLCREATESHADER pCreateShader{nullptr};
    PFNGLSHADERSOURCE pShaderSource{nullptr};
    PFNGLCOMPILESHADER pCompile{nullptr};
    PFNGLATTACHSHADER pAttach{nullptr};
    PFNGLLINKPROGRAM pLink{nullptr};
    PFNGLUSEPROGRAM pUse{nullptr};
    PFNGLGETUNIFORMLOCATION pGetLoc{nullptr};
    PFNGLUNIFORM3F pUniform3{nullptr};
    PFNRAYUNIFORM4F pUniform4{nullptr};
    PFNRAYUNIFORM2F pUniform2{nullptr};
    PFNRAYUNIFORM3FV pUniform3v{nullptr};
    PFNGLUNIFORM1F pUniform1f{nullptr};
    PFNGLUNIFORM1I pUniform1i{nullptr};
    PFNGLGETPROGRAMIV pGetProgIv{nullptr};
    PFNGLGETSHADERIV pGetShaderIv{nullptr};
    PFNGLGETPROGRAMINFOLOG pGetProgLog{nullptr};
    PFNGLGETSHADERINFOLOG pGetShaderLog{nullptr};
    PFNGLGENVERTEXARRAYS pGenVAO{nullptr};
    PFNGLBINDVERTEXARRAY pBindVAO{nullptr};
    PFNGLENABLEVERTEXATTRIBARRAY pEnableAttrib{nullptr};
    PFNGLDISABLEVERTEXATTRIBARRAY pDisableAttrib{nullptr};
    PFNGLVERTEXATTRIBPOINTER pAttribPointer{nullptr};
    PFNGLDRAWARRAYS pDrawArrays{nullptr};
    PFNGLGENBUFFERS pGenBuffers{nullptr};
    PFNGLBINDBUFFER pBindBuffer{nullptr};
    PFNGLBUFFERDATA pBufferData{nullptr};
    PFNRAYGETATTRIBLOCATION pGetAttrib{nullptr};
    PFNRAYACTIVETEXTURE pActiveTexture{nullptr};
    unsigned int vao{0}, vbo{0};

    bool load() {
        auto get = [](const char* n) { return shader_gl_proc(n); };
        pCreate = reinterpret_cast<PFNGLCREATEPROGRAM>(get("glCreateProgram"));
        pCreateShader = reinterpret_cast<PFNGLCREATESHADER>(get("glCreateShader"));
        pShaderSource = reinterpret_cast<PFNGLSHADERSOURCE>(get("glShaderSource"));
        pCompile = reinterpret_cast<PFNGLCOMPILESHADER>(get("glCompileShader"));
        pAttach = reinterpret_cast<PFNGLATTACHSHADER>(get("glAttachShader"));
        pLink = reinterpret_cast<PFNGLLINKPROGRAM>(get("glLinkProgram"));
        pUse = reinterpret_cast<PFNGLUSEPROGRAM>(get("glUseProgram"));
        pGetLoc = reinterpret_cast<PFNGLGETUNIFORMLOCATION>(get("glGetUniformLocation"));
        pUniform3 = reinterpret_cast<PFNGLUNIFORM3F>(get("glUniform3f"));
        pUniform4 = reinterpret_cast<PFNRAYUNIFORM4F>(get("glUniform4f"));
        pUniform2 = reinterpret_cast<PFNRAYUNIFORM2F>(get("glUniform2f"));
        pUniform3v = reinterpret_cast<PFNRAYUNIFORM3FV>(get("glUniform3fv"));
        pUniform1f = reinterpret_cast<PFNGLUNIFORM1F>(get("glUniform1f"));
        pUniform1i = reinterpret_cast<PFNGLUNIFORM1I>(get("glUniform1i"));
        pGetProgIv = reinterpret_cast<PFNGLGETPROGRAMIV>(get("glGetProgramiv"));
        pGetShaderIv = reinterpret_cast<PFNGLGETSHADERIV>(get("glGetShaderiv"));
        pGetProgLog = reinterpret_cast<PFNGLGETPROGRAMINFOLOG>(get("glGetProgramInfoLog"));
        pGetShaderLog = reinterpret_cast<PFNGLGETSHADERINFOLOG>(get("glGetShaderInfoLog"));
        pGenVAO = reinterpret_cast<PFNGLGENVERTEXARRAYS>(get("glGenVertexArrays"));
        pBindVAO = reinterpret_cast<PFNGLBINDVERTEXARRAY>(get("glBindVertexArray"));
        pEnableAttrib = reinterpret_cast<PFNGLENABLEVERTEXATTRIBARRAY>(get("glEnableVertexAttribArray"));
        pDisableAttrib = reinterpret_cast<PFNGLDISABLEVERTEXATTRIBARRAY>(get("glDisableVertexAttribArray"));
        pAttribPointer = reinterpret_cast<PFNGLVERTEXATTRIBPOINTER>(get("glVertexAttribPointer"));
        pDrawArrays = reinterpret_cast<PFNGLDRAWARRAYS>(get("glDrawArrays"));
        pGenBuffers = reinterpret_cast<PFNGLGENBUFFERS>(get("glGenBuffers"));
        pBindBuffer = reinterpret_cast<PFNGLBINDBUFFER>(get("glBindBuffer"));
        pBufferData = reinterpret_cast<PFNGLBUFFERDATA>(get("glBufferData"));
        pGetAttrib = reinterpret_cast<PFNRAYGETATTRIBLOCATION>(get("glGetAttribLocation"));
        pActiveTexture = reinterpret_cast<PFNRAYACTIVETEXTURE>(get("glActiveTexture"));
        if (!pActiveTexture) pActiveTexture = reinterpret_cast<PFNRAYACTIVETEXTURE>(get("glActiveTextureARB"));
        return pCreate && pCreateShader && pShaderSource && pCompile && pAttach && pLink && pUse && pGetLoc &&
               pUniform3 && pUniform4 && pUniform2 && pUniform3v && pUniform1f && pUniform1i && pGetProgIv && pGetShaderIv && pGetProgLog &&
               pGetShaderLog && pGenVAO && pBindVAO && pEnableAttrib && pDisableAttrib && pAttribPointer &&
               pDrawArrays && pGenBuffers && pBindBuffer && pBufferData && pGetAttrib && pActiveTexture;
    }
    bool compile_one(unsigned int type, const char* src, unsigned int& out) {
        out = pCreateShader(type);
        if (!out) return false;
        pShaderSource(out, 1, &src, nullptr);
        pCompile(out);
        int status = 0; pGetShaderIv(out, 0x8B81, &status);
        if (!status) {
            char buf[2048]{};
            pGetShaderLog(out, 2048, nullptr, buf);
            std::fprintf(stderr, "[RayTrace] compile failed: %s\n", buf);
            return false;
        }
        return true;
    }
    bool ensure() {
        if (tried) return ok;
        tried = true;
#ifdef _WIN32
        if (!load()) { std::fprintf(stderr, "[RayTrace] entry points unavailable\n"); return false; }
        unsigned int vs = 0, fs = 0;
        if (!compile_one(0x8B31, kRayVertexShader, vs)) return false;
        if (!compile_one(0x8B30, kRayFragmentShader, fs)) return false;
        program = pCreate();
        if (!program) return false;
        pAttach(program, vs); pAttach(program, fs);
        pLink(program);
        int status = 0; pGetProgIv(program, 0x8B82, &status);
        if (!status) {
            char buf[2048]{};
            pGetProgLog(program, 2048, nullptr, buf);
            std::fprintf(stderr, "[RayTrace] link failed: %s\n", buf);
            return false;
        }
        u_prims = pGetLoc(program, "u_prims"); u_nodes = pGetLoc(program, "u_nodes");
        u_root = pGetLoc(program, "u_root_node"); u_vp = pGetLoc(program, "u_vp");
        u_jitter = pGetLoc(program, "u_jitter");
        u_cam_pos = pGetLoc(program, "u_cam_pos"); u_cam_fwd = pGetLoc(program, "u_cam_forward");
        u_cam_right = pGetLoc(program, "u_cam_right"); u_cam_up = pGetLoc(program, "u_cam_up");
        u_tan = pGetLoc(program, "u_tan_half"); u_aspect = pGetLoc(program, "u_aspect");
        u_near = pGetLoc(program, "u_near"); u_far = pGetLoc(program, "u_far");
        u_sun_dir = pGetLoc(program, "u_sun_dir"); u_sun_color = pGetLoc(program, "u_sun_color");
        u_sun_on = pGetLoc(program, "u_sun_on"); u_sun_cast = pGetLoc(program, "u_sun_cast");
        u_ambient = pGetLoc(program, "u_ambient"); u_sky = pGetLoc(program, "u_sky");
        u_fill_dir = pGetLoc(program, "u_fill_dir"); u_fill_color = pGetLoc(program, "u_fill_color");
        u_local_count = pGetLoc(program, "u_local_count");
        u_local_pos = pGetLoc(program, "u_local_pos[0]");
        u_local_dir = pGetLoc(program, "u_local_dir[0]");
        u_local_color = pGetLoc(program, "u_local_color[0]");
        u_local_params = pGetLoc(program, "u_local_params[0]");
        a_pos = pGetAttrib(program, "a_pos");
        if (a_pos < 0) { std::fprintf(stderr, "[RayTrace] missing a_pos attribute\n"); return false; }
        pGenVAO(1, &vao);
        if (!vao) { std::fprintf(stderr, "[RayTrace] VAO gen failed\n"); return false; }
        pGenBuffers(1, &vbo);
        if (!vbo) { std::fprintf(stderr, "[RayTrace] VBO gen failed\n"); return false; }
        const float quad[12] = {-1,-1, 1,-1, 1,1, -1,-1, 1,1, -1,1};
        pBindBuffer(0x8892, vbo);
        pBufferData(0x8892, sizeof(quad), quad, 0x88E4);
        pBindBuffer(0x8892, 0);
        ok = true;
        return true;
#else
        return false;
#endif
    }
#else
    bool ensure() { return false; }
#endif
};

struct RayRenderer {
    RayProgram prog;
    unsigned int prim_tex{0}, node_tex{0};
    int prim_w{0}, prim_h{0}, node_w{0}, node_h{0};

    static void upload(unsigned int& tex, int& tw, int& th, const std::vector<float>& data, int w, int h) {
        if (!tex) glGenTextures(1, &tex);
        glBindTexture(GL_TEXTURE_2D, tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, 0x8814 /*GL_RGBA32F*/, w, h, 0, GL_RGBA, GL_FLOAT, data.data());
        glBindTexture(GL_TEXTURE_2D, 0);
        tw = w; th = h;
    }

    bool draw(const crumblt::ecs::WorldSnapshot& snap, const RayTraceCamera& cam, const RayTraceOptions& opts) {
#ifdef _WIN32
        if (!prog.ensure()) return false;
        const Scene scene = Scene::build(snap, opts);
        const int kTexW = 1024;
        // Pack primitives: 6 RGBA texels each (geometry + PBR material).
        {
            const int texels = std::max(1, static_cast<int>(scene.prims.size()) * 6);
            const int w = kTexW;
            const int h = (texels + w - 1) / w;
            std::vector<float> data(static_cast<size_t>(w) * h * 4, 0.0f);
            for (size_t i = 0; i < scene.prims.size(); ++i) {
                const Prim& p = scene.prims[i];
                float* t = &data[i * 24];
                if (p.type == 4.0f) {
                    // Triangle: p0 = v0,type | p1 = color,metallic | p2 = 0,roughness
                    //           p3 = v1 | p4 = v2 | p5 = emissive
                    t[0] = p.center[0]; t[1] = p.center[1]; t[2] = p.center[2]; t[3] = p.type;
                    t[4] = p.color[0]; t[5] = p.color[1]; t[6] = p.color[2]; t[7] = p.metallic;
                    t[8] = 0.0f; t[9] = 0.0f; t[10] = 0.0f; t[11] = p.roughness;
                    t[12] = p.v1[0]; t[13] = p.v1[1]; t[14] = p.v1[2]; t[15] = 0.0f;
                    t[16] = p.v2[0]; t[17] = p.v2[1]; t[18] = p.v2[2]; t[19] = 0.0f;
                } else {
                    t[0] = p.center[0]; t[1] = p.center[1]; t[2] = p.center[2]; t[3] = p.type;
                    t[4] = p.color[0]; t[5] = p.color[1]; t[6] = p.color[2]; t[7] = 0.0f;
                    t[8] = p.half[0]; t[9] = p.half[1]; t[10] = p.half[2]; t[11] = p.flags;
                    t[12] = p.q[0]; t[13] = p.q[1]; t[14] = p.q[2]; t[15] = p.q[3];
                    t[16] = p.metallic; t[17] = p.roughness; t[18] = 0.0f; t[19] = 0.0f;
                }
                t[20] = p.emissive[0]; t[21] = p.emissive[1]; t[22] = p.emissive[2]; t[23] = 1.0f;
            }
            upload(prim_tex, prim_w, prim_h, data, w, h);
        }
        // Pack BVH nodes: 2 RGBA texels each (leaf if count > 0).
        {
            const int texels = std::max(1, static_cast<int>(scene.nodes.size()) * 2);
            const int w = kTexW;
            const int h = (texels + w - 1) / w;
            std::vector<float> data(static_cast<size_t>(w) * h * 4, 0.0f);
            for (size_t i = 0; i < scene.nodes.size(); ++i) {
                const Node& n = scene.nodes[i];
                float* t = &data[i * 8];
                const bool leaf = n.count > 0;
                t[0] = n.bmin[0]; t[1] = n.bmin[1]; t[2] = n.bmin[2];
                t[3] = static_cast<float>(leaf ? n.first : n.left);
                t[4] = n.bmax[0]; t[5] = n.bmax[1]; t[6] = n.bmax[2];
                t[7] = static_cast<float>(leaf ? n.count : -(n.right + 1));
            }
            upload(node_tex, node_w, node_h, data, w, h);
        }
        // Camera basis (matches gluLookAt: s = f x up, u = s x f).
        const crumblt::math::Vec3 fwd = (cam.target - cam.pos).length() > 1e-6f
            ? (cam.target - cam.pos) * (1.0f / (cam.target - cam.pos).length())
            : crumblt::math::Vec3{0.0f, 0.0f, -1.0f};
        crumblt::math::Vec3 right = vec_cross(fwd, crumblt::math::Vec3{0.0f, 1.0f, 0.0f});
        if (right.length() < 1e-5f) right = crumblt::math::Vec3{1.0f, 0.0f, 0.0f};
        right = right * (1.0f / right.length());
        const crumblt::math::Vec3 up = vec_cross(right, fwd);
        const crumblt::math::Vec3 sun_dir = key_light_direction();
        crumblt::math::Vec3 fill = crumblt::math::Vec3{0.75f, -0.10f, 0.45f};
        fill = fill * (1.0f / fill.length());
        const crumblt::ecs::RoomSettings& rs = snap.room_settings;
        const float ambient[3] = {rs.lighting_ambient.x + rs.lighting_key_ambient.x,
                                  rs.lighting_ambient.y + rs.lighting_key_ambient.y,
                                  rs.lighting_ambient.z + rs.lighting_key_ambient.z};
        const float sun_on = g_sun_intensity > 0.001f ? 1.0f : 0.0f;
        const float tan_half = std::tan(cam.fov_y_deg * 0.5f * 3.1415926535f / 180.0f);
        const float aspect = cam.aspect > 0.0f ? cam.aspect : 1.0f;

        const unsigned int kUnit0 = 0x84C0, kUnit2 = 0x84C2, kUnit3 = 0x84C3;
        GLint prev_active = static_cast<GLint>(kUnit0);
        glGetIntegerv(0x84E0 /*GL_ACTIVE_TEXTURE*/, &prev_active);
        prog.pActiveTexture(kUnit2);
        GLint prev_bind2 = 0; glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev_bind2);
        prog.pActiveTexture(kUnit3);
        GLint prev_bind3 = 0; glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev_bind3);

        glPushAttrib(GL_ENABLE_BIT | GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_SCISSOR_BIT |
                     GL_CURRENT_BIT | GL_VIEWPORT_BIT | GL_LIGHTING_BIT);
        glDisable(GL_LIGHTING);
        glDisable(GL_COLOR_MATERIAL);
        glDisable(GL_BLEND);
        glDisable(GL_ALPHA_TEST);
        glDisable(GL_CULL_FACE);
        glDisable(GL_TEXTURE_2D);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glEnable(GL_DEPTH_TEST);
        glDepthFunc(GL_LEQUAL);
        glDepthMask(GL_TRUE);
        glViewport(cam.vp_x, cam.vp_y, cam.vp_w, cam.vp_h);
        glClear(GL_DEPTH_BUFFER_BIT);

        prog.pUse(prog.program);
        prog.pActiveTexture(kUnit2);
        glBindTexture(GL_TEXTURE_2D, prim_tex);
        prog.pUniform1i(prog.u_prims, 2);
        prog.pActiveTexture(kUnit3);
        glBindTexture(GL_TEXTURE_2D, node_tex);
        prog.pUniform1i(prog.u_nodes, 3);

        if (prog.u_root >= 0) prog.pUniform1i(prog.u_root, scene.root);
        if (prog.u_vp >= 0) prog.pUniform4(prog.u_vp, static_cast<float>(cam.vp_x), static_cast<float>(cam.vp_y),
                                           static_cast<float>(cam.vp_w), static_cast<float>(cam.vp_h));
        if (prog.u_jitter >= 0) prog.pUniform2(prog.u_jitter, aa_jitter_px_x(), aa_jitter_px_y());
        if (prog.u_cam_pos >= 0) prog.pUniform3(prog.u_cam_pos, cam.pos.x, cam.pos.y, cam.pos.z);
        if (prog.u_cam_fwd >= 0) prog.pUniform3(prog.u_cam_fwd, fwd.x, fwd.y, fwd.z);
        if (prog.u_cam_right >= 0) prog.pUniform3(prog.u_cam_right, right.x, right.y, right.z);
        if (prog.u_cam_up >= 0) prog.pUniform3(prog.u_cam_up, up.x, up.y, up.z);
        if (prog.u_tan >= 0) prog.pUniform1f(prog.u_tan, tan_half);
        if (prog.u_aspect >= 0) prog.pUniform1f(prog.u_aspect, aspect);
        if (prog.u_near >= 0) prog.pUniform1f(prog.u_near, cam.near_z);
        if (prog.u_far >= 0) prog.pUniform1f(prog.u_far, cam.far_z);
        if (prog.u_sun_dir >= 0) prog.pUniform3(prog.u_sun_dir, sun_dir.x, sun_dir.y, sun_dir.z);
        const float sc[3] = {g_sun_color_r * g_sun_intensity, g_sun_color_g * g_sun_intensity, g_sun_color_b * g_sun_intensity};
        if (prog.u_sun_color >= 0) prog.pUniform3(prog.u_sun_color, sc[0], sc[1], sc[2]);
        if (prog.u_sun_on >= 0) prog.pUniform1f(prog.u_sun_on, sun_on);
        if (prog.u_sun_cast >= 0) prog.pUniform1f(prog.u_sun_cast, g_sun_cast_shadows ? 1.0f : 0.0f);
        if (prog.u_ambient >= 0) prog.pUniform3(prog.u_ambient, ambient[0], ambient[1], ambient[2]);
        if (prog.u_sky >= 0) prog.pUniform3(prog.u_sky, rs.lighting_sky.x, rs.lighting_sky.y, rs.lighting_sky.z);
        if (prog.u_fill_dir >= 0) prog.pUniform3(prog.u_fill_dir, fill.x, fill.y, fill.z);
        if (prog.u_fill_color >= 0) prog.pUniform3(prog.u_fill_color, 0.22f, 0.24f, 0.28f);
        const int local_count = static_cast<int>(std::min<size_t>(scene.lights.size(), static_cast<size_t>(kMaxLocalLights)));
        if (prog.u_local_count >= 0) prog.pUniform1i(prog.u_local_count, local_count);
        if (local_count > 0) {
            float lp[kMaxLocalLights][3]{}, ld[kMaxLocalLights][3]{}, lc[kMaxLocalLights][3]{}, lpar[kMaxLocalLights][3]{};
            for (int i = 0; i < local_count; ++i) {
                for (int k = 0; k < 3; ++k) {
                    lp[i][k] = scene.lights[static_cast<size_t>(i)].pos[k];
                    ld[i][k] = scene.lights[static_cast<size_t>(i)].dir[k];
                    lc[i][k] = scene.lights[static_cast<size_t>(i)].color[k];
                    lpar[i][k] = scene.lights[static_cast<size_t>(i)].params[k];
                }
            }
            if (prog.u_local_pos >= 0) prog.pUniform3v(prog.u_local_pos, local_count, &lp[0][0]);
            if (prog.u_local_dir >= 0) prog.pUniform3v(prog.u_local_dir, local_count, &ld[0][0]);
            if (prog.u_local_color >= 0) prog.pUniform3v(prog.u_local_color, local_count, &lc[0][0]);
            if (prog.u_local_params >= 0) prog.pUniform3v(prog.u_local_params, local_count, &lpar[0][0]);
        }

        prog.pBindVAO(prog.vao);
        prog.pBindBuffer(0x8892, prog.vbo);
        prog.pEnableAttrib(static_cast<unsigned int>(prog.a_pos));
        prog.pAttribPointer(static_cast<unsigned int>(prog.a_pos), 2, 0x1406 /*GL_FLOAT*/, 0, 8, nullptr);
        prog.pDrawArrays(0x0004 /*GL_TRIANGLES*/, 0, 6);
        prog.pDisableAttrib(static_cast<unsigned int>(prog.a_pos));
        prog.pBindBuffer(0x8892, 0);
        prog.pBindVAO(0);
        prog.pUse(0);
        glPopAttrib();

        prog.pActiveTexture(kUnit3);
        glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prev_bind3));
        prog.pActiveTexture(kUnit2);
        glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prev_bind2));
        if (prev_active != static_cast<GLint>(kUnit0))
            prog.pActiveTexture(static_cast<unsigned int>(prev_active));
        return true;
#else
        (void)snap; (void)cam; (void)opts;
        return false;
#endif
    }
};

} // namespace raytrace_detail

// Renders the whole scene into the current viewport rect (cam.vp_*).
// Caller must have applied sun/post state from the same snapshot; run the
// normal screen-space post pass afterwards for fog/vignette/grade etc.
inline bool render_raytraced_scene(const crumblt::ecs::WorldSnapshot& snap,
                                   const RayTraceCamera& cam,
                                   const RayTraceOptions& opts = RayTraceOptions{}) {
#ifdef _WIN32
    static raytrace_detail::RayRenderer renderer;
    return renderer.draw(snap, cam, opts);
#else
    (void)snap; (void)cam; (void)opts;
    return false;
#endif
}

} // namespace crumblt::render
