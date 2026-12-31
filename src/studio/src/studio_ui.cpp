#include "studio_all.hpp"
#include "crumblt/core/ecs/component_schema.hpp"
#include "crumblt/core/ecs/entity_class.hpp"
#include "crumblt/core/avatar_animation.hpp"
#include "crumblt/core/avatar_render.hpp"
#include "crumblt/core/aa_gl.hpp"
#include "crumblt/core/studio_plugins.hpp"
#include <fstream>
#include <SDL3/SDL.h>
#include "imgui_internal.h"
#include "misc/cpp/imgui_stdlib.h"
#include <algorithm>
#include <cmath>
#include <iostream>
namespace fs = std::filesystem;
namespace crumblt::studio_ui {
using crumblt::studio_types::AssetCache;
using crumblt::studio_types::Camera;
using crumblt::studio_types::DeveloperConsole;
using crumblt::studio_types::GizmoState;
using crumblt::studio_types::PlaySession;
using crumblt::studio_types::ProjectState;
using crumblt::studio_types::ViewportRect;

// ---- Generic Inspector field drawers (item 4) ----
namespace {
template <typename T>
void* field_ptr(T* comp, size_t off) { return reinterpret_cast<char*>(comp) + off; }

bool draw_field(const crumblt::ecs::FieldSchema& f, void* comp_base, entt::entity sel, bool& dirty) {
    using namespace crumblt::ecs;
    char* base = static_cast<char*>(comp_base);
    switch (f.kind) {
        case FieldKind::String: {
            auto* v = reinterpret_cast<std::string*>(base + f.offset);
            if (ImGui::InputText(f.name, v)) { dirty = true; return true; }
            return false;
        }
        case FieldKind::Multiline: {
            auto* v = reinterpret_cast<std::string*>(base + f.offset);
            if (ImGui::InputTextMultiline(f.name, v, ImVec2(-1.0f, 80.0f))) { dirty = true; return true; }
            return false;
        }
        case FieldKind::Vec3: {
            auto* v = reinterpret_cast<crumblt::math::Vec3*>(base + f.offset);
            float a[3] = {v->x, v->y, v->z};
            bool changed = f.has_range
                ? ImGui::DragFloat3(f.name, a, f.drag_speed, f.drag_min, f.drag_max)
                : ImGui::DragFloat3(f.name, a, f.drag_speed);
            if (changed) { v->x = a[0]; v->y = a[1]; v->z = a[2]; dirty = true; }
            return changed;
        }
        case FieldKind::Color3: {
            auto* v = reinterpret_cast<crumblt::math::Vec3*>(base + f.offset);
            float a[3] = {v->x, v->y, v->z};
            if (ImGui::ColorEdit3(f.name, a)) { v->x = a[0]; v->y = a[1]; v->z = a[2]; dirty = true; return true; }
            return false;
        }
        case FieldKind::Float: {
            auto* v = reinterpret_cast<float*>(base + f.offset);
            bool changed = f.has_range
                ? ImGui::DragFloat(f.name, v, f.drag_speed, f.drag_min, f.drag_max)
                : ImGui::DragFloat(f.name, v, f.drag_speed);
            if (changed) dirty = true;
            return changed;
        }
        case FieldKind::Bool: {
            auto* v = reinterpret_cast<bool*>(base + f.offset);
            if (ImGui::Checkbox(f.name, v)) { dirty = true; return true; }
            return false;
        }
        case FieldKind::UInt32: {
            auto* v = reinterpret_cast<uint32_t*>(base + f.offset);
            int iv = static_cast<int>(*v);
            if (ImGui::InputInt(f.name, &iv)) { *v = static_cast<uint32_t>(std::max(0, iv)); dirty = true; return true; }
            return false;
        }
        case FieldKind::UInt64: {
            auto* v = reinterpret_cast<uint64_t*>(base + f.offset);
            if (ImGui::InputScalar(f.name, ImGuiDataType_U64, v)) { dirty = true; return true; }
            return false;
        }
        case FieldKind::Int64: {
            auto* v = reinterpret_cast<int64_t*>(base + f.offset);
            if (ImGui::InputScalar(f.name, ImGuiDataType_S64, v)) { dirty = true; return true; }
            return false;
        }
        case FieldKind::EulerDeg: {
            auto* v = reinterpret_cast<crumblt::math::Quat*>(base + f.offset);
            static entt::entity rotation_owner = entt::null;
            static float rotation_euler[3] = {0.0f, 0.0f, 0.0f};
            static bool rotation_editing = false;
            if (rotation_owner != sel || (!rotation_editing && !ImGuizmo::IsUsing())) {
                const crumblt::math::Vec3 euler = quat_to_euler_deg(*v);
                rotation_euler[0] = euler.x; rotation_euler[1] = euler.y; rotation_euler[2] = euler.z;
                rotation_owner = sel;
            }
            bool changed = ImGui::DragFloat3(f.name, rotation_euler, 0.5f, -360.0f, 360.0f, "%.1f", ImGuiSliderFlags_AlwaysClamp);
            if (changed) {
                *v = euler_deg_to_quat(crumblt::math::Vec3(rotation_euler[0], rotation_euler[1], rotation_euler[2]));
                dirty = true;
            }
            rotation_editing = ImGui::IsItemActive();
            return changed;
        }
    }
    return false;
}

template <typename T>
void draw_component_fields(const crumblt::ecs::ComponentSchema& schema, T* comp, entt::entity sel, bool& dirty) {
    if (!comp) return;
    if (!ImGui::CollapsingHeader(schema.component, ImGuiTreeNodeFlags_DefaultOpen)) return;
    for (size_t i = 0; i < schema.field_count; ++i) {
        draw_field(schema.fields[i], field_ptr<T>(comp, 0), sel, dirty);
    }
}
} // namespace
void setup_default_dock_layout(ImGuiID dockspace_id, const ImVec2& size) {
    ImGui::DockBuilderRemoveNode(dockspace_id);
    ImGui::DockBuilderAddNode(dockspace_id, ImGuiDockNodeFlags_DockSpace);
    ImGui::DockBuilderSetNodeSize(dockspace_id, size);

    ImGuiID dock_main = dockspace_id;
    ImGuiID dock_bottom = ImGui::DockBuilderSplitNode(dock_main, ImGuiDir_Down, 0.24f, nullptr, &dock_main);
    ImGuiID dock_top = ImGui::DockBuilderSplitNode(dock_main, ImGuiDir_Up, 0.11f, nullptr, &dock_main);
    ImGuiID dock_left = ImGui::DockBuilderSplitNode(dock_main, ImGuiDir_Left, 0.24f, nullptr, &dock_main);
    ImGuiID dock_right = ImGui::DockBuilderSplitNode(dock_main, ImGuiDir_Right, 0.24f, nullptr, &dock_main);
    ImGuiID dock_left_top = ImGui::DockBuilderSplitNode(dock_left, ImGuiDir_Up, 0.60f, nullptr, &dock_left);

    ImGui::DockBuilderDockWindow("Crumblt Studio", dock_top);
    ImGui::DockBuilderDockWindow("Hierarchy", dock_left_top);
    ImGui::DockBuilderDockWindow("Assets", dock_left);
    ImGui::DockBuilderDockWindow("Inspector", dock_right);
    ImGui::DockBuilderDockWindow("Viewport", dock_main);
    ImGui::DockBuilderDockWindow("Developer Console", dock_bottom);
    ImGui::DockBuilderFinish(dockspace_id);
}

void draw_studio_dockspace() {
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    // Leave room for the application menu bar (File / Edit / Help) drawn above.
    const float menu_bar_height = ImGui::GetFrameHeight();
    const ImVec2 host_pos(viewport->Pos.x, viewport->Pos.y + menu_bar_height);
    const ImVec2 host_size(viewport->Size.x, std::max(1.0f, viewport->Size.y - menu_bar_height));
    ImGui::SetNextWindowPos(host_pos);
    ImGui::SetNextWindowSize(host_size);
    ImGui::SetNextWindowViewport(viewport->ID);
    ImGui::SetNextWindowBgAlpha(0.0f);

    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    const ImGuiWindowFlags host_flags =
        ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize |
        ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoBringToFrontOnFocus |
        ImGuiWindowFlags_NoNavFocus | ImGuiWindowFlags_NoDocking;

    ImGui::Begin("##StudioDockSpaceHost", nullptr, host_flags);
    ImGui::PopStyleVar(3);

    const ImGuiID dockspace_id = ImGui::GetID("StudioDockSpace");
    static bool layout_checked = false;
    if (!layout_checked) {
        layout_checked = true;
        bool need_default_layout = ImGui::DockBuilderGetNode(dockspace_id) == nullptr;
        if (!need_default_layout) {
            // Migrate layouts saved before the Developer Console existed (or
            // layouts where the console was left floating) to a docked bottom tab.
            ImGuiWindowSettings* console_settings =
                ImGui::FindWindowSettingsByID(ImGui::GetID("Developer Console"));
            if (!console_settings || console_settings->DockId == 0 ||
                ImGui::DockBuilderGetNode(console_settings->DockId) == nullptr) {
                need_default_layout = true;
            }
        }
        if (need_default_layout) {
            setup_default_dock_layout(dockspace_id, host_size);
        }
    }

    // Keep the dockspace root background transparent so the 3D Viewport scene
    // rendered behind the ImGui draw data remains visible.
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
    ImGui::DockSpace(dockspace_id, ImVec2(0.0f, 0.0f), ImGuiDockNodeFlags_PassthruCentralNode);
    ImGui::PopStyleColor();
    ImGui::End();
}

namespace {
// M4 Studio inspector card: animated avatar appearance + animator intent +
// per-user preview controls (rigged model picker, clip preview, scrub, bones).
void draw_avatar_inspector_section(crumblt::Registry& registry, entt::entity entity,
                                   ProjectState& project, DeveloperConsole& console, bool playing) {
    auto* avatar = registry.try_get<crumblt::ecs::Avatar>(entity);
    auto* appearance = registry.try_get<crumblt::ecs::AvatarAppearance>(entity);
    auto* animator = registry.try_get<crumblt::ecs::AvatarAnimator>(entity);
    if (!avatar && !appearance && !animator) return;

    static AssetListing avatar_models;
    static std::chrono::steady_clock::time_point last_scan{};
    const auto scan_now = std::chrono::steady_clock::now();
    if (last_scan.time_since_epoch().count() == 0 || scan_now - last_scan > std::chrono::seconds(2)) {
        avatar_models = scan_assets();
        last_scan = scan_now;
    }

    ImGui::SeparatorText("Avatar (Animated Rig)");
    std::string asset_error;
    std::vector<std::string> clips;
    const std::string model_asset = appearance ? appearance->model_asset : std::string{};
    const std::string model_hash = appearance ? appearance->model_hash : std::string{};
    const bool asset_ok = !model_asset.empty() &&
        crumblt::avatar::AvatarRenderer::model_available(model_asset, model_hash, &asset_error, &clips);
    if (!model_asset.empty() && !asset_ok) {
        static std::unordered_set<std::string> warned;
        const std::string key = std::to_string(static_cast<uint32_t>(entity)) + "|" + model_asset + "|" + model_hash;
        if (warned.insert(key).second) {
            console.emit_line(ConsoleLevel::Warn, "Avatar asset warning: " + asset_error);
        }
        ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.35f, 1.0f), "Asset warning: %s", asset_error.c_str());
    } else if (model_asset.empty()) {
        ImGui::TextDisabled("No model asset: renders the capsule fallback (legacy v1.5.0 compatible).");
    } else {
        ImGui::TextDisabled("Rig OK: %zu clips, skinned skeleton present.", clips.size());
    }

    ImGui::BeginDisabled(playing);
    if (!appearance) {
        if (ImGui::Button("Add Avatar Appearance")) {
            appearance = &registry.emplace<crumblt::ecs::AvatarAppearance>(entity, crumblt::avatar::default_animated_appearance());
            project.dirty = true;
        }
    }
    if (appearance) {
        ImGui::PushItemWidth(-120.0f);
        const char* current_label = appearance->model_asset.empty() ? "(capsule only)" : appearance->model_asset.c_str();
        if (ImGui::BeginCombo("Model Asset", current_label)) {
            if (ImGui::Selectable("(capsule only)", appearance->model_asset.empty())) {
                appearance->model_asset.clear();
                appearance->model_hash.clear();
                project.dirty = true;
            }
            for (const auto& m : avatar_models.models) {
                std::string err;
                if (!crumblt::avatar::AvatarRenderer::model_available(m.path, std::string(), &err)) continue; // rigged only
                const bool sel = appearance->model_asset == m.path;
                if (ImGui::Selectable(m.path.c_str(), sel)) {
                    appearance->model_asset = m.path;
                    appearance->model_hash = crumblt::avatar::AvatarRenderer::model_resolved_hash(m.path);
                    project.dirty = true;
                }
            }
            ImGui::EndCombo();
        }
        if (ImGui::InputText("Model Path", &appearance->model_asset)) project.dirty = true;
        if (ImGui::DragFloat("Avatar Scale", &appearance->scale, 0.02f, 0.1f, 5.0f)) project.dirty = true;
        if (ImGui::DragFloat("Avatar Height", &appearance->height, 0.02f, 0.2f, 5.0f)) project.dirty = true;
        float tint[3] = {appearance->tint.x, appearance->tint.y, appearance->tint.z};
        if (ImGui::ColorEdit3("Tint", tint)) { appearance->tint = crumblt::math::Vec3(tint[0], tint[1], tint[2]); project.dirty = true; }
        float body[3] = {appearance->body_color.x, appearance->body_color.y, appearance->body_color.z};
        if (ImGui::ColorEdit3("Body Color", body)) { appearance->body_color = crumblt::math::Vec3(body[0], body[1], body[2]); project.dirty = true; }
        float shirt[3] = {appearance->shirt_color.x, appearance->shirt_color.y, appearance->shirt_color.z};
        if (ImGui::ColorEdit3("Shirt Color", shirt)) { appearance->shirt_color = crumblt::math::Vec3(shirt[0], shirt[1], shirt[2]); project.dirty = true; }
        float pants[3] = {appearance->pants_color.x, appearance->pants_color.y, appearance->pants_color.z};
        if (ImGui::ColorEdit3("Pants Color", pants)) { appearance->pants_color = crumblt::math::Vec3(pants[0], pants[1], pants[2]); project.dirty = true; }
        if (ImGui::InputText("Model Hash", &appearance->model_hash)) project.dirty = true;
        if (ImGui::Button("Use Default Rig")) {
            *appearance = crumblt::avatar::default_animated_appearance();
            project.dirty = true;
        }
        ImGui::SameLine();
        if (ImGui::Button("Compute Hash")) {
            appearance->model_hash = crumblt::avatar::AvatarRenderer::model_resolved_hash(appearance->model_asset);
            project.dirty = true;
        }
        ImGui::PopItemWidth();
    }

    if (!animator) {
        if (ImGui::Button("Add Avatar Animator")) {
            animator = &registry.emplace<crumblt::ecs::AvatarAnimator>(entity, crumblt::avatar::default_avatar_animator());
            project.dirty = true;
        }
    }
    if (animator) {
        ImGui::PushItemWidth(-120.0f);
        ImGui::SeparatorText("Animator Intent (replicated)");
        const char* clip_label = animator->current_clip.empty() ? "(none / locomotion)" : animator->current_clip.c_str();
        if (ImGui::BeginCombo("Animator Clip", clip_label)) {
            if (ImGui::Selectable("(none / locomotion)", animator->current_clip.empty())) {
                animator->current_clip.clear();
                project.dirty = true;
            }
            for (const auto& c : clips) {
                if (ImGui::Selectable(c.c_str(), animator->current_clip == c)) {
                    animator->current_clip = c;
                    project.dirty = true;
                }
            }
            ImGui::EndCombo();
        }
        if (ImGui::DragFloat("Animator Speed", &animator->speed, 0.02f, 0.1f, 3.0f)) project.dirty = true;
        if (ImGui::Checkbox("Animator Loop", &animator->loop)) project.dirty = true;
        if (ImGui::Checkbox("Animator Paused", &animator->paused)) project.dirty = true;
        int auth = animator->playback_authority == 1 ? 1 : 0;
        if (ImGui::Combo("Playback Authority", &auth, "Server Authoritative Owning Client Cosmetic ")) {
            animator->playback_authority = static_cast<uint8_t>(auth);
            project.dirty = true;
        }
        ImGui::PopItemWidth();
    }
    ImGui::EndDisabled();

    ImGui::SeparatorText("Preview");
    auto& pv = project.avatar_preview;
    if (pv.preview_entity != entity) {
        if (ImGui::Button("Preview This Avatar")) {
            pv.preview_entity = entity;
            pv.time = 0.0f;
            pv.playing = true;
            if (pv.clip.empty()) pv.clip = "Idle";
        }
        ImGui::SameLine();
        ImGui::TextDisabled("(viewport preview pinned to another entity)");
    } else {
        ImGui::TextDisabled("Pinned preview for this entity in the Studio viewport.");
    }
    auto pin_here = [&]() {
        if (pv.preview_entity != entity) {
            pv.preview_entity = entity;
            pv.time = 0.0f;
        }
    };
    if (ImGui::BeginCombo("Preview Clip", pv.clip.c_str())) {
        for (const auto& c : clips) {
            const bool sel = pv.clip == c;
            if (ImGui::Selectable(c.c_str(), sel)) {
                pin_here();
                pv.clip = c;
                pv.time = 0.0f;
                pv.playing = true;
            }
        }
        if (clips.empty()) ImGui::TextDisabled("No clips (asset unavailable)");
        ImGui::EndCombo();
    }
    float pv_speed = pv.speed;
    if (ImGui::SliderFloat("Preview Speed", &pv_speed, 0.1f, 3.0f)) {
        pin_here();
        pv.speed = pv_speed;
    }
    if (ImGui::Checkbox("Loop##avatar_preview", &pv.loop)) pin_here();
    ImGui::SameLine();
    if (ImGui::Checkbox("Bones##avatar_preview", &pv.show_bones)) {
        pin_here();
        pv.bones_entity = pv.show_bones ? entity : entt::null;
    }
    if (!pv.show_bones && pv.bones_entity == entity) pv.bones_entity = entt::null;
    if (ImGui::Button(pv.playing ? "Pause" : "Play")) {
        pin_here();
        pv.playing = !pv.playing;
    }
    ImGui::SameLine();
    if (ImGui::Button("Restart")) {
        pin_here();
        pv.time = 0.0f;
        pv.playing = true;
    }
    float duration = 4.0f;
    if (auto* rt = crumblt::avatar::shared_renderer().runtime_for(static_cast<uint32_t>(entity))) {
        if (const auto* model = rt->model()) {
            const int idx = rt->resolve_script_clip(pv.clip);
            if (idx >= 0 && static_cast<size_t>(idx) < model->clips.size() &&
                model->clips[static_cast<size_t>(idx)].duration > 0.0f) {
                duration = model->clips[static_cast<size_t>(idx)].duration;
            }
        }
    }
    float scrub = std::max(0.0f, std::min(pv.time, duration));
    if (ImGui::SliderFloat("Preview Time", &scrub, 0.0f, duration)) {
        pin_here();
        pv.time = scrub;
    }
    ImGui::TextDisabled("Preview controls are per-user editor settings; appearance/animator save with the room.");
}
} // namespace

void render_ui(crumblt::Registry& registry, AssetCache& assets, entt::entity& selected_entity, PlaySession& session, Camera& camera, float dt, ViewportRect& viewport_rect, ProjectState& project, GizmoState& gizmo, entt::entity& hovered_entity, DeveloperConsole& console) {
    if (ImGui::IsKeyPressed(ImGuiKey_GraveAccent, false) &&
        !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel)) {
        console.toggle();
    }
    // Rename state shared by the Hierarchy inline editor and Inspector button.
    static entt::entity renaming_entity = entt::null;
    static char rename_buffer[128] = {};
    static bool rename_focus_requested = false;
    static bool show_controls_window = false;
    static bool show_plugins_window = false;
    // Script Editor pane (basic IDE): which entity's Script is open, and the
    // open/ lifetime head. Double-clicking a script object or choosing it
    // from the hierarchy context menu opens it here.
    static entt::entity edit_script_entity = entt::null;
    static bool script_editor_open = false;
    static std::string script_editor_feedback;

    static bool account_restore_tried = false;
    if (!account_restore_tried) {
        account_restore_tried = true;
        crumblt::studio_publish::AccountInfo info;
        if (crumblt::studio_publish::restore_account(info)) {
            project.account_signed_in = true;
            project.account_email = info.email;
            project.account_username = info.username;
            project.account_display_name = info.display_name;
            project.account_user_id = info.user_id;
        }
    }

    // Asset browser listing (refreshed after imports / when the folder changes).
    static bool asset_list_dirty = true;
    static AssetListing asset_listing;
    if (asset_list_dirty) {
        asset_listing = scan_assets();
        asset_list_dirty = false;
    }

    auto begin_rename = [&](entt::entity entity) {
        if (entity == entt::null || !registry.valid(entity)) return;
        renaming_entity = entity;
        const std::string current = entity_display_name(registry, entity);
        std::snprintf(rename_buffer, sizeof(rename_buffer), "%s", current.c_str());
        rename_focus_requested = true;
    };

    auto commit_rename = [&]() {
        if (renaming_entity != entt::null && registry.valid(renaming_entity)) {
            const std::string before = entity_display_name(registry, renaming_entity);
            const std::string clean = sanitize_entity_name(rename_buffer);
            if (!clean.empty() && clean != before) {
                rename_entity(registry, renaming_entity, clean);
                project.dirty = true;
            }
        }
        renaming_entity = entt::null;
    };

    auto prompt_open_modal = [&]() {
        project.modal_error.clear();
        const std::string initial = project.current_path.empty() ? "" : project.current_path;
        std::snprintf(project.path_buffer, sizeof(project.path_buffer), "%s", initial.c_str());
        project.open_modal_requested = true;
    };

    auto save_to_current_or_prompt = [&]() {
        if (project.current_path.empty()) {
            project.modal_error.clear();
            const std::string suggested =
                (project.project_name.empty() || project.project_name == "Untitled Project")
                    ? "my_room"
                    : sanitize_file_stem(project.project_name);
            std::snprintf(project.save_name_buffer, sizeof(project.save_name_buffer), "%s", suggested.c_str());
            {
                std::string dir = project.save_dir_buffer[0] ? std::string(project.save_dir_buffer) : std::string(kRoomsDirectory);
                std::snprintf(project.save_dir_buffer, sizeof(project.save_dir_buffer), "%s", dir.c_str());
            }
            project.save_modal_requested = true;
        } else {
            std::string error;
            if (!save_project_to_file(project, registry, project.current_path, error)) {
                project.status_message = error;
            }
        }
    };

    auto request_new_project = [&]() {
        if (project.dirty) {
            project.pending_after_confirm = 1;
            project.confirm_modal_requested = true;
        } else {
            create_new_project(project, registry, selected_entity);
            renaming_entity = entt::null;
        }
    };

    auto request_open_project = [&]() {
        if (project.dirty) {
            project.pending_after_confirm = 2;
            project.confirm_modal_requested = true;
        } else {
            prompt_open_modal();
        }
    };

    // Keyboard shortcuts for project actions (ignored while typing, in Play Mode, or in a modal).
    const ImGuiIO& io = ImGui::GetIO();
    if (!session.is_playing && !ImGui::IsAnyItemActive() &&
        !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel)) {
        if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_S, false)) {
            save_to_current_or_prompt();
        }
        if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_O, false)) {
            request_open_project();
        }
        if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_N, false)) {
            request_new_project();
        }
    }

    // 0a. Application menu bar: File / Edit / Help.
    if (ImGui::BeginMainMenuBar()) {
        if (ImGui::BeginMenu("File")) {
            const bool playing = session.is_playing;
            ImGui::BeginDisabled(playing);
            if (ImGui::MenuItem("New Project", "Ctrl+N")) {
                request_new_project();
            }
            if (ImGui::MenuItem("Edit Existing Project...", "Ctrl+O")) {
                request_open_project();
            }
            if (ImGui::MenuItem("Save Project", "Ctrl+S")) {
                save_to_current_or_prompt();
            }
            if (ImGui::MenuItem("Publish Room...")) {
                project.publish_message.clear();
                if (!project.supervisor_url_buffer[0])
                    std::snprintf(project.supervisor_url_buffer, sizeof(project.supervisor_url_buffer), "%s", "https://crumblt-dev.tuzy.dev");
                std::snprintf(project.publish_room_name_buffer, sizeof(project.publish_room_name_buffer), "%s", project.room_name.c_str());
                project.publish_modal_requested = true;
            }
            if (project.account_signed_in) {
                const std::string label = "Signed in as " +
                    (project.account_display_name.empty()
                        ? (project.account_username.empty() ? project.account_email : ("@" + project.account_username))
                        : project.account_display_name);
                ImGui::MenuItem(label.c_str(), nullptr, false, false);
                if (ImGui::MenuItem("Log Out")) {
                    crumblt::studio_publish::sign_out_account();
                    project.account_signed_in = false;
                    project.account_email.clear();
                    project.account_username.clear();
                    project.account_display_name.clear();
                    project.account_user_id.clear();
                    project.status_message = "Signed out. Publishing will use a guest identity.";
                }
            } else if (ImGui::MenuItem("Log In...")) {
                project.login_message.clear();
                project.login_modal_requested = true;
            }
            ImGui::Separator();
            if (ImGui::MenuItem("Import Asset...")) {
                project.import_error.clear();
                project.import_modal_requested = true;
            }
            ImGui::EndDisabled();
            ImGui::EndMenu();
        }
        if (ImGui::BeginMenu("Edit")) {
            ImGui::MenuItem("Undo", "Ctrl+Z", false, false);
            ImGui::MenuItem("Redo", "Ctrl+Y", false, false);
            ImGui::Separator();
            ImGui::MenuItem("Cut", nullptr, false, false);
            ImGui::MenuItem("Copy", nullptr, false, false);
            ImGui::MenuItem("Paste", nullptr, false, false);
            ImGui::Separator();
            if (ImGui::MenuItem("Developer Console", "~", console.open)) {
                console.toggle();
            }
            ImGui::EndMenu();
        }
        if (ImGui::BeginMenu("Help")) {
            ImGui::MenuItem("Controls", nullptr, &show_controls_window);
            ImGui::MenuItem("Plugins", nullptr, &show_plugins_window);
            ImGui::Separator();
            ImGui::MenuItem("Version 3.1.3192", nullptr, false, false);
            ImGui::EndMenu();
        }
        ImGui::EndMainMenuBar();
    }

    // 0b. Project modals.
    if (project.confirm_modal_requested) {
        project.confirm_modal_requested = false;
        ImGui::OpenPopup("Unsaved Changes");
    }
    if (ImGui::BeginPopupModal("Unsaved Changes", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::Text("'%s' has unsaved changes.", project.project_name.c_str());
        ImGui::TextDisabled("Continuing will discard them.");
        ImGui::Spacing();
        if (ImGui::Button("Discard Changes", ImVec2(140, 0))) {
            const int action = project.pending_after_confirm;
            project.pending_after_confirm = 0;
            ImGui::CloseCurrentPopup();
            if (action == 1) {
                create_new_project(project, registry, selected_entity);
                renaming_entity = entt::null;
            } else if (action == 2) {
                prompt_open_modal();
            }
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel", ImVec2(90, 0))) {
            project.pending_after_confirm = 0;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }

    if (project.open_modal_requested) {
        project.open_modal_requested = false;
        ImGui::OpenPopup("Edit Existing Project");
    }
    if (ImGui::BeginPopupModal("Edit Existing Project", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::Text("Open a saved project from the rooms/ folder for editing.");
        ImGui::Separator();
        const std::vector<std::string> files = list_project_files();
        if (files.empty()) {
            ImGui::TextDisabled("No saved projects yet in rooms/.");
        } else {
            ImGui::TextDisabled("Saved projects:");
            if (ImGui::BeginChild("##ProjectFileList", ImVec2(420.0f, 140.0f), true)) {
                for (const auto& file : files) {
                    const bool selected = (std::string(project.path_buffer) == file);
                    if (ImGui::Selectable(file.c_str(), selected)) {
                        std::snprintf(project.path_buffer, sizeof(project.path_buffer), "%s", file.c_str());
                        project.modal_error.clear();
                    }
                }
            }
            ImGui::EndChild();
        }
        ImGui::TextUnformatted("Project file path:");
        ImGui::SetNextItemWidth(420.0f);
        ImGui::InputText("##project_file_path", project.path_buffer, sizeof(project.path_buffer));
        if (!project.modal_error.empty()) {
            ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.35f, 1.0f), "%s", project.modal_error.c_str());
        }
        ImGui::Spacing();
        if (ImGui::Button("Open", ImVec2(120, 0))) {
            std::string error;
            if (load_project_from_file(project, registry, selected_entity, project.path_buffer, error)) {
                renaming_entity = entt::null;
                ImGui::CloseCurrentPopup();
            } else {
                project.modal_error = error;
            }
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel", ImVec2(90, 0))) {
            project.modal_error.clear();
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }

    if (project.save_modal_requested) {
        project.save_modal_requested = false;
        ImGui::OpenPopup("Save Project");
    }
    if (ImGui::BeginPopupModal("Save Project", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::Text("Save the current room as a project file.");
        ImGui::TextUnformatted("Project name:");
        ImGui::SetNextItemWidth(320.0f);
        ImGui::InputText("##project_name", project.save_name_buffer, sizeof(project.save_name_buffer));
        ImGui::TextUnformatted("Save folder:");
        ImGui::SetNextItemWidth(420.0f);
        ImGui::InputText("##save_dir", project.save_dir_buffer, sizeof(project.save_dir_buffer));
        ImGui::TextDisabled("Absolute or relative folder; created if missing. Default: rooms/.");
        const std::string preview_stem = sanitize_file_stem(project.save_name_buffer);
        const std::string preview_dir = project.save_dir_buffer[0] ? std::string(project.save_dir_buffer) : std::string(kRoomsDirectory);
        ImGui::TextDisabled("Target: %s/%s.json", preview_dir.c_str(), preview_stem.empty() ? "<name>" : preview_stem.c_str());
        if (!project.modal_error.empty()) {
            ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.35f, 1.0f), "%s", project.modal_error.c_str());
        }
        ImGui::Spacing();
        if (ImGui::Button("Save", ImVec2(120, 0))) {
            const std::string stem = sanitize_file_stem(project.save_name_buffer);
            if (stem.empty()) {
                project.modal_error = "Enter a project name.";
            } else {
                std::string dir = project.save_dir_buffer;
                while (!dir.empty() && (dir.back() == '/' || dir.back() == '\\')) dir.pop_back();
                if (dir.empty()) dir = kRoomsDirectory;
                const std::string path = dir + "/" + stem + ".json";
                std::string error;
                if (save_project_to_file(project, registry, path, error)) {
                    project.modal_error.clear();
                    ImGui::CloseCurrentPopup();
                } else {
                    project.modal_error = error;
                }
            }
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel", ImVec2(90, 0))) {
            project.modal_error.clear();
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }

    if (project.login_modal_requested) {
        project.login_modal_requested = false;
        ImGui::OpenPopup("Log In");
    }
    if (ImGui::BeginPopupModal("Log In", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::Text("Log in with your Crumblt account.");
        ImGui::TextDisabled("Same account as the website and client. Your login is remembered on this PC.");
        ImGui::TextUnformatted("Email or username:");
        ImGui::SetNextItemWidth(320.0f);
        ImGui::InputText("##login_email", project.login_email_buffer, sizeof(project.login_email_buffer));
        ImGui::TextUnformatted("Password:");
        ImGui::SetNextItemWidth(320.0f);
        ImGui::InputText("##login_password", project.login_password_buffer, sizeof(project.login_password_buffer), ImGuiInputTextFlags_Password);
        if (!project.login_message.empty()) {
            ImGui::TextWrapped("%s", project.login_message.c_str());
        }
        ImGui::Spacing();
        if (ImGui::Button("Log In", ImVec2(120, 0))) {
            crumblt::studio_publish::AccountInfo info;
            std::string error;
            if (crumblt::studio_publish::sign_in_account(project.login_email_buffer, project.login_password_buffer, info, error)) {
                project.account_signed_in = true;
                project.account_email = info.email;
                project.account_username = info.username;
            project.account_display_name = info.display_name;
            project.account_user_id = info.user_id;
                project.login_message.clear();
                project.status_message = "Signed in as " + crumblt::studio_publish::account_face_name(info);
                std::fill(std::begin(project.login_password_buffer), std::end(project.login_password_buffer), char{0});
                ImGui::CloseCurrentPopup();
            } else {
                project.login_message = "Login failed: " + error;
            }
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel", ImVec2(90, 0))) {
            project.login_message.clear();
            std::fill(std::begin(project.login_password_buffer), std::end(project.login_password_buffer), char{0});
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }

    if (project.publish_modal_requested) {
        project.publish_modal_requested = false;
        ImGui::OpenPopup("Publish Room");
    }
    if (ImGui::BeginPopupModal("Publish Room", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::Text("Upload the current room to the supervisor.");
        ImGui::TextDisabled("Sends the same room JSON as a local save. Your name on the room comes from your signed-in account when available, otherwise a guest identity.");
        ImGui::TextUnformatted("Supervisor URL:");
        ImGui::SetNextItemWidth(420.0f);
        ImGui::InputText("##supervisor_url", project.supervisor_url_buffer, sizeof(project.supervisor_url_buffer));
        ImGui::TextUnformatted("Room name:");
        ImGui::SetNextItemWidth(320.0f);
        ImGui::InputText("##publish_room_name", project.publish_room_name_buffer, sizeof(project.publish_room_name_buffer));
        ImGui::TextUnformatted("Bearer token (optional):");
        ImGui::SetNextItemWidth(420.0f);
        ImGui::InputText("##bearer_token", project.bearer_buffer, sizeof(project.bearer_buffer), ImGuiInputTextFlags_Password);
        if (project.account_signed_in) {
            const std::string who = project.account_display_name.empty()
                ? (project.account_username.empty() ? project.account_email : ("@" + project.account_username))
                : project.account_display_name;
            ImGui::TextDisabled("Signed in as %s - rooms you publish will be yours.", who.c_str());
        } else {
            ImGui::TextDisabled("Not signed in - publishing as a guest. Log in from File > Log In... to own your rooms.");
        }
        ImGui::Checkbox("Use my signed-in account when available", &project.publish_use_account);
        if (!project.publish_message.empty()) {
            ImGui::TextWrapped("%s", project.publish_message.c_str());
        }
        ImGui::Spacing();
        if (ImGui::Button("Upload Room", ImVec2(140, 0))) {
            const std::string room_name = project.publish_room_name_buffer;
            const std::string supervisor_url = project.supervisor_url_buffer;
            const std::string bearer = project.bearer_buffer;
            const bool use_account = project.publish_use_account;
            project.publish_message = "Uploading...";
            const std::string room_json = crumblt::studio_publish::serialize_room_json(registry, room_name);
            std::string room_id, uploader, error, listing_note;
            if (crumblt::studio_publish::upload_room_json(supervisor_url, room_name, room_json, bearer, use_account, "", "", room_id, uploader, error, &listing_note)) {
                project.publish_message = "Uploaded! Room ID: " + room_id + (uploader.empty() ? std::string{} : " (by " + uploader + ")") + (listing_note.empty() ? std::string{} : "\n" + listing_note);
                project.status_message = project.publish_message;
            } else {
                project.publish_message = "Upload failed: " + error;
            }
        }
        ImGui::SameLine();
        if (ImGui::Button("Close", ImVec2(90, 0))) {
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }

    if (project.import_modal_requested) {
        project.import_modal_requested = false;
        ImGui::OpenPopup("Import Asset");
    }
    if (ImGui::BeginPopupModal("Import Asset", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::Text("Import a glTF 2.0 model (.gltf / .glb) or a texture (.png).");
        ImGui::TextDisabled("Files are copied into the project's assets/ folder.");
        ImGui::SetNextItemWidth(540.0f);
        ImGui::InputText("##import_path", project.import_path_buffer, sizeof(project.import_path_buffer));
        if (!project.import_error.empty()) {
            ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.35f, 1.0f), "%s", project.import_error.c_str());
        }
        ImGui::Spacing();
        if (ImGui::Button("Import", ImVec2(120, 0))) {
            std::string raw = project.import_path_buffer;
            const size_t begin = raw.find_first_not_of(" \t\r\n\"");
            const size_t end = raw.find_last_not_of(" \t\r\n\"");
            std::string path = (begin == std::string::npos) ? std::string{} : raw.substr(begin, end - begin + 1);
            if (path.empty()) {
                project.import_error = "Enter a file path.";
            } else if (crumblt::assets::is_model_path(path)) {
                std::string asset_path, error;
                if (crumblt::assets::import_model_to_assets(path, kAssetsDirectory, asset_path, error)) {
                    assets.forget_model(asset_path);
                    project.status_message = "Imported " + asset_path;
                    project.import_error.clear();
                    asset_list_dirty = true;
                    ImGui::CloseCurrentPopup();
                } else {
                    project.import_error = error;
                }
            } else if (crumblt::assets::is_texture_path(path)) {
                std::string asset_path, error;
                if (crumblt::assets::import_texture_to_assets(path, kAssetsDirectory, asset_path, error)) {
                    assets.forget_texture(asset_path);
                    project.status_message = "Imported " + asset_path;
                    project.import_error.clear();
                    asset_list_dirty = true;
                    ImGui::CloseCurrentPopup();
                } else {
                    project.import_error = error;
                }
            } else {
                project.import_error = "Unsupported format. Use .gltf, .glb, or .png.";
            }
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel", ImVec2(90, 0))) {
            project.import_error.clear();
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }

    // 0c. Full-screen dockspace: tabs can be dragged out and re-docked.
    draw_studio_dockspace();

    // 1. Studio Toolbar Window
    ImGui::Begin("Crumblt Studio");
    if (!session.is_playing) {
        if (ImGui::Button("Play (Start Simulation)", ImVec2(180, 30))) {
            start_play_mode(session, registry);
        }
    } else {
        if (ImGui::Button("Stop (Return to Edit)", ImVec2(180, 30))) {
            stop_play_mode(session, &registry);
        }
        ImGui::SameLine();
        ImGui::TextColored(ImVec4(0.2f, 1.0f, 0.4f, 1.0f), "[PLAY MODE ACTIVE]");
    }
    ImGui::SameLine();
    ImGui::TextDisabled("|");
    ImGui::SameLine();
    ImGui::Text("Project: %s%s", project.project_name.c_str(), project.dirty ? " *" : "");
    if (!project.status_message.empty()) {
        ImGui::SameLine();
        ImGui::TextDisabled("| %s", project.status_message.c_str());
    }
    ImGui::SameLine();
    if (ImGui::SmallButton("Console (~)")) console.toggle();
    if (session.is_playing) {
        ImGui::SameLine();
        if (ImGui::SmallButton("Reload Script")) {
            queue_play_script_reload(session, registry);
        }
    }
    ImGui::End();

    // 2. Viewport Controls & Camera Window
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
    const bool viewport_visible = ImGui::Begin("Viewport", nullptr, ImGuiWindowFlags_NoBackground);
    if (viewport_visible) {
        // Record the content rectangle so the 3D scene is rendered only inside this window.
        const ImVec2 content_pos = ImGui::GetCursorScreenPos();
        const ImVec2 content_avail = ImGui::GetContentRegionAvail();
        viewport_rect.x = content_pos.x;
        viewport_rect.y = content_pos.y;
        viewport_rect.width = content_avail.x;
        viewport_rect.height = content_avail.y;
        viewport_rect.valid = (content_avail.x > 0.0f && content_avail.y > 0.0f);

        ImGui::Text("Camera Pos: [%.1f, %.1f, %.1f]", camera.pos.x, camera.pos.y, camera.pos.z);
        ImGui::SameLine();
        ImGui::TextDisabled("| Gizmo:");
        ImGui::SameLine();

        ImGui::BeginDisabled(session.is_playing);
        auto gizmo_mode_button = [&](const char* label, ImGuizmo::OPERATION operation) {
            const bool active = (gizmo.operation == operation);
            if (active) {
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.90f, 0.22f, 0.27f, 1.0f));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.96f, 0.30f, 0.35f, 1.0f));
            }
            if (ImGui::SmallButton(label)) {
                gizmo.operation = operation;
            }
            if (active) ImGui::PopStyleColor(2);
            ImGui::SameLine();
        };
        gizmo_mode_button("Move [1]", ImGuizmo::TRANSLATE);
        gizmo_mode_button("Rotate [2]", ImGuizmo::ROTATE);
        gizmo_mode_button("Scale [3]", ImGuizmo::SCALE);
        if (ImGui::SmallButton(gizmo.mode == ImGuizmo::LOCAL ? "Local" : "World")) {
            gizmo.mode = (gizmo.mode == ImGuizmo::LOCAL) ? ImGuizmo::WORLD : ImGuizmo::LOCAL;
        }
        ImGui::SameLine();
        ImGui::Checkbox("Snap", &gizmo.snap);
        ImGui::SameLine();
        ImGui::Checkbox("Show", &gizmo.enabled);
        ImGui::EndDisabled();
        ImGui::Separator();

        // Transform manipulator for the selected entity (edit mode only).
        draw_transform_gizmo(registry, selected_entity, camera, viewport_rect, gizmo,
                             session.is_playing.load(), project);

        ImGuiIO& viewport_io = ImGui::GetIO();
        static bool free_looking = false;
        static bool panning = false;
        const bool viewport_hovered = ImGui::IsWindowHovered();
        const bool item_engaged = ImGui::IsAnyItemHovered() || ImGui::IsAnyItemActive();
        const bool has_live_selection = selected_entity != entt::null && registry.valid(selected_entity);
        const bool gizmo_busy = has_live_selection && (ImGuizmo::IsOver() || ImGuizmo::IsUsing());

        // Mouse camera controls: right-drag free look, middle-drag pan, wheel zoom.
        if (viewport_hovered && !item_engaged && !gizmo_busy) {
            if (ImGui::IsMouseClicked(ImGuiMouseButton_Right)) free_looking = true;
            if (ImGui::IsMouseClicked(ImGuiMouseButton_Middle)) panning = true;
        }
        if (!ImGui::IsMouseDown(ImGuiMouseButton_Right)) free_looking = false;
        if (!ImGui::IsMouseDown(ImGuiMouseButton_Middle)) panning = false;

        const ImVec2 mouse_delta = viewport_io.MouseDelta;
        if (free_looking && (mouse_delta.x != 0.0f || mouse_delta.y != 0.0f)) {
            camera_free_look(camera, mouse_delta.x, mouse_delta.y);
        }
        if (panning && (mouse_delta.x != 0.0f || mouse_delta.y != 0.0f)) {
            const crumblt::math::Vec3 forward = (camera.target - camera.pos).normalized();
            crumblt::math::Vec3 right = cross3(forward, crumblt::math::Vec3(0.0f, 1.0f, 0.0f));
            if (right.length() < 1e-5f) right = crumblt::math::Vec3(1.0f, 0.0f, 0.0f);
            right = right.normalized();
            const crumblt::math::Vec3 up = cross3(right, forward).normalized();
            const float pan_scale = std::max(0.001f, (camera.target - camera.pos).length() * 0.0015f);
            const crumblt::math::Vec3 pan_delta =
                right * (-mouse_delta.x * pan_scale) + up * (mouse_delta.y * pan_scale);
            camera.pos = camera.pos + pan_delta;
            camera.target = camera.target + pan_delta;
        }
        if (viewport_hovered && !item_engaged && !gizmo_busy && viewport_io.MouseWheel != 0.0f) {
            const crumblt::math::Vec3 offset = camera.pos - camera.target;
            float distance = std::max(0.001f, offset.length());
            distance = std::max(0.5f, std::min(100.0f, distance * std::pow(0.88f, viewport_io.MouseWheel)));
            camera.pos = camera.target + offset.normalized() * distance;
        }

        // Left-click selection (edit mode only; gizmo handles and UI widgets win).
        const bool can_pick = !session.is_playing && !gizmo_busy && !item_engaged && viewport_rect.valid;
        hovered_entity = (can_pick && viewport_hovered && !free_looking && !panning)
            ? pick_entity_under_mouse(registry, assets, camera, viewport_rect, viewport_io.MousePos)
            : entt::null;
        if (can_pick && viewport_hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
            selected_entity = hovered_entity; // entt::null clears the selection
        }
        if (hovered_entity != entt::null && hovered_entity != selected_entity) {
            ImGui::SetTooltip("%s", entity_display_name(registry, hovered_entity).c_str());
        }

        // Process camera navigation. Edit Mode keeps free-fly (Space/LShift
        // up/down); Play Mode applies gravity vertically and Space jumps.
        const bool viewport_input_active =
            (ImGui::IsWindowHovered() || ImGui::IsWindowFocused()) && !ImGuizmo::IsUsing();
        crumblt::math::Vec3 play_move(0.0f, 0.0f, 0.0f);
        bool play_jump_pressed = false;
        if (viewport_input_active) {
            const bool* keys = SDL_GetKeyboardState(nullptr);
            if (keys && !viewport_io.KeyCtrl) {
                const crumblt::math::Vec3 look = (camera.target - camera.pos).normalized();
                crumblt::math::Vec3 flat_forward(look.x, 0.0f, look.z);
                if (flat_forward.length() < 1e-4f) flat_forward = crumblt::math::Vec3(0.0f, 0.0f, -1.0f);
                flat_forward = flat_forward.normalized();
                crumblt::math::Vec3 flat_right = cross3(flat_forward, crumblt::math::Vec3(0.0f, 1.0f, 0.0f));
                if (flat_right.length() < 1e-4f) flat_right = crumblt::math::Vec3(1.0f, 0.0f, 0.0f);
                flat_right = flat_right.normalized();

                crumblt::math::Vec3 move(0.0f, 0.0f, 0.0f);
                if (keys[SDL_SCANCODE_W]) move = move + flat_forward;
                if (keys[SDL_SCANCODE_S]) move = move - flat_forward;
                if (keys[SDL_SCANCODE_D]) move = move + flat_right;
                if (keys[SDL_SCANCODE_A]) move = move - flat_right;

                if (session.is_playing) {
                    play_move = move;
                    play_jump_pressed = ImGui::IsKeyPressed(ImGuiKey_Space, false);
                } else {
                    if (keys[SDL_SCANCODE_SPACE]) move.y += 1.0f;
                    if (keys[SDL_SCANCODE_LSHIFT]) move.y -= 1.0f;
                    const bool camera_moved = move.length() > 0.0001f;
                    if (camera_moved) {
                        const crumblt::math::Vec3 delta = move * (camera.speed * dt);
                        camera.pos = camera.pos + delta;
                        camera.target = camera.target + delta;
                        if (keys[SDL_SCANCODE_LSHIFT]) {
                            camera.pos.y = std::max(0.5f, camera.pos.y);
                            camera.target.y = std::max(0.0f, camera.target.y);
                        }
                    }
                }
            }
        }

        if (session.is_playing) {
            const crumblt::math::Vec3 horizontal_delta = play_move.length() > 0.0001f
                ? play_move * (camera.speed * dt)
                : crumblt::math::Vec3(0.0f, 0.0f, 0.0f);
            const crumblt::math::Vec3 old_pos = camera.pos;
            const crumblt::math::Vec3 gravity = crumblt::physics::world_gravity(registry);
            session.play_world.sync(registry);
            session.play_world.step_capsule(session.player_body, camera.pos, gravity, dt,
                                            play_jump_pressed, horizontal_delta);
            // Display smoothing toward the predicted camera position
            // (camera.pos is the physics position; the gizmo/render path
            // uses the registry avatar fed below). Keep render copy close:
            // snap on first frame / teleport-sized steps.
            if (!session.play_render_pos_init ||
                (camera.pos - session.play_render_pos).length() > 4.0f) {
                session.play_render_pos = camera.pos;
                session.play_render_pos_init = true;
            } else {
                session.play_render_pos = crumblt::physics::smooth_damp_position(
                    session.play_render_pos, camera.pos, dt);
            }
            // Link the StudioPlayer avatar entity to the predicted player (camera)
            // position every frame; incoming authoritative snapshots may overwrite
            // the entity (apply_to), so re-sync the transform + Avatar/Mesh here.
            crumblt::studio_play::sync_local_play_avatar(registry, session, session.play_render_pos);
            const crumblt::math::Vec3 gravity_delta = camera.pos - old_pos;
            const bool camera_moved = gravity_delta.length() > 0.0001f ||
                                      play_jump_pressed || horizontal_delta.length() > 0.0001f;
            if (gravity_delta.length() > 0.0001f) {
                camera.target = camera.target + gravity_delta;
            }
            if (camera_moved && session.client_host && session.server_peer) {
                // Phase 2b mirror of the standalone client: sequence this
                // input, carry wall sent_ms, and send the post-collision
                // horizontal displacement so the embedded server can ack
                // and Studio can rewind+replay instead of snapping.
                const uint64_t input_seq = ++session.play_input_seq;
                const int64_t sent_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::system_clock::now().time_since_epoch()).count();
                const crumblt::math::Vec3 actual_delta(old_pos.x == camera.pos.x ? 0.0f : (camera.pos.x - old_pos.x), 0.0f, camera.pos.z - old_pos.z);
                session.play_pending_inputs.push_back(
                    PlaySession::PlayPendingInput{input_seq, actual_delta, play_jump_pressed, dt, session.player_body});
                if (session.play_pending_inputs.size() > 512) session.play_pending_inputs.pop_front();
                std::ostringstream ss;
                ss << "{\"type\":\"player_input\",\"position\":[" << camera.pos.x << "," << camera.pos.y << "," << camera.pos.z << "]";
                ss << ",\"seq\":" << input_seq << ",\"sent_ms\":" << sent_ms;
                ss << ",\"move_delta\":[" << actual_delta.x << "," << actual_delta.z << "]";
                if (play_jump_pressed) ss << ",\"jump\":true";
                ss << "}";
                std::string j = ss.str();
                ENetPacket* p = enet_packet_create(j.data(), j.size() + 1, ENET_PACKET_FLAG_RELIABLE);
                enet_peer_send(session.server_peer, 0, p);
                enet_host_flush(session.client_host);
                if (play_debug_enabled()) {
                    static std::atomic<uint32_t> debug_send{0};
                    if ((debug_send.fetch_add(1) % 15u) == 0u) {
                        std::cout << "[Studio][debug] send player_input pos=["
                                  << camera.pos.x << ", " << camera.pos.y << ", " << camera.pos.z << "]\n";
                    }
                }
            }
        }

        if (ImGui::IsWindowFocused() && !viewport_io.WantTextInput) {
            if (ImGui::IsKeyPressed(ImGuiKey_1, false)) gizmo.operation = ImGuizmo::TRANSLATE;
            if (ImGui::IsKeyPressed(ImGuiKey_2, false)) gizmo.operation = ImGuizmo::ROTATE;
            if (ImGui::IsKeyPressed(ImGuiKey_3, false)) gizmo.operation = ImGuizmo::SCALE;
        }

        // Drag-and-drop from the Assets window into the viewport.
        if (viewport_rect.valid && !session.is_playing) {
            const ImVec2 drop_min(viewport_rect.x, viewport_rect.y);
            const ImVec2 drop_max(viewport_rect.x + viewport_rect.width,
                                  viewport_rect.y + viewport_rect.height);
            if (ImGui::BeginDragDropTargetCustom(ImRect(drop_min, drop_max),
                                                 ImGui::GetID("##ViewportAssetDrop"))) {
                if (const ImGuiPayload* payload = ImGui::AcceptDragDropPayload("CRUMBLT_ASSET_MODEL")) {
                    const std::string path(static_cast<const char*>(payload->Data),
                                           payload->DataSize > 0 ? payload->DataSize - 1 : 0);
                    const crumblt::math::Vec3 ground =
                        viewport_ground_point(camera, viewport_rect, viewport_io.MousePos, 0.0f);
                    place_model_entity(registry, assets, path, ground, project, selected_entity);
                }
                if (const ImGuiPayload* payload = ImGui::AcceptDragDropPayload("CRUMBLT_ASSET_TEXTURE")) {
                    const std::string path(static_cast<const char*>(payload->Data),
                                           payload->DataSize > 0 ? payload->DataSize - 1 : 0);
                    const entt::entity target =
                        (hovered_entity != entt::null) ? hovered_entity : selected_entity;
                    assign_texture_to_entity(registry, target, path, project);
                }
                ImGui::EndDragDropTarget();
            }
        }
    } else {
        viewport_rect.valid = false;
    }
    ImGui::End();
    ImGui::PopStyleColor();

    // 3. Hierarchy Window
    ImGui::Begin("Hierarchy");

    const bool has_selection = selected_entity != entt::null && registry.valid(selected_entity);

    {
        size_t placed_count = 0;
        for (auto e : registry.view<crumblt::ecs::Transform>()) { (void)e; ++placed_count; }
        for (auto e : registry.view<crumblt::ecs::Name>()) {
            if (!registry.try_get<crumblt::ecs::Transform>(e) && registry.try_get<crumblt::ecs::Placement>(e)) ++placed_count;
        }
        ImGui::Text("Entities (%zu total)", placed_count);
    }
    // Quick-add Sun / post-processing entities (Workspace).
    if (!session.is_playing) {
        if (ImGui::SmallButton("Sun")) {
            entt::entity sun_ent = create_sun(registry, "Sun");
            selected_entity = sun_ent;
            project.atmosphere_selected = false;
            project.selected_service.clear();
            project.dirty = true;
            project.status_message = "Added Sun to Atmosphere (edit Direction in Inspector)";
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("Post FX")) {
            entt::entity pe_ent = create_post_effect(registry, "Vignette", "vignette");
            selected_entity = pe_ent;
            project.atmosphere_selected = false;
            project.selected_service.clear();
            project.dirty = true;
            project.status_message = "Added Vignette to Atmosphere (edit it in Inspector)";
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("Light")) {
            const float sx = std::round(camera.target.x);
            const float sz = std::round(camera.target.z);
            const crumblt::math::Vec3 pos{sx, 2.5f, sz};
            crumblt::math::Vec3 d{camera.target.x - pos.x, camera.target.y - pos.y, camera.target.z - pos.z};
            const float len = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
            crumblt::math::Quat rot{};
            if (len > 1e-4f) {
                d.x /= len; d.y /= len; d.z /= len;
                const float pitch = std::asin(std::max(-1.0f, std::min(1.0f, d.y))) * 57.2957795f;
                const float yaw = std::atan2(-d.x, -d.z) * 57.2957795f;
                rot = euler_deg_to_quat(crumblt::math::Vec3{pitch, yaw, 0.0f});
            }
            entt::entity li_ent = create_light(registry, "Light", pos, "Workspace", rot);
            selected_entity = li_ent;
            project.atmosphere_selected = false;
            project.selected_service.clear();
            project.dirty = true;
            project.status_message = "Added Light (no physical body; position + aim are on its Transform)";
        }
    }
    ImGui::BeginDisabled(session.is_playing);
    if (ImGui::SmallButton("+ Add")) {
        const float spawn_x = std::round(camera.target.x);
        const float spawn_z = std::round(camera.target.z);
        entt::entity created = create_named_entity(registry, next_entity_name(registry),
                                                   crumblt::math::Vec3{spawn_x, 0.5f, spawn_z});
        selected_entity = created;
        project.selected_service.clear();
        project.atmosphere_selected = false;
        project.dirty = true;
        begin_rename(created);
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(!has_selection);
    if (ImGui::SmallButton("Duplicate")) {
        entt::entity copy = duplicate_entity(registry, selected_entity);
        if (copy != entt::null) {
            selected_entity = copy;
            project.selected_service.clear();
            project.atmosphere_selected = false;
            project.dirty = true;
        }
    }
    ImGui::SameLine();
    if (ImGui::SmallButton("Rename")) {
        begin_rename(selected_entity);
    }
    ImGui::SameLine();
    if (ImGui::SmallButton("Delete")) {
        if (renaming_entity == selected_entity) {
            renaming_entity = entt::null;
        }
        delete_entity(registry, selected_entity);
        selected_entity = entt::null;
        project.dirty = true;
    }
    ImGui::EndDisabled();
    ImGui::EndDisabled();
    ImGui::Separator();

    // Amendment Â§1/Â§3: service spine. Visible, non-deletable, non-reparentable.
    // Structural only -- not serialized as entities (services are fixed).
    // Slice 3.5: service-grouped tree. Canonical wire names stay
    // (Workspace/Lighting/ServerScriptStorage/ServerStorage/
    // ReplicatedStorage); labels show Crumblt-native display names
    // (World/Atmosphere/ServerModules/ServerVault/Shared). Services are
    // non-deletable, non-reparentable, drag targets only -- never sources.
    // Flat/v1 entities (no Placement) default to World root children.
    std::vector<entt::entity> all_entities;
    for (auto entity : registry.view<crumblt::ecs::Transform>()) all_entities.push_back(entity);
    // Play Mode script materializations have no Transform: include placed
    // Name entities too (edit mode shows only room-JSON scripts).
    for (auto entity : registry.view<crumblt::ecs::Name>()) {
        bool seen = false;
        for (auto e : all_entities) if (e == entity) { seen = true; break; }
        if (seen) continue;
        if (registry.try_get<crumblt::ecs::Transform>(entity) == nullptr &&
            !registry.try_get<crumblt::ecs::Placement>(entity)) continue;
        all_entities.push_back(entity);
    }
    auto child_list = [&](uint32_t parent_id, bool root_only, const std::string& svc) {
        std::vector<entt::entity> out;
        for (auto entity : all_entities) {
            if (entity_service(registry, entity) != svc) continue;
            const auto* pl = registry.try_get<crumblt::ecs::Placement>(entity);
            const bool has_parent = pl && pl->has_parent;
            if (root_only) { if (!has_parent) out.push_back(entity); }
            else if (has_parent && pl->parent_id == parent_id) out.push_back(entity);
        }
        std::sort(out.begin(), out.end(), [](entt::entity a, entt::entity b) {
            return static_cast<uint32_t>(a) < static_cast<uint32_t>(b); });
        return out;
    };
    std::function<void(entt::entity, int)> draw_entity_row = [&](entt::entity entity, int depth) {
        ImGui::PushID(static_cast<int>(static_cast<uint32_t>(entity)));
        ImGui::Indent(8.0f * static_cast<float>(depth));
        const uint32_t eid = static_cast<uint32_t>(entity);
        const auto kids = child_list(eid, false, entity_service(registry, entity));
        const bool has_kids = !kids.empty();
        bool open = true;
        if (has_kids) {
            open = ImGui::TreeNodeEx("##node", ImGuiTreeNodeFlags_OpenOnArrow | ImGuiTreeNodeFlags_SpanAvailWidth | ImGuiTreeNodeFlags_DefaultOpen);
        }
        if (renaming_entity == entity) {
            if (rename_focus_requested) {
                ImGui::SetKeyboardFocusHere();
                rename_focus_requested = false;
            }
            ImGui::SetNextItemWidth(-1.0f);
            const bool enter_pressed = ImGui::InputText(
                "##inline_rename", rename_buffer, sizeof(rename_buffer),
                ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll);
            if (enter_pressed) {
                commit_rename();
            } else if (ImGui::IsItemDeactivated()) {
                if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
                    renaming_entity = entt::null;
                } else {
                    commit_rename();
                }
            }
        } else {
            const std::string label = entity_display_name(registry, entity);
            const bool is_selected = (selected_entity == entity);
            if (ImGui::Selectable(label.c_str(), is_selected, ImGuiSelectableFlags_AllowDoubleClick)) {
                selected_entity = entity;
                project.atmosphere_selected = false;
                project.selected_service.clear();
                if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
                    if (entity_is_script_only(registry, entity)) {
                        // Double-click a script object opens its editor.
                        edit_script_entity = entity;
                        script_editor_open = true;
                    } else {
                        begin_rename(entity);
                    }
                }
            }
            // Right-click context menu: add part/script under this entry,
            // rename, delete. Services (Lighting) take no children.
            if (ImGui::BeginPopupContextItem("##hierarchy_ctx")) {
                {
                    const bool playing = session.is_playing;
                    const std::string svc = entity_service(registry, entity);
                    ImGui::BeginDisabled(playing || !crumblt::ecs::service_allows_children(svc));
                    if (ImGui::MenuItem("Add Part")) {
                        const float spawn_x = std::round(camera.target.x);
                        const float spawn_z = std::round(camera.target.z);
                        entt::entity created = create_part(registry, next_entity_name(registry),
                                                           crumblt::math::Vec3{spawn_x, 0.5f, spawn_z}, svc);
                        std::string err;
                        if (set_entity_parent(registry, created, eid, err)) {
                            selected_entity = created;
                            project.dirty = true;
                            project.status_message = "Added Part under " + label;
                            begin_rename(created);
                        } else {
                            delete_entity(registry, created);
                            project.status_message = "Add Part rejected: " + err;
                        }
                    }
                    auto add_script = [&](const char* runtime, const char* context, bool is_module) {
                        const std::string kind = is_module
                            ? (std::string(context) + " ModuleScript")
                            : (std::string(context) + " Script");
                        entt::entity created = create_script_entity(registry, next_script_name(registry, is_module), svc,
                                                                    runtime, context, is_module);
                        std::string err;
                        if (set_entity_parent(registry, created, eid, err)) {
                            selected_entity = created;
                            project.dirty = true;
                            project.status_message = std::string("Added ") + runtime + " " + kind + " under " + label;
                            edit_script_entity = created;
                            script_editor_open = true;
                        } else {
                            delete_entity(registry, created);
                            project.status_message = std::string("Add ") + runtime + " " + kind + " rejected: " + err;
                        }
                    };
                    if (ImGui::MenuItem("Add Light")) {
                        const float sx = std::round(camera.target.x);
                        const float sz = std::round(camera.target.z);
                        entt::entity created = create_light(registry, "Light", crumblt::math::Vec3{sx, 2.5f, sz}, svc);
                        std::string err;
                        if (set_entity_parent(registry, created, eid, err)) {
                            selected_entity = created; project.dirty = true;
                            project.atmosphere_selected = false; project.selected_service.clear();
                            project.status_message = "Added Light under " + label;
                        } else { delete_entity(registry, created); project.status_message = "Add Light rejected: " + err; }
                    }
                    if (ImGui::MenuItem("Add Sun")) {
                        entt::entity created = create_sun(registry, "Sun", svc);
                        std::string err;
                        if (set_entity_parent(registry, created, eid, err)) {
                            selected_entity = created; project.dirty = true;
                            project.status_message = "Added Sun under " + label;
                        } else { delete_entity(registry, created); project.status_message = "Add Sun rejected: " + err; }
                    }
                    if (ImGui::BeginMenu("Add Post FX##ent")) {
                        for (const char* kind : {"vignette", "colorgrade", "grayscale", "invert", "fog"}) {
                            if (ImGui::MenuItem(kind)) {
                                entt::entity created = create_post_effect(registry, std::string(kind) == "colorgrade" ? "Color Grade" : (std::string(kind) == "vignette" ? "Vignette" : (std::string(kind) == "grayscale" ? "Grayscale" : (std::string(kind) == "invert" ? "Invert" : "Fog"))), kind, svc);
                                std::string err;
                                if (set_entity_parent(registry, created, eid, err)) {
                                    selected_entity = created; project.dirty = true;
                                    project.status_message = std::string("Added ") + kind + " post effect under " + label;
                                } else { delete_entity(registry, created); project.status_message = "Add Post FX rejected: " + err; }
                            }
                        }
                        ImGui::EndMenu();
                    }
                    auto add_avatar_like = [&](const char* base) {
                        const float sx = std::round(camera.target.x);
                        const float sz = std::round(camera.target.z);
                        entt::entity created = create_avatar_entity(
                            registry, next_unique_entity_name(registry, base),
                            crumblt::math::Vec3{sx, crumblt::physics::kPlayerGroundY, sz}, svc);
                        std::string err;
                        if (set_entity_parent(registry, created, eid, err)) {
                            selected_entity = created;
                            project.dirty = true;
                            project.atmosphere_selected = false;
                            project.selected_service.clear();
                            project.status_message = std::string("Added ") + base + " under " + label;
                        } else {
                            delete_entity(registry, created);
                            project.status_message = std::string("Add ") + base + " rejected: " + err;
                        }
                    };
                    if (ImGui::MenuItem("Add Avatar")) add_avatar_like("Avatar");
                    if (ImGui::MenuItem("Add Dummy")) add_avatar_like("Dummy");
                    if (ImGui::MenuItem("Add WASM Server Script")) add_script("wasm", "Server", false);
                    if (ImGui::MenuItem("Add Luau Server Script")) add_script("luau", "Server", false);
                    if (ImGui::MenuItem("Add WASM Client Script")) add_script("wasm", "Client", false);
                    if (ImGui::MenuItem("Add Luau Client Script")) add_script("luau", "Client", false);
                    if (ImGui::MenuItem("Add WASM Replicated Script")) add_script("wasm", "Replicated", false);
                    if (ImGui::MenuItem("Add Luau Replicated Script")) add_script("luau", "Replicated", false);
                    ImGui::Separator();
                    if (ImGui::MenuItem("Add WASM ModuleScript")) add_script("wasm", "Server", true);
                    if (ImGui::MenuItem("Add Luau ModuleScript")) add_script("luau", "Server", true);
                    ImGui::EndDisabled();
                    ImGui::Separator();
                    ImGui::BeginDisabled(playing);
                    if (ImGui::MenuItem("Rename")) { begin_rename(entity); }
                    ImGui::Separator();
                    if (ImGui::MenuItem("Delete", nullptr, false, !playing)) {
                        if (renaming_entity == entity) renaming_entity = entt::null;
                        delete_entity(registry, entity);
                        if (selected_entity == entity) selected_entity = entt::null;
                        project.dirty = true;
                        project.status_message = "Deleted " + label;
                    }
                    ImGui::EndDisabled();
                }
                ImGui::EndPopup();
            }
            if (ImGui::BeginDragDropSource(ImGuiDragDropFlags_SourceAllowNullID)) {
                ImGui::SetDragDropPayload("CRUMBLT_ENTITY", &eid, sizeof(eid));
                ImGui::Text("Move %s", label.c_str());
                ImGui::EndDragDropSource();
            }
            if (ImGui::BeginDragDropTarget()) {
                if (const ImGuiPayload* payload = ImGui::AcceptDragDropPayload("CRUMBLT_ENTITY")) {
                    const uint32_t dragged = *static_cast<const uint32_t*>(payload->Data);
                    std::string err;
                    if (dragged != eid && !session.is_playing &&
                        set_entity_parent(registry, static_cast<entt::entity>(dragged), eid, err)) {
                        project.dirty = true;
                        project.status_message = "Parented entity " + std::to_string(dragged) + " under " + label;
                    } else if (!err.empty()) {
                        project.status_message = "Move rejected: " + err;
                    }
                }
                ImGui::EndDragDropTarget();
            }
        }
        ImGui::Unindent(8.0f * static_cast<float>(depth));
        if (has_kids && open) {
            for (auto kid : kids) draw_entity_row(kid, depth + 1);
            ImGui::TreePop();
        }
        ImGui::PopID();
    };

    ImGui::TextDisabled("Room");
    for (const char* svc : {"Workspace", "Lighting", "ServerScriptStorage", "ServerStorage", "ReplicatedStorage"}) {
        ImGui::PushID(svc);
        const std::string display = crumblt::ecs::service_display_name(svc);
        const auto roots = child_list(0, true, svc);
        const std::string label = display + " (" + std::string(svc) + ") [n=" + std::to_string(roots.size()) + "]";
        const bool is_svc_selected = (project.selected_service == svc);
        ImGuiTreeNodeFlags svc_flags = ImGuiTreeNodeFlags_DefaultOpen | ImGuiTreeNodeFlags_OpenOnArrow | ImGuiTreeNodeFlags_SpanAvailWidth;
        if (is_svc_selected) svc_flags |= ImGuiTreeNodeFlags_Selected;
        const bool svc_open = ImGui::TreeNodeEx(label.c_str(), svc_flags);
        // Services are selectable like any other hierarchy entry. Clicking
        // one selects it (and, for Lighting, the Atmosphere inspector);
        // right-click offers the same Add/Rename/Delete as entities --
        // Delete is always refused because services are structural.
        if (ImGui::IsItemClicked(ImGuiMouseButton_Left)) {
            project.selected_service = svc;
            selected_entity = entt::null;
            project.atmosphere_selected = (std::string(svc) == "Lighting");
        }
        if (ImGui::BeginPopupContextItem("##service_ctx")) {
            {
                const bool playing = session.is_playing;
                const bool is_lighting_svc = std::string(svc) == "Lighting";
                auto add_service_script = [&](const char* runtime, const char* context, bool is_module) {
                    const std::string kind = is_module
                        ? (std::string(context) + " ModuleScript")
                        : (std::string(context) + " Script");
                    entt::entity created = create_script_entity(registry, next_script_name(registry, is_module), svc,
                                                                runtime, context, is_module);
                    selected_entity = created;
                    project.selected_service.clear();
                    project.atmosphere_selected = false;
                    project.dirty = true;
                    project.status_message = std::string("Added ") + runtime + " " + kind + " to " + display + " (" + std::string(svc) + ")";
                    edit_script_entity = created;
                    script_editor_open = true;
                };
                ImGui::BeginDisabled(playing || is_lighting_svc);
                if (ImGui::MenuItem("Add Part")) {
                    const float spawn_x = std::round(camera.target.x);
                    const float spawn_z = std::round(camera.target.z);
                    entt::entity created = create_part(registry, next_entity_name(registry),
                                                       crumblt::math::Vec3{spawn_x, 0.5f, spawn_z}, svc);
                    selected_entity = created;
                    project.selected_service.clear();
                    project.atmosphere_selected = false;
                    project.dirty = true;
                    project.status_message = "Added Part to " + display + " (" + std::string(svc) + ")";
                    begin_rename(created);
                }
                if (ImGui::MenuItem("Add Avatar")) {
                    const float spawn_x = std::round(camera.target.x);
                    const float spawn_z = std::round(camera.target.z);
                    entt::entity created = create_avatar_entity(
                        registry, next_unique_entity_name(registry, "Avatar"),
                        crumblt::math::Vec3{spawn_x, crumblt::physics::kPlayerGroundY, spawn_z}, svc);
                    selected_entity = created;
                    project.selected_service.clear();
                    project.atmosphere_selected = false;
                    project.dirty = true;
                    project.status_message = "Added Avatar to " + display + " (" + std::string(svc) + ")";
                }
                if (ImGui::MenuItem("Add Dummy")) {
                    const float spawn_x = std::round(camera.target.x);
                    const float spawn_z = std::round(camera.target.z);
                    entt::entity created = create_avatar_entity(
                        registry, next_unique_entity_name(registry, "Dummy"),
                        crumblt::math::Vec3{spawn_x, crumblt::physics::kPlayerGroundY, spawn_z}, svc);
                    selected_entity = created;
                    project.selected_service.clear();
                    project.atmosphere_selected = false;
                    project.dirty = true;
                    project.status_message = "Added Dummy to " + display + " (" + std::string(svc) + ")";
                }
                ImGui::EndDisabled();
                // Light has a Transform so it is rejected in Lighting (Atmosphere).
                ImGui::BeginDisabled(playing || is_lighting_svc);
                if (ImGui::MenuItem("Add Light")) {
                    const float sx = std::round(camera.target.x);
                    const float sz = std::round(camera.target.z);
                    entt::entity created = create_light(registry, "Light", crumblt::math::Vec3{sx, 2.5f, sz}, svc);
                    selected_entity = created;
                    project.selected_service.clear();
                    project.atmosphere_selected = false;
                    project.dirty = true;
                    project.status_message = "Added Light to " + display + " (" + std::string(svc) + ")";
                }
                ImGui::EndDisabled();
                // Atmosphere effects are allowed in Lighting (Atmosphere) as
                // non-physical entries; other services accept them too.
                ImGui::BeginDisabled(playing);
                if (ImGui::MenuItem("Add Sun")) {
                    entt::entity created = create_sun(registry, "Sun", svc);
                    selected_entity = created;
                    project.selected_service.clear();
                    project.atmosphere_selected = false;
                    project.dirty = true;
                    project.status_message = "Added Sun to " + display + " (" + std::string(svc) + ")";
                }
                if (ImGui::BeginMenu("Add Post FX##svc")) {
                    for (const char* kind : {"vignette", "colorgrade", "grayscale", "invert", "fog"}) {
                        if (ImGui::MenuItem(kind)) {
                            entt::entity created = create_post_effect(registry, std::string(kind) == "colorgrade" ? "Color Grade" : (std::string(kind) == "vignette" ? "Vignette" : (std::string(kind) == "grayscale" ? "Grayscale" : (std::string(kind) == "invert" ? "Invert" : "Fog"))), kind, svc);
                            selected_entity = created;
                            project.selected_service.clear();
                            project.atmosphere_selected = false;
                            project.dirty = true;
                            project.status_message = std::string("Added ") + kind + " post effect to " + display + " (" + std::string(svc) + ")";
                        }
                    }
                    ImGui::EndMenu();
                }
                ImGui::EndDisabled();
                ImGui::BeginDisabled(playing || is_lighting_svc);
                if (ImGui::MenuItem("Add WASM Server Script")) add_service_script("wasm", "Server", false);
                if (ImGui::MenuItem("Add Luau Server Script")) add_service_script("luau", "Server", false);
                if (ImGui::MenuItem("Add WASM Client Script")) add_service_script("wasm", "Client", false);
                if (ImGui::MenuItem("Add Luau Client Script")) add_service_script("luau", "Client", false);
                if (ImGui::MenuItem("Add WASM Replicated Script")) add_service_script("wasm", "Replicated", false);
                if (ImGui::MenuItem("Add Luau Replicated Script")) add_service_script("luau", "Replicated", false);
                ImGui::Separator();
                if (ImGui::MenuItem("Add WASM ModuleScript")) add_service_script("wasm", "Server", true);
                if (ImGui::MenuItem("Add Luau ModuleScript")) add_service_script("luau", "Server", true);
                ImGui::EndDisabled();
                ImGui::Separator();
                ImGui::BeginDisabled(playing);
                if (ImGui::MenuItem("Rename")) {
                    // Services wear fixed display names from their canonical
                    // wire name; there is nothing to rename. Keep the entry
                    // (per request) but explain instead of no-opping silently.
                    project.status_message = display + " (" + std::string(svc) + ") is a built-in service; its name is fixed.";
                }
                ImGui::Separator();
                if (ImGui::MenuItem("Delete", nullptr, false, !playing)) {
                    // Services are structural nodes, never entities: they
                    // cannot be deleted. If a stale selection ever points
                    // here, re-assert the node instead of removing anything.
                    project.selected_service = svc;
                    project.status_message = display + " (" + std::string(svc) + ") is a built-in service and cannot be deleted.";
                }
                ImGui::EndDisabled();
            }
            ImGui::EndPopup();
        }
        if (std::string(svc) == "Lighting" && !session.is_playing) {
            ImGui::SameLine();
            if (ImGui::SmallButton("Edit Atmosphere")) {
                project.status_message = "Atmosphere: edit room lighting in the Inspector, or add non-physical Sun / Post FX from its service menu.";
                project.atmosphere_selected = true;
                project.selected_service = svc;
                selected_entity = entt::null;
            }
        }
        // Services are containers to drop INTO, never sources to drag out.
        if (ImGui::BeginDragDropTarget()) {
            if (const ImGuiPayload* payload = ImGui::AcceptDragDropPayload("CRUMBLT_ENTITY")) {
                const uint32_t dragged = *static_cast<const uint32_t*>(payload->Data);
                const entt::entity de = static_cast<entt::entity>(dragged);
                std::string err;
                if (registry.valid(de) && !session.is_playing &&
                    set_entity_service(registry, de, svc, err)) {
                    project.dirty = true;
                    project.status_message = "Moved " + entity_display_name(registry, de) + " to " + display + " (" + std::string(svc) + ")";
                } else if (!err.empty()) {
                    project.status_message = "Move rejected: " + err;
                } else {
                    project.status_message = "Move rejected: entities/" + std::to_string(dragged) + ".service: entity is no longer valid";
                }
            }
            ImGui::EndDragDropTarget();
        }
        if (svc_open) {
            if (roots.empty()) ImGui::TextDisabled("    (empty)");
            for (auto entity : roots) draw_entity_row(entity, 1);
            ImGui::TreePop();
        }
        ImGui::PopID();
    }
    if (!session.is_playing) {
        ImGui::TextDisabled("Scripts defined in room JSON run in Play Mode under ServerModules.");
    }

    ImGui::End();

    // 3b. Assets Window (import + placement)
    ImGui::Begin("Assets");
    ImGui::BeginDisabled(session.is_playing);
    if (ImGui::Button("Import Asset...")) {
        project.import_error.clear();
        project.import_modal_requested = true;
    }
    ImGui::SameLine();
    if (ImGui::SmallButton("Refresh")) {
        asset_list_dirty = true;
    }
    ImGui::EndDisabled();
    ImGui::TextDisabled("Drag a model into the viewport to place it.");
    ImGui::Separator();

    ImGui::TextDisabled("Models (.gltf / .glb)");
    if (asset_listing.models.empty()) {
        ImGui::TextWrapped("No models yet. Import a glTF/GLB file, or put one under assets/models/.");
    }
    for (const auto& item : asset_listing.models) {
        ImGui::PushID(item.path.c_str());
        const float list_width = std::max(50.0f, ImGui::GetContentRegionAvail().x * 0.40f);
        ImGui::Selectable(item.name.c_str(), false, 0, ImVec2(list_width, 0.0f));
        if (ImGui::BeginDragDropSource()) {
            ImGui::SetDragDropPayload("CRUMBLT_ASSET_MODEL", item.path.c_str(), item.path.size() + 1);
            ImGui::Text("Place %s", item.name.c_str());
            ImGui::EndDragDropSource();
        }
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", item.path.c_str());
        ImGui::SameLine();
        ImGui::BeginDisabled(session.is_playing);
        if (ImGui::SmallButton("Place")) {
            const ImVec2 center(viewport_rect.x + viewport_rect.width * 0.5f,
                                viewport_rect.y + viewport_rect.height * 0.5f);
            const crumblt::math::Vec3 ground =
                viewport_rect.valid
                    ? viewport_ground_point(camera, viewport_rect, center, 0.0f)
                    : crumblt::math::Vec3(camera.target.x, 0.0f, camera.target.z);
            place_model_entity(registry, assets, item.path, ground, project, selected_entity);
            ImGui::SetItemTooltip("Place at the center of the viewport.");
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("Assign")) {
            assign_model_to_entity(registry, assets, selected_entity, item.path, project);
        }
        ImGui::EndDisabled();
        ImGui::PopID();
    }

    ImGui::Separator();
    ImGui::TextDisabled("Textures (.png)");
    if (asset_listing.textures.empty()) {
        ImGui::TextWrapped("No textures yet. Import a PNG, or put one under assets/textures/.");
    }
    for (const auto& item : asset_listing.textures) {
        ImGui::PushID(item.path.c_str());
        const float list_width = std::max(50.0f, ImGui::GetContentRegionAvail().x * 0.58f);
        ImGui::Selectable(item.name.c_str(), false, 0, ImVec2(list_width, 0.0f));
        if (ImGui::BeginDragDropSource()) {
            ImGui::SetDragDropPayload("CRUMBLT_ASSET_TEXTURE", item.path.c_str(), item.path.size() + 1);
            ImGui::Text("Apply %s", item.name.c_str());
            ImGui::EndDragDropSource();
        }
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", item.path.c_str());
        ImGui::SameLine();
        ImGui::BeginDisabled(session.is_playing);
        if (ImGui::SmallButton("Assign")) {
            assign_texture_to_entity(registry, selected_entity, item.path, project);
        }
        ImGui::EndDisabled();
        ImGui::PopID();
    }
    ImGui::End();

    // 4. Inspector Window
    ImGui::Begin("Inspector");
    if (selected_entity != entt::null && registry.valid(selected_entity)) {
        project.atmosphere_selected = false;
        const uint32_t entity_id = static_cast<uint32_t>(selected_entity);
        const auto cls = crumblt::ecs::entity_class_of(registry, selected_entity);
        const auto& cls_info = crumblt::ecs::entity_class_info(cls);
        const std::string svc_canon = entity_service(registry, selected_entity);
        ImGui::TextDisabled("%s (%s)  |  Entity ID %u", cls_info.name, svc_canon.c_str(), entity_id);
        ImGui::SeparatorText("Entity Class");
        ImGui::BeginDisabled(session.is_playing);
        if (cls_info.convertible) {
            if (ImGui::BeginCombo("Class", cls_info.name)) {
                for (const auto& info : crumblt::ecs::entity_classes()) {
                    if (!info.convertible) continue;
                    const bool selected_cls = (info.cls == cls);
                    if (ImGui::Selectable(info.name, selected_cls) && !selected_cls) {
                        std::string err;
                        if (crumblt::ecs::set_entity_class(registry, selected_entity, info.cls, &err)) {
                            if (info.cls == crumblt::ecs::EntityClass::Script ||
                                info.cls == crumblt::ecs::EntityClass::ModuleScript) {
                                const std::string rt = registry.try_get<crumblt::ecs::Script>(selected_entity)
                                    ? registry.get<crumblt::ecs::Script>(selected_entity).runtime : std::string{"wasm"};
                                name_script_from_class(registry, selected_entity,
                                                       info.cls == crumblt::ecs::EntityClass::ModuleScript);
                                ensure_script_defaults(registry, selected_entity, rt.empty() ? "wasm" : rt);
                            }
                            project.dirty = true;
                            project.status_message = std::string("Changed class to ") + info.name;
                        } else {
                            project.status_message = "Class change rejected: " + err;
                        }
                    }
                }
                ImGui::EndCombo();
            }
        } else {
            ImGui::TextDisabled("Class: %s (runtime-only)", cls_info.name);
        }
        ImGui::TextWrapped("%s", cls_info.description);
        {
            static entt::entity name_edit_entity = entt::null;
            static std::string name_edit_buffer;
            if (name_edit_entity != selected_entity) {
                name_edit_entity = selected_entity;
                name_edit_buffer = entity_display_name(registry, selected_entity);
            }
            ImGui::PushItemWidth(-104.0f);
            ImGui::InputText("Name", &name_edit_buffer);
            if (ImGui::IsItemDeactivatedAfterEdit()) {
                rename_entity(registry, selected_entity, name_edit_buffer);
                name_edit_buffer = entity_display_name(registry, selected_entity);
                project.dirty = true;
            }
            ImGui::PopItemWidth();
        }
        ImGui::EndDisabled();

        // Placement: service + parent, through the same validating helpers
        // the Hierarchy drag/drop uses (set_entity_service / set_entity_parent).
        ImGui::SeparatorText("Placement");
        ImGui::BeginDisabled(session.is_playing);
        {
            static const char* kSvcCanon[5] = {"Workspace", "Lighting", "ServerScriptStorage", "ServerStorage", "ReplicatedStorage"};
            static const char* kSvcLabels[5] = {"World (Workspace)", "Atmosphere (Lighting)", "ServerModules (ServerScriptStorage)", "ServerVault (ServerStorage)", "Shared (ReplicatedStorage)"};
            int svc_idx = 0;
            for (int i = 0; i < 5; ++i) if (svc_canon == kSvcCanon[i]) { svc_idx = i; break; }
            ImGui::PushItemWidth(-104.0f);
            if (ImGui::BeginCombo("Service", kSvcLabels[svc_idx])) {
                for (int i = 0; i < 5; ++i) {
                    if (ImGui::Selectable(kSvcLabels[i], i == svc_idx) && i != svc_idx) {
                        std::string err;
                        if (set_entity_service(registry, selected_entity, kSvcCanon[i], err)) {
                            project.dirty = true;
                            project.status_message = std::string("Moved entity to ") + kSvcCanon[i];
                        } else {
                            project.status_message = "Move rejected: " + err;
                        }
                    }
                }
                ImGui::EndCombo();
            }
            const auto* pl = registry.try_get<crumblt::ecs::Placement>(selected_entity);
            const bool has_parent = pl && pl->has_parent;
            const uint32_t cur_parent = has_parent ? pl->parent_id : 0u;
            std::vector<std::pair<uint32_t, std::string>> parents;
            parents.push_back({0u, "None (root of service)"});
            for (auto e : registry.view<const crumblt::ecs::Name>()) {
                if (e == selected_entity) continue;
                parents.push_back({static_cast<uint32_t>(e),
                    entity_display_name(registry, e) + " #" + std::to_string(static_cast<uint32_t>(e))});
            }
            std::sort(parents.begin() + 1, parents.end(),
                      [](const std::pair<uint32_t, std::string>& a, const std::pair<uint32_t, std::string>& b) {
                          return a.first < b.first;
                      });
            int parent_idx = 0;
            if (has_parent) {
                for (size_t i = 1; i < parents.size(); ++i) {
                    if (parents[i].first == cur_parent) { parent_idx = static_cast<int>(i); break; }
                }
            }
            if (ImGui::BeginCombo("Parent", parents[parent_idx].second.c_str())) {
                for (size_t i = 0; i < parents.size(); ++i) {
                    if (ImGui::Selectable(parents[i].second.c_str(), static_cast<int>(i) == parent_idx) &&
                        static_cast<int>(i) != parent_idx) {
                        std::string err;
                        if (set_entity_parent(registry, selected_entity, parents[i].first, err)) {
                            project.dirty = true;
                            project.status_message = parents[i].first == 0
                                ? "Detached entity to service root"
                                : "Parented entity under " + parents[i].second;
                        } else {
                            project.status_message = "Parent rejected: " + err;
                        }
                    }
                }
                ImGui::EndCombo();
            }
            ImGui::PopItemWidth();
        }
        ImGui::EndDisabled();

        auto class_owns_component = [](crumblt::ecs::EntityClass c, const std::string& cname) {
            const auto& info = crumblt::ecs::entity_class_info(c);
            if (cname == "Transform") return info.has_transform;
            if (cname == "Mesh") return info.has_mesh;
            if (cname == "BoxCollider") return info.has_collider;
            if (cname == "Script") return info.has_script;
            if (cname == "SunField") return info.has_sun;
            if (cname == "PostEffect") return info.has_post;
            if (cname == "Light") return info.has_light;
            if (cname == "Avatar") return info.has_avatar;
            return false;
        };
        ImGui::PushItemWidth(-104.0f);
        ImGui::BeginDisabled(session.is_playing);
        auto draw_component_section = [&](bool base_section) {
            for (const auto& schema : crumblt::ecs::component_schemas()) {
                const std::string cname = schema.component;
                if (cname == "Name" || cname == "Placement" || cname == "Space") continue;
                if (class_owns_component(cls, cname) != base_section) continue;
                void* comp = nullptr;
                if (cname == "Transform") comp = registry.try_get<crumblt::ecs::Transform>(selected_entity);
                else if (cname == "Mesh") comp = registry.try_get<crumblt::ecs::Mesh>(selected_entity);
                else if (cname == "Avatar") comp = registry.try_get<crumblt::ecs::Avatar>(selected_entity);
                else if (cname == "Script") comp = registry.try_get<crumblt::ecs::Script>(selected_entity);
                else if (cname == "BoxCollider") comp = registry.try_get<crumblt::ecs::BoxCollider>(selected_entity);
                else if (cname == "UgcOwner") comp = registry.try_get<crumblt::ecs::UgcOwner>(selected_entity);
                else if (cname == "SunField") comp = registry.try_get<crumblt::ecs::SunField>(selected_entity);
                else if (cname == "PostEffect") comp = registry.try_get<crumblt::ecs::PostEffect>(selected_entity);
                else if (cname == "Light") comp = registry.try_get<crumblt::ecs::Light>(selected_entity);
                if (!comp) continue;
                bool comp_dirty = false;
                if (cname == "Transform") draw_component_fields<crumblt::ecs::Transform>(schema, static_cast<crumblt::ecs::Transform*>(comp), selected_entity, comp_dirty);
                else if (cname == "Mesh") draw_component_fields<crumblt::ecs::Mesh>(schema, static_cast<crumblt::ecs::Mesh*>(comp), selected_entity, comp_dirty);
                else if (cname == "Avatar") draw_component_fields<crumblt::ecs::Avatar>(schema, static_cast<crumblt::ecs::Avatar*>(comp), selected_entity, comp_dirty);
                else if (cname == "Script") draw_component_fields<crumblt::ecs::Script>(schema, static_cast<crumblt::ecs::Script*>(comp), selected_entity, comp_dirty);
                else if (cname == "BoxCollider") draw_component_fields<crumblt::ecs::BoxCollider>(schema, static_cast<crumblt::ecs::BoxCollider*>(comp), selected_entity, comp_dirty);
                else if (cname == "UgcOwner") draw_component_fields<crumblt::ecs::UgcOwner>(schema, static_cast<crumblt::ecs::UgcOwner*>(comp), selected_entity, comp_dirty);
                else if (cname == "SunField") draw_component_fields<crumblt::ecs::SunField>(schema, static_cast<crumblt::ecs::SunField*>(comp), selected_entity, comp_dirty);
                else if (cname == "PostEffect") draw_component_fields<crumblt::ecs::PostEffect>(schema, static_cast<crumblt::ecs::PostEffect*>(comp), selected_entity, comp_dirty);
                else if (cname == "Light") draw_component_fields<crumblt::ecs::Light>(schema, static_cast<crumblt::ecs::Light*>(comp), selected_entity, comp_dirty);
                if (comp_dirty) project.dirty = true;
            }
        };
        ImGui::SeparatorText("Base Components");
        draw_component_section(true);
        ImGui::SeparatorText("Attached Components");
        draw_component_section(false);
        { // Script file actions (kept below the component sections)
        if (auto* script = registry.try_get<crumblt::ecs::Script>(selected_entity)) {
            static std::string script_feedback;
            static entt::entity script_feedback_entity = entt::null;
            if (script_feedback_entity != selected_entity) { script_feedback.clear(); script_feedback_entity = selected_entity; }
            if (ImGui::Button("Load Source from Module")) {
                const std::string resolved = resolve_script_path_studio(script->module_path);
                std::ifstream in(resolved, std::ios::binary);
                if (!in.is_open()) script_feedback = "Load failed: cannot open " + resolved;
                else {
                    std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
                    if (content.empty()) script_feedback = "Load failed: script is empty (" + resolved + ")";
                    else { script->script_source = content; project.dirty = true; script_feedback = "Loaded " + resolved + " (" + std::to_string(content.size()) + " bytes)"; project.status_message = "Loaded script source from " + resolved; }
                }
            }
            ImGui::SameLine();
            if (ImGui::Button("Save Source to Module")) {
                if (script->module_path.empty()) script_feedback = "Save failed: set Module path first.";
                else if (!is_safe_subpath("scripts", script->module_path, { ".wat", ".wasm", ".luau" })) script_feedback = "Save blocked: path must stay inside scripts/ and end with .wat, .wasm or .luau.";
                else {
                    std::error_code ec; const std::filesystem::path target(script->module_path);
                    if (target.has_parent_path()) std::filesystem::create_directories(target.parent_path(), ec);
                    std::ofstream out(target, std::ios::binary | std::ios::trunc);
                    if (!out.is_open()) script_feedback = "Save failed: cannot write " + script->module_path;
                    else { out << script->script_source; out.close();
                        if (!out) script_feedback = "Save failed while writing " + script->module_path;
                        else { script_feedback = "Saved " + std::to_string(script->script_source.size()) + " bytes to " + script->module_path; project.status_message = "Saved script source to " + script->module_path; } }
                }
            }
            ImGui::SameLine();
            if (ImGui::Button("Validate")) {
                if (script->module_path.empty()) script_feedback = "Validate failed: set Module path first.";
                else { ScriptModuleInfo info;
                    if (console.validate_script_file(script->module_path, info, false, script->runtime)) { console.script_modules[info.name] = info; script_feedback = "Valid: " + info.name + " (" + info.runtime + ")"; project.status_message = "Validated script " + info.name; }
                    else script_feedback = "Invalid: " + info.error; }
            }
            if (!script_feedback.empty()) {
                const bool bad = script_feedback.find("failed") != std::string::npos || script_feedback.find("Invalid") != std::string::npos || script_feedback.find("blocked") != std::string::npos;
                ImGui::TextColored(bad ? ImVec4(1.0f,0.4f,0.4f,1.0f) : ImVec4(0.4f,0.95f,0.55f,1.0f), "%s", script_feedback.c_str());
            }
        }
        }
        draw_avatar_inspector_section(registry, selected_entity, project, console, session.is_playing.load());
        ImGui::EndDisabled();
        ImGui::PopItemWidth();
    } else {
        const std::string svc = project.selected_service.empty()
            ? (project.atmosphere_selected ? std::string("Lighting") : std::string{})
            : project.selected_service;
        if (!svc.empty()) project.atmosphere_selected = (svc == "Lighting");
        if (svc == "Workspace") {
            ImGui::Text("World (Workspace)");
            ImGui::TextWrapped("Space rules for this room. They live on the Workspace service, not on the Baseplate entity.");
            auto& rs = project.room_settings;
            bool rs_changed = false;
            ImGui::BeginDisabled(session.is_playing);
            ImGui::PushItemWidth(-120.0f);
            if (ImGui::InputText("Space ID", &rs.space_id)) rs_changed = true;
            if (ImGui::InputText("Space Name", &rs.name)) rs_changed = true;
            float g[3] = {rs.gravity.x, rs.gravity.y, rs.gravity.z};
            if (ImGui::DragFloat3("Gravity", g, 0.05f)) { rs.gravity = crumblt::math::Vec3(g[0], g[1], g[2]); rs_changed = true; }
            float bmin[3] = {rs.bounds_min.x, rs.bounds_min.y, rs.bounds_min.z};
            if (ImGui::DragFloat3("Bounds Min", bmin, 0.25f)) { rs.bounds_min = crumblt::math::Vec3(bmin[0], bmin[1], bmin[2]); rs_changed = true; }
            float bmax[3] = {rs.bounds_max.x, rs.bounds_max.y, rs.bounds_max.z};
            if (ImGui::DragFloat3("Bounds Max", bmax, 0.25f)) { rs.bounds_max = crumblt::math::Vec3(bmax[0], bmax[1], bmax[2]); rs_changed = true; }
            int max_occ = static_cast<int>(rs.max_occupants);
            if (ImGui::InputInt("Max Occupants", &max_occ)) { rs.max_occupants = static_cast<uint32_t>(std::clamp(max_occ, 1, 100000)); rs_changed = true; }
            if (ImGui::DragFloat("Interest Radius", &rs.interest_radius, 0.5f, 0.0f, 100000.0f)) rs_changed = true;
            bool animated_preview = project.avatar_preview.animated_preview;
            if (ImGui::Checkbox("Animated Avatar Preview", &animated_preview)) {
                project.avatar_preview.animated_preview = animated_preview;
            }
            ImGui::PopItemWidth();
            ImGui::TextDisabled("Animated Avatar Preview: on = skinned rig in Studio; off = capsule-only preview. Play Mode always uses the animated rig.");
            ImGui::EndDisabled();
            if (rs_changed) { crumblt::ecs::set_room_settings(registry, rs); project.dirty = true; }
            ImGui::Separator();
            size_t svc_count = 0, script_count = 0, avatar_count = 0;
            for (auto e : registry.view<const crumblt::ecs::Placement>()) {
                if (entity_service(registry, e) == "Workspace") {
                    ++svc_count;
                    if (registry.try_get<crumblt::ecs::Script>(e)) ++script_count;
                }
            }
            for (auto e : registry.view<const crumblt::ecs::Transform>()) {
                if (!registry.try_get<crumblt::ecs::Placement>(e)) {
                    ++svc_count;
                    if (registry.try_get<crumblt::ecs::Script>(e)) ++script_count;
                }
            }
            for (auto e : registry.view<const crumblt::ecs::Avatar>()) { (void)e; ++avatar_count; }
            ImGui::Text("Workspace entities: %zu", svc_count);
            ImGui::Text("Server scripts: %zu", script_count);
            ImGui::Text("Avatar entities: %zu", avatar_count);
            ImGui::TextDisabled("0 interest radius = replicate everything. Space fields are saved in room_settings.");
        } else if (svc == "Lighting") {
            ImGui::Text("Atmosphere (Lighting)");
            ImGui::TextDisabled("Room settings singleton; Sun and Post FX are non-physical effects stored here.");
            auto& rs_atm = project.room_settings;
            float amb[3] = {rs_atm.lighting_ambient.x, rs_atm.lighting_ambient.y, rs_atm.lighting_ambient.z};
            float key[3] = {rs_atm.lighting_key_ambient.x, rs_atm.lighting_key_ambient.y, rs_atm.lighting_key_ambient.z};
            float sky[3] = {rs_atm.lighting_sky.x, rs_atm.lighting_sky.y, rs_atm.lighting_sky.z};
            ImGui::BeginDisabled(session.is_playing);
            if (ImGui::ColorEdit3("Ambient", amb)) { rs_atm.lighting_ambient = crumblt::math::Vec3(amb[0], amb[1], amb[2]); crumblt::ecs::set_room_settings(registry, rs_atm); project.dirty = true; }
            if (ImGui::ColorEdit3("Key Ambient", key)) { rs_atm.lighting_key_ambient = crumblt::math::Vec3(key[0], key[1], key[2]); crumblt::ecs::set_room_settings(registry, rs_atm); project.dirty = true; }
            if (ImGui::ColorEdit3("Sky / Clear", sky)) { rs_atm.lighting_sky = crumblt::math::Vec3(sky[0], sky[1], sky[2]); crumblt::ecs::set_room_settings(registry, rs_atm); project.dirty = true; }
            ImGui::EndDisabled();
            ImGui::Separator();
            { const auto cur_tier = crumblt::studio_render::quality_tier();
              int qt = cur_tier == crumblt::render::QualityTier::RayTraced ? 2 : (cur_tier == crumblt::render::QualityTier::Standard ? 1 : 0);
              if (ImGui::Combo("Quality Tier", &qt, "Primitive\0Standard\0Ray Traced\0"))
                  crumblt::studio_render::set_quality_tier(qt == 2 ? crumblt::render::QualityTier::RayTraced : (qt == 1 ? crumblt::render::QualityTier::Standard : crumblt::render::QualityTier::Primitive));
              ImGui::TextDisabled("Per-user preview setting; not saved in the room. Ray Traced is a software tracer (no RT cores needed)."); }
            { const auto cur_aa = crumblt::render::aa_mode();
              int am = cur_aa == crumblt::render::AntiAliasingMode::Dynamic ? 2 : (cur_aa == crumblt::render::AntiAliasingMode::FXAA ? 1 : 0);
              if (ImGui::Combo("Anti-Aliasing", &am, "Off\0FXAA\0Dynamic\0"))
                  crumblt::render::set_aa_mode(am == 2 ? crumblt::render::AntiAliasingMode::Dynamic : (am == 1 ? crumblt::render::AntiAliasingMode::FXAA : crumblt::render::AntiAliasingMode::Off));
              ImGui::TextDisabled("Dynamic = FXAA + jittered temporal accumulation (converges on a static view)."); }
            ImGui::Separator();
            const size_t sun_count = registry.view<const crumblt::ecs::SunField>().size();
            const size_t post_count = registry.view<const crumblt::ecs::PostEffect>().size();
            ImGui::Text("Sun effects: %zu", sun_count);
            ImGui::Text("Post FX effects: %zu", post_count);
            ImGui::TextDisabled("Lighting is a room singleton stored in room_settings (not an entity).");
            if (ImGui::SmallButton("Done")) {
                project.atmosphere_selected = false;
                project.selected_service.clear();
            }
        } else if (svc == "ServerScriptStorage" || svc == "ServerStorage" || svc == "ReplicatedStorage") {
            const std::string disp = crumblt::ecs::service_display_name(svc);
            ImGui::Text("%s (%s)", disp.c_str(), svc.c_str());
            if (svc == "ReplicatedStorage") {
                ImGui::TextWrapped("Shared service: replicated to clients (Shared / ReplicatedStorage).");
            } else {
                ImGui::TextWrapped("Server-only service: not replicated to clients (ServerModules/ServerVault).");
            }
            size_t svc_count = 0, script_count = 0;
            for (auto e : registry.view<const crumblt::ecs::Placement>()) {
                if (entity_service(registry, e) == svc) {
                    ++svc_count;
                    if (registry.try_get<crumblt::ecs::Script>(e)) ++script_count;
                }
            }
            ImGui::Separator();
            ImGui::Text("Entities in service: %zu", svc_count);
            ImGui::Text("Server scripts: %zu", script_count);
        } else {
            ImGui::TextDisabled("No entity or service selected.");
            ImGui::TextWrapped("Select an entity or a service from the Hierarchy window to view and edit it.");
        }
    }
    ImGui::End();

    // 4b. Script Editor window (basic IDE): edits the selected Script's
    // source in place. Save writes module_path (must stay inside scripts/
    // and end .wat/.wasm/.luau, matching Script.runtime); Validate re-runs
    // the module info probe through the matching sandbox. Opening a
    // script-only entity from the Hierarchy lands here automatically.
    if (script_editor_open && edit_script_entity != entt::null &&
        registry.valid(edit_script_entity) &&
        registry.try_get<crumblt::ecs::Script>(edit_script_entity)) {
        ImGui::SetNextWindowSize(ImVec2(560.0f, 420.0f), ImGuiCond_FirstUseEver);
        crumblt::ecs::Script* editor_script = registry.try_get<crumblt::ecs::Script>(edit_script_entity);
        const std::string editor_title = std::string(editor_script->is_module ? "ModuleScript Editor - " : "Script Editor - ") +
            entity_display_name(registry, edit_script_entity);
        if (ImGui::Begin(editor_title.c_str(), &script_editor_open)) {
            ImGui::TextDisabled("%s | %s | context: %s | runtime: %s",
                editor_script->module_path.empty() ? "(no module path)" : editor_script->module_path.c_str(),
                editor_script->is_module ? "ModuleScript (require-able, no auto-run)" : "Script",
                editor_script->script_context.c_str(), editor_script->runtime.c_str());
            {
                // Server-only services never replicate, so a Client script or
                // module placed here only works locally in Studio Play.
                const std::string ed_svc = entity_service(registry, edit_script_entity);
                const bool sv_only = ed_svc == "ServerScriptStorage" || ed_svc == "ServerStorage" ||
                                     ed_svc.rfind("PlayerStorage", 0) == 0;
                const std::string sv_label = crumblt::ecs::service_display_name(ed_svc);
                if (sv_only && editor_script->is_module) {
                    ImGui::TextColored(ImVec4(1.0f, 0.72f, 0.30f, 1.0f),
                        "%s is server-only: clients cannot require this ModuleScript. Put shared modules in Shared (ReplicatedStorage) or World (Workspace).",
                        sv_label.c_str());
                } else if (sv_only) {
                    crumblt::ecs::ScriptContext ed_ctx = crumblt::ecs::ScriptContext::Server;
                    const bool ed_ctx_ok = crumblt::ecs::script_context_from_name(editor_script->script_context, ed_ctx);
                    if (ed_ctx_ok && crumblt::ecs::script_context_runs_on_client(ed_ctx, true)) {
                        ImGui::TextColored(ImVec4(1.0f, 0.72f, 0.30f, 1.0f),
                            "%s is server-only: this %s script runs only in Studio Play here. Move it to Shared (ReplicatedStorage) or World (Workspace) to run for clients online.",
                            sv_label.c_str(), editor_script->script_context.c_str());
                    }
                }
            }
            ImGui::BeginDisabled(session.is_playing);
            if (ImGui::InputTextMultiline("##script_source", &editor_script->script_source, ImVec2(-1.0f, -52.0f))) {
                project.dirty = true;
            }
            ImGui::Separator();
            if (ImGui::Button("Save to Module")) {
                if (editor_script->module_path.empty()) script_editor_feedback = "Save failed: set Module path first.";
                else if (!is_safe_subpath("scripts", editor_script->module_path, { ".wat", ".wasm", ".luau" })) script_editor_feedback = "Save blocked: path must stay inside scripts/ and end with .wat, .wasm or .luau.";
                else {
                    std::error_code ec; const std::filesystem::path target(editor_script->module_path);
                    if (target.has_parent_path()) std::filesystem::create_directories(target.parent_path(), ec);
                    std::ofstream out(target, std::ios::binary | std::ios::trunc);
                    if (!out.is_open()) script_editor_feedback = "Save failed: cannot write " + editor_script->module_path;
                    else { out << editor_script->script_source; out.close();
                        if (!out) script_editor_feedback = "Save failed while writing " + editor_script->module_path;
                        else { script_editor_feedback = "Saved " + std::to_string(editor_script->script_source.size()) + " bytes to " + editor_script->module_path; project.status_message = "Saved script source to " + editor_script->module_path; } }
                }
            }
            ImGui::SameLine();
            if (ImGui::Button("Validate")) {
                if (editor_script->module_path.empty()) script_editor_feedback = "Validate failed: set Module path first.";
                else { ScriptModuleInfo info;
                    if (console.validate_script_file(editor_script->module_path, info, false, editor_script->runtime)) { console.script_modules[info.name] = info; script_editor_feedback = "Valid: " + info.name + " (" + info.runtime + ")"; project.status_message = "Validated script " + editor_script->module_path; }
                    else script_editor_feedback = "Invalid: " + info.error; }
            }
            ImGui::SameLine();
            if (ImGui::Button("Reload from Module")) {
                const std::string resolved = resolve_script_path_studio(editor_script->module_path);
                std::ifstream in(resolved, std::ios::binary);
                if (!in.is_open()) script_editor_feedback = "Reload failed: cannot open " + resolved;
                else {
                    std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
                    if (content.empty()) script_editor_feedback = "Reload failed: script is empty (" + resolved + ")";
                    else { editor_script->script_source = content; project.dirty = true; script_editor_feedback = "Loaded " + resolved + " (" + std::to_string(content.size()) + " bytes)"; }
                }
            }
            ImGui::EndDisabled();
            if (!script_editor_feedback.empty()) {
                const bool bad = script_editor_feedback.find("failed") != std::string::npos || script_editor_feedback.find("Invalid") != std::string::npos || script_editor_feedback.find("blocked") != std::string::npos;
                ImGui::TextColored(bad ? ImVec4(1.0f,0.4f,0.4f,1.0f) : ImVec4(0.4f,0.95f,0.55f,1.0f), "%s", script_editor_feedback.c_str());
            }
        }
        ImGui::End();
    }

    if (show_controls_window) {
        ImGui::SetNextWindowSize(ImVec2(420.0f, 0.0f), ImGuiCond_FirstUseEver);
        if (ImGui::Begin("Controls", &show_controls_window)) {
            ImGui::TextDisabled("Reference only. Controls are currently fixed.");
            ImGui::Separator();

            if (ImGui::CollapsingHeader("Viewport Camera", ImGuiTreeNodeFlags_DefaultOpen)) {
                ImGui::BulletText("Right-drag: free look");
                ImGui::BulletText("Middle-drag: pan");
                ImGui::BulletText("Mouse wheel: zoom");
                ImGui::BulletText("W / A / S / D: move");
                ImGui::BulletText("Edit Mode Space / LShift: up / down");
            }

            if (ImGui::CollapsingHeader("Play Mode", ImGuiTreeNodeFlags_DefaultOpen)) {
                ImGui::BulletText("W / A / S / D: move horizontally");
                ImGui::BulletText("Space: jump when grounded");
                ImGui::BulletText("Gravity is active only in Play Mode");
            }

            if (ImGui::CollapsingHeader("Selection & Gizmos", ImGuiTreeNodeFlags_DefaultOpen)) {
                ImGui::BulletText("Left-click: select entity");
                ImGui::BulletText("1 / 2 / 3: Move / Rotate / Scale gizmo");
                ImGui::BulletText("Hold Ctrl: snap while dragging a gizmo");
            }

            if (ImGui::CollapsingHeader("Project & Windows", ImGuiTreeNodeFlags_DefaultOpen)) {
                ImGui::BulletText("Ctrl+N: new project");
                ImGui::BulletText("Ctrl+O: open project");
                ImGui::BulletText("Ctrl+S: save project");
                ImGui::BulletText("~: toggle Developer Console");
            }
        }
        ImGui::End();
    }

    if (show_plugins_window) {
        ImGui::SetNextWindowSize(ImVec2(620.0f, 320.0f), ImGuiCond_FirstUseEver);
        if (ImGui::Begin("Plugins", &show_plugins_window)) {
            ImGui::TextDisabled("This legacy ImGui editor lists and manages plugins only. Plugin panels, menus and toolbar buttons render in Qt Studio.");
            ImGui::Separator();
            if (console.plugins) {
                static std::string plugin_feedback;
                const auto& instances = console.plugins->instances();
                if (instances.empty()) {
                    ImGui::TextDisabled("No plugins installed. Use the console: plugins install <path>");
                } else if (ImGui::BeginTable("##legacy_plugins", 5, ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
                    ImGui::TableSetupColumn("Name");
                    ImGui::TableSetupColumn("Version");
                    ImGui::TableSetupColumn("Scope");
                    ImGui::TableSetupColumn("Status");
                    ImGui::TableSetupColumn("Actions");
                    ImGui::TableHeadersRow();
                    for (const auto& inst : instances) {
                        if (!inst) continue;
                        const std::string pid = inst->manifest.id;
                        ImGui::PushID(pid.c_str());
                        ImGui::TableNextRow();
                        ImGui::TableNextColumn();
                        ImGui::TextUnformatted(inst->manifest.name.empty() ? pid.c_str() : inst->manifest.name.c_str());
                        if (!inst->last_error.empty()) {
                            ImGui::TextDisabled("%s", inst->last_error.c_str());
                        }
                        if (!inst->declared.empty()) {
                            std::string caps;
                            for (const auto& cap : inst->declared) {
                                if (!caps.empty()) caps += ", ";
                                caps += cap;
                            }
                            ImGui::TextDisabled("%s", caps.c_str());
                        }
                        ImGui::TableNextColumn();
                        ImGui::TextUnformatted(inst->manifest.version.c_str());
                        ImGui::TableNextColumn();
                        ImGui::TextUnformatted(inst->scope.c_str());
                        ImGui::TableNextColumn();
                        ImGui::TextUnformatted(inst->status.c_str());
                        ImGui::TableNextColumn();
                        const bool running = inst->enabled;
                        if (running) {
                            if (ImGui::SmallButton("Disable")) {
                                std::string err;
                                plugin_feedback = console.plugins->disable_plugin(pid, err) ? ("Disabled " + pid) : ("Disable failed: " + err);
                            }
                        } else {
                            if (ImGui::SmallButton("Enable")) {
                                std::string err;
                                if (inst->needs_consent) {
                                    plugin_feedback = "Consent required: run 'plugins consent " + pid + "'";
                                } else {
                                    plugin_feedback = console.plugins->enable_plugin(pid, err) ? ("Enabled " + pid) : ("Enable failed: " + err);
                                }
                            }
                        }
                        ImGui::SameLine();
                        if (ImGui::SmallButton("Reload")) {
                            std::string err;
                            plugin_feedback = console.plugins->reload_plugin(pid, err) ? ("Reloaded " + pid) : ("Reload failed: " + err);
                        }
                        ImGui::PopID();
                    }
                    ImGui::EndTable();
                }
                if (!plugin_feedback.empty()) {
                    ImGui::Separator();
                    ImGui::TextWrapped("%s", plugin_feedback.c_str());
                }
            } else {
                ImGui::TextDisabled("Plugin manager is not available in this Studio build.");
            }
        }
        ImGui::End();
    }

    console.render();
}

} // namespace crumblt::studio_ui
