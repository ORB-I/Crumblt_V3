#pragma once
#include "studio_types.hpp"
namespace crumblt::studio_ui {
using crumblt::studio_types::AssetCache;
using crumblt::studio_types::Camera;
using crumblt::studio_types::DeveloperConsole;
using crumblt::studio_types::GizmoState;
using crumblt::studio_types::PlaySession;
using crumblt::studio_types::ProjectState;
using crumblt::studio_types::ViewportRect;
void setup_default_dock_layout(ImGuiID dockspace_id, const ImVec2& size);
void draw_studio_dockspace();
void render_ui(crumblt::Registry& registry, AssetCache& assets, entt::entity& selected_entity, PlaySession& session, Camera& camera, float dt, ViewportRect& viewport_rect, ProjectState& project, GizmoState& gizmo, entt::entity& hovered_entity, DeveloperConsole& console);
} // namespace crumblt::studio_ui
