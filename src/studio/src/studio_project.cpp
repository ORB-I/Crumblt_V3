#include "studio_all.hpp"
#include "ImGuizmo.h"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <fstream>
#include <iostream>
namespace fs = std::filesystem;
namespace crumblt::studio_project {
using crumblt::studio_types::AssetCache;
using crumblt::studio_types::AssetListEntry;
using crumblt::studio_types::AssetListing;
using crumblt::studio_types::Camera;
using crumblt::studio_types::GizmoState;
using crumblt::studio_types::ProjectState;
using crumblt::studio_types::ScriptManifestInfo;
using crumblt::studio_types::ViewportRect;
// --- Project (room) file management --------------------------------------


;

// --- Asset browser helpers ----------------------------------------------

;

;

AssetListing scan_assets() {
    AssetListing listing;
    std::error_code ec;
    const std::filesystem::path root(kAssetsDirectory);
    const std::filesystem::path models_dir = root / "models";
    if (std::filesystem::is_directory(models_dir, ec)) {
        for (const auto& entry : std::filesystem::recursive_directory_iterator(models_dir, ec)) {
            if (!entry.is_regular_file(ec)) continue;
            const std::string path = entry.path().generic_string();
            if (!crumblt::assets::is_model_path(path)) continue;
            listing.models.push_back({path, entry.path().stem().string()});
        }
    }
    const std::filesystem::path textures_dir = root / "textures";
    if (std::filesystem::is_directory(textures_dir, ec)) {
        for (const auto& entry : std::filesystem::recursive_directory_iterator(textures_dir, ec)) {
            if (!entry.is_regular_file(ec)) continue;
            const std::string path = entry.path().generic_string();
            if (!crumblt::assets::is_texture_path(path)) continue;
            listing.textures.push_back({path, entry.path().filename().string()});
        }
    }
    auto by_path = [](const AssetListEntry& a, const AssetListEntry& b) { return a.path < b.path; };
    std::sort(listing.models.begin(), listing.models.end(), by_path);
    std::sort(listing.textures.begin(), listing.textures.end(), by_path);
    return listing;
}

std::string unique_entity_name(const crumblt::Registry& registry, const std::string& base) {
    auto name_view = registry.view<const crumblt::ecs::Name>();
    auto name_taken = [&](const std::string& candidate) {
        for (auto [entity, name] : name_view.each()) {
            (void)entity;
            if (name.value == candidate) return true;
        }
        return false;
    };
    if (!name_taken(base)) return base;
    for (int index = 2; index < 100000; ++index) {
        const std::string candidate = base + " " + std::to_string(index);
        if (!name_taken(candidate)) return candidate;
    }
    return base;
}

// Spawns a placed instance of an imported model with its bottom resting on ground_pos.y.
entt::entity place_model_entity(crumblt::Registry& registry, AssetCache& assets,
                                const std::string& asset_path,
                                const crumblt::math::Vec3& ground_pos,
                                ProjectState& project, entt::entity& selected_entity) {
    AssetCache::ModelEntry* entry = assets.get_model(asset_path);
    if (!entry || !entry->loaded || !entry->data.has_geometry) {
        std::cerr << "[Studio] Cannot place model '" << asset_path << "': "
                  << (entry && !entry->error.empty() ? entry->error : "no geometry") << "\n";
        return entt::null;
    }

    std::string base_name = entry->data.name.empty()
        ? std::filesystem::path(asset_path).stem().string()
        : entry->data.name;
    if (base_name.empty()) base_name = "Model";
    const std::string entity_name = unique_entity_name(registry, base_name);

    crumblt::math::Vec3 spawn = ground_pos;
    spawn.y = ground_pos.y - entry->data.bounds_min.y;

    entt::entity entity = create_named_entity(registry, entity_name, spawn);
    registry.emplace<crumblt::ecs::Mesh>(entity, asset_path, "materials/default.mat");
    // Static box collider matching the model's local AABB (the crate is a box).
    const auto& bounds_min = entry->data.bounds_min;
    const auto& bounds_max = entry->data.bounds_max;
    crumblt::ecs::BoxCollider collider;
    collider.center = crumblt::math::Vec3(
        (bounds_min.x + bounds_max.x) * 0.5f,
        (bounds_min.y + bounds_max.y) * 0.5f,
        (bounds_min.z + bounds_max.z) * 0.5f);
    collider.half_extents = crumblt::math::Vec3(
        std::max(0.05f, std::fabs(bounds_max.x - bounds_min.x) * 0.5f),
        std::max(0.05f, std::fabs(bounds_max.y - bounds_min.y) * 0.5f),
        std::max(0.05f, std::fabs(bounds_max.z - bounds_min.z) * 0.5f));
    collider.is_static = true;
    registry.emplace<crumblt::ecs::BoxCollider>(entity, collider);
    selected_entity = entity;
    project.dirty = true;
    project.status_message = "Placed " + entity_name;
    return entity;
}

void assign_texture_to_entity(crumblt::Registry& registry, entt::entity entity,
                              const std::string& texture_path, ProjectState& project) {
    if (entity == entt::null || !registry.valid(entity)) return;
    auto* mesh = registry.try_get<crumblt::ecs::Mesh>(entity);
    if (!mesh) {
        mesh = &registry.emplace<crumblt::ecs::Mesh>(entity, "models/primitive_cube.obj", texture_path);
    } else {
        mesh->material_id = texture_path;
    }
    if (!registry.try_get<crumblt::ecs::BoxCollider>(entity)) {
        registry.emplace<crumblt::ecs::BoxCollider>(entity);
    }
    project.dirty = true;
    project.status_message = "Assigned texture " + std::filesystem::path(texture_path).filename().string();
}

void assign_model_to_entity(crumblt::Registry& registry, AssetCache& assets,
                            entt::entity entity, const std::string& model_path,
                            ProjectState& project) {
    if (entity == entt::null || !registry.valid(entity)) return;
    auto* mesh = registry.try_get<crumblt::ecs::Mesh>(entity);
    if (!mesh) {
        mesh = &registry.emplace<crumblt::ecs::Mesh>(entity, model_path, "materials/default.mat");
    } else {
        mesh->mesh_asset = model_path;
        mesh->is_visible = true;
    }
    crumblt::ecs::BoxCollider collider;
    AssetCache::ModelEntry* entry = assets.get_model(model_path);
    if (entry && entry->loaded && entry->data.has_geometry) {
        const auto& bounds_min = entry->data.bounds_min;
        const auto& bounds_max = entry->data.bounds_max;
        collider.center = crumblt::math::Vec3(
            (bounds_min.x + bounds_max.x) * 0.5f,
            (bounds_min.y + bounds_max.y) * 0.5f,
            (bounds_min.z + bounds_max.z) * 0.5f);
        collider.half_extents = crumblt::math::Vec3(
            std::max(0.05f, std::fabs(bounds_max.x - bounds_min.x) * 0.5f),
            std::max(0.05f, std::fabs(bounds_max.y - bounds_min.y) * 0.5f),
            std::max(0.05f, std::fabs(bounds_max.z - bounds_min.z) * 0.5f));
    }
    registry.emplace_or_replace<crumblt::ecs::BoxCollider>(entity, collider);
    project.dirty = true;
    project.status_message = "Assigned model " + std::filesystem::path(model_path).stem().string();
}

;

// Draws the translate/rotate/scale manipulator for the selected entity inside
// the Viewport window. The matrices mirror the fixed-function scene render so
// the handles align exactly with the drawn geometry.
void draw_transform_gizmo(crumblt::Registry& registry, entt::entity selected_entity,
                          const Camera& camera, const ViewportRect& viewport,
                          GizmoState& gizmo, bool playing, ProjectState& project) {
    if (playing || !gizmo.enabled) return;
    if (!viewport.valid || viewport.width < 1.0f || viewport.height < 1.0f) return;
    if (selected_entity == entt::null || !registry.valid(selected_entity)) return;

    auto* transform = registry.try_get<crumblt::ecs::Transform>(selected_entity);
    if (!transform) return;

    const Mat4 view = mat4_look_at(camera.pos, camera.target, crumblt::math::Vec3(0.0f, 1.0f, 0.0f));
    const Mat4 projection = mat4_perspective(
        60.0f, viewport.width / std::max(1.0f, viewport.height), 0.1f, 1000.0f);
    Mat4 object = mat4_from_trs(transform->position, transform->rotation, transform->scale);

    ImGuizmo::SetOrthographic(false);
    ImGuizmo::AllowAxisFlip(false);
    ImGuizmo::SetDrawlist(ImGui::GetWindowDrawList());
    ImGuizmo::SetRect(viewport.x, viewport.y, viewport.width, viewport.height);

    float snap_values[3] = {0.5f, 0.5f, 0.5f};
    if (gizmo.operation == ImGuizmo::ROTATE) {
        snap_values[0] = snap_values[1] = snap_values[2] = 15.0f;
    }
    const bool snap_active = gizmo.snap || ImGui::GetIO().KeyCtrl;
    const float* snap = snap_active ? snap_values : nullptr;

    if (ImGuizmo::Manipulate(view.m, projection.m, gizmo.operation, gizmo.mode,
                             object.m, nullptr, snap)) {
        crumblt::math::Vec3 position, scale;
        crumblt::math::Quat rotation;
        mat4_to_trs(object, position, rotation, scale);
        transform->position = position;
        transform->rotation = rotation;
        transform->scale = scale;
        project.dirty = true;
    }
}

std::string sanitize_file_stem(const std::string& raw) {
    const size_t begin = raw.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos) return {};
    const size_t end = raw.find_last_not_of(" \t\r\n");
    std::string out;
    out.reserve(end - begin + 1);
    for (size_t i = begin; i <= end; ++i) {
        const unsigned char ch = static_cast<unsigned char>(raw[i]);
        if (ch < 0x20) continue;
        switch (raw[i]) {
            case '<': case '>': case ':': case '"': case '/': case '\\': case '|': case '?': case '*':
                out += '_';
                break;
            default:
                out += raw[i];
                break;
        }
    }
    // Avoid trailing dots/spaces which are awkward on Windows.
    while (!out.empty() && (out.back() == '.' || out.back() == ' ')) out.pop_back();
    return out;
}

std::vector<std::string> list_project_files() {
    std::vector<std::string> files;
    std::error_code ec;
    if (std::filesystem::is_directory(kRoomsDirectory, ec)) {
        for (const auto& entry : std::filesystem::directory_iterator(kRoomsDirectory, ec)) {
            if (!entry.is_regular_file(ec)) continue;
            if (entry.path().extension() == ".json") {
                files.push_back(entry.path().generic_string());
            }
        }
    }
    std::sort(files.begin(), files.end());
    return files;
}

bool is_safe_subpath(const std::filesystem::path& base_dir,
    const std::filesystem::path& target_path,
    const std::vector<std::string>& allowed_exts) {
    std::error_code ec;
    std::filesystem::create_directories(base_dir, ec);
    const auto canon_base = std::filesystem::weakly_canonical(base_dir, ec);
    if (ec) return false;

    const auto canon_target = std::filesystem::weakly_canonical(target_path, ec);
    if (ec) return false;

    auto mismatch = std::mismatch(canon_base.begin(), canon_base.end(), canon_target.begin());
    if (mismatch.first != canon_base.end() || canon_target == canon_base) {
        return false;
    }

    if (!allowed_exts.empty()) {
        std::string ext = canon_target.extension().string();
        std::transform(ext.begin(), ext.end(), ext.begin(),
            [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (std::find(allowed_exts.begin(), allowed_exts.end(), ext) == allowed_exts.end()) {
            return false;
        }
    }
    return true;
}

bool save_project_to_file(ProjectState& project, const crumblt::Registry& registry,
                          const std::string& path, std::string& error) {
    std::error_code ec;
    const std::filesystem::path fs_path(path);
    if (fs_path.has_parent_path()) {
        std::filesystem::create_directories(fs_path.parent_path(), ec);
    }
    const std::string room_name = project.room_name.empty() ? "Room-Alpha" : project.room_name;
    crumblt::ecs::set_room_settings(const_cast<crumblt::Registry&>(registry), project.room_settings);
    crumblt::WorldSnapshot snapshot = crumblt::WorldSnapshot::capture(registry, 0, room_name);
    if (!snapshot.save_to_file(path)) {
        error = "Failed to save project: " + path;
        return false;
    }
    project.current_path = path;
    project.project_name = fs_path.stem().string();
    project.dirty = false;
    project.status_message = "Saved " + path;
    return true;
}

bool load_project_from_file(ProjectState& project, crumblt::Registry& registry,
                            entt::entity& selected_entity, const std::string& path, std::string& error) {
    crumblt::WorldSnapshot snapshot;
    if (!crumblt::WorldSnapshot::load_from_file(path, snapshot)) {
        error = "Could not load project file: " + path;
        return false;
    }
    snapshot.apply_to(registry);
    project.room_settings = snapshot.room_settings;
    crumblt::ecs::set_room_settings(registry, project.room_settings);
    selected_entity = entt::null;
    project.current_path = path;
    project.project_name = std::filesystem::path(path).stem().string();
    project.room_name = snapshot.room_name.empty() ? "Room-Alpha" : snapshot.room_name;
    project.dirty = false;
    project.status_message = "Loaded " + path;
    if (snapshot.schema_version < crumblt::ecs::kSupportedSchemaVersion) {
        project.status_message += " (v1 flat room: entities defaulted to World; re-save to upgrade)";
        std::cout << "[Studio] Loaded v1 flat room " << path
                  << ": entities defaulted to World (placement deprecation)\n";
    }
    return true;
}

void create_new_project(ProjectState& project, crumblt::Registry& registry, entt::entity& selected_entity) {
    crumblt::WorldSnapshot starter = crumblt::WorldSnapshot::create_default();
    starter.apply_to(registry);
    project.room_settings = starter.room_settings;
    crumblt::ecs::set_room_settings(registry, project.room_settings);
    selected_entity = entt::null;
    project.current_path.clear();
    project.project_name = "Untitled Project";
    project.room_name = starter.room_name;
    project.dirty = false;
    project.status_message = "New project created (starter room template)";
}

std::string resolve_relative_file(const std::string& relative) {
    namespace fs = std::filesystem;
    std::vector<std::string> candidates = {
        relative,
        "../" + relative,
        "../../" + relative,
        "../../../" + relative
    };
    for (const auto& candidate : candidates) {
        std::error_code ec;
        if (fs::exists(candidate, ec)) return candidate;
    }
    return relative;
}

bool is_script_module_extension(const std::filesystem::path& path) {
    std::string ext = path.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return ext == ".wat" || ext == ".wast" || ext == ".wasm" || ext == ".luau";
}

std::string canonical_script_key(const std::string& path) {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path canonical = fs::weakly_canonical(fs::path(path), ec);
    if (ec || canonical.empty()) canonical = fs::path(path).lexically_normal();
    std::string key = canonical.generic_string();
#ifdef _WIN32
    std::transform(key.begin(), key.end(), key.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
#endif
    return key;
}

// Stable identity tag persisted in UgcOwner. Scripts inside a scripts/
// folder use a project-relative "scripts/..." key so Studio, the standalone
// server, and restarts from different working directories agree on ownership.
std::string stable_script_id(const std::string& path) {
    std::string key = canonical_script_key(path);
    static const std::string marker = "/scripts/";
    const size_t pos = key.rfind(marker);
    if (pos != std::string::npos) return key.substr(pos + 1);
    return key;
}

// Discover every playable module dropped into the project scripts/ folder.
// Folder scripts are autoloaded; entities do not need Script components for them.
std::vector<std::string> list_autoload_script_files() {
    namespace fs = std::filesystem;
    std::vector<std::string> files;
    std::error_code ec;
    const fs::path scripts_dir = resolve_relative_file("scripts");
    if (!fs::is_directory(scripts_dir, ec)) return files;
    for (const auto& entry : fs::directory_iterator(scripts_dir, ec)) {
        if (ec) break;
        if (!entry.is_regular_file(ec)) continue;
        if (!is_script_module_extension(entry.path())) continue;
        files.push_back(entry.path().generic_string());
    }
    std::sort(files.begin(), files.end());
    return files;
}

bool studio_manifest_bool_field(const std::string& json, const char* key, bool& out) {
    size_t pos = json.find(std::string("\"") + key + "\"");
    if (pos == std::string::npos) return false;
    size_t colon = json.find(':', pos);
    if (colon == std::string::npos) return false;
    size_t start = json.find_first_not_of(" \t\r\n", colon + 1);
    if (start == std::string::npos) return false;
    if (json.compare(start, 4, "true") == 0) { out = true; return true; }
    if (json.compare(start, 5, "false") == 0) { out = false; return true; }
    return false;
}

std::string studio_manifest_norm_key(std::string value) {
    std::replace(value.begin(), value.end(), '\\', '/');
    while (value.size() > 2 && value[0] == '.' && value[1] == '/') {
        value.erase(0, 2);
    }
    return value;
}

;

bool studio_manifest_persist_for(const ScriptManifestInfo& manifest, const std::string& script_id) {
    const std::string norm = studio_manifest_norm_key(script_id);
    for (const auto& entry : manifest.persist_overrides) {
        const std::string key = studio_manifest_norm_key(entry.first);
        if (key.empty()) continue;
        if (norm == key || (norm.size() > key.size() &&
                            norm.compare(norm.size() - key.size(), key.size(), key) == 0 &&
                            norm[norm.size() - key.size() - 1] == '/')) {
            return entry.second;
        }
    }
    return manifest.persist_across_reload;
}

bool load_script_manifest_info(const std::string& manifest_path, ScriptManifestInfo& info) {
    info = ScriptManifestInfo{};
    std::ifstream in(manifest_path);
    if (!in.is_open()) return false;
    std::string json((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());

    // "script" path (optional)
    {
        size_t p = json.find("\"script\"");
        if (p != std::string::npos) {
            size_t colon = json.find(':', p);
            size_t q1 = colon == std::string::npos ? std::string::npos : json.find('"', colon + 1);
            size_t q2 = q1 == std::string::npos ? std::string::npos : json.find('"', q1 + 1);
            if (q1 != std::string::npos && q2 != std::string::npos) {
                info.script_path = json.substr(q1 + 1, q2 - q1 - 1);
            }
        }
    }

    size_t cap_pos = json.find("\"capabilities\"");
    if (cap_pos != std::string::npos) {
        size_t open = json.find('[', cap_pos);
        size_t close = json.find(']', open == std::string::npos ? cap_pos : open);
        if (open != std::string::npos && close != std::string::npos && close > open) {
            std::string arr = json.substr(open + 1, close - open - 1);
            size_t cursor = 0;
            while (true) {
                size_t q1 = arr.find('"', cursor);
                if (q1 == std::string::npos) break;
                size_t q2 = arr.find('"', q1 + 1);
                if (q2 == std::string::npos) break;
                info.capabilities.insert(arr.substr(q1 + 1, q2 - q1 - 1));
                cursor = q2 + 1;
            }
        }
    }

    {
        size_t tn_pos = json.find("\"trusted_native\"");
        if (tn_pos != std::string::npos) {
            size_t open = json.find('[', tn_pos);
            size_t close = json.find(']', open == std::string::npos ? tn_pos : open);
            if (open != std::string::npos && close != std::string::npos && close > open) {
                std::string arr = json.substr(open + 1, close - open - 1);
                size_t cursor = 0;
                while (info.trusted_native.size() < 16) {
                    size_t q1 = arr.find('"', cursor);
                    if (q1 == std::string::npos) break;
                    size_t q2 = arr.find('"', q1 + 1);
                    if (q2 == std::string::npos) break;
                    info.trusted_native.push_back(arr.substr(q1 + 1, q2 - q1 - 1));
                    cursor = q2 + 1;
                }
            }
        }
    }
    studio_manifest_bool_field(json, "persist_across_reload", info.persist_across_reload);

    size_t ov_pos = json.find("\"persist_overrides\"");
    if (ov_pos != std::string::npos) {
        size_t open = json.find('{', ov_pos);
        if (open != std::string::npos) {
            int depth = 0;
            size_t close = std::string::npos;
            for (size_t i = open; i < json.size(); ++i) {
                if (json[i] == '{') ++depth;
                else if (json[i] == '}') {
                    --depth;
                    if (depth == 0) { close = i; break; }
                }
            }
            if (close != std::string::npos) {
                std::string obj = json.substr(open + 1, close - open - 1);
                size_t cursor = 0;
                while (true) {
                    size_t q1 = obj.find('"', cursor);
                    if (q1 == std::string::npos) break;
                    size_t q2 = obj.find('"', q1 + 1);
                    if (q2 == std::string::npos) break;
                    std::string key = obj.substr(q1 + 1, q2 - q1 - 1);
                    size_t colon = obj.find(':', q2 + 1);
                    if (colon == std::string::npos) break;
                    size_t vstart = obj.find_first_not_of(" \t\r\n", colon + 1);
                    if (vstart == std::string::npos) break;
                    if (obj.compare(vstart, 4, "true") == 0) {
                        info.persist_overrides[key] = true;
                        cursor = vstart + 4;
                    } else if (obj.compare(vstart, 5, "false") == 0) {
                        info.persist_overrides[key] = false;
                        cursor = vstart + 5;
                    } else {
                        size_t next = obj.find(',', vstart);
                        if (next == std::string::npos) break;
                        cursor = next + 1;
                    }
                }
            }
        }
    }
    return true;
}

bool load_capability_manifest(const std::string& manifest_path, std::unordered_set<std::string>& caps) {
    caps.clear();
    ScriptManifestInfo info;
    if (!load_script_manifest_info(manifest_path, info)) return false;
    caps = std::move(info.capabilities);
    return true;
}


} // namespace crumblt::studio_project
namespace crumblt::studio_types { std::string stable_script_id(const std::string& path) { return crumblt::studio_project::stable_script_id(path); } }


namespace crumblt::studio_types::studio_project_fwd {
bool save_project_to_file(struct ProjectState& pr, const crumblt::Registry& reg, const std::string& path, std::string& error) { return crumblt::studio_project::save_project_to_file(pr, reg, path, error); }
std::string resolve_relative_file(const std::string& r) { return crumblt::studio_project::resolve_relative_file(r); }
bool load_capability_manifest(const std::string& mp, std::unordered_set<std::string>& caps) { return crumblt::studio_project::load_capability_manifest(mp, caps); }
}
