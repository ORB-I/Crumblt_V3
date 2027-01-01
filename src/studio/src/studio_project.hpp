#pragma once
#include "studio_types.hpp"
namespace crumblt::studio_project {
using crumblt::studio_types::AssetCache;
using crumblt::studio_types::AssetListEntry;
using crumblt::studio_types::AssetListing;
using crumblt::studio_types::Camera;
using crumblt::studio_types::GizmoState;
using crumblt::studio_types::ProjectState;
using crumblt::studio_types::ScriptManifestInfo;
using crumblt::studio_types::ViewportRect;
inline constexpr const char* kStudioVersion = "3.1.3192";
inline constexpr const char* kRoomsDirectory = "rooms";
inline constexpr const char* kAssetsDirectory = "assets";
AssetListing scan_assets();
std::string unique_entity_name(const crumblt::Registry& registry, const std::string& base);
entt::entity place_model_entity(crumblt::Registry& registry, AssetCache& assets, const std::string& asset_path, const crumblt::math::Vec3& ground_pos, ProjectState& project, entt::entity& selected_entity);
void assign_texture_to_entity(crumblt::Registry& registry, entt::entity entity, const std::string& texture_path, ProjectState& project);
void assign_model_to_entity(crumblt::Registry& registry, AssetCache& assets, entt::entity entity, const std::string& model_path, ProjectState& project);
void draw_transform_gizmo(crumblt::Registry& registry, entt::entity selected_entity, const Camera& camera, const ViewportRect& viewport, GizmoState& gizmo, bool playing, ProjectState& project);
std::string sanitize_file_stem(const std::string& raw);
std::vector<std::string> list_project_files();
bool is_safe_subpath(const std::filesystem::path& base_dir, const std::filesystem::path& target_path, const std::vector<std::string>& allowed_exts);
bool save_project_to_file(ProjectState& project, const crumblt::Registry& registry, const std::string& path, std::string& error);
bool load_project_from_file(ProjectState& project, crumblt::Registry& registry, entt::entity& selected_entity, const std::string& path, std::string& error);
void create_new_project(ProjectState& project, crumblt::Registry& registry, entt::entity& selected_entity);
std::string resolve_relative_file(const std::string& relative);
bool is_script_module_extension(const std::filesystem::path& path);
std::string canonical_script_key(const std::string& path);
std::string stable_script_id(const std::string& path);
bool studio_manifest_bool_field(const std::string& json, const char* key, bool& out);
std::string studio_manifest_norm_key(std::string value);
bool studio_manifest_persist_for(const ScriptManifestInfo& manifest, const std::string& script_id);
bool load_script_manifest_info(const std::string& manifest_path, ScriptManifestInfo& info);
bool load_capability_manifest(const std::string& manifest_path, std::unordered_set<std::string>& caps);
std::unordered_set<std::string> studio_effective_capabilities(
    const ScriptManifestInfo& manifest, const std::string& script_id,
    const std::string& context = "Server", bool on_client_machine = false);
bool studio_legacy_full_object_trust(const ScriptManifestInfo& manifest,
                                     const std::string& script_id);
crumblt::capabilities::ScriptLimits studio_manifest_limits(const ScriptManifestInfo& manifest);
} // namespace crumblt::studio_project
