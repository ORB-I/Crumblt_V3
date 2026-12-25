#pragma once

#include <cstdint>
#include <string>
#include <vector>
#include "crumblt/core/math.hpp"

namespace crumblt::assets {

// A single indexed vertex of a loaded model mesh.
struct MeshVertex {
    math::Vec3 position;
    math::Vec3 normal;
    float u{0.0f};
    float v{0.0f};
};

// One glTF primitive (a triangle list) with bounds in model-local space.
struct MeshData {
    std::string name;
    std::vector<MeshVertex> vertices;
    std::vector<uint32_t> indices;
    math::Vec3 bounds_min{0.0f, 0.0f, 0.0f};
    math::Vec3 bounds_max{0.0f, 0.0f, 0.0f};
    int material_index{-1};
};

struct MaterialData {
    std::string name;
    int texture_index{-1};
    math::Vec3 base_color{1.0f, 1.0f, 1.0f};
};

// Decoded RGBA8 image (top-left origin, matching glTF UV space).
struct TextureData {
    int width{0};
    int height{0};
    std::vector<uint8_t> rgba;
    std::string source;
};

// Loaded model (glTF 2.0 .gltf or .glb) flattened into world-space primitives.
struct ModelData {
    std::string name;
    std::vector<MeshData> meshes;
    std::vector<MaterialData> materials;
    std::vector<TextureData> textures;
    math::Vec3 bounds_min{0.0f, 0.0f, 0.0f};
    math::Vec3 bounds_max{0.0f, 0.0f, 0.0f};
    bool has_geometry{false};

    uint32_t triangle_count() const {
        uint32_t total = 0;
        for (const auto& mesh : meshes) {
            total += static_cast<uint32_t>(mesh.indices.size() / 3);
        }
        return total;
    }

    uint32_t vertex_count() const {
        uint32_t total = 0;
        for (const auto& mesh : meshes) {
            total += static_cast<uint32_t>(mesh.vertices.size());
        }
        return total;
    }
};

// Loads a glTF 2.0 (.gltf with external/data-URI buffers and images, or .glb)
// file. Supports triangle primitives, node transforms, normals, TEXCOORD_0,
// indices, and base-color textures stored as PNG/JPEG/etc.
bool load_gltf(const std::string& path, ModelData& out_model, std::string& out_error);

// Decodes an image file (PNG is the supported Phase 2a texture format; stb_image
// also accepts JPEG/BMP/TGA) into RGBA8.
bool load_texture(const std::string& path, TextureData& out_texture, std::string& out_error);

// Decodes an image already held in memory (used for embedded glTF images).
bool load_texture_from_memory(const unsigned char* data, size_t size,
                              TextureData& out_texture, std::string& out_error);

// True when the path has a texture extension.
bool is_texture_path(const std::string& path);
// True when the path has a .gltf/.glb extension.
bool is_model_path(const std::string& path);

// Sanitizes a file stem so it can be used as an asset folder/file name.
std::string sanitize_asset_stem(const std::string& raw);

// Copies a model (plus its external buffers/images for .gltf) into
// <assets_root>/models/<stem>/ and returns the asset-relative path
// (e.g. "assets/models/duck/duck.gltf"). Files already inside assets_root are
// returned in place without copying.
bool import_model_to_assets(const std::string& source_path, const std::string& assets_root,
                            std::string& out_asset_path, std::string& out_error);

// Copies a texture into <assets_root>/textures/<stem>.<ext> and returns the
// asset-relative path (e.g. "assets/textures/brick.png").
bool import_texture_to_assets(const std::string& source_path, const std::string& assets_root,
                              std::string& out_asset_path, std::string& out_error);

} // namespace crumblt::assets
