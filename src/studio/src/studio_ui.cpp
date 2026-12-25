#include "studio_all.hpp"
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
        ImGui::Text("Save the current room as a project file in rooms/.");
        ImGui::TextUnformatted("Project name:");
        ImGui::SetNextItemWidth(320.0f);
        ImGui::InputText("##project_name", project.save_name_buffer, sizeof(project.save_name_buffer));
        const std::string preview_stem = sanitize_file_stem(project.save_name_buffer);
        ImGui::TextDisabled("Target: rooms/%s.json", preview_stem.empty() ? "<name>" : preview_stem.c_str());
        if (!project.modal_error.empty()) {
            ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.35f, 1.0f), "%s", project.modal_error.c_str());
        }
        ImGui::Spacing();
        if (ImGui::Button("Save", ImVec2(120, 0))) {
            const std::string stem = sanitize_file_stem(project.save_name_buffer);
            if (stem.empty()) {
                project.modal_error = "Enter a project name.";
            } else {
                const std::string path = std::string(kRoomsDirectory) + "/" + stem + ".json";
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
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.26f, 0.52f, 0.86f, 1.0f));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.30f, 0.58f, 0.94f, 1.0f));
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
            const auto colliders = crumblt::physics::collect_static_colliders(registry);
            crumblt::physics::step_player(session.player_body, camera.pos, gravity, dt,
                                          play_jump_pressed, colliders, horizontal_delta);
            // Link the StudioPlayer avatar entity to the predicted player (camera)
            // position every frame; incoming authoritative snapshots may overwrite
            // the entity (apply_to), so re-sync the transform + Avatar/Mesh here.
            crumblt::studio_play::sync_local_play_avatar(registry, session, camera.pos);
            const crumblt::math::Vec3 gravity_delta = camera.pos - old_pos;
            const bool camera_moved = gravity_delta.length() > 0.0001f ||
                                      play_jump_pressed || horizontal_delta.length() > 0.0001f;
            if (gravity_delta.length() > 0.0001f) {
                camera.target = camera.target + gravity_delta;
            }
            if (camera_moved && session.client_host && session.server_peer) {
                std::ostringstream ss;
                ss << "{\"type\":\"player_input\",\"position\":[" << camera.pos.x << "," << camera.pos.y << "," << camera.pos.z << "]";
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
    ImGui::BeginDisabled(session.is_playing);
    if (ImGui::SmallButton("+ Add")) {
        const float spawn_x = std::round(camera.target.x);
        const float spawn_z = std::round(camera.target.z);
        entt::entity created = create_named_entity(registry, next_entity_name(registry),
                                                   crumblt::math::Vec3{spawn_x, 0.5f, spawn_z});
        selected_entity = created;
        project.dirty = true;
        begin_rename(created);
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(!has_selection);
    if (ImGui::SmallButton("Duplicate")) {
        entt::entity copy = duplicate_entity(registry, selected_entity);
        if (copy != entt::null) {
            selected_entity = copy;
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

    // Amendment §1/§3: service spine. Visible, non-deletable, non-reparentable.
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
                if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
                    begin_rename(entity);
                }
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
        const bool svc_open = ImGui::TreeNodeEx(label.c_str(), ImGuiTreeNodeFlags_DefaultOpen | ImGuiTreeNodeFlags_OpenOnArrow);
        if (std::string(svc) == "Lighting" && !session.is_playing) {
            ImGui::SameLine();
            if (ImGui::SmallButton("Edit Atmosphere")) {
                // No entity selected: the inspector shows the Atmosphere
                // editor when the Lighting service is chosen. We signal it
                // by selecting the first Workspace entity if any, else by
                // storing the choice in project state via status message.
                project.status_message = "Atmosphere: edit lighting in the Inspector (room singleton).";
                // Trigger the editor by faking a Lighting selection: use the
                // dedicated flag on ProjectState.
                project.atmosphere_selected = true;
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
    if (project.atmosphere_selected) {
        ImGui::Text("Atmosphere (Lighting singleton)");
        ImGui::TextDisabled("Room settings singleton - no children, no entity.");
        auto& rs_atm = project.room_settings;
        float amb[3] = {rs_atm.lighting_ambient.x, rs_atm.lighting_ambient.y, rs_atm.lighting_ambient.z};
        float key[3] = {rs_atm.lighting_key_ambient.x, rs_atm.lighting_key_ambient.y, rs_atm.lighting_key_ambient.z};
        float sky[3] = {rs_atm.lighting_sky.x, rs_atm.lighting_sky.y, rs_atm.lighting_sky.z};
        ImGui::BeginDisabled(session.is_playing);
        if (ImGui::ColorEdit3("Ambient", amb)) { rs_atm.lighting_ambient = crumblt::math::Vec3(amb[0], amb[1], amb[2]); crumblt::ecs::set_room_settings(registry, rs_atm); project.dirty = true; }
        if (ImGui::ColorEdit3("Key Ambient", key)) { rs_atm.lighting_key_ambient = crumblt::math::Vec3(key[0], key[1], key[2]); crumblt::ecs::set_room_settings(registry, rs_atm); project.dirty = true; }
        if (ImGui::ColorEdit3("Sky / Clear", sky)) { rs_atm.lighting_sky = crumblt::math::Vec3(sky[0], sky[1], sky[2]); crumblt::ecs::set_room_settings(registry, rs_atm); project.dirty = true; }
        ImGui::EndDisabled();
        if (ImGui::SmallButton("Done")) { project.atmosphere_selected = false; }
        ImGui::Separator();
    }
    if (selected_entity != entt::null && registry.valid(selected_entity)) {
        uint32_t entity_id = static_cast<uint32_t>(selected_entity);
        const std::string selected_name = entity_display_name(registry, selected_entity);
        ImGui::Text("Selected: %s", selected_name.c_str());
        {
            const std::string svc_canon = entity_service(registry, selected_entity);
            const std::string svc_disp = crumblt::ecs::service_display_name(svc_canon);
            ImGui::TextDisabled("%s (%s)", svc_disp.c_str(), svc_canon.c_str());
            if (const auto* pl = registry.try_get<crumblt::ecs::Placement>(selected_entity)) {
                if (pl->has_parent) {
                    ImGui::TextDisabled("Parent: %s", entity_display_name(registry, static_cast<entt::entity>(pl->parent_id)).c_str());
                }
            }
            if (svc_canon == "Lighting") {
                ImGui::TextWrapped("Atmosphere is a settings singleton: no children, no components. Edit the room lighting below.");
                {
                    auto& rs = project.room_settings;
                    float amb[3] = {rs.lighting_ambient.x, rs.lighting_ambient.y, rs.lighting_ambient.z};
                    float key[3] = {rs.lighting_key_ambient.x, rs.lighting_key_ambient.y, rs.lighting_key_ambient.z};
                    float sky[3] = {rs.lighting_sky.x, rs.lighting_sky.y, rs.lighting_sky.z};
                    ImGui::BeginDisabled(session.is_playing);
                    if (ImGui::ColorEdit3("Ambient", amb)) { rs.lighting_ambient = crumblt::math::Vec3(amb[0], amb[1], amb[2]); crumblt::ecs::set_room_settings(registry, rs); project.dirty = true; }
                    if (ImGui::ColorEdit3("Key Ambient", key)) { rs.lighting_key_ambient = crumblt::math::Vec3(key[0], key[1], key[2]); crumblt::ecs::set_room_settings(registry, rs); project.dirty = true; }
                    if (ImGui::ColorEdit3("Sky / Clear", sky)) { rs.lighting_sky = crumblt::math::Vec3(sky[0], sky[1], sky[2]); crumblt::ecs::set_room_settings(registry, rs); project.dirty = true; }
                    ImGui::EndDisabled();
                    ImGui::TextDisabled("Lighting is a room singleton stored in room_settings (not an entity).");
                }
            } else if (svc_canon == "ServerScriptStorage" || svc_canon == "ServerStorage") {
                ImGui::TextWrapped("Server-only service: not replicated to clients (ServerModules/ServerVault).");
            }
        }
        ImGui::BeginDisabled(session.is_playing);
        if (ImGui::SmallButton("Rename")) {
            begin_rename(selected_entity);
        }
        ImGui::EndDisabled();
        ImGui::TextDisabled("Entity ID %u", entity_id);
        ImGui::Separator();

        ImGui::BeginDisabled(session.is_playing);
        ImGui::PushItemWidth(-104.0f);

        if (entity_service(registry, selected_entity) == "Workspace") {
        if (auto* transform = registry.try_get<crumblt::ecs::Transform>(selected_entity)) {
            if (ImGui::CollapsingHeader("Transform", ImGuiTreeNodeFlags_DefaultOpen)) {
                float pos[3] = { transform->position.x, transform->position.y, transform->position.z };
                if (ImGui::DragFloat3("Position", pos, 0.1f)) {
                    transform->position.x = pos[0];
                    transform->position.y = pos[1];
                    transform->position.z = pos[2];
                    project.dirty = true;
                }

                // Euler display cache keeps drags stable while the quaternion is
                // the source of truth (gizmo/Play Mode may rewrite it externally).
                static entt::entity rotation_owner = entt::null;
                static float rotation_euler[3] = {0.0f, 0.0f, 0.0f};
                static bool rotation_editing = false;
                if (rotation_owner != selected_entity || (!rotation_editing && !ImGuizmo::IsUsing())) {
                    const crumblt::math::Vec3 euler = quat_to_euler_deg(transform->rotation);
                    rotation_euler[0] = euler.x;
                    rotation_euler[1] = euler.y;
                    rotation_euler[2] = euler.z;
                    rotation_owner = selected_entity;
                }
                if (ImGui::DragFloat3("Rotation", rotation_euler, 0.5f, -360.0f, 360.0f, "%.1f", ImGuiSliderFlags_AlwaysClamp)) {
                    transform->rotation = euler_deg_to_quat(crumblt::math::Vec3(
                        rotation_euler[0], rotation_euler[1], rotation_euler[2]));
                    project.dirty = true;
                }
                rotation_editing = ImGui::IsItemActive();

                float scale[3] = { transform->scale.x, transform->scale.y, transform->scale.z };
                if (ImGui::DragFloat3("Scale", scale, 0.1f, 0.01f, 100.0f)) {
                    transform->scale.x = scale[0];
                    transform->scale.y = scale[1];
                    transform->scale.z = scale[2];
                    project.dirty = true;
                }
            }
        }

        }
        if (entity_service(registry, selected_entity) == "Workspace") {
        if (auto* mesh = registry.try_get<crumblt::ecs::Mesh>(selected_entity)) {
            if (ImGui::CollapsingHeader("Mesh", ImGuiTreeNodeFlags_DefaultOpen)) {
                if (ImGui::InputText("Asset", &mesh->mesh_asset)) project.dirty = true;
                if (ImGui::InputText("Material", &mesh->material_id)) project.dirty = true;
                float color[3] = { mesh->tint_color.x, mesh->tint_color.y, mesh->tint_color.z };
                if (ImGui::ColorEdit3("Tint Color", color)) {
                    mesh->tint_color.x = color[0];
                    mesh->tint_color.y = color[1];
                    mesh->tint_color.z = color[2];
                    project.dirty = true;
                }
                if (ImGui::Checkbox("Visible", &mesh->is_visible)) project.dirty = true;
                if (ImGui::Checkbox("Cast Shadows", &mesh->cast_shadows)) project.dirty = true;
            }
        }

        }
        if (entity_service(registry, selected_entity) == "Workspace") {
        if (auto* avatar = registry.try_get<crumblt::ecs::Avatar>(selected_entity)) {
            if (ImGui::CollapsingHeader("Avatar", ImGuiTreeNodeFlags_DefaultOpen)) {
                if (ImGui::InputText("User ID", &avatar->user_id)) project.dirty = true;
                if (ImGui::InputText("Username", &avatar->username)) project.dirty = true;
                int peer_id = static_cast<int>(avatar->peer_id);
                if (ImGui::InputInt("Peer ID", &peer_id)) {
                    avatar->peer_id = static_cast<uint32_t>(std::max(0, peer_id));
                    project.dirty = true;
                }
                if (ImGui::DragFloat("Eye Height", &avatar->eye_height, 0.05f, 0.5f, 3.0f)) project.dirty = true;
                if (ImGui::Checkbox("Grounded", &avatar->is_grounded)) project.dirty = true;
            }
        }

        }
        if (auto* script = registry.try_get<crumblt::ecs::Script>(selected_entity)) {
            if (ImGui::CollapsingHeader("Script", ImGuiTreeNodeFlags_DefaultOpen)) {
                static std::string script_feedback;
                static entt::entity script_feedback_entity = entt::null;
                if (script_feedback_entity != selected_entity) {
                    script_feedback.clear();
                    script_feedback_entity = selected_entity;
                }
                if (ImGui::InputText("Module", &script->module_path)) {
                    project.dirty = true;
                    script_feedback.clear();
                }
                if (ImGui::InputTextMultiline("Source", &script->script_source, ImVec2(-1.0f, 80.0f))) {
                    project.dirty = true;
                    script_feedback.clear();
                }
                if (ImGui::Button("Load Source from Module")) {
                    const std::string resolved = resolve_script_path_studio(script->module_path);
                    std::ifstream in(resolved, std::ios::binary);
                    if (!in.is_open()) {
                        script_feedback = "Load failed: cannot open " + resolved;
                    } else {
                        std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
                        if (content.empty()) {
                            script_feedback = "Load failed: script is empty (" + resolved + ")";
                        } else {
                            script->script_source = content;
                            project.dirty = true;
                            script_feedback = "Loaded " + resolved + " (" + std::to_string(content.size()) + " bytes)";
                            project.status_message = "Loaded script source from " + resolved;
                        }
                    }
                }
                ImGui::SameLine();
                if (ImGui::Button("Save Source to Module")) {
                    if (script->module_path.empty()) {
                        script_feedback = "Save failed: set Module path first.";
                    }
                    else if (!is_safe_subpath("scripts", script->module_path, { ".wat", ".wasm" })) {
                        script_feedback = "Save blocked: path must stay inside scripts/ and end with .wat or .wasm.";
                    }
                    else {
                        std::error_code ec;
                        const std::filesystem::path target(script->module_path);
                        if (target.has_parent_path()) {
                            std::filesystem::create_directories(target.parent_path(), ec);
                        }
                        std::ofstream out(target, std::ios::binary | std::ios::trunc);
                        if (!out.is_open()) {
                            script_feedback = "Save failed: cannot write " + script->module_path;
                        } else {
                            out << script->script_source;
                            out.close();
                            if (!out) {
                                script_feedback = "Save failed while writing " + script->module_path;
                            } else {
                                script_feedback = "Saved " + std::to_string(script->script_source.size()) +
                                                  " bytes to " + script->module_path;
                                project.status_message = "Saved script source to " + script->module_path;
                            }
                        }
                    }
                }
                ImGui::SameLine();
                if (ImGui::Button("Validate")) {
                    if (script->module_path.empty()) {
                        script_feedback = "Validate failed: set Module path first.";
                    } else {
                        ScriptModuleInfo info;
                        if (console.validate_script_file(script->module_path, info, false)) {
                            console.script_modules[info.name] = info;
                            script_feedback = "Valid: " + info.name + " exports=[" +
                                              DeveloperConsole::join_strings(info.exports) + "]";
                            project.status_message = "Validated script " + info.name;
                        } else {
                            script_feedback = "Invalid: " + info.error;
                        }
                    }
                }
                if (!script_feedback.empty()) {
                    const bool bad = script_feedback.find("failed") != std::string::npos ||
                                     script_feedback.find("Invalid") != std::string::npos;
                    ImGui::TextColored(bad ? ImVec4(1.0f, 0.4f, 0.4f, 1.0f)
                                           : ImVec4(0.4f, 0.95f, 0.55f, 1.0f),
                                       "%s", script_feedback.c_str());
                }
                if (ImGui::InputScalar("Fuel Limit", ImGuiDataType_U64, &script->fuel_limit)) {
                    project.dirty = true;
                }
                if (ImGui::Checkbox("Active", &script->is_active)) project.dirty = true;
                int tick_interval = static_cast<int>(script->tick_interval);
                if (ImGui::InputInt("Tick Interval", &tick_interval)) {
                    script->tick_interval = static_cast<uint32_t>(std::max(1, tick_interval));
                    project.dirty = true;
                }
            }
        }

        if (auto* space = registry.try_get<crumblt::ecs::Space>(selected_entity)) {
            if (ImGui::CollapsingHeader("Space", ImGuiTreeNodeFlags_DefaultOpen)) {
                if (ImGui::InputText("Space ID", &space->space_id)) project.dirty = true;
                if (ImGui::InputText("Space Name", &space->name)) project.dirty = true;
                float gravity[3] = { space->gravity.x, space->gravity.y, space->gravity.z };
                if (ImGui::DragFloat3("Gravity", gravity, 0.1f)) {
                    space->gravity = crumblt::math::Vec3(gravity[0], gravity[1], gravity[2]);
                    project.dirty = true;
                }
                float bounds_min[3] = { space->bounds_min.x, space->bounds_min.y, space->bounds_min.z };
                if (ImGui::DragFloat3("Bounds Min", bounds_min, 0.5f)) {
                    space->bounds_min = crumblt::math::Vec3(bounds_min[0], bounds_min[1], bounds_min[2]);
                    project.dirty = true;
                }
                float bounds_max[3] = { space->bounds_max.x, space->bounds_max.y, space->bounds_max.z };
                if (ImGui::DragFloat3("Bounds Max", bounds_max, 0.5f)) {
                    space->bounds_max = crumblt::math::Vec3(bounds_max[0], bounds_max[1], bounds_max[2]);
                    project.dirty = true;
                }
                int max_occupants = static_cast<int>(space->max_occupants);
                if (ImGui::InputInt("Max Occupants", &max_occupants)) {
                    space->max_occupants = static_cast<uint32_t>(std::max(0, max_occupants));
                    project.dirty = true;
                }
            }
        }

        ImGui::PopItemWidth();
        ImGui::EndDisabled();
    } else {
        ImGui::TextDisabled("No entity selected.");
        ImGui::TextWrapped("Select an entity from the Hierarchy window to view and edit its components.");
    }
    ImGui::End();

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

    console.render();
}

} // namespace crumblt::studio_ui
