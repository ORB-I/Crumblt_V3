#include "crumblt/core/avatar_render.hpp"

#include "crumblt/core/assets.hpp"
#include "crumblt/core/avatar_animation.hpp"
#include "crumblt/core/avatar_model.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <iostream>
#include <memory>
#include <mutex>
#include <system_error>
#include <unordered_map>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <GL/gl.h>
#ifndef GL_TEXTURE_GEN_S
#define GL_TEXTURE_GEN_S 0x0C60
#define GL_TEXTURE_GEN_T 0x0C61
#define GL_TEXTURE_GEN_R 0x0C62
#define GL_TEXTURE_GEN_Q 0x0C63
#endif
#ifndef GL_CLAMP_TO_EDGE
#define GL_CLAMP_TO_EDGE 0x812F
#endif
#else
#include <limits.h>
#include <unistd.h>
#endif

namespace crumblt::avatar {

namespace {

namespace fs = std::filesystem;

constexpr size_t kMaxAvatarAssetPathBytes = 1024;
constexpr uintmax_t kMaxAvatarAssetFileBytes = 64ull * 1024ull * 1024ull;

bool reserved_device_component(const std::string& component) {
    const size_t dot = component.find('.');
    std::string stem = component.substr(0, dot);
    for (char& c : stem) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    if (stem == "CON" || stem == "PRN" || stem == "AUX" || stem == "NUL") return true;
    if (stem.size() == 4 && (stem.rfind("COM", 0) == 0 || stem.rfind("LPT", 0) == 0) &&
        stem[3] >= '1' && stem[3] <= '9') {
        return true;
    }
    return false;
}

fs::path executable_directory() {
#ifdef _WIN32
    char buf[MAX_PATH * 4]{};
    const DWORD n = GetModuleFileNameA(nullptr, buf, static_cast<DWORD>(sizeof(buf)));
    if (n > 0 && n < sizeof(buf)) {
        return fs::path(std::string(buf, n)).parent_path();
    }
#else
    char buf[4096]{};
    const ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n > 0) {
        return fs::path(std::string(buf, static_cast<size_t>(n))).parent_path();
    }
#endif
    return {};
}

bool hash_equal_ci(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        char ca = a[i];
        char cb = b[i];
        if (ca >= 'A' && ca <= 'Z') ca = static_cast<char>(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = static_cast<char>(cb - 'A' + 'a');
        if (ca != cb) return false;
    }
    return true;
}

math::Vec3 vmul(const math::Vec3& a, const math::Vec3& b) {
    return math::Vec3(a.x * b.x, a.y * b.y, a.z * b.z);
}

bool finite_vec(const math::Vec3& v) {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}

std::string lower_ascii(const std::string& s) {
    std::string out = s;
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

bool contains_ci(const std::string& haystack_lower, const char* needle) {
    return haystack_lower.find(needle) != std::string::npos;
}

math::Vec3 part_color_for(const AvatarDrawInput& in, const std::string& material_name) {
    const std::string lower = lower_ascii(material_name);
    if (contains_ci(lower, "face")) return vmul(in.tint, in.body_color);
    if (contains_ci(lower, "torso") || contains_ci(lower, "arm") || contains_ci(lower, "shirt") ||
        contains_ci(lower, "hand")) {
        return vmul(in.tint, in.shirt_color);
    }
    if (contains_ci(lower, "leg") || contains_ci(lower, "pant") || contains_ci(lower, "shoe") ||
        contains_ci(lower, "foot")) {
        return vmul(in.tint, in.pants_color);
    }
    return in.tint;
}

ModelCache& helper_cache() {
    static ModelCache cache;
    return cache;
}

#ifdef _WIN32
typedef void (APIENTRY* PfnUseProgramLocal)(unsigned int);
void unbind_shader_program() {
    static PfnUseProgramLocal fn = reinterpret_cast<PfnUseProgramLocal>(
        reinterpret_cast<void*>(wglGetProcAddress("glUseProgram")));
    if (fn) fn(0);
}
#endif

} // namespace

bool is_legacy_avatar_capsule_asset(const std::string& mesh_asset) {
    return mesh_asset.find("avatar_capsule") != std::string::npos;
}

bool is_safe_avatar_asset_path(const std::string& logical_path) {
    if (logical_path.empty() || logical_path.size() > kMaxAvatarAssetPathBytes) return false;
    for (unsigned char c : logical_path) {
        if (c < 0x20 || c == 0x7f) return false;
        if (c == '\\' || c == ':' || c == '<' || c == '>' || c == '"' ||
            c == '|' || c == '?' || c == '*') {
            return false;
        }
    }
    if (logical_path.rfind("assets/", 0) != 0) return false;
    if (!assets::is_model_path(logical_path)) return false;

    size_t start = 0;
    while (start <= logical_path.size()) {
        size_t slash = logical_path.find('/', start);
        if (slash == std::string::npos) slash = logical_path.size();
        if (slash == start) return false;
        const std::string component = logical_path.substr(start, slash - start);
        if (component == "." || component == "..") return false;
        if (component.back() == '.' || component.back() == ' ') return false;
        if (reserved_device_component(component)) return false;
        if (slash == logical_path.size()) break;
        start = slash + 1;
    }
    return true;
}

std::string resolve_avatar_asset_path(const std::string& logical_path) {
    if (!is_safe_avatar_asset_path(logical_path)) return {};

    std::vector<fs::path> bases;
    std::error_code ec;
    const fs::path cwd = fs::current_path(ec);
    if (!ec && !cwd.empty()) bases.push_back(cwd);

    fs::path exe_dir = executable_directory();
    for (int depth = 0; depth < 8 && !exe_dir.empty(); ++depth) {
        bases.push_back(exe_dir);
        const fs::path parent = exe_dir.parent_path();
        if (parent.empty() || parent == exe_dir) break;
        exe_dir = parent;
    }

    for (const fs::path& base : bases) {
        ec.clear();
        const fs::path assets_root = fs::weakly_canonical(base / "assets", ec);
        if (ec || assets_root.empty()) continue;
        ec.clear();
        if (!fs::is_directory(assets_root, ec) || ec) continue;

        ec.clear();
        const fs::path target = fs::weakly_canonical(base / fs::path(logical_path), ec);
        if (ec || target.empty()) continue;
        const fs::path rel = target.lexically_relative(assets_root);
        if (rel.empty() || rel == "." || rel.is_absolute()) continue;
        bool escapes = false;
        for (const fs::path& component : rel) {
            if (component == "..") { escapes = true; break; }
        }
        if (escapes) continue;
        if (!assets::is_model_path(target.string())) continue;

        ec.clear();
        if (!fs::is_regular_file(target, ec) || ec) continue;
        ec.clear();
        const uintmax_t size = fs::file_size(target, ec);
        if (ec || size == 0 || size > kMaxAvatarAssetFileBytes) continue;
        return target.generic_string();
    }
    return {};
}

struct AvatarRenderer::Impl {
    struct ModelEntry {
        std::shared_ptr<const SkinnedModelData> model;
        std::vector<unsigned int> gl_textures;
        bool textures_uploaded{false};
    };

    struct EntityState {
        AvatarAnimationRuntime runtime;
        const SkinnedModelData* model{nullptr};
        std::string asset_key;
        std::vector<SkinnedMeshOutput> skinned;
        std::vector<float> pos_buf;
        std::vector<float> nrm_buf;
        std::vector<float> uv_buf;
        Pose pose{};
        bool has_pose{false};
        bool has_skinned{false};
        math::Vec3 position{0.0f, 0.0f, 0.0f};
        math::Quat rotation{0.0f, 0.0f, 0.0f, 1.0f};
        math::Vec3 combined_scale{1.0f, 1.0f, 1.0f};
        uint32_t last_frame{0};
        std::vector<std::pair<std::string, math::Vec3>> joints;
    };

    ~Impl() {
#ifdef _WIN32
        for (auto& kv : models) {
            if (kv.second.textures_uploaded) {
                for (unsigned int tex : kv.second.gl_textures) {
                    if (tex != 0) glDeleteTextures(1, &tex);
                }
            }
        }
#endif
    }

    void release_all() {
#ifdef _WIN32
        for (auto& kv : models) {
            if (kv.second.textures_uploaded) {
                for (unsigned int tex : kv.second.gl_textures) {
                    if (tex != 0) glDeleteTextures(1, &tex);
                }
            }
        }
#endif
        models.clear();
        entities.clear();
        current_frame = 0;
        frame_accum_ms = 0.0;
        frame_ring_count = 0;
        frame_ring_pos = 0;
        std::fill(std::begin(frame_ring), std::end(frame_ring), 0.0);
    }

    void roll_frame(uint32_t frame_id, AvatarRenderStats& stats) {
        if (current_frame == frame_id) return;
        if (current_frame != 0) {
            const double ms = frame_accum_ms;
            stats.last_frame_skin_ms = ms;
            frame_ring[frame_ring_pos] = ms;
            frame_ring_pos = (frame_ring_pos + 1) % 16;
            if (frame_ring_count < 16) ++frame_ring_count;
            double sum = 0.0;
            for (size_t i = 0; i < frame_ring_count; ++i) sum += frame_ring[i];
            stats.last_16_skin_ms = frame_ring_count > 0 ? sum / static_cast<double>(frame_ring_count) : 0.0;
            if (ms > stats.peak_skin_ms) stats.peak_skin_ms = ms;
        }
        current_frame = frame_id;
        frame_accum_ms = 0.0;
        stats.skinned_this_frame = 0;
        stats.capped_this_frame = 0;
    }

    void upload_textures(ModelEntry& me) {
#ifdef _WIN32
        if (me.textures_uploaded || !me.model) return;
        me.textures_uploaded = true;
        const auto& textures = me.model->textures;
        me.gl_textures.assign(textures.size(), 0);
        GLint prev_unpack = 4;
        glGetIntegerv(GL_UNPACK_ALIGNMENT, &prev_unpack);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        for (size_t i = 0; i < textures.size(); ++i) {
            const assets::TextureData& tex = textures[i];
            if (tex.width <= 0 || tex.height <= 0) continue;
            const size_t need = static_cast<size_t>(tex.width) * static_cast<size_t>(tex.height) * 4u;
            if (tex.rgba.size() < need) continue;
            GLuint id = 0;
            glGenTextures(1, &id);
            if (id == 0) continue;
            glBindTexture(GL_TEXTURE_2D, id);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, tex.width, tex.height, 0, GL_RGBA,
                         GL_UNSIGNED_BYTE, tex.rgba.data());
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            me.gl_textures[i] = id;
        }
        glPixelStorei(GL_UNPACK_ALIGNMENT, prev_unpack);
        glBindTexture(GL_TEXTURE_2D, 0);
#else
        (void)me;
#endif
    }

    void update_joint_cache(EntityState& es) const {
        es.joints.clear();
        if (!es.model) return;
        const Skeleton* skeleton = es.model->primary_skeleton();
        if (!skeleton || skeleton->joints.empty()) return;
        es.joints.reserve(skeleton->joints.size());
        for (size_t i = 0; i < skeleton->joints.size(); ++i) {
            math::Vec3 local;
            if (!joint_world_position(*skeleton, es.pose, static_cast<int>(i), local)) continue;
            const math::Vec3 scaled = vmul(local, es.combined_scale);
            const math::Vec3 world = es.position + quat_rotate(es.rotation, scaled);
            es.joints.emplace_back(skeleton->joints[i].name, world);
        }
    }

    bool skin_entity(EntityState& es, const AvatarDrawInput& in) {
        if (!es.model) return false;
        math::Vec3 bmin, bmax;
        if (!skin_runtime_avatar(*es.model, es.runtime, es.skinned, es.pose, &bmin, &bmax)) return false;
        es.has_pose = true;
        es.has_skinned = true;
        es.position = in.position;
        es.rotation = normalize_quat(in.rotation);
        float app_scale = in.appearance_scale;
        if (!std::isfinite(app_scale) || app_scale <= 0.0f) app_scale = 1.0f;
        app_scale = std::max(0.01f, std::min(100.0f, app_scale));
        es.combined_scale = math::Vec3(in.entity_scale.x * app_scale,
                                       in.entity_scale.y * app_scale,
                                       in.entity_scale.z * app_scale);
        es.last_frame = in.frame_id;
        update_joint_cache(es);
        return true;
    }

    void draw_gl_entity(ModelEntry& me, EntityState& es, const AvatarDrawInput& in,
                        AvatarDrawPass pass, AvatarRenderStats& stats) {
#ifdef _WIN32
        (void)stats;
        if (!me.model) return;
        unbind_shader_program();
        glPushAttrib(GL_ENABLE_BIT | GL_CURRENT_BIT | GL_TEXTURE_BIT | GL_LIGHTING_BIT);
        glDisable(GL_TEXTURE_GEN_S);
        glDisable(GL_TEXTURE_GEN_T);
        glDisable(GL_TEXTURE_GEN_R);
        glDisable(GL_TEXTURE_GEN_Q);
        glEnable(GL_DEPTH_TEST);
        glDepthMask(GL_TRUE);
        glDisable(GL_BLEND);
        glDisable(GL_ALPHA_TEST);
        glDisable(GL_CULL_FACE);
        if (pass == AvatarDrawPass::Shadow) {
            glDisable(GL_TEXTURE_2D);
            glDisable(GL_LIGHTING);
        } else {
            upload_textures(me);
            if (glIsEnabled(GL_LIGHTING)) {
                glEnable(GL_COLOR_MATERIAL);
                glColorMaterial(GL_FRONT_AND_BACK, GL_AMBIENT_AND_DIFFUSE);
            }
        }
        glEnableClientState(GL_VERTEX_ARRAY);
        glEnableClientState(GL_NORMAL_ARRAY);
        glDisableClientState(GL_COLOR_ARRAY);
        if (pass == AvatarDrawPass::Color) {
            glEnableClientState(GL_TEXTURE_COORD_ARRAY);
        } else {
            glDisableClientState(GL_TEXTURE_COORD_ARRAY);
        }

        const SkinnedModelData& model = *me.model;
        for (size_t m = 0; m < model.meshes.size() && m < es.skinned.size(); ++m) {
            const SkinnedMeshData& mesh = model.meshes[m];
            const SkinnedMeshOutput& out = es.skinned[m];
            size_t offset = 0;
            for (const SkinnedPrimitive& prim : mesh.primitives) {
                const size_t n = prim.vertices.size();
                if (n == 0) continue;
                if (offset + n > out.positions.size() || offset + n > out.normals.size()) break;
                es.pos_buf.resize(n * 3);
                es.nrm_buf.resize(n * 3);
                es.uv_buf.resize(n * 2);
                for (size_t i = 0; i < n; ++i) {
                    const math::Vec3& p = out.positions[offset + i];
                    const math::Vec3& nm = out.normals[offset + i];
                    es.pos_buf[i * 3 + 0] = p.x;
                    es.pos_buf[i * 3 + 1] = p.y;
                    es.pos_buf[i * 3 + 2] = p.z;
                    es.nrm_buf[i * 3 + 0] = nm.x;
                    es.nrm_buf[i * 3 + 1] = nm.y;
                    es.nrm_buf[i * 3 + 2] = nm.z;
                    es.uv_buf[i * 2 + 0] = prim.vertices[i].u;
                    es.uv_buf[i * 2 + 1] = prim.vertices[i].v;
                }
                glVertexPointer(3, GL_FLOAT, 0, es.pos_buf.data());
                glNormalPointer(GL_FLOAT, 0, es.nrm_buf.data());
                if (pass == AvatarDrawPass::Color) {
                    glTexCoordPointer(2, GL_FLOAT, 0, es.uv_buf.data());
                    const assets::MaterialData* mat = nullptr;
                    if (prim.material_index >= 0 &&
                        static_cast<size_t>(prim.material_index) < model.materials.size()) {
                        mat = &model.materials[static_cast<size_t>(prim.material_index)];
                    }
                    math::Vec3 col = part_color_for(in, mat ? mat->name : std::string());
                    float alpha = 1.0f;
                    if (mat) {
                        col = vmul(col, mat->base_color);
                        alpha = std::max(0.0f, std::min(1.0f, mat->alpha));
                    }
                    glColor4f(col.x, col.y, col.z, alpha);
                    if (mat && mat->texture_index >= 0 &&
                        static_cast<size_t>(mat->texture_index) < me.gl_textures.size() &&
                        me.gl_textures[static_cast<size_t>(mat->texture_index)] != 0) {
                        glEnable(GL_TEXTURE_2D);
                        glBindTexture(GL_TEXTURE_2D, me.gl_textures[static_cast<size_t>(mat->texture_index)]);
                        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
                    } else {
                        glDisable(GL_TEXTURE_2D);
                    }
                }
                if (!prim.indices.empty()) {
                    glDrawElements(GL_TRIANGLES, static_cast<GLsizei>(prim.indices.size()),
                                   GL_UNSIGNED_INT, prim.indices.data());
                } else {
                    glDrawArrays(GL_TRIANGLES, 0, static_cast<GLsizei>(n));
                }
                offset += n;
            }
        }

        if (pass == AvatarDrawPass::Color && in.draw_bones) {
            glDisableClientState(GL_VERTEX_ARRAY);
            glDisableClientState(GL_NORMAL_ARRAY);
            glDisableClientState(GL_TEXTURE_COORD_ARRAY);
            glDisable(GL_TEXTURE_2D);
            glDisable(GL_LIGHTING);
            glDisable(GL_DEPTH_TEST);
            const Skeleton* skeleton = model.primary_skeleton();
            if (skeleton && skeleton->joints.size() == es.joints.size()) {
                // The caller's modelview already applies translate(pos) * rot *
                // scale(combined). Joint cache stores world coordinates, so
                // convert world -> local before emitting vertices.
                const math::Quat inv_rot(-es.rotation.x, -es.rotation.y, -es.rotation.z, es.rotation.w);
                auto world_to_local = [&](const math::Vec3& w) {
                    const math::Vec3 d(w.x - es.position.x, w.y - es.position.y, w.z - es.position.z);
                    const math::Vec3 r = quat_rotate(inv_rot, d);
                    auto div = [](float a, float s) { return std::fabs(s) > 1e-6f ? a / s : 0.0f; };
                    return math::Vec3(div(r.x, es.combined_scale.x),
                                      div(r.y, es.combined_scale.y),
                                      div(r.z, es.combined_scale.z));
                };
                glLineWidth(2.0f);
                glColor4f(0.25f, 1.0f, 0.45f, 1.0f);
                glBegin(GL_LINES);
                for (size_t i = 0; i < skeleton->joints.size(); ++i) {
                    const int parent = skeleton->joints[i].parent;
                    if (parent < 0 || static_cast<size_t>(parent) >= es.joints.size()) continue;
                    const math::Vec3 a = world_to_local(es.joints[i].second);
                    const math::Vec3 b = world_to_local(es.joints[static_cast<size_t>(parent)].second);
                    glVertex3f(a.x, a.y, a.z);
                    glVertex3f(b.x, b.y, b.z);
                }
                glEnd();
                glPointSize(5.0f);
                glColor4f(1.0f, 0.85f, 0.2f, 1.0f);
                glBegin(GL_POINTS);
                for (const auto& j : es.joints) {
                    const math::Vec3 p = world_to_local(j.second);
                    glVertex3f(p.x, p.y, p.z);
                }
                glEnd();
            }
        }

        glDisableClientState(GL_VERTEX_ARRAY);
        glDisableClientState(GL_NORMAL_ARRAY);
        glDisableClientState(GL_TEXTURE_COORD_ARRAY);
        glPopAttrib();
#else
        (void)me; (void)es; (void)in; (void)pass; (void)stats;
#endif
    }

    ModelCache cache;
    std::unordered_map<std::string, ModelEntry> models;
    std::unordered_map<uint32_t, EntityState> entities;
    uint32_t current_frame{0};
    double frame_accum_ms{0.0};
    double frame_ring[16]{};
    size_t frame_ring_count{0};
    size_t frame_ring_pos{0};
};

AvatarRenderer::AvatarRenderer() : impl_(std::make_unique<Impl>()) {}
AvatarRenderer::~AvatarRenderer() = default;

bool AvatarRenderer::draw(const AvatarDrawInput& in, AvatarDrawPass pass) {
    if (!in.visible) return false;
    Impl& impl = *impl_;
    impl.roll_frame(in.frame_id, stats_);

    if (!finite_vec(in.position) || !finite_vec(in.entity_scale)) {
        ++stats_.fallback_calls;
        return false;
    }

    if (in.asset_path.empty()) {
        ++stats_.fallback_calls;
        return false;
    }

    const std::string resolved = resolve_avatar_asset_path(in.asset_path);
    std::string model_key;
    if (resolved.empty()) {
        model_key = "missing:" + in.asset_path;
    } else {
        model_key = resolved + "|" + in.expected_hash;
    }

    auto mit = impl.models.find(model_key);
    if (mit == impl.models.end()) {
        Impl::ModelEntry me;
        std::string load_error;
        if (!resolved.empty()) {
            me.model = impl.cache.load(resolved, &load_error);
            if (me.model && !in.expected_hash.empty() &&
                !hash_equal_ci(me.model->source_hash, in.expected_hash)) {
                load_error = "hash mismatch for " + in.asset_path + " (expected " + in.expected_hash +
                             ", got " + me.model->source_hash + ")";
                me.model.reset();
            }
            if (me.model) {
                const Skeleton* skel = me.model->primary_skeleton();
                if (!skel || skel->joints.empty() || !me.model->has_geometry) {
                    load_error = "model has no skinned skeleton/geometry: " + in.asset_path;
                    me.model.reset();
                }
            }
        } else {
            load_error = "asset not found: " + in.asset_path;
        }
        if (!me.model) {
            std::cerr << "[Avatar] avatar fallback to capsule (entity " << in.entity_id << "): "
                      << (load_error.empty() ? std::string("model unavailable") : load_error) << std::endl;
        }
        mit = impl.models.emplace(model_key, std::move(me)).first;
    }
    Impl::ModelEntry& me = mit->second;
    if (!me.model) {
        ++stats_.fallback_calls;
        stats_.cached_models = impl.models.size();
        stats_.cached_entities = impl.entities.size();
        return false;
    }

    Impl::EntityState& es = impl.entities[in.entity_id];
    if (es.model != me.model.get() || es.asset_key != model_key) {
        es.runtime.reset();
        es.runtime.set_model(me.model.get());
        es.model = me.model.get();
        es.asset_key = model_key;
        es.has_pose = false;
        es.has_skinned = false;
        es.skinned.clear();
        es.pose = Pose{};
        es.joints.clear();
    }

    if (pass == AvatarDrawPass::Shadow) {
        if (!es.has_skinned) {
            if (!impl.skin_entity(es, in)) {
                ++stats_.fallback_calls;
                return false;
            }
        }
        impl.draw_gl_entity(me, es, in, pass, stats_);
        ++stats_.shadow_draw_calls;
        stats_.cached_models = impl.models.size();
        stats_.cached_entities = impl.entities.size();
        return true;
    }

    if (stats_.skinned_this_frame >= kMaxSkinnedAvatars) {
        ++stats_.capped_this_frame;
        ++stats_.fallback_calls;
        return false;
    }
    if (impl.frame_accum_ms >= kFrameBudgetMs) {
        ++stats_.capped_this_frame;
        ++stats_.fallback_calls;
        return false;
    }

    const auto t0 = std::chrono::steady_clock::now();
    const bool use_preview = in.preview && !in.preview_clip.empty();
    if (use_preview) {
        es.runtime.set_preview(in.preview_clip, in.preview_time, in.preview_speed,
                               in.preview_loop, in.preview_paused);
    } else {
        if (es.runtime.preview_active()) es.runtime.clear_preview();
        if (!in.freeze_animation) {
            es.runtime.update(in.dt, in.grounded, in.velocity,
                              in.has_animator ? &in.animator : nullptr, in.server_tick);
        }
    }
    if (!impl.skin_entity(es, in)) {
        ++stats_.fallback_calls;
        return false;
    }
    const auto t1 = std::chrono::steady_clock::now();
    const double skin_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    impl.frame_accum_ms += skin_ms;

    std::string warning;
    while (es.runtime.consume_warning(warning)) {
        std::cerr << "[Avatar] " << warning << " (entity " << in.entity_id << ")" << std::endl;
    }

    ++stats_.skinned_this_frame;
    ++stats_.draw_calls;
    impl.draw_gl_entity(me, es, in, pass, stats_);
    stats_.cached_models = impl.models.size();
    stats_.cached_entities = impl.entities.size();
    return true;
}

void AvatarRenderer::remove_entity(uint32_t entity_id) {
    impl_->entities.erase(entity_id);
}

void AvatarRenderer::prune(const std::unordered_set<uint32_t>& live_ids) {
    for (auto it = impl_->entities.begin(); it != impl_->entities.end();) {
        if (live_ids.find(it->first) == live_ids.end()) {
            it = impl_->entities.erase(it);
        } else {
            ++it;
        }
    }
}

void AvatarRenderer::clear() {
    impl_->release_all();
    stats_ = AvatarRenderStats{};
}

AvatarAnimationRuntime* AvatarRenderer::runtime_for(uint32_t entity_id) {
    auto it = impl_->entities.find(entity_id);
    if (it == impl_->entities.end()) return nullptr;
    return &it->second.runtime;
}

bool AvatarRenderer::joint_world_positions(
    uint32_t entity_id, std::vector<std::pair<std::string, math::Vec3>>& out) const {
    auto it = impl_->entities.find(entity_id);
    if (it == impl_->entities.end()) return false;
    if (it->second.joints.empty()) return false;
    out = it->second.joints;
    return true;
}

void AvatarRenderer::reset_stats() {
    const double budget = stats_.frame_budget_ms;
    stats_ = AvatarRenderStats{};
    stats_.frame_budget_ms = budget;
    impl_->frame_ring_count = 0;
    impl_->frame_ring_pos = 0;
    std::fill(std::begin(impl_->frame_ring), std::end(impl_->frame_ring), 0.0);
}

bool AvatarRenderer::model_available(const std::string& asset_path, const std::string& expected_hash,
                                     std::string* out_error, std::vector<std::string>* out_clips) {
    if (out_error) out_error->clear();
    const std::string resolved = resolve_avatar_asset_path(asset_path);
    if (resolved.empty()) {
        if (out_error) *out_error = "asset not found: " + asset_path;
        return false;
    }
    std::string err;
    auto model = helper_cache().load(resolved, &err);
    if (!model) {
        if (out_error) *out_error = err.empty() ? ("failed to load " + asset_path) : err;
        return false;
    }
    if (!expected_hash.empty() && !hash_equal_ci(model->source_hash, expected_hash)) {
        if (out_error) *out_error = "hash mismatch for " + asset_path;
        return false;
    }
    const Skeleton* skel = model->primary_skeleton();
    if (!skel || skel->joints.empty() || !model->has_geometry) {
        if (out_error) *out_error = "model has no skinned skeleton: " + asset_path;
        return false;
    }
    if (out_clips) {
        out_clips->clear();
        for (const auto& clip : model->clips) out_clips->push_back(clip.name);
    }
    return true;
}

std::vector<std::string> AvatarRenderer::model_clip_names(const std::string& asset_path) {
    std::vector<std::string> clips;
    std::string err;
    if (!model_available(asset_path, std::string(), &err, &clips)) clips.clear();
    return clips;
}

std::vector<std::string> AvatarRenderer::model_joint_names(const std::string& asset_path) {
    std::vector<std::string> names;
    const std::string resolved = resolve_avatar_asset_path(asset_path);
    if (resolved.empty()) return names;
    std::string err;
    auto model = helper_cache().load(resolved, &err);
    if (!model) return names;
    const Skeleton* skel = model->primary_skeleton();
    if (!skel) return names;
    for (const auto& j : skel->joints) names.push_back(j.name);
    return names;
}

std::string AvatarRenderer::model_resolved_hash(const std::string& asset_path) {
    const std::string resolved = resolve_avatar_asset_path(asset_path);
    if (resolved.empty()) return {};
    std::string hash, err;
    if (!assets::compute_model_asset_hash(resolved, hash, err)) return {};
    return hash;
}

AvatarRenderer& shared_renderer() {
    static AvatarRenderer renderer;
    return renderer;
}

void reset_shared_renderer() {
    shared_renderer().clear();
}

const AvatarRenderStats& shared_stats() {
    return shared_renderer().stats();
}

AvatarSkinBenchmark benchmark_skin_avatars(size_t avatars, size_t frames, const std::string& asset_path) {
    AvatarSkinBenchmark result;
    result.avatars = avatars;
    result.frames = frames;
    if (avatars == 0 || frames == 0) return result;
    const std::string resolved = resolve_avatar_asset_path(asset_path);
    if (resolved.empty()) return result;
    std::string err;
    auto model = helper_cache().load(resolved, &err);
    if (!model || !model->primary_skeleton()) return result;
    result.vertices_per_avatar = model->vertex_count();

    std::vector<AvatarAnimationRuntime> runtimes(avatars);
    for (auto& rt : runtimes) rt.set_model(model.get());
    std::vector<std::vector<SkinnedMeshOutput>> outputs(avatars);
    std::vector<Pose> poses(avatars);

    const float dt = 1.0f / 60.0f;
    double total_ms = 0.0;
    double max_ms = 0.0;
    for (size_t frame = 0; frame < frames; ++frame) {
        const auto t0 = std::chrono::steady_clock::now();
        for (size_t i = 0; i < avatars; ++i) {
            const size_t mode = i % 4;
            if (mode == 3 && (frame % 90) < 20) {
                const math::Vec3 vel(0.0f, 1.2f, 0.0f);
                runtimes[i].update(dt, false, vel, nullptr, 0);
            } else if (mode == 2) {
                const math::Vec3 vel(6.0f, 0.0f, 0.0f);
                runtimes[i].update(dt, true, vel, nullptr, 0);
            } else if (mode == 1) {
                const math::Vec3 vel(2.0f, 0.0f, 0.0f);
                runtimes[i].update(dt, true, vel, nullptr, 0);
            } else {
                const math::Vec3 vel(0.0f, 0.0f, 0.0f);
                runtimes[i].update(dt, true, vel, nullptr, 0);
            }
            math::Vec3 bmin, bmax;
            (void)skin_runtime_avatar(*model, runtimes[i], outputs[i], poses[i], &bmin, &bmax);
        }
        const auto t1 = std::chrono::steady_clock::now();
        const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
        total_ms += ms;
        if (ms > max_ms) max_ms = ms;
    }
    result.avg_ms_per_frame = total_ms / static_cast<double>(frames);
    result.max_ms_per_frame = max_ms;
    return result;
}

} // namespace crumblt::avatar
