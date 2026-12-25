#pragma once
#include "crumblt/core/assets.hpp"
#include "crumblt/core/json.hpp"
#include <filesystem>
#include <string>
#include <vector>
namespace crumblt::assets::gltf_detail {
using Json = crumblt::json::Value;
struct BufferViewInfo { int buffer{-1}; size_t byteOffset{0}; size_t byteLength{0}; size_t byteStride{0}; };
struct AccessorInfo { int bufferView{-1}; size_t byteOffset{0}; int componentType{0}; size_t count{0}; int components{0}; bool normalized{false}; };
struct GltfContext { std::vector<std::vector<uint8_t>> buffers; std::vector<BufferViewInfo> bufferViews; std::vector<AccessorInfo> accessors; std::vector<TextureData> textures; std::vector<int> imageTextureIndex; std::vector<MaterialData> materials; std::vector<Json> meshes; std::filesystem::path base_dir; std::string error; };
bool load_gltf_impl(const std::string& path, ModelData& out_model, std::string& out_error);
bool load_texture_from_memory(const unsigned char* data, size_t size, TextureData& out_texture, std::string& out_error);
} // namespace crumblt::assets::gltf_detail
