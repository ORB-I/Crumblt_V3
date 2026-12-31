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
    // glTF metallic-roughness PBR fields (defaults per glTF spec). Consumed
    // by the Standard lit shader (GGX metallic workflow), the fixed-function
    // fallback (specular/shininess/emissive approximation) and the software
    // ray tracer (GGX direct light + Fresnel-weighted environment reflection).
    float alpha{1.0f};
    float metallic{1.0f};
    float roughness{1.0f};
    math::Vec3 emissive{0.0f, 0.0f, 0.0f};
    std::string alpha_mode{"OPAQUE"};  // OPAQUE | MASK | BLEND
    bool double_sided{false};
};

// Resolved material for one mesh primitive (item 6). mesh.material_id is a
// user-authored string with three meanings, in priority order:
//   1. empty/"materials/default.mat"/unknown: no override - use the glTF
//      material (or the built-in default when the primitive has none).
//   2. a texture path (.png/.jpg/.bmp/.tga): texture override.
//   3. a built-in name ("player","metal","wood","brick","glass") or a
//      glTF material *name* in the same model: procedural tint override
//      that replaces the glTF material entirely.
// Anything else (e.g. "materials/custom.mat") resolves to the glTF material
// unchanged - unknown ids never break rendering.
struct ResolvedMaterial {
    MaterialData gltf;            // effective glTF material (or built-in default)
    bool has_gltf{false};
    bool is_builtin_override{false};
    MaterialData builtin;         // valid when is_builtin_override
    bool has_texture_override{false};
    std::string texture_override_path;
    bool has_named_override{false};
    MaterialData named;           // valid when has_named_override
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
        for (const auto& mesh : meshes) total += static_cast<uint32_t>(mesh.vertices.size());
        return total;
    }
};

ResolvedMaterial resolve_material(const std::string& material_id,
                                  const ModelData* model, int gltf_material_index);
// Effective material for shading: builtin override > named override > glTF/default.
MaterialData effective_material(const ResolvedMaterial& resolved);
// Clamp PBR factors into valid ranges (metallic/roughness [0,1], alpha [0,1],
// non-negative emissive) so malformed glTF values never produce NaN shading.
MaterialData pbr_sanitize(const MaterialData& in);
bool lookup_builtin_material(const std::string& material_id, MaterialData& out);
const MaterialData& builtin_default_material();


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

// Same as load_texture_from_memory, but checks the declared image dimensions
// against max_dimension before decoding so hostile embedded images cannot
// force huge allocations. max_dimension <= 0 is rejected.
bool load_texture_from_memory_limited(const unsigned char* data, size_t size, int max_dimension,
                                      TextureData& out_texture, std::string& out_error);

// True when the path has a texture extension.
bool is_texture_path(const std::string& path);
// True when the path has a .gltf/.glb extension.
bool is_model_path(const std::string& path);

// Sanitizes a file stem so it can be used as an asset folder/file name.
std::string sanitize_asset_stem(const std::string& raw);

// Result metadata for an asset import.
struct AssetImportInfo {
    bool skinned{false};            // true when imported through the skinned loader
    bool deduplicated{false};       // true when an identical asset already existed
    bool copied{false};             // false when the source was already under assets_root
    uint32_t format_version{1};     // skinned model format marker (0 for static models)
    std::string sha256;             // content hash (GLB bytes or composite glTF hash)
};

// Content hash for a model: SHA-256 of the .glb bytes, or a framed composite of
// the .gltf JSON plus its local external buffer/image files in sorted order.
// Unsafe external URIs (URLs, absolute paths, '..') are rejected.
bool compute_model_asset_hash(const std::string& path, std::string& out_sha256,
                              std::string& out_error);

// Copies a model (plus its external buffers/images for .gltf) into
// <assets_root>/models/<stem>/ and returns the asset-relative path
// (e.g. "assets/models/duck/duck.gltf"). Files already inside assets_root are
// returned in place without copying. Identical content already present under
// <assets_root>/models is deduplicated and its existing path is returned.
// When provided, out_info receives the hash and import outcome.
bool import_model_to_assets(const std::string& source_path, const std::string& assets_root,
                            std::string& out_asset_path, std::string& out_error,
                            AssetImportInfo* out_info = nullptr);

// Copies a texture into <assets_root>/textures/<stem>.<ext> and returns the
// asset-relative path (e.g. "assets/textures/brick.png").
bool import_texture_to_assets(const std::string& source_path, const std::string& assets_root,
                              std::string& out_asset_path, std::string& out_error);

} // namespace crumblt::assets
