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

bool decode_data_uri(const std::string& uri, std::vector<uint8_t>& out) {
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

Mat4f mat4_identity() { return Mat4f{}; }

Mat4f mat4_mul(const Mat4f& a, const Mat4f& b) {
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

Mat4f mat4_from_trs(const math::Vec3& t, const math::Quat& q, const math::Vec3& s) {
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

math::Vec3 transform_point(const Mat4f& mat, const math::Vec3& p) {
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
math::Vec3 transform_normal(const Mat4f& mat, const math::Vec3& n) {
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

// ---------------------------------------------------------------------------
// glTF loading
// ---------------------------------------------------------------------------

struct BufferViewInfo {
    int buffer{-1};
    size_t byteOffset{0};
    size_t byteLength{0};
    size_t byteStride{0};
};

struct AccessorInfo {
    int bufferView{-1};
    size_t byteOffset{0};
    int componentType{0};
    size_t count{0};
    int components{0};
    bool normalized{false};
};

struct GltfContext {
    std::vector<std::vector<uint8_t>> buffers;
    std::vector<BufferViewInfo> bufferViews;
    std::vector<AccessorInfo> accessors;
    std::vector<TextureData> textures;
    std::vector<int> imageTextureIndex; // image index -> textures index or -1
    std::vector<MaterialData> materials;
    std::vector<Json> meshes;
    fs::path base_dir;
    std::string error;
};

int component_size(int componentType) {
    switch (componentType) {
        case 5120: case 5121: return 1; // BYTE, UNSIGNED_BYTE
        case 5122: case 5123: return 2; // SHORT, UNSIGNED_SHORT
        case 5125: case 5126: return 4; // UNSIGNED_INT, FLOAT
        default: return 0;
    }
}

int type_components(const std::string& type) {
    if (type == "SCALAR") return 1;
    if (type == "VEC2") return 2;
    if (type == "VEC3") return 3;
    if (type == "VEC4") return 4;
    if (type == "MAT2") return 4;
    if (type == "MAT3") return 9;
    if (type == "MAT4") return 16;
    return 0;
}

bool read_accessor_raw(const GltfContext& ctx, int accessor_index,
                       std::vector<double>& out, size_t& out_components, std::string& error) {
    if (accessor_index < 0 || static_cast<size_t>(accessor_index) >= ctx.accessors.size()) {
        error = "glTF accessor index out of range";
        return false;
    }
    const AccessorInfo& acc = ctx.accessors[static_cast<size_t>(accessor_index)];
    if (acc.bufferView < 0 || static_cast<size_t>(acc.bufferView) >= ctx.bufferViews.size()) {
        error = "glTF accessor has no bufferView";
        return false;
    }
    const BufferViewInfo& view = ctx.bufferViews[static_cast<size_t>(acc.bufferView)];
    if (view.buffer < 0 || static_cast<size_t>(view.buffer) >= ctx.buffers.size()) {
        error = "glTF bufferView has invalid buffer";
        return false;
    }
    const int comp_size = component_size(acc.componentType);
    if (comp_size == 0 || acc.components == 0) {
        error = "Unsupported glTF accessor component type";
        return false;
    }
    const std::vector<uint8_t>& buffer = ctx.buffers[static_cast<size_t>(view.buffer)];
    const size_t element_size = static_cast<size_t>(comp_size) * static_cast<size_t>(acc.components);
    const size_t stride = view.byteStride > 0 ? view.byteStride : element_size;
    const size_t base_offset = view.byteOffset + acc.byteOffset;
    if (acc.count > 0 && base_offset + (acc.count - 1) * stride + element_size > buffer.size()) {
        error = "glTF accessor reads past end of buffer";
        return false;
    }

    out_components = static_cast<size_t>(acc.components);
    out.assign(acc.count * out_components, 0.0);
    for (size_t i = 0; i < acc.count; ++i) {
        const uint8_t* elem = buffer.data() + base_offset + i * stride;
        for (int c = 0; c < acc.components; ++c) {
            const uint8_t* src = elem + c * comp_size;
            double value = 0.0;
            switch (acc.componentType) {
                case 5120: {
                    int8_t v = 0; std::memcpy(&v, src, 1);
                    value = acc.normalized ? std::max(-1.0, v / 127.0) : static_cast<double>(v);
                    break;
                }
                case 5121: {
                    uint8_t v = 0; std::memcpy(&v, src, 1);
                    value = acc.normalized ? (v / 255.0) : static_cast<double>(v);
                    break;
                }
                case 5122: {
                    int16_t v = 0; std::memcpy(&v, src, 2);
                    value = acc.normalized ? std::max(-1.0, v / 32767.0) : static_cast<double>(v);
                    break;
                }
                case 5123: {
                    uint16_t v = 0; std::memcpy(&v, src, 2);
                    value = acc.normalized ? (v / 65535.0) : static_cast<double>(v);
                    break;
                }
                case 5125: {
                    uint32_t v = 0; std::memcpy(&v, src, 4);
                    value = static_cast<double>(v);
                    break;
                }
                case 5126: {
                    float v = 0.0f; std::memcpy(&v, src, 4);
                    value = static_cast<double>(v);
                    break;
                }
                default: break;
            }
            out[i * out_components + static_cast<size_t>(c)] = value;
        }
    }
    return true;
}

bool read_gltf_image_bytes(const Json& root, const GltfContext& ctx, const Json& image,
                           std::vector<uint8_t>& out, std::string& error) {
    const std::string uri = gltf_json::string_or(image,"uri");
    if (!uri.empty()) {
        if (uri.rfind("data:", 0) == 0) {
            if (!decode_data_uri(uri, out)) {
                error = "Invalid data URI image";
                return false;
            }
            return true;
        }
        const fs::path rel = uri_to_relative_path(uri);
        if (!is_safe_relative_path(rel)) {
            error = "Unsafe glTF image URI: " + uri;
            return false;
        }
        return read_file_bytes(ctx.base_dir / rel, out, error);
    }
    const int buffer_view_index = gltf_json::int_or(image,"bufferView", -1);
    if (buffer_view_index >= 0 && static_cast<size_t>(buffer_view_index) < ctx.bufferViews.size()) {
        const BufferViewInfo& view = ctx.bufferViews[static_cast<size_t>(buffer_view_index)];
        if (view.buffer >= 0 && static_cast<size_t>(view.buffer) < ctx.buffers.size()) {
            const auto& buffer = ctx.buffers[static_cast<size_t>(view.buffer)];
            if (view.byteOffset + view.byteLength <= buffer.size()) {
                out.assign(buffer.begin() + static_cast<std::ptrdiff_t>(view.byteOffset),
                           buffer.begin() + static_cast<std::ptrdiff_t>(view.byteOffset + view.byteLength));
                return true;
            }
        }
    }
    (void)root;
    error = "glTF image has no usable source";
    return false;
}

bool load_gltf_buffers_and_images(const Json& root, GltfContext& ctx,
                                  const std::vector<uint8_t>& glb_bin, std::string& error) {
    const Json* buffers = root.find("buffers");
    if (buffers && buffers->is_array()) {
        for (size_t i = 0; i < buffers->as_array().size(); ++i) {
            const Json& buf = buffers->as_array()[i];
            const std::string uri = gltf_json::string_or(buf,"uri");
            std::vector<uint8_t> bytes;
            if (uri.empty()) {
                if (i == 0 && !glb_bin.empty()) {
                    bytes = glb_bin;
                } else {
                    error = "glTF buffer " + std::to_string(i) + " has no URI or GLB BIN chunk";
                    return false;
                }
            } else if (uri.rfind("data:", 0) == 0) {
                if (!decode_data_uri(uri, bytes)) {
                    error = "Invalid base64 data URI in glTF buffer";
                    return false;
                }
            } else {
                const fs::path rel = uri_to_relative_path(uri);
                if (!is_safe_relative_path(rel)) {
                    error = "Unsafe glTF buffer URI: " + uri;
                    return false;
                }
                if (!read_file_bytes(ctx.base_dir / rel, bytes, error)) return false;
            }
            ctx.buffers.push_back(std::move(bytes));
        }
    }

    const Json* bufferViews = root.find("bufferViews");
    if (bufferViews && bufferViews->is_array()) {
        for (const Json& bv : bufferViews->as_array()) {
            BufferViewInfo info;
            info.buffer = gltf_json::int_or(bv,"buffer", -1);
            info.byteOffset = static_cast<size_t>(std::max(0.0, gltf_json::number_or(bv,"byteOffset", 0.0)));
            info.byteLength = static_cast<size_t>(std::max(0.0, gltf_json::number_or(bv,"byteLength", 0.0)));
            info.byteStride = static_cast<size_t>(std::max(0.0, gltf_json::number_or(bv,"byteStride", 0.0)));
            ctx.bufferViews.push_back(info);
        }
    }

    const Json* accessors = root.find("accessors");
    if (accessors && accessors->is_array()) {
        for (const Json& acc : accessors->as_array()) {
            AccessorInfo info;
            info.bufferView = gltf_json::int_or(acc,"bufferView", -1);
            info.byteOffset = static_cast<size_t>(std::max(0.0, gltf_json::number_or(acc,"byteOffset", 0.0)));
            info.componentType = gltf_json::int_or(acc,"componentType", 0);
            info.count = static_cast<size_t>(std::max(0.0, gltf_json::number_or(acc,"count", 0.0)));
            info.components = type_components(gltf_json::string_or(acc,"type"));
            info.normalized = gltf_json::bool_or(acc,"normalized", false);
            ctx.accessors.push_back(info);
        }
    }

    // Decode images into textures.
    const Json* images = root.find("images");
    if (images && images->is_array()) {
        for (size_t i = 0; i < images->as_array().size(); ++i) {
            const Json& image = images->as_array()[i];
            std::vector<uint8_t> bytes;
            std::string image_error;
            if (!read_gltf_image_bytes(root, ctx, image, bytes, image_error)) {
                // Missing/broken texture should not prevent geometry from loading.
                ctx.imageTextureIndex.push_back(-1);
                continue;
            }
            TextureData texture;
            std::string decode_error;
            if (!load_texture_from_memory(bytes.data(), bytes.size(), texture, decode_error)) {
                ctx.imageTextureIndex.push_back(-1);
                continue;
            }
            texture.source = gltf_json::string_or(image,"uri", gltf_json::string_or(image,"name", "embedded"));
            ctx.textures.push_back(std::move(texture));
            ctx.imageTextureIndex.push_back(static_cast<int>(ctx.textures.size() - 1));
        }
    }

    // Materials.
    const Json* materials = root.find("materials");
    if (materials && materials->is_array()) {
        for (const Json& mat : materials->as_array()) {
            MaterialData data;
            data.name = gltf_json::string_or(mat,"name", "material");
            const Json* pbr = mat.find("pbrMetallicRoughness");
            if (pbr && pbr->is_object()) {
                const Json* factor = pbr->find("baseColorFactor");
                if (factor && factor->is_array() && factor->as_array().size() >= 3) {
                    data.base_color = math::Vec3(
                        static_cast<float>(factor->as_array()[0].as_number(1.0)),
                        static_cast<float>(factor->as_array()[1].as_number(1.0)),
                        static_cast<float>(factor->as_array()[2].as_number(1.0)));
                }
                const Json* tex_info = pbr->find("baseColorTexture");
                if (tex_info && tex_info->is_object()) {
                    const int tex_index = gltf_json::int_or(*tex_info,"index", -1);
                    const Json* textures = root.find("textures");
                    if (textures && textures->is_array() &&
                        tex_index >= 0 && static_cast<size_t>(tex_index) < textures->as_array().size()) {
                        const Json& tex = textures->as_array()[static_cast<size_t>(tex_index)];
                        const int source = gltf_json::int_or(tex,"source", -1);
                        if (source >= 0 && static_cast<size_t>(source) < ctx.imageTextureIndex.size()) {
                            data.texture_index = ctx.imageTextureIndex[static_cast<size_t>(source)];
                        }
                    }
                }
            }
            ctx.materials.push_back(data);
        }
    }
    return true;
}

bool build_primitive_mesh(const GltfContext& ctx, int /*mesh_index*/, size_t primitive_index,
                          const Json& primitive, const Mat4f& world,
                          const std::string& mesh_name, MeshData& out_mesh, std::string& error) {
    const Json* attributes = primitive.find("attributes");
    if (!attributes || !attributes->is_object()) {
        error = "glTF primitive missing attributes";
        return false;
    }
    const int position_index = gltf_json::int_or(*attributes,"POSITION", -1);
    if (position_index < 0) {
        error = "glTF primitive missing POSITION";
        return false;
    }

    std::vector<double> positions;
    size_t pos_comps = 0;
    if (!read_accessor_raw(ctx, position_index, positions, pos_comps, error)) return false;
    if (pos_comps != 3) {
        error = "glTF POSITION accessor is not VEC3";
        return false;
    }
    const size_t vertex_count = positions.size() / 3;
    if (vertex_count == 0) return false;

    std::vector<double> normals;
    size_t normal_comps = 0;
    const int normal_index = gltf_json::int_or(*attributes,"NORMAL", -1);
    bool has_normals = false;
    if (normal_index >= 0 && read_accessor_raw(ctx, normal_index, normals, normal_comps, error) &&
        normal_comps == 3 && normals.size() == vertex_count * 3) {
        has_normals = true;
    }

    std::vector<double> uvs;
    size_t uv_comps = 0;
    const int uv_index = gltf_json::int_or(*attributes,"TEXCOORD_0", -1);
    bool has_uvs = false;
    if (uv_index >= 0 && read_accessor_raw(ctx, uv_index, uvs, uv_comps, error) &&
        uv_comps == 2 && uvs.size() == vertex_count * 2) {
        has_uvs = true;
    }

    std::vector<uint32_t> indices;
    const int indices_index = gltf_json::int_or(primitive,"indices", -1);
    if (indices_index >= 0) {
        std::vector<double> raw_indices;
        size_t idx_comps = 0;
        if (!read_accessor_raw(ctx, indices_index, raw_indices, idx_comps, error)) return false;
        indices.reserve(raw_indices.size());
        for (double value : raw_indices) {
            const long long iv = static_cast<long long>(std::llround(value));
            if (iv < 0 || static_cast<size_t>(iv) >= vertex_count) {
                error = "glTF index out of range";
                return false;
            }
            indices.push_back(static_cast<uint32_t>(iv));
        }
    } else {
        indices.resize(vertex_count);
        for (size_t i = 0; i < vertex_count; ++i) indices[i] = static_cast<uint32_t>(i);
    }
    if (indices.size() < 3) return false;
    indices.resize(indices.size() - (indices.size() % 3));

    out_mesh = MeshData{};
    out_mesh.name = mesh_name + "_" + std::to_string(primitive_index);
    out_mesh.vertices.resize(vertex_count);
    math::Vec3 bmin(std::numeric_limits<float>::max(), std::numeric_limits<float>::max(), std::numeric_limits<float>::max());
    math::Vec3 bmax(std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest());
    for (size_t i = 0; i < vertex_count; ++i) {
        const math::Vec3 local_pos(
            static_cast<float>(positions[i * 3 + 0]),
            static_cast<float>(positions[i * 3 + 1]),
            static_cast<float>(positions[i * 3 + 2]));
        const math::Vec3 world_pos = transform_point(world, local_pos);
        MeshVertex& v = out_mesh.vertices[i];
        v.position = world_pos;
        v.normal = has_normals
            ? transform_normal(world, math::Vec3(
                  static_cast<float>(normals[i * 3 + 0]),
                  static_cast<float>(normals[i * 3 + 1]),
                  static_cast<float>(normals[i * 3 + 2])))
            : math::Vec3(0.0f, 0.0f, 0.0f);
        if (has_uvs) {
            v.u = static_cast<float>(uvs[i * 2 + 0]);
            v.v = static_cast<float>(uvs[i * 2 + 1]);
        } else {
            // Give untextured primitives a valid planar UV (maps 0..1 across the
            // dominant face) so assigning an external texture still works.
            v.u = local_pos.x + 0.5f;
            v.v = local_pos.z + 0.5f;
        }
        bmin.x = std::min(bmin.x, world_pos.x);
        bmin.y = std::min(bmin.y, world_pos.y);
        bmin.z = std::min(bmin.z, world_pos.z);
        bmax.x = std::max(bmax.x, world_pos.x);
        bmax.y = std::max(bmax.y, world_pos.y);
        bmax.z = std::max(bmax.z, world_pos.z);
    }
    out_mesh.indices = std::move(indices);
    out_mesh.bounds_min = bmin;
    out_mesh.bounds_max = bmax;
    out_mesh.material_index = gltf_json::int_or(primitive,"material", -1);

    if (!has_normals) {
        // Accumulate area-weighted face normals per vertex.
        for (size_t i = 0; i + 2 < out_mesh.indices.size(); i += 3) {
            MeshVertex& a = out_mesh.vertices[out_mesh.indices[i + 0]];
            MeshVertex& b = out_mesh.vertices[out_mesh.indices[i + 1]];
            MeshVertex& c = out_mesh.vertices[out_mesh.indices[i + 2]];
            const math::Vec3 n = vec_cross(b.position - a.position, c.position - a.position);
            a.normal = a.normal + n;
            b.normal = b.normal + n;
            c.normal = c.normal + n;
        }
        for (auto& v : out_mesh.vertices) {
            const float len = v.normal.length();
            v.normal = len > 1e-8f ? v.normal * (1.0f / len) : math::Vec3(0.0f, 1.0f, 0.0f);
        }
    }
    return true;
}

void traverse_gltf_node(const Json& root, const GltfContext& ctx, int node_index,
                        const Mat4f& parent, std::vector<bool>& visiting,
                        ModelData& out_model, bool& ok, std::string& error) {
    const Json* nodes = root.find("nodes");
    if (!ok || !nodes || !nodes->is_array()) return;
    if (node_index < 0 || static_cast<size_t>(node_index) >= nodes->as_array().size()) return;
    if (visiting[static_cast<size_t>(node_index)]) {
        error = "glTF node hierarchy contains a cycle";
        ok = false;
        return;
    }
    visiting[static_cast<size_t>(node_index)] = true;
    const Json& node = nodes->as_array()[static_cast<size_t>(node_index)];

    Mat4f local;
    const Json* matrix = node.find("matrix");
    if (matrix && matrix->is_array() && matrix->as_array().size() == 16) {
        for (size_t i = 0; i < 16; ++i) {
            local.m[i] = static_cast<float>(matrix->as_array()[i].as_number(0.0));
        }
    } else {
        math::Vec3 translation(0.0f, 0.0f, 0.0f);
        math::Quat rotation = math::Quat::identity();
        math::Vec3 scale(1.0f, 1.0f, 1.0f);
        if (const Json* t = node.find("translation"); t && t->is_array() && t->as_array().size() >= 3) {
            translation = math::Vec3(
                static_cast<float>(t->as_array()[0].as_number(0.0)),
                static_cast<float>(t->as_array()[1].as_number(0.0)),
                static_cast<float>(t->as_array()[2].as_number(0.0)));
        }
        if (const Json* r = node.find("rotation"); r && r->is_array() && r->as_array().size() >= 4) {
            rotation = math::Quat(
                static_cast<float>(r->as_array()[0].as_number(0.0)),
                static_cast<float>(r->as_array()[1].as_number(0.0)),
                static_cast<float>(r->as_array()[2].as_number(0.0)),
                static_cast<float>(r->as_array()[3].as_number(1.0)));
        }
        if (const Json* s = node.find("scale"); s && s->is_array() && s->as_array().size() >= 3) {
            scale = math::Vec3(
                static_cast<float>(s->as_array()[0].as_number(1.0)),
                static_cast<float>(s->as_array()[1].as_number(1.0)),
                static_cast<float>(s->as_array()[2].as_number(1.0)));
        }
        local = mat4_from_trs(translation, rotation, scale);
    }

    const Mat4f world = mat4_mul(parent, local);

    const int mesh_index = gltf_json::int_or(node,"mesh", -1);
    if (mesh_index >= 0 && static_cast<size_t>(mesh_index) < ctx.meshes.size()) {
        const Json& mesh = ctx.meshes[static_cast<size_t>(mesh_index)];
        const Json* primitives = mesh.find("primitives");
        if (primitives && primitives->is_array()) {
            const std::string mesh_name = gltf_json::string_or(mesh,"name", "mesh_" + std::to_string(mesh_index));
            for (size_t p = 0; p < primitives->as_array().size(); ++p) {
                const Json& primitive = primitives->as_array()[p];
                if (gltf_json::int_or(primitive,"mode", 4) != 4) continue; // triangles only
                MeshData mesh_data;
                if (!build_primitive_mesh(ctx, mesh_index, p, primitive, world, mesh_name, mesh_data, error)) {
                    ok = false;
                    return;
                }
                out_model.meshes.push_back(std::move(mesh_data));
            }
        }
    }

    if (const Json* children = node.find("children"); children && children->is_array()) {
        for (const Json& child : children->as_array()) {
            traverse_gltf_node(root, ctx, static_cast<int>(child.as_number(-1.0)), world,
                               visiting, out_model, ok, error);
            if (!ok) return;
        }
    }
    visiting[static_cast<size_t>(node_index)] = false;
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

bool load_gltf(const std::string& path, ModelData& out_model, std::string& out_error) {
    out_model = ModelData{};
    out_error.clear();
    const fs::path gltf_path(path);
    std::vector<uint8_t> file_bytes;
    if (!read_file_bytes(gltf_path, file_bytes, out_error)) return false;
    if (file_bytes.size() < 4) {
        out_error = "glTF file is too small: " + path;
        return false;
    }

    std::string json_text;
    std::vector<uint8_t> glb_bin;
    const bool is_glb = file_bytes[0] == 'g' && file_bytes[1] == 'l' && file_bytes[2] == 'T' && file_bytes[3] == 'F';
    if (is_glb) {
        if (file_bytes.size() < 20) {
            out_error = "GLB header is truncated: " + path;
            return false;
        }
        uint32_t version = 0, total_length = 0;
        std::memcpy(&version, file_bytes.data() + 4, 4);
        std::memcpy(&total_length, file_bytes.data() + 8, 4);
        if (version != 2) {
            out_error = "Unsupported GLB version (expected 2): " + path;
            return false;
        }
        const size_t limit = std::min<size_t>(file_bytes.size(), total_length);
        size_t offset = 12;
        bool have_json = false;
        while (offset + 8 <= limit) {
            uint32_t chunk_length = 0, chunk_type = 0;
            std::memcpy(&chunk_length, file_bytes.data() + offset, 4);
            std::memcpy(&chunk_type, file_bytes.data() + offset + 4, 4);
            offset += 8;
            if (offset + chunk_length > limit) {
                out_error = "GLB chunk is truncated: " + path;
                return false;
            }
            if (chunk_type == 0x4E4F534A && !have_json) {
                json_text.assign(reinterpret_cast<const char*>(file_bytes.data() + offset), chunk_length);
                have_json = true;
            } else if (chunk_type == 0x004E4942 && glb_bin.empty()) {
                glb_bin.assign(file_bytes.begin() + static_cast<std::ptrdiff_t>(offset),
                               file_bytes.begin() + static_cast<std::ptrdiff_t>(offset + chunk_length));
            }
            offset += chunk_length;
        }
        if (!have_json) {
            out_error = "GLB file has no JSON chunk: " + path;
            return false;
        }
    } else {
        json_text.assign(reinterpret_cast<const char*>(file_bytes.data()), file_bytes.size());
    }

    Json root;
    if (!gltf_json::parse_doc(json_text, root)) {
        out_error = "Invalid glTF JSON: " + path;
        return false;
    }

    const Json* asset = root.find("asset");
    if (asset && asset->is_object()) {
        const std::string version = gltf_json::string_or(*asset,"version");
        if (!version.empty() && version.rfind("2.", 0) != 0) {
            out_error = "Unsupported glTF version '" + version + "' (expected 2.x): " + path;
            return false;
        }
    }

    GltfContext ctx;
    ctx.base_dir = gltf_path.has_parent_path() ? gltf_path.parent_path() : fs::path(".");
    if (!load_gltf_buffers_and_images(root, ctx, glb_bin, out_error)) return false;

    const Json* meshes = root.find("meshes");
    if (meshes && meshes->is_array()) {
        ctx.meshes = meshes->as_array();
    }

    out_model.name = gltf_path.stem().string();

    // Traverse the (first) scene so node transforms are baked into vertices.
    const Json* scenes = root.find("scenes");
    const Json* nodes = root.find("nodes");
    bool ok = true;
    if (nodes && nodes->is_array() && !nodes->as_array().empty()) {
        std::vector<bool> visiting(nodes->as_array().size(), false);
        const Json* scene = nullptr;
        if (scenes && scenes->is_array() && !scenes->as_array().empty()) {
            const size_t scene_index = static_cast<size_t>(std::max(0, gltf_json::int_or(root,"scene", 0)));
            if (scene_index < scenes->as_array().size()) scene = &scenes->as_array()[scene_index];
        }
        const Json* scene_nodes = scene ? scene->find("nodes") : nullptr;
        const Mat4f identity = mat4_identity();
        if (scene_nodes && scene_nodes->is_array()) {
            for (const Json& node_ref : scene_nodes->as_array()) {
                traverse_gltf_node(root, ctx, static_cast<int>(node_ref.as_number(-1.0)), identity,
                                   visiting, out_model, ok, out_error);
                if (!ok) return false;
            }
        } else {
            for (size_t i = 0; i < nodes->as_array().size(); ++i) {
                traverse_gltf_node(root, ctx, static_cast<int>(i), identity, visiting,
                                   out_model, ok, out_error);
                if (!ok) return false;
            }
        }
    } else {
        // No node hierarchy: emit each mesh directly.
        for (size_t m = 0; m < ctx.meshes.size(); ++m) {
            const Json& mesh = ctx.meshes[m];
            const Json* primitives = mesh.find("primitives");
            if (!primitives || !primitives->is_array()) continue;
            const std::string mesh_name = gltf_json::string_or(mesh,"name", "mesh_" + std::to_string(m));
            for (size_t p = 0; p < primitives->as_array().size(); ++p) {
                const Json& primitive = primitives->as_array()[p];
                if (gltf_json::int_or(primitive,"mode", 4) != 4) continue;
                MeshData mesh_data;
                if (!build_primitive_mesh(ctx, static_cast<int>(m), p, primitive, mat4_identity(),
                                          mesh_name, mesh_data, out_error)) {
                    return false;
                }
                out_model.meshes.push_back(std::move(mesh_data));
            }
        }
    }

    if (out_model.meshes.empty()) {
        out_error = "glTF contains no triangle geometry: " + path;
        return false;
    }

    out_model.textures = std::move(ctx.textures);
    out_model.materials = std::move(ctx.materials);
    out_model.has_geometry = true;
    // Compute overall bounds.
    out_model.bounds_min = math::Vec3(std::numeric_limits<float>::max(),
                                      std::numeric_limits<float>::max(),
                                      std::numeric_limits<float>::max());
    out_model.bounds_max = math::Vec3(std::numeric_limits<float>::lowest(),
                                      std::numeric_limits<float>::lowest(),
                                      std::numeric_limits<float>::lowest());
    for (const auto& mesh : out_model.meshes) {
        out_model.bounds_min.x = std::min(out_model.bounds_min.x, mesh.bounds_min.x);
        out_model.bounds_min.y = std::min(out_model.bounds_min.y, mesh.bounds_min.y);
        out_model.bounds_min.z = std::min(out_model.bounds_min.z, mesh.bounds_min.z);
        out_model.bounds_max.x = std::max(out_model.bounds_max.x, mesh.bounds_max.x);
        out_model.bounds_max.y = std::max(out_model.bounds_max.y, mesh.bounds_max.y);
        out_model.bounds_max.z = std::max(out_model.bounds_max.z, mesh.bounds_max.z);
    }
    return true;
}

bool is_texture_path(const std::string& path) {
    const std::string ext = lowercase_extension(fs::path(path));
    return ext == ".png" || ext == ".jpg" || ext == ".jpeg" || ext == ".bmp" || ext == ".tga";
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
