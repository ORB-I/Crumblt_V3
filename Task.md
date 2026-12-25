The ImGui layout is perfect, but the 'Viewport' window is currently drawing an opaque dark-grey background over the 3D scene, so the 3D grid and entities are completely hidden.

We need to make the Viewport window a transparent 'hole' to the background.

Your directive:
1. In render_ui(), inside the ImGui::Begin("Viewport") block, use ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0,0,0,0)) before Begin, and ImGui::PopStyleColor() after End().
2. Also disable ImGui rendering for that specific window's background. You can do this by using ImGuiWindowFlags_NoBackground on the ImGui::Begin("Viewport", nullptr, ImGuiWindowFlags_NoBackground) call.
3. Make sure the 3D scene is rendered to the screen BEFORE ImGui::Render() is called.
4. Recompile and test. The 3D grid and entities should now be visible inside the 'Viewport' window area.
5. Write phase2a_viewport_transparent.log and STOP.