#include "crumblt/core/assets.hpp"
#include "crumblt/core/json.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <unordered_map>

#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"

namespace crumblt::assets {

namespace {

namespace fs = std::filesystem;
using Json = crumblt::json::Value;
namespace gltf_json {
inline const crumblt::json::Value* get(const crumblt::json::Value& v, const char* key) { return v.find(key); }
inline std::string string_or(const crumblt::json::Value& v, const char* key, const std::string& fb = {}) { const auto* f = v.find(key); return (f && f->is_string()) ? f->as_string() : fb; }
inline double number_or(const crumblt::json::Value& v, const char* key, double fb = 0.0) { const auto* f = v.find(key); return f ? f->as_number(fb) : fb; }
inline int int_or(const crumblt::json::Value& v, const char* key, int fb = 0) { const auto* f = v.find(key); return f ? static_cast<int>(f->as_number(static_cast<double>(fb))) : fb; }
inline bool bool_or(const crumblt::json::Value& v, const char* key, bool fb = false) { const auto* f = v.find(key); return (f && f->is_bool()) ? f->as_bool() : fb; }
inline bool parse_doc(const std::string& text, crumblt::json::Value& out) { std::string e; return crumblt::json::Value::parse(text, out, e) && out.is_object(); }
} // namespace gltf_json


// ---------------------------------------------------------------------------
// Minimal JSON parser (enough for glTF documents)
// ---------------------------------------------------------------------------


// ---------------------------------------------------------------------------

std::string lowercase_extension(const fs::path& path) {
    std::string ext = path.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return ext;
}

bool read_file_bytes(const fs::path& path, std::vector<uint8_t>& out, std::string& error) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        error = "Could not open file: " + path.generic_string();
        return false;
    }
    file.seekg(0, std::ios::end);
    const std::streamoff size = file.tellg();
    if (size < 0) {
        error = "Could not read file size: " + path.generic_string();
        return false;
    }
    file.seekg(0, std::ios::beg);
    out.resize(static_cast<size_t>(size));
    if (size > 0 && !file.read(reinterpret_cast<char*>(out.data()), size)) {
        error = "Could not read file: " + path.generic_string();
        return false;
    }
    return true;
}

bool read_file_text(const fs::path& path, std::string& out, std::string& error) {
    std::vector<uint8_t> bytes;
    if (!read_file_bytes(path, bytes, error)) return false;
    out.assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    return true;
}

int base64_value(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

bool decode_base64(const std::string& input, std::vector<uint8_t>& out) {
    out.clear();
    out.reserve(input.size() * 3 / 4 + 3);
    uint32_t buffer = 0;
    int bits = 0;
    for (char c : input) {
        if (c == '=' || c == '\r' || c == '\n' || c == ' ' || c == '\t') continue;
        const int value = base64_value(c);
        if (value < 0) return false;
        buffer = (buffer << 6) | static_cast<uint32_t>(value);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<uint8_t>((buffer >> bits) & 0xFF));
        }
    }
    return true;
}

[[maybe_unused]] bool decode_data_uri(const std::string& uri, std::vector<uint8_t>& out) {
    if (uri.rfind("data:", 0) != 0) return false;
    const size_t comma = uri.find(',');
    if (comma == std::string::npos) return false;
    const std::string meta = uri.substr(0, comma);
    const std::string payload = uri.substr(comma + 1);
    if (meta.find(";base64") != std::string::npos) {
        return decode_base64(payload, out);
    }
    out.assign(payload.begin(), payload.end());
    return true;
}

std::string percent_decode(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '%' && i + 2 < in.size()) {
            auto hex = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                return -1;
            };
            const int hi = hex(in[i + 1]);
            const int lo = hex(in[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out += static_cast<char>((hi << 4) | lo);
                i += 2;
                continue;
            }
        }
        out += in[i];
    }
    return out;
}

fs::path uri_to_relative_path(const std::string& uri) {
    std::string decoded = percent_decode(uri);
    std::replace(decoded.begin(), decoded.end(), '\\', '/');
    return fs::path(decoded);
}

bool is_safe_relative_path(const fs::path& path) {
    if (path.empty() || path.is_absolute()) return false;
    for (const auto& part : path) {
        const std::string s = part.string();
        if (s == "..") return false;
        if (s.size() >= 2 && s[1] == ':') return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Matrix math (column-major, matching OpenGL/glTF)
// ---------------------------------------------------------------------------

struct Mat4f {
    float m[16]{
        1, 0, 0, 0,
        0, 1, 0, 0,
        0, 0, 1, 0,
        0, 0, 0, 1
    };
};

[[maybe_unused]] Mat4f mat4_identity() { return Mat4f{}; }

[[maybe_unused]] Mat4f mat4_mul(const Mat4f& a, const Mat4f& b) {
    Mat4f out;
    for (int col = 0; col < 4; ++col) {
        for (int row = 0; row < 4; ++row) {
            float sum = 0.0f;
            for (int k = 0; k < 4; ++k) {
                sum += a.m[k * 4 + row] * b.m[col * 4 + k];
            }
            out.m[col * 4 + row] = sum;
        }
    }
    return out;
}

[[maybe_unused]] Mat4f mat4_from_trs(const math::Vec3& t, const math::Quat& q, const math::Vec3& s) {
    const float x = q.x, y = q.y, z = q.z, w = q.w;
    Mat4f out;
    out.m[0] = (1.0f - 2.0f * (y * y + z * z)) * s.x;
    out.m[1] = (2.0f * (x * y + w * z)) * s.x;
    out.m[2] = (2.0f * (x * z - w * y)) * s.x;
    out.m[3] = 0.0f;
    out.m[4] = (2.0f * (x * y - w * z)) * s.y;
    out.m[5] = (1.0f - 2.0f * (x * x + z * z)) * s.y;
    out.m[6] = (2.0f * (y * z + w * x)) * s.y;
    out.m[7] = 0.0f;
    out.m[8] = (2.0f * (x * z + w * y)) * s.z;
    out.m[9] = (2.0f * (y * z - w * x)) * s.z;
    out.m[10] = (1.0f - 2.0f * (x * x + y * y)) * s.z;
    out.m[11] = 0.0f;
    out.m[12] = t.x;
    out.m[13] = t.y;
    out.m[14] = t.z;
    out.m[15] = 1.0f;
    return out;
}

[[maybe_unused]] math::Vec3 transform_point(const Mat4f& mat, const math::Vec3& p) {
    return math::Vec3(
        mat.m[0] * p.x + mat.m[4] * p.y + mat.m[8] * p.z + mat.m[12],
        mat.m[1] * p.x + mat.m[5] * p.y + mat.m[9] * p.z + mat.m[13],
        mat.m[2] * p.x + mat.m[6] * p.y + mat.m[10] * p.z + mat.m[14]);
}

math::Vec3 vec_cross(const math::Vec3& a, const math::Vec3& b) {
    return math::Vec3(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x);
}

// Transforms a normal by the inverse-transpose of the upper 3x3 basis.
// The cross-product rows below form the cofactor matrix, which equals
// det(M) * inverse-transpose(M); divide out the sign of the determinant so
// mirrored (negative-determinant) transforms keep outward-facing normals.
[[maybe_unused]] math::Vec3 transform_normal(const Mat4f& mat, const math::Vec3& n) {
    const math::Vec3 c0(mat.m[0], mat.m[1], mat.m[2]);
    const math::Vec3 c1(mat.m[4], mat.m[5], mat.m[6]);
    const math::Vec3 c2(mat.m[8], mat.m[9], mat.m[10]);
    const math::Vec3 r0 = vec_cross(c1, c2);
    const math::Vec3 r1 = vec_cross(c2, c0);
    const math::Vec3 r2 = vec_cross(c0, c1);
    math::Vec3 out = r0 * n.x + r1 * n.y + r2 * n.z;
    if (c0.dot(r0) < 0.0f) {
        out = out * -1.0f;
    }
    const float len = out.length();
    return len > 1e-8f ? out * (1.0f / len) : math::Vec3(0.0f, 1.0f, 0.0f);
}

} // namespace

bool load_texture_from_memory(const unsigned char* data, size_t size,
                              TextureData& out_texture, std::string& out_error) {
    if (!data || size == 0 || size > static_cast<size_t>(std::numeric_limits<int>::max())) {
        out_error = "Texture data is empty or too large";
        return false;
    }
    int width = 0, height = 0, channels = 0;
    stbi_uc* pixels = stbi_load_from_memory(data, static_cast<int>(size), &width, &height, &channels, 4);
    if (!pixels || width <= 0 || height <= 0) {
        out_error = "Could not decode texture image";
        if (pixels) stbi_image_free(pixels);
        return false;
    }
    out_texture = TextureData{};
    out_texture.width = width;
    out_texture.height = height;
    out_texture.rgba.assign(pixels, pixels + static_cast<size_t>(width) * static_cast<size_t>(height) * 4);
    stbi_image_free(pixels);
    return true;
}

bool load_texture(const std::string& path, TextureData& out_texture, std::string& out_error) {
    std::vector<uint8_t> bytes;
    if (!read_file_bytes(fs::path(path), bytes, out_error)) return false;
    if (!load_texture_from_memory(bytes.data(), bytes.size(), out_texture, out_error)) {
        out_error = "Could not decode texture '" + path + "': " + out_error;
        return false;
    }
    out_texture.source = path;
    return true;
}

bool is_texture_path(const std::string& path) {
    const std::string ext = lowercase_extension(fs::path(path));
    return ext == ".png" || ext == ".jpg" || ext == ".jpeg" || ext == ".bmp" || ext == ".tga";
}

bool lookup_builtin_material(const std::string& material_id, MaterialData& out) {
    std::string key = material_id;
    std::transform(key.begin(), key.end(), key.begin(), [](unsigned char c){ return static_cast<char>(std::tolower(c)); });
    const size_t slash = key.find_last_of("/\\");
    if (slash != std::string::npos) key = key.substr(slash + 1);
    const size_t dot = key.find_last_of('.');
    if (dot != std::string::npos) key = key.substr(0, dot);
    auto named = [&](const char* name, float r, float g, float b, float alpha, float metallic, float roughness, const char* mode,
                     float er = 0.0f, float eg = 0.0f, float eb = 0.0f) {
        if (key != name) return false;
        out = MaterialData{}; out.name = name; out.base_color = math::Vec3(r,g,b);
        out.alpha = alpha; out.metallic = metallic; out.roughness = roughness; out.alpha_mode = mode;
        out.emissive = math::Vec3(er, eg, eb); return true; };
    if (named("default",1,1,1,1,0,0.9f,"OPAQUE")) return true;
    if (named("player",0.2f,0.85f,0.4f,1,0,0.85f,"OPAQUE")) return true;
    if (named("metal",0.75f,0.78f,0.82f,1,0.9f,0.35f,"OPAQUE")) return true;
    if (named("gold",1.0f,0.78f,0.34f,1,1.0f,0.22f,"OPAQUE")) return true;
    if (named("wood",0.62f,0.4f,0.2f,1,0,0.9f,"OPAQUE")) return true;
    if (named("brick",0.72f,0.3f,0.25f,1,0,0.95f,"OPAQUE")) return true;
    if (named("glass",0.65f,0.85f,0.95f,0.4f,0,0.1f,"BLEND")) return true;
    if (named("neon",0.2f,0.9f,1.0f,1,0,0.4f,"OPAQUE",0.2f,0.9f,1.0f)) return true;
    return false;
}
const MaterialData& builtin_default_material() {
    static const MaterialData kDefault = []{ MaterialData m; m.name="default"; m.base_color=math::Vec3(1,1,1); m.alpha=1; m.metallic=0; m.roughness=0.9f; return m; }();
    return kDefault; }
ResolvedMaterial resolve_material(const std::string& material_id, const ModelData* model, int gltf_material_index) {
    ResolvedMaterial r;
    if (model && gltf_material_index>=0 && static_cast<size_t>(gltf_material_index)<model->materials.size()) { r.gltf=model->materials[static_cast<size_t>(gltf_material_index)]; r.has_gltf=true; }
    else { r.gltf=builtin_default_material(); r.has_gltf=false; }
    if (material_id.empty() || is_texture_path(material_id)) { if(!material_id.empty()){ r.has_texture_override=true; r.texture_override_path=material_id; } return r; }
    MaterialData builtin;
    if (lookup_builtin_material(material_id, builtin)) { if (builtin.name=="default") return r; r.is_builtin_override=true; r.builtin=builtin; return r; }
    if (model) for (const MaterialData& m : model->materials) if (material_id==m.name) { r.has_named_override=true; r.named=m; return r; }
    return r; }
MaterialData effective_material(const ResolvedMaterial& resolved) {
    if (resolved.is_builtin_override) return pbr_sanitize(resolved.builtin);
    if (resolved.has_named_override) return pbr_sanitize(resolved.named);
    return pbr_sanitize(resolved.gltf);
}
MaterialData pbr_sanitize(const MaterialData& in) {
    MaterialData m = in;
    auto clamp01 = [](float v) { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); };
    m.metallic = clamp01(m.metallic);
    m.roughness = clamp01(m.roughness);
    m.alpha = clamp01(m.alpha);
    m.base_color = math::Vec3(clamp01(m.base_color.x), clamp01(m.base_color.y), clamp01(m.base_color.z));
    m.emissive = math::Vec3(std::max(0.0f, m.emissive.x), std::max(0.0f, m.emissive.y), std::max(0.0f, m.emissive.z));
    return m;
}

bool is_model_path(const std::string& path) {
    const std::string ext = lowercase_extension(fs::path(path));
    return ext == ".gltf" || ext == ".glb";
}

std::string sanitize_asset_stem(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    for (char c : raw) {
        const unsigned char uc = static_cast<unsigned char>(c);
        if (std::isalnum(uc) || c == '-' || c == '_') {
            out += c;
        } else if (c == ' ' || c == '.') {
            out += '_';
        } else {
            out += '_';
        }
    }
    while (!out.empty() && (out.front() == '.' || out.front() == '_')) out.erase(out.begin());
    while (!out.empty() && (out.back() == '.' || out.back() == '_')) out.pop_back();
    if (out.empty()) out = "asset";
    return out;
}

namespace {

// Returns true and sets out_relative when view_path is already inside assets_root.
bool relative_inside_assets(const fs::path& view_path, const fs::path& assets_root,
                            fs::path& out_relative) {
    std::error_code ec;
    const fs::path abs_view = fs::weakly_canonical(fs::absolute(view_path, ec), ec);
    if (ec) return false;
    const fs::path abs_root = fs::weakly_canonical(fs::absolute(assets_root, ec), ec);
    if (ec) return false;
    const fs::path rel = abs_view.lexically_relative(abs_root);
    if (rel.empty() || rel == ".") return false;
    const std::string rel_str = rel.generic_string();
    if (rel_str.rfind("..", 0) == 0) return false;
    out_relative = rel;
    return true;
}

} // namespace

bool import_model_to_assets(const std::string& source_path, const std::string& assets_root,
                            std::string& out_asset_path, std::string& out_error) {
    out_asset_path.clear();
    out_error.clear();
    const fs::path source(source_path);
    if (!is_model_path(source_path)) {
        out_error = "Unsupported model format (expected .gltf or .glb): " + source_path;
        return false;
    }
    std::error_code ec;
    if (!fs::is_regular_file(source, ec)) {
        out_error = "Model file not found: " + source_path;
        return false;
    }

    // Validate before touching assets/.
    ModelData probe;
    std::string load_error;
    if (!load_gltf(source.string(), probe, load_error)) {
        out_error = load_error;
        return false;
    }

    const fs::path root(assets_root.empty() ? "assets" : assets_root);
    fs::path rel_inside;
    if (relative_inside_assets(source, root, rel_inside)) {
        out_asset_path = (root / rel_inside).generic_string();
        return true;
    }

    const std::string stem = sanitize_asset_stem(source.stem().string());
    const fs::path dest_dir = root / "models" / stem;
    fs::create_directories(dest_dir, ec);
    if (ec) {
        out_error = "Could not create asset directory: " + dest_dir.generic_string();
        return false;
    }
    const fs::path dest_file = dest_dir / source.filename();

    const std::string ext = lowercase_extension(source);
    if (ext == ".glb") {
        fs::copy_file(source, dest_file, fs::copy_options::overwrite_existing, ec);
        if (ec) {
            out_error = "Could not copy GLB: " + ec.message();
            return false;
        }
    } else {
        // Read the JSON to copy external buffers/images alongside the .gltf.
        std::string text;
        if (!read_file_text(source, text, out_error)) return false;
        Json root_json;
        if (!gltf_json::parse_doc(text, root_json)) {
            out_error = "Invalid glTF JSON: " + source_path;
            return false;
        }
        fs::copy_file(source, dest_file, fs::copy_options::overwrite_existing, ec);
        if (ec) {
            out_error = "Could not copy glTF: " + ec.message();
            return false;
        }
        const fs::path source_dir = source.has_parent_path() ? source.parent_path() : fs::path(".");
        auto copy_dependencies = [&](const char* array_key, bool required) -> bool {
            const Json* arr = root_json.find(array_key);
            if (!arr || !arr->is_array()) return true;
            for (const Json& item : arr->as_array()) {
                const std::string uri = gltf_json::string_or(item,"uri");
                if (uri.empty() || uri.rfind("data:", 0) == 0) continue;
                const fs::path rel = uri_to_relative_path(uri);
                if (!is_safe_relative_path(rel)) {
                    out_error = "Unsafe external URI in glTF: " + uri;
                    return false;
                }
                const fs::path src_dep = source_dir / rel;
                const fs::path dst_dep = dest_dir / rel;
                if (!fs::is_regular_file(src_dep, ec)) {
                    if (required) {
                        out_error = "Missing glTF dependency: " + src_dep.generic_string();
                        return false;
                    }
                    continue;
                }
                if (dst_dep.has_parent_path()) fs::create_directories(dst_dep.parent_path(), ec);
                fs::copy_file(src_dep, dst_dep, fs::copy_options::overwrite_existing, ec);
                if (ec) {
                    out_error = "Could not copy glTF dependency '" + rel.generic_string() + "': " + ec.message();
                    return false;
                }
            }
            return true;
        };
        if (!copy_dependencies("buffers", true)) return false;
        if (!copy_dependencies("images", false)) return false;
    }

    // Verify the copied asset still loads from its new location.
    ModelData verify;
    std::string verify_error;
    if (!load_gltf(dest_file.string(), verify, verify_error)) {
        out_error = "Imported model failed verification: " + verify_error;
        return false;
    }

    out_asset_path = (root / "models" / stem / source.filename()).generic_string();
    return true;
}

bool import_texture_to_assets(const std::string& source_path, const std::string& assets_root,
                              std::string& out_asset_path, std::string& out_error) {
    out_asset_path.clear();
    out_error.clear();
    const fs::path source(source_path);
    if (!is_texture_path(source_path)) {
        out_error = "Unsupported texture format (expected .png): " + source_path;
        return false;
    }
    std::error_code ec;
    if (!fs::is_regular_file(source, ec)) {
        out_error = "Texture file not found: " + source_path;
        return false;
    }
    TextureData probe;
    std::string decode_error;
    if (!load_texture(source.string(), probe, decode_error)) {
        out_error = decode_error;
        return false;
    }

    const fs::path root(assets_root.empty() ? "assets" : assets_root);
    fs::path rel_inside;
    if (relative_inside_assets(source, root, rel_inside)) {
        out_asset_path = (root / rel_inside).generic_string();
        return true;
    }

    const std::string stem = sanitize_asset_stem(source.stem().string());
    const std::string ext = lowercase_extension(source);
    const fs::path dest_dir = root / "textures";
    fs::create_directories(dest_dir, ec);
    if (ec) {
        out_error = "Could not create asset directory: " + dest_dir.generic_string();
        return false;
    }
    const fs::path dest_file = dest_dir / (stem + ext);
    fs::copy_file(source, dest_file, fs::copy_options::overwrite_existing, ec);
    if (ec) {
        out_error = "Could not copy texture: " + ec.message();
        return false;
    }

    TextureData verify;
    if (!load_texture(dest_file.string(), verify, decode_error)) {
        out_error = "Imported texture failed verification: " + decode_error;
        return false;
    }
    out_asset_path = (root / "textures" / (stem + ext)).generic_string();
    return true;
}

} // namespace crumblt::assets
