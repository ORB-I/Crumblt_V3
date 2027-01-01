#include "studio_all.hpp"
#include "crumblt/core/avatar_animation.hpp"
#include "crumblt/core/avatar_render.hpp"
#include "crumblt/core/remotes.hpp"
#include "crumblt/core/datastore.hpp"
#include "crumblt/core/aa_gl.hpp"
#include <GL/gl.h>
#include <GL/glu.h>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
namespace fs = std::filesystem;
namespace crumblt::studio_play {
using crumblt::studio_types::AssetCache;
using crumblt::studio_types::Camera;
using crumblt::studio_types::PlaySession;
using crumblt::studio_types::g_enet_ready;
using crumblt::studio_types::g_last_draw_calls;
;

// Opt-in Play Mode tracing for debugging local player/camera sync.
// Enable by setting CRUMBLT_DEBUG_PLAY=1 in the environment.
bool play_debug_enabled() {
    static const bool enabled = std::getenv("CRUMBLT_DEBUG_PLAY") != nullptr;
    return enabled;
}

std::unordered_set<uint32_t> collect_preserved_play_entity_ids(
    const crumblt::Registry& registry) {
    std::unordered_set<uint32_t> ids;
    // Placement is the canonical service carrier (captured into snapshots
    // even without Transform); Transform-only entities are Workspace by
    // definition, so collect from Placement views only.
    for (auto [entity, pl] : registry.view<const crumblt::ecs::Placement>().each()) {
        if (!crumblt::ecs::is_replicated_entity(pl.service, "", ""))
            ids.insert(static_cast<uint32_t>(entity));
    }
    // Transform-less entities that have Script but somehow no Placement
    // fall back to Workspace in apply_to, so they would already be kept by
    // replication; only mirror the Placement pass above.
    return ids;
}

void sync_play_client_scripts(PlaySession& session, crumblt::Registry& registry,
                              const crumblt::WorldSnapshot& applied_snapshot) {
    if (!session.is_playing && !session.has_edit_snapshot) return;
    if (!session.client_scripts) {
        crumblt::client_script::Options opts;
        opts.allow_editor = true;
        opts.capabilities = session.script_capabilities;
        // Play Mode client scripts are real client-context scripts, so the GUI
        // capability set is available even when a manifest only lists gameplay
        // capabilities. An explicit empty manifest capability set stays empty.
        if (!opts.capabilities.empty()) {
            for (const char* c : {"gui_create", "gui_read", "gui_write",
                                  "gui_events", "gui_focus", "gui_tween"}) {
                opts.capabilities.insert(c);
            }
        }
        opts.limits = session.script_limits;
        // Client script print/warn/error lines go to the Studio Developer
        // Console (drained on the UI thread from luau_output_queue).
        opts.output_sink = [&session](int level, const std::string& source, const std::string& text) {
            std::lock_guard<std::mutex> lock(session.luau_output_mutex);
            session.luau_output_queue.emplace_back(
                "client:" + source,
                crumblt::luau::LuauSandbox::OutputLine{level, text});
        };
        session.client_scripts = std::make_unique<crumblt::client_script::ClientScriptRuntime>(
            registry, session.my_avatar_id, std::move(opts));
        // Prediction world backs client-side Workspace:Raycast/env.raycast.
        session.client_scripts->set_physics_world(&session.play_world);
        if (!session.gui_renderer) {
            session.gui_renderer = std::make_unique<crumblt::gui::GuiRenderer>();
            std::error_code ec;
            if (fs::is_directory("assets", ec)) session.gui_renderer->set_asset_root("assets");
        }
    }
    // M2 remotes transport for Studio Play: only install while Play Mode has
    // a live ENet loopback peer; editor-preview mode stays unconnected so
    // FireServer/InvokeServer fail with ERR_NOT_CONNECTED instead of hanging.
    if (session.is_playing) {
        session.client_scripts->set_remote_transport([&session](const std::string& json, bool reliable) {
            if (!session.server_peer || !session.client_host) return;
            ENetPacket* pkt = enet_packet_create(json.data(), json.size() + 1,
                reliable ? ENET_PACKET_FLAG_RELIABLE : ENET_PACKET_FLAG_UNSEQUENCED);
            enet_peer_send(session.server_peer, reliable ? 0 : 1, pkt);
            enet_host_flush(session.client_host);
        });
    } else {
        session.client_scripts->set_remote_transport(nullptr);
    }
    // Wire snapshots only carry replicated services. Studio Play runs on the
    // edit machine, so merge any active client-runnable script
    // (Client/Replicated/Editor context) or ModuleScript from the local
    // registry that the applied snapshot did not contain -- e.g. a Client
    // script or module placed in ServerModules/ServerVault. It then runs in
    // Studio Play only; real clients still receive replicated services only.
    crumblt::WorldSnapshot runtime_snap = applied_snapshot;
    std::unordered_set<uint32_t> present;
    present.reserve(runtime_snap.entities.size() * 2 + 8);
    for (const auto& e : runtime_snap.entities) present.insert(e.id);
    for (auto [entity, sc] : registry.view<const crumblt::ecs::Script>().each()) {
        if (!sc.is_active) continue;
        if (sc.module_path.empty() && sc.script_source.empty()) continue;
        if (!sc.is_module) {
            crumblt::ecs::ScriptContext ctx = crumblt::ecs::ScriptContext::Server;
            if (!crumblt::ecs::script_context_from_name(sc.script_context, ctx)) {
                if (!sc.script_context.empty()) continue;
                ctx = crumblt::ecs::ScriptContext::Server;
            }
            if (!crumblt::ecs::script_context_runs_on_client(ctx, true)) continue;
        }
        const uint32_t id = static_cast<uint32_t>(entity);
        if (present.count(id) != 0) continue;
        crumblt::EntitySnapshot es;
        es.id = id;
        if (const auto* n = registry.try_get<crumblt::ecs::Name>(entity)) {
            es.has_name = true;
            es.name = *n;
        }
        es.has_script = true;
        es.script = sc;
        if (const auto* pl = registry.try_get<crumblt::ecs::Placement>(entity)) {
            es.has_parent = pl->has_parent;
            es.parent_id = pl->parent_id;
            if (!pl->service.empty()) es.service = crumblt::ecs::canonical_service_name(pl->service);
        }
        runtime_snap.entities.push_back(std::move(es));
        present.insert(id);
    }
    // Apply room UI before scripts load so top-level GUI lookups (PlayerGui
    // children / WaitForChild) see the authored screens immediately.
    sync_play_gui(session);
    session.client_scripts->sync(runtime_snap);
}

void tick_play_client_scripts(PlaySession& session, double dt_seconds) {
    if (!session.client_scripts) return;
    sync_play_gui(session);
    session.client_scripts->tick(dt_seconds);
}

void stop_play_client_scripts(PlaySession& session) {
    if (session.client_scripts) {
        session.client_scripts->on_disconnect("play stopped");
        session.client_scripts->stop();
        session.client_scripts.reset();
    }
    session.applied_gui_json.clear();
    session.has_applied_gui = false;
    if (session.gui_renderer) {
        session.gui_renderer->release();
        session.gui_renderer.reset();
    }
}

// ---- M5 GUI: StarterGui authoring + Play input plumbing ------------------

namespace {
std::string gui_trim_copy(const std::string& s) {
    size_t a = 0;
    size_t b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}
std::string gui_lower_copy(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}
} // namespace

std::string serialize_starter_gui(const ProjectState& project) {
    return project.starter_gui.to_json();
}

void invalidate_gui_preview(ProjectState& project) {
    project.gui_preview_dirty = true;
    ++project.gui_revision;
}

void reset_starter_gui(ProjectState& project) {
    project.starter_gui.reset(crumblt::gui::GuiClass::StarterGui);
    project.gui_selected_node = 0;
    invalidate_gui_preview(project);
}

bool apply_starter_gui_json(ProjectState& project, const std::string& json, std::string& error) {
    if (json.empty()) {
        reset_starter_gui(project);
        return true;
    }
    crumblt::gui::GuiDocument doc;
    std::string err;
    if (!crumblt::gui::GuiDocument::from_json(json, doc, &err)) {
        error = err.empty() ? "invalid GUI document JSON" : err;
        return false;
    }
    if (doc.root_class() != crumblt::gui::GuiClass::StarterGui) {
        error = "ERR_INVALID_ROOT: GUI document root must be StarterGui";
        return false;
    }
    if (!doc.validate(&err)) {
        error = err.empty() ? "GUI document failed validation" : err;
        return false;
    }
    project.starter_gui = std::move(doc);
    if (project.gui_selected_node != 0 && project.gui_selected_node != project.starter_gui.root() &&
        !project.starter_gui.has(project.gui_selected_node)) {
        project.gui_selected_node = 0;
    }
    invalidate_gui_preview(project);
    return true;
}

crumblt::gui::GuiRuntime& ensure_gui_preview_runtime(ProjectState& project) {
    if (!project.gui_preview_runtime) {
        project.gui_preview_runtime = std::make_shared<crumblt::gui::GuiRuntime>();
        project.gui_preview_dirty = true;
    }
    if (project.gui_preview_dirty) {
        crumblt::gui::GuiDocument pg;
        pg.reset(crumblt::gui::GuiClass::PlayerGui);
        std::string err;
        crumblt::gui::gui_apply_starter_gui(project.starter_gui, pg, false, &err);
        project.gui_preview_runtime->set_document(std::move(pg));
        project.gui_preview_dirty = false;
    }
    return *project.gui_preview_runtime;
}

void sync_play_gui(PlaySession& session) {
    if (!session.client_scripts) return;
    if (session.starter_gui_revision == 0 && session.starter_gui_json.empty()) return;
    if (session.has_applied_gui && session.applied_gui_json == session.starter_gui_json) return;
    std::string err;
    if (!session.client_scripts->apply_room_ui(session.starter_gui_json, &err)) {
        std::cerr << "[Studio] Play GUI update rejected: " << err << "\n";
    }
    // Record the payload attempted so a rejected document is not retried
    // every tick (the previous PlayerGui stays in place).
    session.applied_gui_json = session.starter_gui_json;
    session.has_applied_gui = true;
}

void play_set_gui_view(PlaySession& session, int width, int height) {
    if (width > 0) session.gui_view_w = width;
    if (height > 0) session.gui_view_h = height;
    if (session.client_scripts) {
        session.client_scripts->gui_runtime().set_viewport(
            static_cast<float>(std::max(1, session.gui_view_w)),
            static_cast<float>(std::max(1, session.gui_view_h)), 1.0f);
    }
}

bool play_gui_keyboard_captured(const PlaySession& session) {
    return session.client_scripts && session.client_scripts->gui_runtime().focused() != 0;
}

namespace {
crumblt::gui::GuiVec2 play_gui_virtual_point(PlaySession& session, float x, float y) {
    play_set_gui_view(session, session.gui_view_w, session.gui_view_h);
    const crumblt::gui::GuiVirtualViewport vp = crumblt::gui::compute_virtual_viewport(
        static_cast<float>(std::max(1, session.gui_view_w)),
        static_cast<float>(std::max(1, session.gui_view_h)), 1.0f);
    return crumblt::gui::screen_to_virtual(vp, x, y);
}
} // namespace

bool play_gui_pointer_move(PlaySession& session, float x, float y) {
    if (!session.client_scripts) return false;
    const crumblt::gui::GuiVec2 v = play_gui_virtual_point(session, x, y);
    auto& rt = session.client_scripts->gui_runtime();
    rt.set_pointer(v.x, v.y);
    return rt.hovered() != 0;
}

bool play_gui_pointer_down(PlaySession& session, int button, float x, float y) {
    if (!session.client_scripts) return false;
    const crumblt::gui::GuiVec2 v = play_gui_virtual_point(session, x, y);
    auto& rt = session.client_scripts->gui_runtime();
    rt.pointer_down(button, v.x, v.y);
    return rt.pressed() != 0;
}

void play_gui_pointer_up(PlaySession& session, int button, float x, float y) {
    if (!session.client_scripts) return;
    const crumblt::gui::GuiVec2 v = play_gui_virtual_point(session, x, y);
    session.client_scripts->gui_runtime().pointer_up(button, v.x, v.y);
}

void play_gui_pointer_wheel(PlaySession& session, float x, float y, float delta) {
    if (!session.client_scripts) return;
    const crumblt::gui::GuiVec2 v = play_gui_virtual_point(session, x, y);
    session.client_scripts->gui_runtime().pointer_wheel(v.x, v.y, delta);
}

void play_gui_char(PlaySession& session, const std::string& utf8) {
    if (!session.client_scripts) return;
    session.client_scripts->gui_runtime().key_char(utf8);
}

void play_gui_backspace(PlaySession& session) {
    if (!session.client_scripts) return;
    session.client_scripts->gui_runtime().key_backspace();
}

void play_gui_submit(PlaySession& session) {
    if (!session.client_scripts) return;
    session.client_scripts->gui_runtime().key_submit();
}

void play_gui_escape(PlaySession& session) {
    if (!session.client_scripts) return;
    session.client_scripts->gui_runtime().key_escape();
}

void play_gui_tab_focus(PlaySession& session, bool reverse) {
    if (!session.client_scripts) return;
    session.client_scripts->gui_runtime().focus_next_text_box(reverse);
}

uint32_t gui_resolve_path(const crumblt::gui::GuiDocument& doc, const std::string& path) {
    const uint32_t root = doc.root();
    if (root == 0) return 0;
    std::string p = gui_trim_copy(path);
    if (p.empty() || p == "." || p == "/") return root;
    if (p[0] == '/') p.erase(p.begin());
    std::vector<std::string> tokens;
    std::string cur;
    for (char c : p) {
        if (c == '/' || c == '.') {
            if (!cur.empty()) {
                tokens.push_back(cur);
                cur.clear();
            }
        } else {
            cur += c;
        }
    }
    if (!cur.empty()) tokens.push_back(cur);
    const crumblt::gui::GuiNode* root_node = doc.find(root);
    const std::string root_cls = root_node ? gui_lower_copy(crumblt::gui::gui_class_name(root_node->cls)) : std::string();
    uint32_t cur_id = root;
    for (const std::string& raw_tok : tokens) {
        const std::string tok = gui_trim_copy(raw_tok);
        if (tok.empty()) continue;
        const std::string lower = gui_lower_copy(tok);
        if (cur_id == root && (lower == root_cls || lower == "startergui" || lower == "playergui")) continue;
        if (lower == "game" || lower == "players" || lower == "localplayer" ||
            lower == "starterplayer" || lower == "coregui") {
            continue;
        }
        const crumblt::gui::GuiNode* node = doc.find(cur_id);
        if (!node) return 0;
        if (tok[0] == '#' || std::isdigit(static_cast<unsigned char>(tok[0]))) {
            uint32_t id = 0;
            bool numeric = true;
            bool any_digit = false;
            for (char c : tok) {
                if (c == '#') continue;
                if (!std::isdigit(static_cast<unsigned char>(c))) {
                    numeric = false;
                    break;
                }
                any_digit = true;
                id = id * 10 + static_cast<uint32_t>(c - '0');
            }
            if (numeric && any_digit && id != 0 && doc.has(id)) {
                cur_id = id;
                continue;
            }
        }
        uint32_t next = 0;
        uint32_t ci_match = 0;
        for (uint32_t child : doc.children_of(cur_id)) {
            const std::string name = doc.get_string(child, "Name");
            if (name == tok) {
                next = child;
                break;
            }
            if (ci_match == 0 && gui_lower_copy(name) == lower) ci_match = child;
        }
        if (next == 0) next = ci_match;
        if (next == 0) return 0;
        cur_id = next;
    }
    return cur_id;
}

std::string gui_node_path(const crumblt::gui::GuiDocument& doc, uint32_t id) {
    std::vector<std::string> parts;
    uint32_t cur = id;
    size_t guard = 0;
    while (cur != 0 && guard++ < 256) {
        const crumblt::gui::GuiNode* n = doc.find(cur);
        if (!n) break;
        std::string name = doc.get_string(cur, "Name");
        if (name.empty()) name = crumblt::gui::gui_class_name(n->cls);
        parts.push_back(name);
        if (cur == doc.root()) break;
        cur = n->parent;
    }
    std::string out;
    for (auto it = parts.rbegin(); it != parts.rend(); ++it) {
        if (!out.empty()) out += ".";
        out += *it;
    }
    return out;
}

bool route_play_client_remote_packet(PlaySession& session, const std::string& payload) {
    if (!session.client_scripts) return false;
    if (payload.find("\"remote_") == std::string::npos) return false;
    crumblt::json::Value root;
    std::string err;
    if (!crumblt::json::Value::parse(payload, root, err) || !root.is_object()) return false;
    const std::string type = root["type"].as_string();
    if (type.rfind("remote_", 0) != 0) return false;
    session.client_scripts->on_remote_packet(payload);
    return true;
}

void queue_play_script_reload(PlaySession& session, const crumblt::Registry& registry) {
    {
        std::lock_guard<std::mutex> lock(session.inline_update_mutex);
        session.inline_source_updates.clear();
        auto script_view = registry.view<const crumblt::ecs::Script>();
        for (auto [entity, script] : script_view.each()) {
            if (!script.is_active || script.script_source.empty()) continue;
            session.inline_source_updates[static_cast<uint32_t>(entity)] = script.script_source;
        }
    }
    session.script_reload_requested = true;
}

namespace {
// Ray-traced tier model lookup: returns cached glTF geometry for imported
// model entities so the tracer draws real triangles instead of a box.
const crumblt::assets::ModelData* resolve_studio_rt_model(const std::string& asset_path, void* user) {
    auto* cache = static_cast<AssetCache*>(user);
    if (!cache || asset_path.empty() || !crumblt::assets::is_model_path(asset_path)) return nullptr;
    AssetCache::ModelEntry* entry = cache->get_model(asset_path);
    return (entry && entry->loaded && entry->data.has_geometry) ? &entry->data : nullptr;
}
} // namespace

std::string resolve_script_path_studio(const std::string& raw) {
    namespace fs = std::filesystem;
    std::error_code ec;
    if (fs::exists(raw, ec)) return raw;
    return resolve_relative_file(raw);
}

void render_scene_3d(crumblt::Registry& registry, AssetCache& assets, const Camera& camera,
                     int framebuffer_width, int framebuffer_height,
                     int viewport_x, int viewport_y, int viewport_width, int viewport_height,
                     bool hide_local_avatar, uint32_t local_avatar_id,
                         entt::entity selected_entity,
                         entt::entity hovered_entity,
                         PlaySession* play_session,
                         ProjectState* project) {
    if (framebuffer_width <= 0 || framebuffer_height <= 0) return;
    if (viewport_width <= 0 || viewport_height <= 0) return;

    viewport_x = std::max(0, std::min(viewport_x, framebuffer_width));
    viewport_y = std::max(0, std::min(viewport_y, framebuffer_height));
    viewport_width = std::min(viewport_width, framebuffer_width - viewport_x);
    viewport_height = std::min(viewport_height, framebuffer_height - viewport_y);
    if (viewport_width <= 0 || viewport_height <= 0) return;
    crumblt::studio_render::set_raytrace_model_resolver(&resolve_studio_rt_model, &assets);

    // Render the 3D scene only inside the Viewport window's content rectangle.
    glEnable(GL_SCISSOR_TEST);
    glScissor(viewport_x, viewport_y, viewport_width, viewport_height);
    glViewport(viewport_x, viewport_y, viewport_width, viewport_height);
    { const crumblt::ecs::RoomSettings rs = crumblt::ecs::room_settings_or_default(registry); glClearColor(rs.lighting_sky.x, rs.lighting_sky.y, rs.lighting_sky.z, 1.0f); }
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LEQUAL);

    float aspect = static_cast<float>(viewport_width) / static_cast<float>(viewport_height > 0 ? viewport_height : 1);
    {
        const auto tier = crumblt::studio_render::quality_tier();
        const float tier_f = tier == crumblt::render::QualityTier::RayTraced ? 2.0f
                           : (tier == crumblt::render::QualityTier::Standard ? 1.0f : 0.0f);
        const float view_key[7] = {camera.pos.x, camera.pos.y, camera.pos.z,
                                   camera.target.x, camera.target.y, camera.target.z, tier_f};
        crumblt::render::aa_begin_frame(view_key, 7, viewport_width, viewport_height);
    }
    setup_perspective(60.0f, aspect, 0.1f, 1000.0f);

    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
    gluLookAt(
        camera.pos.x, camera.pos.y, camera.pos.z,
        camera.target.x, camera.target.y, camera.target.z,
        0.0, 1.0, 0.0
    );
    crumblt::ecs::WorldSnapshot snap_now = crumblt::ecs::WorldSnapshot::capture(registry, 0, "");
    crumblt::studio_render::apply_sun_state(&snap_now);
    crumblt::studio_render::apply_post_state(crumblt::studio_render::resolve_post_state(&snap_now));
    crumblt::studio_render::apply_light_state(&snap_now);
    setup_model_lighting(crumblt::ecs::room_settings_or_default(registry), &camera.pos, &camera.target);

    // --- M4 animated avatars: per-frame clock, preview pin, render info ----
    static uint32_t s_avatar_frame_counter = 0;
    static std::chrono::steady_clock::time_point s_avatar_last_frame_time{};
    static std::unordered_map<uint32_t, crumblt::math::Vec3> s_avatar_prev_pos;
    static AvatarPreviewState s_default_avatar_preview;
    const uint32_t avatar_frame_id = ++s_avatar_frame_counter;
    const auto avatar_now = std::chrono::steady_clock::now();
    float avatar_dt = 0.016f;
    if (s_avatar_last_frame_time.time_since_epoch().count() != 0) {
        const double delta = std::chrono::duration<double>(avatar_now - s_avatar_last_frame_time).count();
        if (delta > 1e-4) avatar_dt = static_cast<float>(std::max(0.001, std::min(0.1, delta)));
    }
    s_avatar_last_frame_time = avatar_now;
    AvatarPreviewState* avatar_preview = project ? &project->avatar_preview : &s_default_avatar_preview;
    const bool avatar_edit_mode = !(play_session && play_session->is_playing.load());

    struct StudioAvatarFrameInfo {
        crumblt::ecs::Transform render_tf;
        crumblt::math::Vec3 velocity{};
        bool grounded{true};
    };
    std::unordered_map<uint32_t, StudioAvatarFrameInfo> avatar_frame_info;
    {
        std::unordered_map<uint32_t, crumblt::math::Vec3> next_prev;
        for (auto entity : registry.view<const crumblt::ecs::Transform>()) {
            const uint32_t eid = static_cast<uint32_t>(entity);
            const auto& tf = registry.get<const crumblt::ecs::Transform>(entity);
            StudioAvatarFrameInfo info;
            info.render_tf = tf;
            if (play_session && play_session->is_playing.load()) {
                crumblt::ecs::Transform interp_tf;
                if (play_interp_transform(*play_session, eid, interp_tf, avatar_now)) {
                    info.render_tf = interp_tf;
                }
                if (eid == local_avatar_id) {
                    // Display-only smoothed local position. Snapshot apply can
                    // briefly write the authoritative transform into the
                    // registry between ticks; always draw the local avatar at
                    // the same smoothed position the camera orbits, otherwise
                    // it snaps back and forth at snapshot rate.
                    if (play_session->play_render_pos_init) {
                        info.render_tf.position = play_session->play_render_pos;
                    }
                    info.grounded = play_session->player_body.grounded;
                } else if (const auto* av = registry.try_get<crumblt::ecs::Avatar>(entity)) {
                    info.grounded = av->is_grounded;
                }
            }
            auto prev = s_avatar_prev_pos.find(eid);
            if (prev != s_avatar_prev_pos.end()) {
                const float inv = 1.0f / std::max(avatar_dt, 1e-4f);
                info.velocity = crumblt::math::Vec3(
                    (info.render_tf.position.x - prev->second.x) * inv,
                    (info.render_tf.position.y - prev->second.y) * inv,
                    (info.render_tf.position.z - prev->second.z) * inv);
                // Guard against teleport/seek spikes feeding bogus locomotion.
                const float speed = info.velocity.length();
                if (!std::isfinite(speed) || speed > 40.0f) info.velocity = crumblt::math::Vec3{};
            }
            next_prev[eid] = info.render_tf.position;
            avatar_frame_info.emplace(eid, info);
        }
        s_avatar_prev_pos.swap(next_prev);
    }
    // Studio edit-mode preview clock: advance the pinned clip time.
    if (avatar_edit_mode && avatar_preview->playing) {
        float duration = 0.0f;
        const uint32_t pid = static_cast<uint32_t>(avatar_preview->preview_entity);
        if (auto* rt = crumblt::avatar::shared_renderer().runtime_for(pid)) {
            if (const auto* model = rt->model()) {
                const int idx = rt->resolve_script_clip(avatar_preview->clip);
                if (idx >= 0 && static_cast<size_t>(idx) < model->clips.size()) {
                    duration = model->clips[static_cast<size_t>(idx)].duration;
                }
            }
        }
        const float spd = std::isfinite(avatar_preview->speed) ? avatar_preview->speed : 1.0f;
        float next_time = avatar_preview->time + avatar_dt * spd;
        if (duration > 0.0f) {
            if (avatar_preview->loop) {
                next_time = std::fmod(next_time, duration);
                if (next_time < 0.0f) next_time += duration;
            } else if (next_time >= duration) {
                next_time = duration;
                avatar_preview->playing = false;
            }
        } else if (next_time > 3600.0f) {
            next_time = 0.0f;
        }
        avatar_preview->time = std::max(0.0f, next_time);
    }
    // Workspace "Animated Avatar Preview" toggles the Studio edit preview;
    // Play Mode always renders the animated rig the room ships with.
    const bool use_animated_avatars = avatar_preview->animated_preview || !avatar_edit_mode;
    auto avatar_draw_scale = [](float s) {
        if (!std::isfinite(s) || s <= 0.0f) return 1.0f;
        return std::max(0.01f, std::min(100.0f, s));
    };
    auto make_avatar_draw_input = [&](uint32_t entity_id,
                                      const crumblt::ecs::AvatarAppearance& ap,
                                      const crumblt::ecs::AvatarAnimator* anim,
                                      const crumblt::ecs::Mesh* mesh,
                                      const crumblt::ecs::Transform& rtf,
                                      const crumblt::math::Vec3& velocity,
                                      bool grounded) {
        crumblt::avatar::AvatarDrawInput in;
        in.entity_id = entity_id;
        in.frame_id = avatar_frame_id;
        in.asset_path = ap.model_asset;
        in.expected_hash = ap.model_hash;
        in.position = rtf.position;
        in.rotation = rtf.rotation;
        in.entity_scale = rtf.scale;
        in.appearance_scale = avatar_draw_scale(ap.scale);
        in.has_appearance = true;
        in.has_animator = anim != nullptr;
        if (anim) in.animator = *anim;
        in.tint = ap.tint;
        in.body_color = ap.body_color;
        in.shirt_color = ap.shirt_color;
        in.pants_color = ap.pants_color;
        in.grounded = grounded;
        in.velocity = velocity;
        in.server_tick = play_session ? static_cast<uint64_t>(play_session->server_tick.load()) : 0ull;
        in.dt = avatar_dt;
        in.visible = true;
        in.cast_shadows = mesh ? mesh->cast_shadows : true;
        in.preview = avatar_edit_mode && avatar_preview->preview_entity == static_cast<entt::entity>(entity_id) &&
                     !avatar_preview->clip.empty();
        in.preview_clip = avatar_preview->clip;
        in.preview_time = avatar_preview->time;
        in.preview_speed = avatar_preview->speed;
        in.preview_loop = avatar_preview->loop;
        in.preview_paused = !avatar_preview->playing;
        in.draw_bones = avatar_preview->show_bones &&
                        avatar_preview->bones_entity == static_cast<entt::entity>(entity_id);
        return in;
    };

    // Ray Traced tier: trace the whole captured scene (interpolated in Play
    // Mode, local avatar hidden in first person) in one fragment-shader pass.
    // Falls back to the raster path below if the shader is unavailable.
    bool rt_drawn = false;
    if (crumblt::studio_render::quality_tier() == crumblt::render::QualityTier::RayTraced) {
        if (play_session && play_session->is_playing.load()) {
            const auto render_now = std::chrono::steady_clock::now();
            for (auto& e : snap_now.entities) {
                if (!e.has_transform) continue;
                crumblt::ecs::Transform interp_tf;
                if (play_interp_transform(*play_session, e.id, interp_tf, render_now)) {
                    e.transform = interp_tf;
                }
            }
        }
        rt_drawn = crumblt::studio_render::draw_raytraced_scene(
            snap_now, camera.pos, camera.target,
            viewport_x, viewport_y, viewport_width, viewport_height, aspect,
            local_avatar_id, hide_local_avatar);
    }

    g_last_draw_calls = 0;
    if (!rt_drawn) {
        crumblt::studio_render::draw_sun_disc(camera.pos);
        draw_grid(20.0f, 1.0f);
        g_last_draw_calls++;
    }

    glDisable(GL_TEXTURE_2D);
    auto draw_loaded_model = [&](AssetCache::ModelEntry& entry, const crumblt::ecs::Mesh& mesh) {
        const bool standard = crumblt::studio_render::quality_is_standard();
        if (standard) { glEnable(GL_LIGHTING); glEnable(GL_COLOR_MATERIAL); } else { glDisable(GL_LIGHTING); }
        unsigned int override_texture = 0;
        if (!mesh.material_id.empty() && crumblt::assets::is_texture_path(mesh.material_id)) {
            AssetCache::TextureEntry* tex = assets.get_texture(mesh.material_id);
            if (tex && tex->loaded) {
                if (tex->gl_texture == 0) tex->gl_texture = upload_texture_gl(tex->data);
                override_texture = tex->gl_texture;
            }
        }
        for (const auto& part : entry.data.meshes) {
            const crumblt::assets::ResolvedMaterial resolved =
                crumblt::assets::resolve_material(mesh.material_id, &entry.data, part.material_index);
            const crumblt::assets::MaterialData effective = crumblt::assets::effective_material(resolved);
            crumblt::math::Vec3 base_color = effective.base_color;
            int texture_index = -1;
            if (!resolved.is_builtin_override && !resolved.has_named_override) texture_index = effective.texture_index;
            if (resolved.has_named_override) texture_index = resolved.named.texture_index;
            float alpha_use = effective.alpha;
            if (effective.alpha_mode == "BLEND" || alpha_use < 0.999f) { glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA); }
            if (effective.double_sided) glDisable(GL_CULL_FACE);
            unsigned int texture_id = override_texture;
            if (texture_id == 0 && texture_index >= 0 &&
                static_cast<size_t>(texture_index) < entry.data.textures.size() &&
                static_cast<size_t>(texture_index) < entry.gl_textures.size()) {
                if (entry.gl_textures[static_cast<size_t>(texture_index)] == 0) {
                    entry.gl_textures[static_cast<size_t>(texture_index)] =
                        upload_texture_gl(entry.data.textures[static_cast<size_t>(texture_index)]);
                }
                texture_id = entry.gl_textures[static_cast<size_t>(texture_index)];
            }
            if (texture_id != 0) {
                glEnable(GL_TEXTURE_2D);
                glBindTexture(GL_TEXTURE_2D, texture_id);
            } else {
                glDisable(GL_TEXTURE_2D);
            }
            if (standard) {
                const float tcx = base_color.x * mesh.tint_color.x;
                const float tcy = base_color.y * mesh.tint_color.y;
                const float tcz = base_color.z * mesh.tint_color.z;
                const float rough = std::max(0.03f, std::min(1.0f, effective.roughness));
                const float metal = std::max(0.0f, std::min(1.0f, effective.metallic));
                const float atten = 1.0f - rough * 0.65f;
                const GLfloat sp[4] = {
                    (0.04f * (1.0f - metal) + tcx * metal) * atten,
                    (0.04f * (1.0f - metal) + tcy * metal) * atten,
                    (0.04f * (1.0f - metal) + tcz * metal) * atten, 1.0f};
                glMaterialfv(GL_FRONT_AND_BACK, GL_SPECULAR, sp);
                glMaterialf(GL_FRONT_AND_BACK, GL_SHININESS, 2.0f + 126.0f * (1.0f - rough) * (1.0f - rough));
                const GLfloat em[4] = {effective.emissive.x, effective.emissive.y, effective.emissive.z, 1.0f};
                glMaterialfv(GL_FRONT_AND_BACK, GL_EMISSION, em);
            }
            glColor4f(base_color.x * mesh.tint_color.x,
                      base_color.y * mesh.tint_color.y,
                      base_color.z * mesh.tint_color.z, alpha_use);
            glBegin(GL_TRIANGLES);
            for (uint32_t index : part.indices) {
                if (index >= part.vertices.size()) continue;
                const auto& vertex = part.vertices[index];
                glNormal3f(vertex.normal.x, vertex.normal.y, vertex.normal.z);
                if (texture_id != 0) glTexCoord2f(vertex.u, vertex.v);
                glVertex3f(vertex.position.x, vertex.position.y, vertex.position.z);
            }
            glEnd();
            if (effective.double_sided) glEnable(GL_CULL_FACE);
            if (effective.alpha_mode == "BLEND" || alpha_use < 0.999f) glDisable(GL_BLEND);
            if (texture_id != 0) {
                glBindTexture(GL_TEXTURE_2D, 0);
                glDisable(GL_TEXTURE_2D);
            }
        }
        if (standard) { const GLfloat em0[4] = {0.0f, 0.0f, 0.0f, 1.0f}; glMaterialfv(GL_FRONT_AND_BACK, GL_EMISSION, em0); glDisable(GL_COLOR_MATERIAL); glDisable(GL_LIGHTING); }
    };

    const bool shadow_pass =
        crumblt::studio_render::quality_is_standard() &&
        crumblt::studio_render::shadow_begin_depth_pass(camera.target, camera.pos);
    // Resolve material_id into PBR parameters + base color for primitive entities.
    // Built-in/named overrides replace color and drive metallic/roughness/emissive;
    // otherwise the entity tint_color is used with the primitive's default look.
    auto resolve_prim_pbr = [](const crumblt::ecs::Mesh& m, float cr, float cg, float cb,
                               float& metal, float& rough, float& er, float& eg, float& eb,
                               float& out_r, float& out_g, float& out_b) {
        const auto pres = crumblt::assets::resolve_material(m.material_id, nullptr, -1);
        metal = -1.0f; rough = -1.0f; er = eg = eb = 0.0f;
        out_r = cr; out_g = cg; out_b = cb;
        if (pres.is_builtin_override || pres.has_named_override) {
            const auto eff = crumblt::assets::effective_material(pres);
            metal = eff.metallic; rough = eff.roughness;
            er = eff.emissive.x; eg = eff.emissive.y; eb = eff.emissive.z;
            out_r = eff.base_color.x * m.tint_color.x;
            out_g = eff.base_color.y * m.tint_color.y;
            out_b = eff.base_color.z * m.tint_color.z;
        }
    };
    auto draw_scene_entities = [&](bool depth_only, bool avatars_only = false) {
    auto view = registry.view<crumblt::ecs::Transform>();
    for (auto entity : view) {
        // Light entities have no physical object: never rasterized (in either
        // pass) or shadow-cast. Their editor-only icon is drawn later.
        if (registry.try_get<crumblt::ecs::Light>(entity) != nullptr) continue;
        if (depth_only) {
            const auto* cmesh = registry.try_get<crumblt::ecs::Mesh>(entity);
            const auto* cavatar = registry.try_get<crumblt::ecs::Avatar>(entity);
            const auto* capp = registry.try_get<crumblt::ecs::AvatarAppearance>(entity);
            const auto* cname = registry.try_get<crumblt::ecs::Name>(entity);
            const bool mesh_caster = cmesh && cmesh->is_visible && cmesh->cast_shadows &&
                static_cast<uint32_t>(entity) != 0;
            // Animated avatar entities cast skinned shadows even without a
            // visible legacy capsule mesh (mesh.cast_shadows=false opts out).
            const bool animated_caster = use_animated_avatars && capp &&
                !capp->model_asset.empty() && cavatar != nullptr &&
                (!cmesh || cmesh->cast_shadows) &&
                static_cast<uint32_t>(entity) != 0;
            if ((!mesh_caster && !animated_caster) || (cname && cname->value == "Baseplate")) continue;
            // Depth replay: draw the primitive shape directly (imported-model 
            // replay under the shadow FBO is unreliable); imported models 
            // fall back to their unit cube for shadow purposes.
        }
        // First-person play mode: do not draw the local player's own avatar
        // capsule at the camera eye position, as it would fill/obstruct the view.
        if (hide_local_avatar &&
            static_cast<uint32_t>(entity) == local_avatar_id &&
            registry.try_get<crumblt::ecs::Avatar>(entity) != nullptr) {
            continue;
        }

        auto& tf = registry.get<crumblt::ecs::Transform>(entity);
        auto* avatar = registry.try_get<crumblt::ecs::Avatar>(entity);
        auto* mesh = registry.try_get<crumblt::ecs::Mesh>(entity);
        const auto* appearance = registry.try_get<crumblt::ecs::AvatarAppearance>(entity);
        const auto* animator = registry.try_get<crumblt::ecs::AvatarAnimator>(entity);
        const uint32_t entity_id = static_cast<uint32_t>(entity);
        const bool has_appearance = appearance && !appearance->model_asset.empty();
        const bool is_avatar_entity = avatar != nullptr || entity_id == local_avatar_id ||
            has_appearance ||
            (mesh && crumblt::avatar::is_legacy_avatar_capsule_asset(mesh->mesh_asset));
        if (!avatar && mesh && !mesh->is_visible) {
            continue;
        }
        if (avatars_only && !is_avatar_entity) continue;
        // Play Mode remote interpolation (50 ms behind): script-driven and
        // remote transforms render smoothly between the last two
        // authoritative samples instead of stepping at 20 Hz. Frame info was
        // computed once per render call so shadow/color passes agree.
        crumblt::ecs::Transform render_tf = tf;
        crumblt::math::Vec3 render_velocity(0.0f, 0.0f, 0.0f);
        bool render_grounded = avatar ? avatar->is_grounded : true;
        {
            auto fi = avatar_frame_info.find(entity_id);
            if (fi != avatar_frame_info.end()) {
                render_tf = fi->second.render_tf;
                render_velocity = fi->second.velocity;
                render_grounded = fi->second.grounded;
            }
        }

        glPushMatrix();
        glTranslatef(render_tf.position.x, render_tf.position.y, render_tf.position.z);
        apply_rotation(render_tf.rotation);
        glScalef(render_tf.scale.x, render_tf.scale.y, render_tf.scale.z);
        g_last_draw_calls++;

        // Mirror the client renderer (client_world.cpp): an entity is an avatar
        // if it has the Avatar component, is the local player id, or carries the
        // avatar_capsule mesh -- and always draws the client capsule primitive,
        // never the orange fallback cube. Local teal, remote green (client colors).
        if (depth_only) {
            if (use_animated_avatars && has_appearance && is_avatar_entity &&
                avatar != nullptr && (mesh == nullptr || mesh->cast_shadows) &&
                entity_id != 0) {
                crumblt::avatar::AvatarDrawInput in = make_avatar_draw_input(
                    entity_id, *appearance, animator, mesh, render_tf, render_velocity, render_grounded);
                glPushMatrix();
                // Capsule-center transform -> feet-at-origin rig.
                glTranslatef(0.0f, -crumblt::physics::kCapsuleHalfHeight, 0.0f);
                glScalef(in.appearance_scale, in.appearance_scale, in.appearance_scale);
                const bool drew_shadow = crumblt::avatar::shared_renderer().draw(
                    in, crumblt::avatar::AvatarDrawPass::Shadow);
                glPopMatrix();
                if (drew_shadow) {
                    glPopMatrix();
                    continue;
                }
            }
            // Caster replay: same shape the lit pass draws, depth only.
            if (avatar) {
                draw_capsule(crumblt::physics::kCapsuleRadius, crumblt::physics::kCapsuleHeight, 0.9f, 0.9f, 0.9f);
            } else if (mesh) {
                if (mesh->mesh_asset.find("orb") != std::string::npos) draw_orb(0.5f, 0.9f, 0.9f, 0.9f);
                else if (mesh->mesh_asset.find("pyramid") != std::string::npos) draw_pyramid(1.0f, 0.9f, 0.9f, 0.9f);
                else if (crumblt::assets::is_model_path(mesh->mesh_asset)) {
                    // Imported model: replay geometry if cached (best effort).
                    AssetCache::ModelEntry* imp = assets.get_model(mesh->mesh_asset);
                    if (imp && imp->loaded) { draw_loaded_model(*imp, *mesh); }
                    else draw_cube(1.0f, 0.9f, 0.9f, 0.9f);
                }
                else draw_cube(1.0f, 0.9f, 0.9f, 0.9f);
            } else {
                draw_cube(1.0f, 0.9f, 0.9f, 0.9f);
            }
            glPopMatrix();
            continue;
        }
        const bool is_avatar = is_avatar_entity;
        if (is_avatar) {
            // M4: skinned animated avatar via the shared renderer; capsule
            // remains the fallback for legacy rooms, missing/mismatched
            // assets, unskinned models, cap hits and frame-budget limits.
            bool drew_avatar_model = false;
            if (use_animated_avatars && has_appearance) {
                crumblt::avatar::AvatarDrawInput in = make_avatar_draw_input(
                    entity_id, *appearance, animator, mesh, render_tf, render_velocity, render_grounded);
                glPushMatrix();
                glTranslatef(0.0f, -crumblt::physics::kCapsuleHalfHeight, 0.0f);
                glScalef(in.appearance_scale, in.appearance_scale, in.appearance_scale);
                drew_avatar_model = crumblt::avatar::shared_renderer().draw(
                    in, crumblt::avatar::AvatarDrawPass::Color);
                glPopMatrix();
            }
            if (!drew_avatar_model) {
                if (entity_id == local_avatar_id) {
                    draw_capsule(crumblt::physics::kCapsuleRadius, crumblt::physics::kCapsuleHeight,
                                 0.1f, 0.9f, 0.8f);
                } else {
                    draw_capsule(crumblt::physics::kCapsuleRadius, crumblt::physics::kCapsuleHeight,
                                 0.2f, 0.85f, 0.4f);
                }
            }
        } else if (mesh) {
            AssetCache::ModelEntry* imported = nullptr;
            if (crumblt::assets::is_model_path(mesh->mesh_asset)) {
                imported = assets.get_model(mesh->mesh_asset);
                if (imported && !imported->loaded) imported = nullptr;
            }
            if (imported) {
                draw_loaded_model(*imported, *mesh);
            } else if (!mesh->material_id.empty() && crumblt::assets::is_texture_path(mesh->material_id)) {
                AssetCache::TextureEntry* tex = assets.get_texture(mesh->material_id);
                if (tex && tex->loaded) {
                    if (tex->gl_texture == 0) tex->gl_texture = upload_texture_gl(tex->data);
                    glEnable(GL_TEXTURE_2D);
                    glBindTexture(GL_TEXTURE_2D, tex->gl_texture);
                    draw_textured_cube(1.0f, mesh->tint_color.x, mesh->tint_color.y, mesh->tint_color.z);
                    glBindTexture(GL_TEXTURE_2D, 0);
                    glDisable(GL_TEXTURE_2D);
                } else {
                    draw_cube(1.0f, mesh->tint_color.x, mesh->tint_color.y, mesh->tint_color.z);
                }
            } else {
                float metal, rough, er, eg, eb, pr, pg, pb;
                resolve_prim_pbr(*mesh, mesh->tint_color.x, mesh->tint_color.y, mesh->tint_color.z,
                                 metal, rough, er, eg, eb, pr, pg, pb);
                if (mesh->mesh_asset.find("orb") != std::string::npos) {
                    draw_orb(0.5f, pr, pg, pb, metal, rough, er, eg, eb);
                } else if (mesh->mesh_asset.find("pyramid") != std::string::npos) {
                    draw_pyramid(1.0f, pr, pg, pb, metal, rough, er, eg, eb);
                } else {
                    draw_cube(1.0f, pr, pg, pb, metal, rough, er, eg, eb);
                }
            }
        } else {
            draw_cube(1.0f, 0.85f, 0.55f, 0.25f);
        }

        glPopMatrix();
    }
    };
    if (!rt_drawn) {
        if (shadow_pass) {
            draw_scene_entities(true);
            crumblt::studio_render::shadow_end_depth_pass();
            // Restore camera state clobbered by the depth pass FBO/viewport.
            glViewport(viewport_x, viewport_y, viewport_width, viewport_height);
            crumblt::studio_render::shadow_apply_receiver(camera.pos, camera.target, camera.target);
        }
        const bool lit_ok = crumblt::studio_render::quality_is_standard() &&
            crumblt::studio_render::lit_begin_frame_with(crumblt::studio_render::shadow_depth_texture(), camera.pos, camera.target, aspect, crumblt::ecs::room_settings_or_default(registry), shadow_pass);
        draw_scene_entities(false);
        if (lit_ok) crumblt::studio_render::lit_end_frame();
        if (shadow_pass) crumblt::studio_render::shadow_remove_receiver();
    } else {
        // Ray-traced tier: CPU-skinned avatars render through the raster pass
        // on top of the traced scene (documented M4 limitation: traced
        // geometry does not occlude raster avatars).
        glMatrixMode(GL_MODELVIEW);
        glLoadIdentity();
        gluLookAt(
            camera.pos.x, camera.pos.y, camera.pos.z,
            camera.target.x, camera.target.y, camera.target.z,
            0.0, 1.0, 0.0);
        setup_model_lighting(crumblt::ecs::room_settings_or_default(registry), &camera.pos, &camera.target);
        draw_scene_entities(false, true);
    }
    // M4: dispatch animation events (animation_started/finished/looped) to
    // Studio Play client scripts, then drop renderer state for avatars no
    // longer in the scene.
    if (play_session && play_session->client_scripts) {
        for (auto entity : registry.view<const crumblt::ecs::AvatarAppearance>()) {
            const uint32_t eid = static_cast<uint32_t>(entity);
            const auto& ap = registry.get<const crumblt::ecs::AvatarAppearance>(entity);
            if (ap.model_asset.empty() || !use_animated_avatars) continue;
            auto* rt = crumblt::avatar::shared_renderer().runtime_for(eid);
            if (!rt) continue;
            for (const auto& ev : rt->frame_events()) {
                const std::string ev_name = crumblt::avatar::animation_event_name(ev.kind);
                if (ev_name.empty()) continue;
                play_session->client_scripts->dispatch_event(
                    ev_name, crumblt::avatar::animation_event_payload_json(eid, ev));
            }
        }
    }
    {
        std::unordered_set<uint32_t> live_avatars;
        for (auto entity : registry.view<const crumblt::ecs::AvatarAppearance>()) {
            const auto& ap = registry.get<const crumblt::ecs::AvatarAppearance>(entity);
            if (use_animated_avatars && !ap.model_asset.empty()) {
                live_avatars.insert(static_cast<uint32_t>(entity));
            }
        }
        crumblt::avatar::shared_renderer().prune(live_avatars);
    }
    glDisable(GL_TEXTURE_2D);

    // Selection / hover outlines drawn on top of the scene geometry.
    auto draw_entity_outline = [&](entt::entity entity, float r, float g, float b, float inflate) {
        if (entity == entt::null || !registry.valid(entity)) return;
        if (registry.try_get<crumblt::ecs::Light>(entity) != nullptr) return;
        const auto* tf = registry.try_get<crumblt::ecs::Transform>(entity);
        if (!tf) return;
        if (hide_local_avatar &&
            static_cast<uint32_t>(entity) == local_avatar_id &&
            registry.try_get<crumblt::ecs::Avatar>(entity) != nullptr) {
            return;
        }

        crumblt::math::Vec3 bounds_min, bounds_max;
        entity_local_bounds(registry, entity, assets, bounds_min, bounds_max);
        const crumblt::math::Vec3 center((bounds_min.x + bounds_max.x) * 0.5f,
                                         (bounds_min.y + bounds_max.y) * 0.5f,
                                         (bounds_min.z + bounds_max.z) * 0.5f);
        const crumblt::math::Vec3 half((bounds_max.x - bounds_min.x) * 0.5f * inflate,
                                       (bounds_max.y - bounds_min.y) * 0.5f * inflate,
                                       (bounds_max.z - bounds_min.z) * 0.5f * inflate);

        glPushMatrix();
        glTranslatef(tf->position.x, tf->position.y, tf->position.z);
        apply_rotation(tf->rotation);
        glScalef(tf->scale.x, tf->scale.y, tf->scale.z);
        glColor3f(r, g, b);
        const float corners[8][3] = {
            {center.x - half.x, center.y - half.y, center.z - half.z},
            {center.x + half.x, center.y - half.y, center.z - half.z},
            {center.x + half.x, center.y + half.y, center.z - half.z},
            {center.x - half.x, center.y + half.y, center.z - half.z},
            {center.x - half.x, center.y - half.y, center.z + half.z},
            {center.x + half.x, center.y - half.y, center.z + half.z},
            {center.x + half.x, center.y + half.y, center.z + half.z},
            {center.x - half.x, center.y + half.y, center.z + half.z},
        };
        const int edges[12][2] = {
            {0, 1}, {1, 2}, {2, 3}, {3, 0},
            {4, 5}, {5, 6}, {6, 7}, {7, 4},
            {0, 4}, {1, 5}, {2, 6}, {3, 7},
        };
        g_last_draw_calls++;
        glBegin(GL_LINES);
        for (const auto& edge : edges) {
            glVertex3f(corners[edge[0]][0], corners[edge[0]][1], corners[edge[0]][2]);
            glVertex3f(corners[edge[1]][0], corners[edge[1]][1], corners[edge[1]][2]);
        }
        glEnd();
        glPopMatrix();
    };

    glDisable(GL_DEPTH_TEST);
    glLineWidth(2.0f);
    if (hovered_entity != entt::null && hovered_entity != selected_entity) {
        draw_entity_outline(hovered_entity, 0.85f, 0.92f, 1.0f, 1.06f);
    }
    draw_entity_outline(selected_entity, 1.0f, 0.82f, 0.2f, 1.05f);

    // Editor-only Light gizmos: bulb rings + rays, aim arrow along local -Z,
    // and the emission cone. Never drawn in Play Mode (and never in the client).
    const bool edit_mode = !(play_session && play_session->is_playing.load());
    if (edit_mode) {
        auto vsub = [](const crumblt::math::Vec3& a, const crumblt::math::Vec3& b) { return crumblt::math::Vec3{a.x - b.x, a.y - b.y, a.z - b.z}; };
        auto vadd = [](const crumblt::math::Vec3& a, const crumblt::math::Vec3& b) { return crumblt::math::Vec3{a.x + b.x, a.y + b.y, a.z + b.z}; };
        auto vmul = [](const crumblt::math::Vec3& a, float s) { return crumblt::math::Vec3{a.x * s, a.y * s, a.z * s}; };
        auto vcross = [](const crumblt::math::Vec3& a, const crumblt::math::Vec3& b) {
            return crumblt::math::Vec3{a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
        };
        auto vnorm = [](const crumblt::math::Vec3& a) {
            const float l = std::sqrt(a.x * a.x + a.y * a.y + a.z * a.z);
            return l > 1e-6f ? crumblt::math::Vec3{a.x / l, a.y / l, a.z / l} : crumblt::math::Vec3{0, 0, 1};
        };
        const crumblt::math::Vec3 fwd = vnorm(vsub(camera.target, camera.pos));
        const crumblt::math::Vec3 right = vnorm(vcross(fwd, crumblt::math::Vec3{0, 1, 0}));
        const crumblt::math::Vec3 up = vnorm(vcross(right, fwd));
        glDisable(GL_LIGHTING);
        glDisable(GL_TEXTURE_2D);
        glLineWidth(2.0f);
        for (auto entity : registry.view<const crumblt::ecs::Light, const crumblt::ecs::Transform>()) {
            const auto& lt = registry.get<const crumblt::ecs::Light>(entity);
            const auto& tf = registry.get<const crumblt::ecs::Transform>(entity);
            const crumblt::math::Vec3 p0 = tf.position;
            const crumblt::math::Vec3 dir = vnorm(rotate_by_quat(tf.rotation, crumblt::math::Vec3{0.0f, 0.0f, -1.0f}));
            const float cr = lt.color.x * lt.intensity, cg = lt.color.y * lt.intensity, cb = lt.color.z * lt.intensity;
            const float k = std::max(0.25f, std::min(1.0f, std::max(cr, std::max(cg, cb)) * 0.65f + 0.25f));
            if (lt.enabled) glColor3f(std::min(1.0f, lt.color.x * 0.6f + 0.45f), std::min(1.0f, lt.color.y * 0.55f + 0.35f), std::min(1.0f, lt.color.z * 0.4f + 0.1f));
            else glColor3f(0.45f * k, 0.45f * k, 0.45f * k);
            auto ring = [&](const crumblt::math::Vec3& c, float radius, int segs) {
                glBegin(GL_LINE_LOOP);
                for (int i = 0; i < segs; ++i) {
                    const float a = 6.2831853f * static_cast<float>(i) / static_cast<float>(segs);
                    const crumblt::math::Vec3 q = vadd(c, vadd(vmul(right, std::cos(a) * radius), vmul(up, std::sin(a) * radius)));
                    glVertex3f(q.x, q.y, q.z);
                }
                glEnd();
            };
            // Bulb (camera-facing double ring) + 8 radial rays.
            ring(p0, 0.26f, 20);
            ring(p0, 0.14f, 16);
            glBegin(GL_LINES);
            for (int i = 0; i < 8; ++i) {
                const float a = 6.2831853f * static_cast<float>(i) / 8.0f;
                const crumblt::math::Vec3 rd = vadd(vmul(right, std::cos(a)), vmul(up, std::sin(a)));
                const crumblt::math::Vec3 a0 = vadd(p0, vmul(rd, 0.36f));
                const crumblt::math::Vec3 a1 = vadd(p0, vmul(rd, 0.56f));
                glVertex3f(a0.x, a0.y, a0.z);
                glVertex3f(a1.x, a1.y, a1.z);
            }
            // Aim arrow along local -Z.
            const crumblt::math::Vec3 tip = vadd(p0, vmul(dir, 1.7f));
            const crumblt::math::Vec3 base = vadd(p0, vmul(dir, 1.25f));
            glVertex3f(p0.x, p0.y, p0.z); glVertex3f(tip.x, tip.y, tip.z);
            const crumblt::math::Vec3 ah1 = vnorm(vadd(vmul(dir, -0.8f), vmul(right, 0.6f)));
            const crumblt::math::Vec3 ah2 = vnorm(vadd(vmul(dir, -0.8f), vmul(right, -0.6f)));
            const crumblt::math::Vec3 e1 = vadd(base, vmul(ah1, 0.4f));
            const crumblt::math::Vec3 e2 = vadd(base, vmul(ah2, 0.4f));
            glVertex3f(tip.x, tip.y, tip.z); glVertex3f(e1.x, e1.y, e1.z);
            glVertex3f(tip.x, tip.y, tip.z); glVertex3f(e2.x, e2.y, e2.z);
            glEnd();
            // Emission cone (skip near-omni): tip ring + 4 silhouette lines.
            if (lt.cone_angle < 179.0f && lt.cone_angle > 1.0f) {
                const float half = lt.cone_angle * 0.5f * 0.0174532925f;
                const float d = 1.9f;
                float rad = std::tan(half) * d;
                rad = std::min(rad, 9.0f);
                const crumblt::math::Vec3 c = vadd(p0, vmul(dir, d));
                const crumblt::math::Vec3 ax = vnorm(vcross(dir, crumblt::math::Vec3{0, 1, 0}));
                const crumblt::math::Vec3 ay = vnorm(vcross(ax, dir));
                auto qpt = [&](float a) { return vadd(c, vadd(vmul(ax, std::cos(a) * rad), vmul(ay, std::sin(a) * rad))); };
                glBegin(GL_LINE_LOOP);
                for (int i = 0; i < 24; ++i) {
                    const crumblt::math::Vec3 q = qpt(6.2831853f * static_cast<float>(i) / 24.0f);
                    glVertex3f(q.x, q.y, q.z);
                }
                glEnd();
                glBegin(GL_LINES);
                for (int i = 0; i < 4; ++i) {
                    const crumblt::math::Vec3 q = qpt(1.5707963f * static_cast<float>(i));
                    glVertex3f(p0.x, p0.y, p0.z);
                    glVertex3f(q.x, q.y, q.z);
                }
                glEnd();
            }
            g_last_draw_calls++;
        }
        glColor3f(1.0f, 1.0f, 1.0f);
        glLineWidth(1.0f);
    }
    // M6: world-space GUIs (BillboardGui/SurfaceGui) are painted into offscreen
    // canvases and mapped onto adornee billboards/faces before post-process.
    {
        const crumblt::gui::GuiDocument* world_doc = nullptr;
        if (play_session && play_session->is_playing && play_session->client_scripts) {
            world_doc = &play_session->client_scripts->gui_runtime().document();
        } else if (project) {
            world_doc = &project->starter_gui;
        }
        bool has_world = false;
        if (world_doc) {
            for (uint32_t cid : world_doc->children_of(world_doc->root())) {
                const auto* wn = world_doc->find(cid);
                if (wn && crumblt::gui::gui_class_is_world(wn->cls)) {
                    has_world = true;
                    break;
                }
            }
        }
        if (has_world) {
            std::vector<crumblt::gui::GuiWorldEntity> wentities;
            wentities.reserve(snap_now.entities.size());
            for (const auto& e : snap_now.entities) {
                if (!e.has_transform && !e.has_collider && !e.has_avatar) continue;
                crumblt::gui::GuiWorldEntity we;
                we.id = e.id;
                if (e.has_name) we.name = e.name.value;
                const crumblt::ecs::Transform& tf = e.transform;
                we.pos[0] = tf.position.x;
                we.pos[1] = tf.position.y;
                we.pos[2] = tf.position.z;
                we.rot[0] = tf.rotation.w;
                we.rot[1] = tf.rotation.x;
                we.rot[2] = tf.rotation.y;
                we.rot[3] = tf.rotation.z;
                const float sx = std::fabs(tf.scale.x), sy = std::fabs(tf.scale.y), sz = std::fabs(tf.scale.z);
                if (e.has_avatar) {
                    we.is_avatar = true;
                    we.avatar_height = 2.0f * sy;
                    we.size[0] = 0.8f * sx;
                    we.size[1] = we.avatar_height;
                    we.size[2] = 0.8f * sz;
                } else if (e.has_collider) {
                    we.size[0] = e.collider.half_extents.x * 2.0f * sx;
                    we.size[1] = e.collider.half_extents.y * 2.0f * sy;
                    we.size[2] = e.collider.half_extents.z * 2.0f * sz;
                } else {
                    we.size[0] = sx;
                    we.size[1] = sy;
                    we.size[2] = sz;
                }
                wentities.push_back(std::move(we));
            }
            const crumblt::math::Vec3 fd = camera.target - camera.pos;
            const float fl = fd.length();
            const crumblt::math::Vec3 fwd = fl > 1e-6f ? fd * (1.0f / fl)
                                                       : crumblt::math::Vec3{0.0f, 0.0f, -1.0f};
            crumblt::math::Vec3 rgt{-fwd.z, 0.0f, fwd.x};
            const float rl = rgt.length();
            rgt = rl > 1e-6f ? rgt * (1.0f / rl) : crumblt::math::Vec3{1.0f, 0.0f, 0.0f};
            const crumblt::math::Vec3 upv{rgt.y * fwd.z - rgt.z * fwd.y, rgt.z * fwd.x - rgt.x * fwd.z,
                                          rgt.x * fwd.y - rgt.y * fwd.x};
            crumblt::gui::GuiWorldCamera gc;
            gc.pos[0] = camera.pos.x; gc.pos[1] = camera.pos.y; gc.pos[2] = camera.pos.z;
            gc.forward[0] = fwd.x; gc.forward[1] = fwd.y; gc.forward[2] = fwd.z;
            gc.up[0] = upv.x; gc.up[1] = upv.y; gc.up[2] = upv.z;
            gc.right[0] = rgt.x; gc.right[1] = rgt.y; gc.right[2] = rgt.z;
            gc.fov_y_deg = 60.0f;
            gc.near_z = 0.1f;
            gc.far_z = 1000.0f;
            static crumblt::gui::GuiRenderer world_renderer;
            static bool world_renderer_init = false;
            if (!world_renderer_init) {
                std::error_code wrec;
                if (fs::is_directory("assets", wrec)) world_renderer.set_asset_root("assets");
                world_renderer_init = true;
            }
            g_last_draw_calls += static_cast<int>(
                world_renderer.draw_world(*world_doc, wentities, gc, viewport_width, viewport_height));
        }
    }
    glEnable(GL_DEPTH_TEST);
    crumblt::studio_render::draw_post_process(viewport_x, viewport_y, viewport_width, viewport_height, aspect);

    // M5: 2D ScreenGui pass, drawn above the 3D world + post-process and
    // below host overlays. Play Mode renders the client PlayerGui built from
    // the room StarterGui; edit mode previews ProjectState::starter_gui.
    if (viewport_width > 0 && viewport_height > 0 && framebuffer_width > 0 && framebuffer_height > 0) {
        const int gui_top = framebuffer_height - (viewport_y + viewport_height);
        if (play_session && play_session->is_playing && play_session->client_scripts) {
            play_set_gui_view(*play_session, viewport_width, viewport_height);
            if (!play_session->gui_renderer) {
                play_session->gui_renderer = std::make_unique<crumblt::gui::GuiRenderer>();
                std::error_code ec;
                if (fs::is_directory("assets", ec)) play_session->gui_renderer->set_asset_root("assets");
            }
            g_last_draw_calls += static_cast<int>(play_session->gui_renderer->draw_runtime_in_rect(
                play_session->client_scripts->gui_runtime(), viewport_width, viewport_height,
                viewport_x, gui_top, framebuffer_width, framebuffer_height));
        } else if (project) {
            crumblt::gui::GuiRuntime& preview = ensure_gui_preview_runtime(*project);
            preview.set_viewport(static_cast<float>(viewport_width), static_cast<float>(viewport_height), 1.0f);
            static crumblt::gui::GuiRenderer preview_renderer;
            static bool preview_renderer_init = false;
            if (!preview_renderer_init) {
                std::error_code ec;
                if (fs::is_directory("assets", ec)) preview_renderer.set_asset_root("assets");
                preview_renderer_init = true;
            }
            g_last_draw_calls += static_cast<int>(preview_renderer.draw_runtime_in_rect(
                preview, viewport_width, viewport_height,
                viewport_x, gui_top, framebuffer_width, framebuffer_height));

            // Editor overlay: selected element's bounds + anchor/pivot cross.
            // Drawn in a top-left pixel ortho so it lines up with the GUI pass.
            if (project->gui_show_guides) {
                glDisable(GL_DEPTH_TEST);
                glDisable(GL_TEXTURE_2D);
                glDisable(GL_SCISSOR_TEST);
                glMatrixMode(GL_PROJECTION);
                glPushMatrix();
                glLoadIdentity();
                glOrtho(0.0, static_cast<double>(framebuffer_width),
                        static_cast<double>(framebuffer_height), 0.0, -1.0, 1.0);
                glMatrixMode(GL_MODELVIEW);
                glPushMatrix();
                glLoadIdentity();
                glLineWidth(1.0f);
                auto rect_lines = [](float x0, float y0, float x1, float y1) {
                    glBegin(GL_LINES);
                    glVertex2f(x0, y0); glVertex2f(x1, y0);
                    glVertex2f(x1, y0); glVertex2f(x1, y1);
                    glVertex2f(x1, y1); glVertex2f(x0, y1);
                    glVertex2f(x0, y1); glVertex2f(x0, y0);
                    glEnd();
                };
                // Selected element outline + anchor cross.
                if (project->gui_selected_node != 0 &&
                    project->starter_gui.has(project->gui_selected_node)) {
                    const std::string sel_path =
                        gui_node_path(project->starter_gui, project->gui_selected_node);
                    const uint32_t sel_preview = gui_resolve_path(preview.document(), sel_path);
                    const crumblt::gui::GuiLayoutEntry* sel_entry =
                        sel_preview ? preview.layout().find(sel_preview) : nullptr;
                    if (sel_entry && sel_entry->rect.w > 0.0f && sel_entry->rect.h > 0.0f) {
                        const crumblt::gui::GuiVirtualViewport vv = crumblt::gui::compute_virtual_viewport(
                            static_cast<float>(viewport_width), static_cast<float>(viewport_height), 1.0f);
                        const float ox = static_cast<float>(viewport_x) + vv.offset_x;
                        const float oy = static_cast<float>(viewport_y) + vv.offset_y;
                        const float x0 = ox + sel_entry->rect.x * vv.scale;
                        const float y0 = oy + sel_entry->rect.y * vv.scale;
                        const float x1 = x0 + sel_entry->rect.w * vv.scale;
                        const float y1 = y0 + sel_entry->rect.h * vv.scale;
                        glColor4f(1.0f, 0.82f, 0.25f, 0.95f);
                        rect_lines(x0, y0, x1, y1);
                        const float cx = (x0 + x1) * 0.5f;
                        const float cy = (y0 + y1) * 0.5f;
                        glBegin(GL_LINES);
                        glVertex2f(cx - 8.0f, cy); glVertex2f(cx + 8.0f, cy);
                        glVertex2f(cx, cy - 8.0f); glVertex2f(cx, cy + 8.0f);
                        glEnd();
                    }
                }
                glMatrixMode(GL_PROJECTION);
                glPopMatrix();
                glMatrixMode(GL_MODELVIEW);
                glPopMatrix();
            }
        }
    }

    glDisable(GL_SCISSOR_TEST);
    glViewport(0, 0, framebuffer_width, framebuffer_height);
}

void run_server_simulation(std::atomic<bool>& should_run, ENetHost* srv, uint32_t avatar_id,
                           crumblt::WorldSnapshot initial_state, PlaySession& session) {
    if (!srv) return;

    crumblt::Registry srv_reg;
    initial_state.apply_to(srv_reg);
    uint64_t tick = 0;
    entt::entity server_avatar = entt::null;
    std::unordered_map<uint32_t, entt::entity> id_to_entity;
    struct EmbeddedPlayerSim {
        crumblt::physics::PlayerBody body;
        float target_x{0.0f};
        float target_z{0.0f};
        bool has_target{false};
        bool jump_pending{false};
        // Phase 2b delta mode (mirrors standalone server): summed queued
        // move_deltas + newest queued seq, acked on Avatar after stepping.
        crumblt::math::Vec3 pending_move_delta{0.0f, 0.0f, 0.0f};
        uint64_t pending_move_seq{0};
    };
    std::unordered_map<uint32_t, EmbeddedPlayerSim> player_sim;
    // Native Jolt world: static colliders, unanchored (BoxCollider Static off)
    // dynamic parts, and player capsules all share one persistent world.
    crumblt::physics::PhysicsWorld physics_world;
    // M7 datastore for Play Mode: in-memory (Studio Play sessions never write
    // persistent room data; standalone servers persist next to the room file).
    crumblt::datastore::DataStore play_datastore;
    uint32_t next_ugc_id = 500;
    std::vector<uint32_t> online_user_ids;
    // Map every room entity id (including script entities that carry no
    // Transform, e.g. ReplicatedStorage/ServerScriptStorage scripts) so
    // materialization reuses them instead of creating duplicate entities.
    auto index_entities = [&](auto&& view) {
        for (auto entity : view) {
            const uint32_t id = static_cast<uint32_t>(entity);
            id_to_entity[id] = entity;
            if (id >= next_ugc_id) next_ugc_id = id + 1;
        }
    };
    index_entities(srv_reg.view<const crumblt::ecs::Transform>());
    index_entities(srv_reg.view<const crumblt::ecs::Name>());
    index_entities(srv_reg.view<const crumblt::ecs::Placement>());
    index_entities(srv_reg.view<const crumblt::ecs::Script>());

    struct PlayScriptRuntime {
        std::string source_path;
        std::string resolved_path;
        std::string inline_source;
        std::string module_name;
        std::string script_id;
        bool inline_script{false};
        bool persist_across_reload{false};
        uint32_t entity_id{0};
        uint64_t fuel_limit{50000};
        uint64_t generation{0};
        uint32_t tick_interval{1};
        std::string runtime{"wasm"};
        std::string context{"Server"};
        std::string service{"ServerScriptStorage"};
        std::unique_ptr<crumblt::wasm::WasmSandbox> sandbox;
        std::unique_ptr<crumblt::luau::LuauSandbox> luau_sandbox;
        std::filesystem::file_time_type mtime{};
        bool loaded{false};
        std::vector<uint8_t> state_blob;
        // Effective (context-filtered) capabilities + clamped limits.
        std::shared_ptr<std::unordered_set<std::string>> caps;
        bool legacy_full_object_trust{false};
        crumblt::capabilities::ScriptLimits limits{};
    };
    std::vector<PlayScriptRuntime> scripts;
    scripts.reserve(session.script_specs.size());
    // Scripting API v2 (slices 2/3): embedded Play server bridge. Server-side
    // events relay to the Studio Play client over the reliable channel 0.
    crumblt::luau::ScriptBridge script_bridge;
    script_bridge.network_fire = [&](const std::string& event_name, const crumblt::luau::ScriptValue& payload) {
        crumblt::json::Value packet_json = crumblt::json::Value::make_object();
        packet_json["type"] = crumblt::json::Value::make_string("script_event");
        packet_json["name"] = crumblt::json::Value::make_string(event_name);
        const std::string payload_text = crumblt::luau::script_value_to_json(payload);
        crumblt::json::Value payload_value;
        std::string payload_error;
        if (crumblt::json::Value::parse(payload_text, payload_value, payload_error)) {
            packet_json["payload"] = payload_value;
        } else {
            packet_json["payload"] = crumblt::json::Value::make_object();
        }
        const std::string out = packet_json.dump();
        if (out.size() > 65536) return;
        ENetPacket* packet = enet_packet_create(out.data(), out.size() + 1, ENET_PACKET_FLAG_RELIABLE);
        enet_host_broadcast(srv, 0, packet);
        enet_host_flush(srv);
    };
    for (const auto& spec : session.script_specs) {
        PlayScriptRuntime rt;
        rt.source_path = spec.source_path;
        rt.resolved_path = spec.resolved_path;
        rt.inline_source = spec.inline_source;
        rt.module_name = spec.module_name.empty() ? "StudioPlayScript" : spec.module_name;
        rt.script_id = spec.script_id();
        rt.inline_script = spec.inline_script;
        rt.persist_across_reload = spec.persist_across_reload;
        rt.entity_id = spec.entity_id;
        rt.fuel_limit = spec.fuel_limit;
        rt.runtime = spec.runtime.empty() ? "wasm" : spec.runtime;
        rt.context = spec.context;
        rt.tick_interval = std::max<uint32_t>(1u, spec.tick_interval);
        rt.caps = std::make_shared<std::unordered_set<std::string>>(
            studio_effective_capabilities(session.manifest_info, rt.script_id, rt.context, false));
        rt.legacy_full_object_trust = studio_legacy_full_object_trust(session.manifest_info, rt.script_id);
        rt.limits = session.script_limits;
        scripts.push_back(std::move(rt));
    }
    // Slice 3.5 mirror of server slice 3: every Play Mode runtime is
    // materialized as a ServerScriptStorage entity in the embedded server
    // registry (Script + Name ServerScript_N + Placement). Room-loaded
    // script entities reuse their existing id; anything else gets a fresh
    // 900000+ id. No Transform, so capture() places it structurally and the
    // per-recipient filter below keeps it off the wire exactly like the real server.
    {
        uint32_t next_sss_id = 900000;
        for (size_t si = 0; si < scripts.size(); ++si) {
            auto& rt = scripts[si];
            uint32_t sid = rt.entity_id != 0 ? rt.entity_id : next_sss_id++;
            if (rt.entity_id == 0) rt.entity_id = sid;
            const std::string sname = "ServerScript_" + std::to_string(si);
            entt::entity se = entt::null;
            auto existing = id_to_entity.find(sid);
            entt::entity candidate = entt::null;
            if (existing != id_to_entity.end() && srv_reg.valid(existing->second)) {
                candidate = existing->second;
            } else if (srv_reg.valid(static_cast<entt::entity>(sid))) {
                // Valid room entity not yet indexed: reuse it as well.
                candidate = static_cast<entt::entity>(sid);
            }
            if (candidate != entt::null) {
                se = candidate;
                id_to_entity[sid] = se;
                // Room-loaded script entity: keep its existing Script
                // (source/context/module) and Placement so replicated
                // Workspace/ReplicatedStorage scripts keep replicating.
                if (!srv_reg.all_of<crumblt::ecs::Script>(se)) {
                    crumblt::ecs::Script sc;
                    sc.module_path = rt.inline_script ? std::string{} : rt.resolved_path;
                    sc.runtime = rt.runtime;
                    sc.is_active = true;
                    srv_reg.emplace<crumblt::ecs::Script>(se, sc);
                }
            } else {
                while (id_to_entity.count(sid) != 0) { sid = next_sss_id++; rt.entity_id = sid; }
                se = srv_reg.create(static_cast<entt::entity>(sid));
                id_to_entity[sid] = se;
                crumblt::ecs::Script sc;
                sc.module_path = rt.inline_script ? std::string{} : rt.resolved_path;
                sc.runtime = rt.runtime;
                sc.is_active = true;
                srv_reg.emplace_or_replace<crumblt::ecs::Script>(se, sc);
                srv_reg.emplace_or_replace<crumblt::ecs::Name>(se, sname);
                crumblt::ecs::Placement pl;
                pl.service = "ServerScriptStorage";
                pl.has_parent = false;
                srv_reg.emplace_or_replace<crumblt::ecs::Placement>(se, pl);
            }
            if (const auto* pl = srv_reg.try_get<crumblt::ecs::Placement>(se)) {
                rt.service = crumblt::ecs::canonical_service_name(pl->service);
            }
        }
        if (!scripts.empty()) {
            std::cout << "[Studio] Play Mode: materialized " << scripts.size()
                      << " script entit(y/ies) under ServerModules (ServerScriptStorage, amendment slice 3 mirror)\n";
        }
    }

    session.script_loaded_count = 0;
    const std::string play_manifest_path = resolve_relative_file("scripts/script_manifest.json");

    auto script_label = [](const PlayScriptRuntime& rt) {
        return rt.inline_script ? std::string("inline source") : rt.resolved_path;
    };

    // Drop stale owned props from a previous run for non-persistent scripts
    // before any init runs.
    for (const auto& rt : scripts) {
        if (rt.persist_across_reload || rt.script_id.empty()) continue;
        size_t removed = crumblt::wasm::WasmSandbox::despawn_owned(srv_reg, id_to_entity, rt.script_id);
        if (removed > 0) {
            std::cout << "[Studio] Play Mode: removed " << removed
                      << " stale owned entities for " << rt.script_id
                      << " (persist_across_reload=false)\n";
        }
    }

    auto handle_play_runtime_failure = [&](PlayScriptRuntime& rt, const char* phase) {
        if (rt.persist_across_reload || (!rt.sandbox && !rt.luau_sandbox)) return;
        size_t removed = crumblt::wasm::WasmSandbox::despawn_owned(srv_reg, id_to_entity, rt.script_id);
        std::cerr << "[Studio] Play Mode script failed during " << phase << " ("
                  << script_label(rt) << "); despawned " << removed
                  << " owned entities (persist_across_reload=false)\n";
    };

    // Relay Luau output to the console queue (drained on the UI thread).
    auto relay_luau_output = [&](PlayScriptRuntime& rt, crumblt::luau::LuauSandbox& sb) {
        std::vector<crumblt::luau::LuauSandbox::OutputLine> lines;
        sb.drain_output(lines);
        if (lines.empty()) return;
        std::lock_guard<std::mutex> lock(session.luau_output_mutex);
        for (auto& line : lines) session.luau_output_queue.emplace_back(rt.module_name, std::move(line));
    };

    // M2 remotes (Studio Play loopback): server-side runtime shared by the
    // embedded server's scripts. The single Play peer maps to avatar_id.
    ENetPeer* authorized_peer = nullptr;
    crumblt::remotes::RemoteRuntime srv_remotes(crumblt::remotes::RemoteSide::Server);
    srv_remotes.set_max_payload_bytes(static_cast<size_t>(session.script_limits.max_payload_bytes));
    srv_remotes.set_remote_resolver([&](const std::string& name, crumblt::remotes::RemoteKind kind, uint32_t& out_id) {
        return crumblt::remotes::find_remote_entity_in_registry(srv_reg, &id_to_entity, name, kind, out_id);
    });
    srv_remotes.set_send_to_client([&](uint32_t peer_id, const std::string& json, bool reliable) {
        if (!authorized_peer || peer_id != avatar_id) return;
        ENetPacket* pkt = enet_packet_create(json.data(), json.size() + 1,
            reliable ? ENET_PACKET_FLAG_RELIABLE : ENET_PACKET_FLAG_UNSEQUENCED);
        enet_peer_send(authorized_peer, reliable ? 0 : 1, pkt);
        enet_host_flush(srv);
    });
    srv_remotes.set_peer_provider([&]() {
        std::vector<uint32_t> ids;
        if (authorized_peer) ids.push_back(avatar_id);
        return ids;
    });
    srv_remotes.set_peer_position([&](uint32_t peer_id, crumblt::math::Vec3& out) -> bool {
        auto it = id_to_entity.find(peer_id);
        if (it == id_to_entity.end() || !srv_reg.valid(it->second)) return false;
        const auto* tf = srv_reg.try_get<crumblt::ecs::Transform>(it->second);
        if (!tf) return false;
        out = tf->position;
        return true;
    });
    {
        crumblt::remotes::RemoteHooks rh;
        auto prepare_ctx = [&](PlayScriptRuntime& rt) {
            const uint64_t t = session.server_tick.load();
            if (rt.luau_sandbox) {
                rt.luau_sandbox->host_ctx.current_tick = t;
                rt.luau_sandbox->host_ctx.clock_seconds = static_cast<double>(t) / 20.0;
                rt.luau_sandbox->host_ctx.physics_world = &physics_world;
                rt.luau_sandbox->host_ctx.datastore = &play_datastore;
            } else if (rt.sandbox) {
                rt.sandbox->host_ctx.current_tick = t;
                rt.sandbox->host_ctx.clock_seconds = static_cast<double>(t) / 20.0;
                rt.sandbox->host_ctx.physics_world = &physics_world;
                rt.sandbox->host_ctx.datastore = &play_datastore;
            }
        };
        rh.on_event = [&](const std::string& name, const std::string& payload_json, uint32_t caller_id) {
            for (auto& rt : scripts) {
                if (!rt.loaded) continue;
                prepare_ctx(rt);
                if (rt.luau_sandbox) {
                    (void)rt.luau_sandbox->dispatch_remote_event(name, payload_json, caller_id, true);
                    relay_luau_output(rt, *rt.luau_sandbox);
                } else if (rt.sandbox) {
                    (void)rt.sandbox->dispatch_remote_event(name, payload_json, caller_id, true);
                }
            }
        };
        rh.on_invoke = [&](const std::string& name, const std::string& payload_json, uint32_t caller_id,
                           std::string& result_json, std::string& error) -> bool {
            std::string last_no_handler = "ERR_NO_HANDLER no remote invoke handler";
            for (auto& rt : scripts) {
                if (!rt.loaded) continue;
                prepare_ctx(rt);
                std::string res, err;
                bool handled = false;
                if (rt.luau_sandbox) {
                    handled = rt.luau_sandbox->dispatch_remote_invoke(name, payload_json, caller_id, true, res, err);
                    relay_luau_output(rt, *rt.luau_sandbox);
                } else if (rt.sandbox) {
                    handled = rt.sandbox->dispatch_remote_invoke(name, payload_json, caller_id, true, res, err);
                }
                if (handled) {
                    result_json = res.empty() ? std::string("null") : res;
                    return true;
                }
                if (!err.empty() && err.rfind("ERR_NO_HANDLER", 0) != 0) {
                    error = err;
                    return false;
                }
                if (!err.empty()) last_no_handler = err;
            }
            error = last_no_handler;
            return false;
        };
        rh.on_result = [&](uint32_t cid, bool ok, const std::string& result_json, const std::string& error) {
            for (auto& rt : scripts) {
                if (!rt.loaded) continue;
                prepare_ctx(rt);
                if (rt.luau_sandbox) {
                    if (rt.luau_sandbox->pending_remote_invokes.count(cid) == 0) continue;
                    rt.luau_sandbox->resolve_remote_invoke(cid, ok, result_json, error);
                    relay_luau_output(rt, *rt.luau_sandbox);
                } else if (rt.sandbox) {
                    rt.sandbox->resolve_remote_invoke(cid, ok, result_json, error);
                }
            }
        };
        rh.on_error = [&](uint32_t cid, const std::string& error) {
            std::lock_guard<std::mutex> lock(session.luau_output_mutex);
            session.luau_output_queue.emplace_back("Remote",
                crumblt::luau::LuauSandbox::OutputLine{1,
                    "remote error (cid=" + std::to_string(cid) + "): " + error});
        };
        srv_remotes.set_hooks(std::move(rh));
    }

    auto load_script_runtime = [&](PlayScriptRuntime& rt, bool initial_load) -> bool {
        if (rt.inline_script ? rt.inline_source.empty() : rt.resolved_path.empty()) {
            return false;
        }
        if (!rt.inline_script) {
            std::error_code ec;
            auto mt = std::filesystem::last_write_time(rt.resolved_path, ec);
            if (!ec) rt.mtime = mt;
        }
        if (rt.persist_across_reload && rt.sandbox) {
            std::vector<uint8_t> blob;
            if (rt.sandbox->capture_state_blob(blob)) rt.state_blob = std::move(blob);
        }
        if (rt.persist_across_reload && rt.luau_sandbox) {
            std::vector<uint8_t> blob;
            if (rt.luau_sandbox->capture_state_blob(blob)) rt.state_blob = std::move(blob);
        }
        // Default reload: despawn the old instance's spawned entities
        // BEFORE the new instance's init runs so props are not duplicated.
        if ((rt.sandbox || rt.luau_sandbox) && !rt.persist_across_reload) {
            size_t removed = crumblt::wasm::WasmSandbox::despawn_owned(srv_reg, id_to_entity, rt.script_id);
            if (removed > 0) {
                std::cout << "[Studio] Play Mode: despawned " << removed
                          << " owned entities before reload of " << rt.script_id << "\n";
            }
        }
        rt.generation++;
        rt.legacy_full_object_trust = studio_legacy_full_object_trust(session.manifest_info, rt.script_id);
        if (rt.runtime == "luau") {
            auto candidate = std::make_unique<crumblt::luau::LuauSandbox>();
            candidate->caller_context = rt.context;
            candidate->allow_server_services = true;
            if (!rt.caps) {
                rt.caps = std::make_shared<std::unordered_set<std::string>>(
                    studio_effective_capabilities(session.manifest_info, rt.script_id, rt.context, false));
            }
            const auto& limits = rt.limits;
            if (!candidate->init(nullptr, limits.luau_instruction_budget,
                                 static_cast<size_t>(std::min<uint64_t>(limits.memory_limit_bytes,
                                     crumblt::luau::kMaxMemoryLimitBytes)),
                                 &srv_reg, &id_to_entity, &next_ugc_id,
                                 rt.caps.get(), &online_user_ids,
                                 rt.script_id, rt.generation, rt.persist_across_reload,
                                 rt.entity_id, limits.spawn_limit)) {
                session.script_errors++;
                std::cerr << "[Studio] Play Mode script init failed ("
                          << script_label(rt) << "): " << candidate->last_error << "\n";
                return false;
            }
            candidate->host_ctx.script_name = rt.module_name.empty() ? rt.script_id : rt.module_name;
            candidate->host_ctx.script_context = rt.context;
            candidate->host_ctx.current_tick = session.server_tick.load();
            candidate->host_ctx.clock_seconds = static_cast<double>(session.server_tick.load()) / 20.0;
            candidate->host_ctx.physics_world = &physics_world;
            candidate->host_ctx.datastore = &play_datastore;
            candidate->host_ctx.legacy_full_object_trust = rt.legacy_full_object_trust;
            candidate->host_ctx.log_limiter.set_limits(limits.log_lines_per_sec, 1.0);
            candidate->max_module_depth = limits.max_module_depth;
            candidate->max_tick_callbacks = limits.max_tick_callbacks;
            candidate->set_remote_runtime(&srv_remotes);
            if (rt.persist_across_reload && !rt.state_blob.empty()) candidate->pending_restore_blob = rt.state_blob;
            candidate->bind_bridge(&script_bridge, rt.entity_id, rt.service, true);
            // Register every active ModuleScript entity for require().
            for (auto [ment, msc] : srv_reg.view<const crumblt::ecs::Script>().each()) {
                if (!msc.is_module || !msc.is_active) continue;
                std::string msrc = msc.script_source;
                if (msrc.empty() && !msc.module_path.empty()) {
                    std::error_code mec;
                    std::string mpath = msc.module_path;
                    if (!std::filesystem::is_regular_file(mpath, mec)) {
                        mpath = resolve_script_path_studio(msc.module_path);
                    }
                    if (std::filesystem::is_regular_file(mpath, mec)) {
                        std::ifstream min(mpath, std::ios::binary);
                        if (min.is_open()) {
                            msrc.assign((std::istreambuf_iterator<char>(min)),
                                        std::istreambuf_iterator<char>());
                        }
                    }
                }
                if (msrc.empty()) continue;
                crumblt::luau::ModuleSource ms;
                if (const auto* mn = srv_reg.try_get<crumblt::ecs::Name>(ment)) ms.name = mn->value;
                ms.path = msc.module_path;
                ms.runtime = msc.runtime.empty() ? "wasm" : msc.runtime;
                ms.source = std::move(msrc);
                ms.entity_id = static_cast<uint32_t>(ment);
                if (const auto* mpl = srv_reg.try_get<crumblt::ecs::Placement>(ment)) {
                    ms.service = crumblt::ecs::canonical_service_name(mpl->service);
                }
                candidate->register_module(ms);
            }
            const bool loaded = rt.inline_script
                ? candidate->load_source(rt.inline_source, rt.module_name)
                : candidate->load_file(rt.resolved_path, rt.module_name);
            relay_luau_output(rt, *candidate);
            if (!loaded) {
                if (!rt.persist_across_reload) {
                    crumblt::luau::LuauSandbox::despawn_owned(srv_reg, id_to_entity, rt.script_id);
                }
                session.script_errors++;
                std::cerr << "[Studio] Play Mode script load failed ("
                          << script_label(rt) << "): "
                          << (candidate->last_error.empty() ? "compile error" : candidate->last_error)
                          << "\n";
                candidate->cleanup();
                if (rt.luau_sandbox) rt.luau_sandbox->bind_bridge(&script_bridge, rt.entity_id, rt.service, true);
                return false;
            }
            relay_luau_output(rt, *candidate);
            if (rt.sandbox) rt.sandbox->cleanup();
            rt.sandbox.reset();
            if (rt.luau_sandbox) rt.luau_sandbox->cleanup();
            rt.luau_sandbox = std::move(candidate);
            rt.loaded = true;
            std::cout << "[Studio] Play Mode script "
                      << (initial_load ? "loaded" : "reloaded") << ": "
                      << script_label(rt) << " (runtime=luau, generation=" << rt.generation
                      << ", persist=" << (rt.persist_across_reload ? "true" : "false")
                      << ", exports:";
            if (rt.luau_sandbox->has_init) std::cout << " init";
            if (rt.luau_sandbox->has_on_tick) std::cout << " on_tick";
            if (rt.luau_sandbox->has_on_user_enter) std::cout << " on_user_enter";
            if (rt.luau_sandbox->has_on_user_leave) std::cout << " on_user_leave";
            if (rt.luau_sandbox->has_on_serialize) std::cout << " on_serialize";
            if (rt.luau_sandbox->has_on_deserialize) std::cout << " on_deserialize";
            std::cout << ")\n";
            return true;
        }
        auto candidate = std::make_unique<crumblt::wasm::WasmSandbox>();
        if (!rt.caps) {
            rt.caps = std::make_shared<std::unordered_set<std::string>>(
                studio_effective_capabilities(session.manifest_info, rt.script_id, rt.context, false));
        }
        const auto& limits = rt.limits;
        if (!candidate->init(nullptr, std::min<uint64_t>(rt.fuel_limit, limits.wasm_fuel_limit),
                             static_cast<size_t>(std::min<uint64_t>(limits.memory_limit_bytes,
                                 crumblt::wasm::kMaxMemoryLimitBytes)),
                             &srv_reg, &id_to_entity, &next_ugc_id,
                             rt.caps.get(), &online_user_ids,
                             rt.script_id, rt.generation, rt.persist_across_reload,
                             rt.entity_id, limits.spawn_limit)) {
            session.script_errors++;
            std::cerr << "[Studio] Play Mode script init failed ("
                      << script_label(rt) << "): " << candidate->last_error << "\n";
            return false;
        }
        candidate->host_ctx.script_name = rt.module_name.empty() ? rt.script_id : rt.module_name;
        candidate->host_ctx.script_context = rt.context;
        candidate->host_ctx.current_tick = session.server_tick.load();
        candidate->host_ctx.clock_seconds = static_cast<double>(session.server_tick.load()) / 20.0;
        candidate->host_ctx.physics_world = &physics_world;
        candidate->host_ctx.datastore = &play_datastore;
        candidate->host_ctx.legacy_full_object_trust = rt.legacy_full_object_trust;
        candidate->host_ctx.log_limiter.set_limits(limits.log_lines_per_sec, 1.0);
        candidate->host_ctx.remote_runtime = &srv_remotes;
        if (rt.persist_across_reload && !rt.state_blob.empty()) candidate->pending_restore_blob = rt.state_blob;
        candidate->host_ctx.call_script_host = [&](uint32_t target_id, const std::string& fn_name,
                                                   const std::string& args_json) -> bool {
            const crumblt::luau::ScriptValue arg = crumblt::luau::script_value_from_json(args_json);
            const bool has_arg = arg.type != crumblt::luau::ScriptValue::Type::Nil;
            std::string err;
            if (!crumblt::luau::bridge_call_export(script_bridge, rt.entity_id, "Server", true,
                                                   target_id, fn_name, arg, has_arg, nullptr, err)) {
                std::lock_guard<std::mutex> lock(session.luau_output_mutex);
                session.luau_output_queue.emplace_back(rt.module_name,
                    crumblt::luau::LuauSandbox::OutputLine{1, "env.call_script failed: " + err});
                return false;
            }
            return true;
        };
        candidate->host_ctx.require_script_host = [&](uint32_t target_id) -> bool {
            if (crumblt::luau::bridge_require_allowed(script_bridge, rt.entity_id, "Server", true, target_id)) {
                return true;
            }
            entt::entity target = entt::null;
            const auto found = id_to_entity.find(target_id);
            if (found != id_to_entity.end() && srv_reg.valid(found->second)) {
                target = found->second;
            } else if (srv_reg.valid(static_cast<entt::entity>(target_id))) {
                target = static_cast<entt::entity>(target_id);
            }
            if (target == entt::null) return false;
            const auto* sc = srv_reg.try_get<crumblt::ecs::Script>(target);
            if (!sc || !sc->is_active || !sc->is_module) return false;
            std::string svc = "Workspace";
            if (const auto* pl = srv_reg.try_get<crumblt::ecs::Placement>(target)) {
                svc = crumblt::ecs::canonical_service_name(pl->service);
            }
            return crumblt::luau::context_allows_require_script("Server", "Module", svc, true);
        };
        bool loaded = false;
        if (rt.inline_script) {
            loaded = candidate->load_wat(rt.inline_source, rt.module_name);
        } else {
            loaded = candidate->load_file(rt.resolved_path, rt.module_name);
        }
        if (!loaded) {
            if (!rt.persist_across_reload) {
                crumblt::wasm::WasmSandbox::despawn_owned(srv_reg, id_to_entity, rt.script_id);
            }
            session.script_errors++;
            std::cerr << "[Studio] Play Mode script load failed ("
                      << script_label(rt) << "): "
                      << (candidate->last_error.empty() ? "compile/instantiate error" : candidate->last_error)
                      << "\n";
            return false;
        }
        if (rt.luau_sandbox) rt.luau_sandbox->cleanup();
        rt.luau_sandbox.reset();
        rt.sandbox = std::move(candidate);
        rt.loaded = true;
        std::cout << "[Studio] Play Mode script "
                  << (initial_load ? "loaded" : "reloaded") << ": "
                  << script_label(rt) << " (runtime=wasm, generation=" << rt.generation
                  << ", persist=" << (rt.persist_across_reload ? "true" : "false")
                  << ", exports:";
        for (const auto& name : rt.sandbox->export_names()) std::cout << " " << name;
        std::cout << ")\n";
        return true;
    };

    uint32_t loaded_count = 0;
    for (auto& rt : scripts) {
        if (load_script_runtime(rt, true)) ++loaded_count;
    }
    session.script_loaded_count = loaded_count;
    if (scripts.empty()) {
        std::cout << "[Studio] Play Mode: no WASM scripts found "
                     "(scripts/ folder empty and no active Script components).\n";
    }

    while (should_run) {
        auto t0 = std::chrono::steady_clock::now();
        ENetEvent ev;
        while (enet_host_service(srv, &ev, 0) > 0) {
            if (ev.type == ENET_EVENT_TYPE_CONNECT) {
                if (!authorized_peer) {
                    authorized_peer = ev.peer;
                }
                else {
                    enet_peer_disconnect_now(ev.peer, 0);
                    continue;
                }
                auto snap = crumblt::ecs::filter_snapshot_for_recipient(
                    crumblt::WorldSnapshot::capture(srv_reg, tick, "StudioSimulation"), "");
                std::string j = snap.to_json();
                ENetPacket* p = enet_packet_create(j.data(), j.size() + 1, ENET_PACKET_FLAG_RELIABLE);
                enet_peer_send(ev.peer, 0, p);
                enet_host_flush(srv);
            }
            else if (ev.type == ENET_EVENT_TYPE_DISCONNECT) {
                if (ev.peer == authorized_peer) {
                    authorized_peer = nullptr;
                    srv_remotes.on_peer_disconnect(avatar_id);
                }
            }
            else if (ev.type == ENET_EVENT_TYPE_RECEIVE) {
                const size_t raw_len = ev.packet->dataLength;
                if (ev.peer != authorized_peer || raw_len > 65536u + 512u) {
                    enet_packet_destroy(ev.packet);
                    continue;
                }
                std::string payload(reinterpret_cast<char*>(ev.packet->data), raw_len);
                while (!payload.empty() && payload.back() == '\0') payload.pop_back();
                enet_packet_destroy(ev.packet);
                const bool is_remote_packet = payload.find("\"remote_") != std::string::npos;
                if (raw_len > (is_remote_packet ? 65536u + 512u : 4096u)) continue;
                if (is_remote_packet) {
                    // M2 remotes: loopback remote_call / remote_result /
                    // remote_error from the Studio client script runtime.
                    srv_remotes.set_time(static_cast<double>(tick) / 20.0);
                    srv_remotes.on_client_packet(avatar_id, payload);
                    continue;
                }
                if (payload.find("\"player_input\"") != std::string::npos) {
                    size_t p_pos = payload.find("\"position\"");
                    if (p_pos != std::string::npos) {
                        size_t b1 = payload.find('[', p_pos);
                        size_t b2 = payload.find(']', b1);
                        if (b1 != std::string::npos && b2 != std::string::npos) {
                            std::stringstream ss(payload.substr(b1 + 1, b2 - b1 - 1));
                            std::string item;
                            std::vector<float> coords;
                            while (std::getline(ss, item, ',')) {
                                try { coords.push_back(std::stof(item)); } catch (...) {}
                            }
                            if (coords.size() >= 3 &&
                                std::isfinite(coords[0]) && std::isfinite(coords[1]) && std::isfinite(coords[2])) {
                                bool jump_requested = false;
                                size_t jump_pos = payload.find("\"jump\"");
                                if (jump_pos != std::string::npos) {
                                    size_t c = payload.find(':', jump_pos);
                                    if (c != std::string::npos) {
                                        const size_t t = payload.find("true", c);
                                        const size_t end_val = payload.find_first_of(",}\n", c);
                                        jump_requested = (t != std::string::npos &&
                                                          (end_val == std::string::npos || t < end_val));
                                    }
                                }
                                // Phase 2b input fields (mirror standalone server
                                // parse): seq / sent_ms / move_delta are carried
                                // alongside position for reconciliation. Legacy
                                // packets without them fall back to chase mode.
                                uint64_t input_seq = 0;
                                int64_t sent_ms = 0;
                                {
                                    size_t sp = payload.find("\"seq\"");
                                    if (sp != std::string::npos) {
                                        size_t c = payload.find(':', sp);
                                        if (c != std::string::npos) {
                                            try { input_seq = std::stoull(payload.substr(c + 1, payload.find_first_of(",}", c + 1) - (c + 1))); } catch (...) {}
                                        }
                                    }
                                    size_t mp = payload.find("\"sent_ms\"");
                                    if (mp != std::string::npos) {
                                        size_t c = payload.find(':', mp);
                                        if (c != std::string::npos) {
                                            try { sent_ms = std::stoll(payload.substr(c + 1, payload.find_first_of(",}", c + 1) - (c + 1))); } catch (...) {}
                                        }
                                    }
                                }
                                bool move_delta_ok = false;
                                float mdx_clamped = 0.0f, mdz_clamped = 0.0f;
                                {
                                    size_t mp = payload.find("\"move_delta\"");
                                    if (mp != std::string::npos) {
                                        size_t b1 = payload.find('[', mp);
                                        size_t b2 = (b1 == std::string::npos) ? std::string::npos : payload.find(']', b1);
                                        if (b1 != std::string::npos && b2 != std::string::npos) {
                                            std::stringstream mss(payload.substr(b1 + 1, b2 - b1 - 1));
                                            std::string item;
                                            std::vector<float> mv;
                                            while (std::getline(mss, item, ',')) {
                                                try { mv.push_back(std::stof(item)); } catch (...) {}
                                            }
                                            if (mv.size() >= 2 && std::isfinite(mv[0]) && std::isfinite(mv[1])) {
                                                float mdx = mv[0], mdz = mv[1];
                                                const float mlen = std::sqrt(mdx * mdx + mdz * mdz);
                                                constexpr float kMaxInputDelta = 2.0f;
                                                if (mlen > kMaxInputDelta && mlen > 1e-6f) {
                                                    mdx *= kMaxInputDelta / mlen;
                                                    mdz *= kMaxInputDelta / mlen;
                                                }
                                                mdx_clamped = mdx;
                                                mdz_clamped = mdz;
                                                move_delta_ok = true;
                                            }
                                        }
                                    }
                                }
                                // Keep the Studio simulation server authoritative over client transforms.
                                float px = std::max(-100.0f, std::min(100.0f, coords[0]));
                                float py = std::max(0.0f, std::min(100.0f, coords[1]));
                                float pz = std::max(-100.0f, std::min(100.0f, coords[2]));

                                auto av_entity = static_cast<entt::entity>(avatar_id);
                                // The seeded StudioPlayer entity already exists in srv_reg
                                // (initial snapshot): adopt it instead of creating a duplicate.
                                if (server_avatar == entt::null && srv_reg.valid(av_entity) &&
                                    srv_reg.try_get<crumblt::ecs::Avatar>(av_entity)) {
                                    server_avatar = av_entity;
                                }
                                const bool have_avatar = server_avatar != entt::null &&
                                                         srv_reg.valid(server_avatar);
                                if (!have_avatar) {
                                    av_entity = srv_reg.create(av_entity);
                                    server_avatar = av_entity;
                                    if (py < crumblt::physics::kCapsuleHalfHeight) {
                                        py = crumblt::physics::kCapsuleHalfHeight;
                                    }
                                    srv_reg.emplace_or_replace<crumblt::ecs::Transform>(av_entity, crumblt::math::Vec3(px, py, pz));
                                    srv_reg.emplace_or_replace<crumblt::ecs::Mesh>(av_entity, "models/avatar_capsule.obj", "materials/player.mat");
                                    srv_reg.emplace_or_replace<crumblt::ecs::Avatar>(av_entity, "StudioUser", "StudioPlayer", 1u);
                                    srv_reg.emplace_or_replace<crumblt::ecs::AvatarAppearance>(av_entity, crumblt::avatar::default_animated_appearance());
                                    srv_reg.emplace_or_replace<crumblt::ecs::AvatarAnimator>(av_entity, crumblt::avatar::default_avatar_animator());
                                    id_to_entity[avatar_id] = av_entity;
                                    online_user_ids.push_back(avatar_id);
                                    {
                                        auto& sim = player_sim[static_cast<uint32_t>(av_entity)];
                                        sim.body = crumblt::physics::PlayerBody{};
                                        sim.body.grounded = true;
                                        sim.target_x = px;
                                        sim.target_z = pz;
                                        sim.has_target = true;
                                        sim.jump_pending = jump_requested;
                                        if (move_delta_ok) {
                                            sim.pending_move_delta.x += mdx_clamped;
                                            sim.pending_move_delta.z += mdz_clamped;
                                            if (input_seq > sim.pending_move_seq) sim.pending_move_seq = input_seq;
                                            sim.has_target = false;
                                        }
                                        if (auto* av = srv_reg.try_get<crumblt::ecs::Avatar>(av_entity)) {
                                            if (sent_ms > 0 && sent_ms < (1LL << 50) &&
                                                input_seq >= av->last_input_seq) {
                                                av->last_input_sent_ms = sent_ms;
                                                av->last_input_seq = input_seq;
                                            }
                                        }
                                    }
                                    for (auto& rt : scripts) {
                                        if (!rt.loaded) continue;
                                        bool ok = false;
                                        if (rt.luau_sandbox) {
                                            rt.luau_sandbox->host_ctx.current_tick = session.server_tick.load();
                                            rt.luau_sandbox->host_ctx.clock_seconds = static_cast<double>(session.server_tick.load()) / 20.0;
                                            rt.luau_sandbox->host_ctx.physics_world = &physics_world;
                                            rt.luau_sandbox->host_ctx.datastore = &play_datastore;
                                            ok = !rt.luau_sandbox->has_on_user_enter || rt.luau_sandbox->execute_on_user_enter(avatar_id);
                                            relay_luau_output(rt, *rt.luau_sandbox);
                                        } else if (rt.sandbox) {
                                            rt.sandbox->host_ctx.current_tick = session.server_tick.load();
                                            rt.sandbox->host_ctx.clock_seconds = static_cast<double>(session.server_tick.load()) / 20.0;
                                            rt.sandbox->host_ctx.physics_world = &physics_world;
                                            rt.sandbox->host_ctx.datastore = &play_datastore;
                                            ok = !rt.sandbox->has_on_user_enter || rt.sandbox->execute_on_user_enter(avatar_id,
                                                std::min<uint64_t>(25000, rt.limits.wasm_tick_fuel));
                                        }
                                        if (!ok) {
                                            session.script_errors++;
                                            handle_play_runtime_failure(rt, "on_user_enter");
                                        }
                                    }
                                } else {
                                    av_entity = server_avatar;
                                    auto& sim = player_sim[static_cast<uint32_t>(av_entity)];
                                    if (move_delta_ok) {
                                        sim.pending_move_delta.x += mdx_clamped;
                                        sim.pending_move_delta.z += mdz_clamped;
                                        if (input_seq > sim.pending_move_seq) sim.pending_move_seq = input_seq;
                                        sim.has_target = false; // delta mode supersedes chase
                                    } else {
                                        sim.target_x = px;
                                        sim.target_z = pz;
                                        sim.has_target = true;
                                    }
                                    if (jump_requested) sim.jump_pending = true;
                                    if (auto* av = srv_reg.try_get<crumblt::ecs::Avatar>(av_entity)) {
                                        if (sent_ms > 0 && sent_ms < (1LL << 50) &&
                                            input_seq >= av->last_input_seq) {
                                            av->last_input_sent_ms = sent_ms;
                                            av->last_input_seq = input_seq;
                                        }
                                    }
                                }
                                if (play_debug_enabled()) {
                                    static std::atomic<uint32_t> debug_count{0};
                                    if ((debug_count.fetch_add(1) % 15u) == 0u) {
                                        const auto* dbg_tf = srv_reg.try_get<crumblt::ecs::Transform>(av_entity);
                                        std::cout << "[Studio][debug] server avatar="
                                                  << static_cast<uint32_t>(av_entity)
                                                  << " created=" << (!have_avatar ? 1 : 0)
                                                  << " pos=["
                                                  << (dbg_tf ? dbg_tf->position.x : 0.0f) << ", "
                                                  << (dbg_tf ? dbg_tf->position.y : 0.0f) << ", "
                                                  << (dbg_tf ? dbg_tf->position.z : 0.0f) << "]\n";
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }

        // Script watch-folder swap / explicit reload request (simple swap per script).
        const bool reload_all_requested = session.script_reload_requested.exchange(false);
        std::unordered_map<uint32_t, std::string> inline_updates;
        if (reload_all_requested) {
            std::lock_guard<std::mutex> lock(session.inline_update_mutex);
            inline_updates = session.inline_source_updates;
            session.inline_source_updates.clear();
        }
        for (auto& rt : scripts) {
            bool reload_rt = reload_all_requested;
            if (reload_all_requested && rt.inline_script && rt.entity_id != 0) {
                auto update = inline_updates.find(rt.entity_id);
                if (update != inline_updates.end() && !update->second.empty()) {
                    rt.inline_source = update->second;
                }
            }
            if (!rt.inline_script && !rt.resolved_path.empty()) {
                std::error_code ec;
                auto mt = std::filesystem::last_write_time(rt.resolved_path, ec);
                if (!ec && mt != rt.mtime) {
                    rt.mtime = mt;
                    reload_rt = true;
                }
            }
            if (reload_rt) {
                // Pick up manifest persist_across_reload changes on reload.
                ScriptManifestInfo live_manifest;
                if (load_script_manifest_info(play_manifest_path, live_manifest)) {
                    rt.persist_across_reload = studio_manifest_persist_for(live_manifest, rt.script_id);
                }
                load_script_runtime(rt, false);
            }
        }
        uint32_t loaded_count_now = 0;
        for (const auto& rt : scripts) {
            if (rt.loaded) ++loaded_count_now;
        }
        session.script_loaded_count = loaded_count_now;

        tick++;
        session.server_tick = static_cast<uint32_t>(tick);

        // Authoritative simulation (20Hz fixed step). One native Jolt world
        // owns static colliders, dynamic unanchored parts (fall/collide/push),
        // and the player capsules stepped against them.
        {
            const crumblt::math::Vec3 gravity = crumblt::physics::world_gravity(srv_reg);
            physics_world.step_dynamics(srv_reg, 0.05f);
            for (auto [entity, avatar, tf] :
                 srv_reg.view<crumblt::ecs::Avatar, crumblt::ecs::Transform>().each()) {
                auto& sim = player_sim[static_cast<uint32_t>(entity)];
                crumblt::math::Vec3 delta(0.0f, 0.0f, 0.0f);
                bool applied_input = false;
                // Phase 2b delta mode first (mirror standalone server):
                // summed queued move_deltas, speed-capped like chase.
                const float queued_len = std::sqrt(sim.pending_move_delta.x * sim.pending_move_delta.x +
                                                   sim.pending_move_delta.z * sim.pending_move_delta.z);
                // Zero-horizontal inputs (standing jump) still count as
                // applied when their seq is queued, so the ack advances
                // and Studio can replay the airborne arc instead of
                // blending toward the server while airborne.
                if (queued_len > 1e-8f || sim.pending_move_seq > avatar.acked_input_seq) {
                    delta.x = sim.pending_move_delta.x;
                    delta.z = sim.pending_move_delta.z;
                    constexpr float kMaxTickStep = 0.8f;
                    if (queued_len > kMaxTickStep) {
                        const float scale = kMaxTickStep / queued_len;
                        delta.x *= scale;
                        delta.z *= scale;
                    }
                    sim.pending_move_delta = crumblt::math::Vec3(0.0f, 0.0f, 0.0f);
                    applied_input = true;
                } else if (sim.has_target) {
                    delta.x = sim.target_x - tf.position.x;
                    delta.z = sim.target_z - tf.position.z;
                    applied_input = true;
                }
                const bool jump = sim.jump_pending;
                sim.jump_pending = false;
                physics_world.step_capsule(sim.body, tf.position, gravity, 0.05f,
                                           jump, delta);
                // Unanchored parts touched by a moving capsule get shoved.
                physics_world.push_from_capsule(tf.position, delta, 0.05f);
                avatar.is_grounded = sim.body.grounded;
                // Phase 2b ack (mirror standalone server): publish last
                // applied input so Studio reconciles instead of snapping.
                if (applied_input) {
                    if (sim.pending_move_seq > avatar.acked_input_seq) {
                        avatar.acked_input_seq = sim.pending_move_seq;
                        avatar.acked_tick = static_cast<uint64_t>(tick);
                    } else if (avatar.last_input_seq > avatar.acked_input_seq) {
                        avatar.acked_input_seq = avatar.last_input_seq;
                        avatar.acked_tick = static_cast<uint64_t>(tick);
                    }
                }
            }
        }

        srv_remotes.set_time(static_cast<double>(tick) / 20.0);
        for (auto& rt : scripts) {
            if (!rt.loaded) continue;
            if (rt.tick_interval > 1 && (tick % rt.tick_interval != 0)) continue;
            if (rt.luau_sandbox) {
                rt.luau_sandbox->host_ctx.current_tick = tick;
                rt.luau_sandbox->host_ctx.clock_seconds = static_cast<double>(tick) / 20.0;
                rt.luau_sandbox->host_ctx.physics_world = &physics_world;
                rt.luau_sandbox->host_ctx.datastore = &play_datastore;
                session.script_ticks++;
                // execute_on_tick also pumps the task scheduler when on_tick is absent.
                if (!rt.luau_sandbox->execute_on_tick(0.05)) {
                    relay_luau_output(rt, *rt.luau_sandbox);
                    session.script_errors++;
                    handle_play_runtime_failure(rt, "on_tick");
                } else {
                    relay_luau_output(rt, *rt.luau_sandbox);
                }
            } else if (rt.sandbox) {
                rt.sandbox->host_ctx.current_tick = tick;
                rt.sandbox->host_ctx.clock_seconds = static_cast<double>(tick) / 20.0;
                rt.sandbox->host_ctx.physics_world = &physics_world;
                rt.sandbox->host_ctx.datastore = &play_datastore;
                if (!rt.sandbox->has_on_tick) continue;
                session.script_ticks++;
                if (!rt.sandbox->execute_on_tick(std::min<uint64_t>(rt.fuel_limit, rt.limits.wasm_tick_fuel))) {
                    session.script_errors++;
                    handle_play_runtime_failure(rt, "on_tick");
                }
            }
        }

        if (srv->connectedPeers > 0) {
            auto snap = crumblt::ecs::filter_snapshot_for_recipient(
                crumblt::WorldSnapshot::capture(srv_reg, tick, "StudioSimulation"), "");
            std::string j = snap.to_json();
            ENetPacket* p = enet_packet_create(j.data(), j.size() + 1, ENET_PACKET_FLAG_UNSEQUENCED);
            enet_host_broadcast(srv, 1, p);
            enet_host_flush(srv);
        }

        auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0);
        if (elapsed < std::chrono::milliseconds(50)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50) - elapsed);
        }
    }

    scripts.clear();
    enet_host_destroy(srv);
}

uint32_t choose_avatar_entity_id(const crumblt::WorldSnapshot& initial_snap,
                                 uint32_t start_id, uint32_t limit) {
    using entity_traits = entt::entt_traits<entt::entity>;
    // Compare entity indices, not raw handles: saved/protocol entity IDs may
    // carry EnTT version bits, so a room entity at index 888 can have a raw
    // ID like 3146616 and still collide with the avatar slot.
    for (uint32_t id = start_id; id < limit; ++id) {
        const uint32_t avatar_index = static_cast<uint32_t>(
            entity_traits::to_entity(static_cast<entt::entity>(id)));
        bool index_in_use = false;
        for (const auto& e : initial_snap.entities) {
            const uint32_t entity_index = static_cast<uint32_t>(
                entity_traits::to_entity(static_cast<entt::entity>(e.id)));
            if (entity_index == avatar_index) {
                index_in_use = true;
                break;
            }
        }
        if (!index_in_use) return id;
    }
    return start_id;
}

void sync_local_play_avatar(crumblt::Registry& registry, const PlaySession& session,
                            const crumblt::math::Vec3& pos) {
    const uint32_t avatar_id = session.my_avatar_id;
    entt::entity entity = static_cast<entt::entity>(avatar_id);
    if (!registry.valid(entity)) {
        const auto raw_index = entt::entt_traits<entt::entity>::to_entity(entity);
        if (raw_index < registry.storage<entt::entity>().size()) {
            const entt::entity live = entt::entt_traits<entt::entity>::construct(
                raw_index, registry.current(entity));
            if (live != entity && registry.valid(live)) registry.destroy(live);
        }
        entity = registry.create(entity);
    }
    registry.emplace_or_replace<crumblt::ecs::Transform>(
        entity, crumblt::math::Vec3(pos.x, pos.y, pos.z));
    registry.emplace_or_replace<crumblt::ecs::Mesh>(
        entity, "models/avatar_capsule.obj", "materials/player.mat");
    registry.emplace_or_replace<crumblt::ecs::Avatar>(
        entity, "StudioUser", "StudioPlayer", 1u);
    registry.emplace_or_replace<crumblt::ecs::Name>(entity, "StudioPlayer");
    // M4: Play Mode avatars use the default animated rig; the capsule Mesh
    // above stays as fallback. Existing components (script overrides) win.
    if (registry.try_get<crumblt::ecs::AvatarAppearance>(entity) == nullptr) {
        registry.emplace<crumblt::ecs::AvatarAppearance>(entity, crumblt::avatar::default_animated_appearance());
    }
    if (registry.try_get<crumblt::ecs::AvatarAnimator>(entity) == nullptr) {
        registry.emplace<crumblt::ecs::AvatarAnimator>(entity, crumblt::avatar::default_avatar_animator());
    }
    crumblt::ecs::Placement pl;
    pl.service = "Workspace";
    pl.has_parent = false;
    registry.emplace_or_replace<crumblt::ecs::Placement>(entity, pl);
}

void start_play_mode(PlaySession& session, const crumblt::Registry& current_reg,
                     const std::unordered_set<std::string>& capabilities) {
    if (session.is_playing) return;
    if (!g_enet_ready) {
        std::cerr << "[Studio] Play Mode unavailable: ENet failed to initialize.\n";
        return;
    }

    // Capture the edit-time scene so Play Mode runtime mutations can be rolled back on Stop.
    session.edit_snapshot = crumblt::WorldSnapshot::capture(current_reg, 0, "StudioLiveState");
    session.has_edit_snapshot = true;
    // Fresh avatar renderer runtimes/textures for the Play session.
    crumblt::avatar::shared_renderer().clear();
    // The embedded server filters server-only services off the wire;
    // remember those ids so filtered play snapshots preserve (rather
    // than delete) the editor hierarchy's script entities.
    session.preserved_play_entity_ids = collect_preserved_play_entity_ids(current_reg);

    // Build Play Mode scripts from active Script components on room entities
    // only (no scripts/ folder autoload).
    {
        std::lock_guard<std::mutex> lock(session.inline_update_mutex);
        session.inline_source_updates.clear();
    }
    session.script_specs.clear();
    session.script_fuel_limit = 50000;
    session.script_reload_requested = false;
    session.server_tick = 0;
    session.script_loaded_count = 0;
    session.script_ticks = 0;
    session.script_errors = 0;
    session.script_spawns = 0;
    session.player_body = crumblt::physics::PlayerBody{};
    session.play_world.reset();
    session.play_pending_inputs.clear();
    session.play_input_seq = 0;
    session.play_last_acked_seq = 0;
    session.play_reconcile_active = false;
    stop_play_client_scripts(session);

    // Only active Script components on entities that are actually in the
    // room run in Play Mode. Loose files in scripts/ are module storage;
    // they are never autoloaded without an entity referencing them.
    std::unordered_set<std::string> seen_script_files;

    std::vector<entt::entity> script_entities;
    for (auto entity : current_reg.view<const crumblt::ecs::Script>()) {
        script_entities.push_back(entity);
    }
    std::sort(script_entities.begin(), script_entities.end(),
              [](entt::entity a, entt::entity b) {
                  return static_cast<uint32_t>(a) < static_cast<uint32_t>(b);
              });
    for (entt::entity entity : script_entities) {
        const auto* script = current_reg.try_get<crumblt::ecs::Script>(entity);
        if (!script || !script->is_active) continue;
        if (script->module_path.empty() && script->script_source.empty()) continue;
        // ModuleScripts never auto-run; they are required on demand.
        if (script->is_module) continue;
        // Only Server/Replicated contexts execute in the embedded server;
        // Client/Replicated/Editor scripts run in the Play client runtime.
        std::string spec_context = "Server";
        {
            crumblt::ecs::ScriptContext ctx = crumblt::ecs::ScriptContext::Server;
            if (!crumblt::ecs::script_context_from_name(script->script_context, ctx)) {
                if (!script->script_context.empty()) continue;
                ctx = crumblt::ecs::ScriptContext::Server;
            }
            if (!crumblt::ecs::script_context_runs_on_server(ctx)) continue;
            spec_context = crumblt::ecs::script_context_name(ctx);
        }
        PlaySession::PlayScriptSpec spec;
        spec.entity_id = static_cast<uint32_t>(entity);
        spec.context = spec_context;
        spec.runtime = script->runtime.empty() ? "wasm" : script->runtime;
        spec.fuel_limit = std::max<uint64_t>(10000ULL, script->fuel_limit);
        spec.tick_interval = std::max<uint32_t>(1u, script->tick_interval);
        spec.source_path = script->module_path;
        if (!script->script_source.empty()) {
            spec.inline_script = true;
            spec.inline_source = script->script_source;
            spec.module_name = script->module_path.empty() ? "StudioInlineScript"
                : std::filesystem::path(script->module_path).stem().string();
            if (spec.module_name.empty()) spec.module_name = "StudioPlayScript";
            session.script_specs.push_back(std::move(spec));
        } else {
            spec.inline_script = false;
            spec.resolved_path = resolve_script_path_studio(script->module_path);
            const std::string key = canonical_script_key(spec.resolved_path);
            if (seen_script_files.find(key) != seen_script_files.end()) {
                // Two entities referencing the same module file run once.
                continue;
            }
            seen_script_files.insert(key);
            spec.module_name = std::filesystem::path(spec.resolved_path).stem().string();
            if (spec.module_name.empty()) spec.module_name = "StudioPlayScript";
            session.script_specs.push_back(std::move(spec));
            session.script_fuel_limit = std::max(session.script_fuel_limit,
                                                 session.script_specs.back().fuel_limit);
        }
    }
    for (const auto& spec : session.script_specs) {
        if (!spec.inline_script) {
            session.script_fuel_limit = std::max(session.script_fuel_limit, spec.fuel_limit);
        }
    }
    ScriptManifestInfo manifest_info;
    const std::string manifest_path = resolve_relative_file("scripts/script_manifest.json");
    const bool have_manifest = load_script_manifest_info(manifest_path, manifest_info);
    for (auto& spec : session.script_specs) {
        spec.persist_across_reload = studio_manifest_persist_for(manifest_info, spec.script_id());
    }
    session.script_capabilities = capabilities;
    if (session.script_capabilities.empty()) {
        if (have_manifest) {
            // An explicit manifest capability set (including an empty deny-all
            // set) is authoritative; only a missing manifest uses legacy caps.
            session.script_capabilities = manifest_info.capabilities;
        } else {
            session.script_capabilities = {"spawn_prop", "set_transform", "identity", "read_transform",
                                           "hierarchy_read", "hierarchy_write", "call_scripts"};
        }
    }
    // Persist the effective manifest view for this Play session: per-script
    // rules/deny and limits apply to both the embedded server and client hosts.
    manifest_info.capabilities = session.script_capabilities;
    session.manifest_info = manifest_info;
    session.script_limits = studio_manifest_limits(manifest_info);
    if (session.script_specs.size() > session.script_limits.max_scripts_per_room) {
        std::cerr << "[Studio] Play Mode: script limit ("
                  << session.script_limits.max_scripts_per_room
                  << ") reached; extra scripts ignored\n";
        session.script_specs.resize(session.script_limits.max_scripts_per_room);
    }


    auto initial_snap = session.edit_snapshot;
    // Avatars are connection-scoped and must not be seeded into a fresh Play session.
    initial_snap.entities.erase(
        std::remove_if(initial_snap.entities.begin(), initial_snap.entities.end(),
            [](const crumblt::EntitySnapshot& e) { return e.has_avatar; }),
        initial_snap.entities.end()
    );

    // Slice 3.5: mirror server materialization into the CLIENT-visible
    // snapshot so the editor hierarchy shows real ServerScript_N entities
    // under ServerModules during Play Mode only. Edit mode keeps showing
    // "scripts defined in room JSON" (the spec entities already in edit_snapshot).
    // The embedded server thread materializes the same entities in srv_reg;
    // the per-recipient filter then keeps them off the wire (slice 2).
    {
        std::unordered_set<uint32_t> snap_ids;
        for (const auto& e : initial_snap.entities) snap_ids.insert(e.id);
        uint32_t next_sss_id = 900000;
        for (size_t si = 0; si < session.script_specs.size(); ++si) {
            const auto& spec = session.script_specs[si];
            uint32_t sid = spec.entity_id != 0 ? spec.entity_id : next_sss_id++;
            while (snap_ids.count(sid) != 0 && !(spec.entity_id != 0 && sid == spec.entity_id)) {
                sid = next_sss_id++;
            }
            const std::string sname = "ServerScript_" + std::to_string(si);
            crumblt::EntitySnapshot se;
            se.id = sid;
            se.has_name = true;
            se.name = crumblt::ecs::Name(sname);
            se.service = "ServerScriptStorage";
            se.has_script = true;
            se.script.module_path = spec.inline_script ? std::string{} : spec.resolved_path;
            se.script.runtime = spec.runtime;
            se.script.is_active = true;
            if (snap_ids.count(sid) != 0) {
                // Room-loaded script entity already present: leave its
                // snapshot entry (source/context/module/service) untouched.
                continue;
            }
            initial_snap.entities.push_back(se);
            snap_ids.insert(sid);
        }
    }

    // Replicated script/module entities that only carry a module_path need
    // their source in the Play snapshot so client-side scripts and require()
    // modules work in Play Mode (mirror of the standalone server backfill).
    for (auto& e : initial_snap.entities) {
        if (!e.has_script || !e.script.script_source.empty() || e.script.module_path.empty()) continue;
        const std::string svc = e.service.empty() ? std::string("Workspace")
                                                  : crumblt::ecs::canonical_service_name(e.service);
        if (svc != "Workspace" && svc != "ReplicatedStorage" &&
            svc.rfind("PlayerStorage", 0) != 0) {
            continue;
        }
        std::error_code fec;
        std::string spath = e.script.module_path;
        if (!std::filesystem::is_regular_file(spath, fec)) {
            spath = resolve_script_path_studio(e.script.module_path);
        }
        if (!std::filesystem::is_regular_file(spath, fec)) continue;
        const auto fsize = std::filesystem::file_size(spath, fec);
        if (fec || fsize > crumblt::client_script::kMaxClientScriptBytes) continue;
        std::ifstream fin(spath, std::ios::binary);
        if (!fin.is_open()) continue;
        e.script.script_source.assign((std::istreambuf_iterator<char>(fin)),
                                      std::istreambuf_iterator<char>());
    }

    uint32_t avatar_id = choose_avatar_entity_id(initial_snap);
    session.my_avatar_id = avatar_id;
    // Seed the linked StudioPlayer avatar in the CLIENT-visible snapshot so it ships
    // in the first authoritative snapshot (client capsule primitive, player ground Y).
    // The UI syncs its transform to the predicted camera/player position every frame.
    {
        crumblt::EntitySnapshot av;
        av.id = avatar_id;
        av.has_name = true;
        av.name = crumblt::ecs::Name("StudioPlayer");
        av.has_transform = true;
        av.transform = crumblt::ecs::Transform(
            crumblt::math::Vec3(0.0f, crumblt::physics::kPlayerGroundY, 4.0f));
        av.has_mesh = true;
        av.mesh = crumblt::ecs::Mesh("models/avatar_capsule.obj", "materials/player.mat");
        av.has_avatar = true;
        av.avatar = crumblt::ecs::Avatar("StudioUser", "StudioPlayer", 1u);
        av.has_appearance = true;
        av.appearance = crumblt::avatar::default_animated_appearance();
        av.has_animator = true;
        av.animator = crumblt::avatar::default_avatar_animator();
        av.service = "Workspace";
        initial_snap.entities.push_back(av);
    }

    ENetAddress srv_addr;
    enet_address_set_host(&srv_addr, "127.0.0.1");
    srv_addr.port = session.port;
    ENetHost* srv = enet_host_create(&srv_addr, 1, 2, 0, 0);
    if (!srv) {
        std::cerr << "[Studio] Play Mode failed: could not bind ENet server port " << session.port << ".\n";
        session.has_edit_snapshot = false;
        return;
    }

    session.server_should_run = true;
    session.server_thread = std::thread(
        run_server_simulation,
        std::ref(session.server_should_run),
        srv,
        avatar_id,
        std::move(initial_snap),
        std::ref(session)
    );

    session.client_host = enet_host_create(nullptr, 1, 2, 0, 0);
    if (!session.client_host) {
        std::cerr << "[Studio] Play Mode failed: could not create client ENet host.\n";
        session.server_should_run = false;
        if (session.server_thread.joinable()) session.server_thread.join();
        session.has_edit_snapshot = false;
        return;
    }

    ENetAddress addr;
    enet_address_set_host(&addr, "127.0.0.1");
    addr.port = session.port;
    session.server_peer = enet_host_connect(session.client_host, &addr, 2, 0);
    if (!session.server_peer) {
        std::cerr << "[Studio] Play Mode failed: could not initiate ENet connection.\n";
        enet_host_destroy(session.client_host);
        session.client_host = nullptr;
        session.server_should_run = false;
        if (session.server_thread.joinable()) session.server_thread.join();
        session.has_edit_snapshot = false;
        return;
    }
    session.client_connected = false;
    session.is_playing = true;
    std::cout << "[Studio] Play Mode started: Headless server thread running on port " << session.port << ".\n";
}


bool reconcile_play_camera(PlaySession& session, Camera& camera,
                           const crumblt::Registry& registry,
                           const crumblt::WorldSnapshot& snap) {
    const crumblt::EntitySnapshot* mine = nullptr;
    for (const auto& entity : snap.entities) {
        if (entity.id == session.my_avatar_id && entity.has_transform) { mine = &entity; break; }
    }
    if (!mine) return false;
    const uint64_t acked = mine->has_avatar ? mine->avatar.acked_input_seq : 0;
    const crumblt::math::Vec3 before = camera.pos;
    if (acked > 0 && acked >= session.play_last_acked_seq && !session.play_pending_inputs.empty()) {
        crumblt::math::Vec3 replay_pos = mine->transform.position;
        crumblt::physics::PlayerBody replay_body;
        const bool auth_grounded = mine->has_avatar ? mine->avatar.is_grounded : true;
        replay_body.grounded = auth_grounded;
        // Seed vertical velocity from the last acked input's predicted
        // body (vy=0 restart snapped mid-air every snapshot).
        for (const auto& pend : session.play_pending_inputs) {
            if (pend.seq > acked) break;
            replay_body.vertical_velocity = pend.body_after.vertical_velocity;
            replay_body.grounded = pend.body_after.grounded;
        }
        if (auth_grounded) {
            replay_body.grounded = true;
            replay_body.vertical_velocity = 0.0f;
        } else {
            replay_body.grounded = false;
        }
        const crumblt::math::Vec3 gravity = crumblt::physics::world_gravity(registry);
        session.play_world.sync(registry);
        for (const auto& pend : session.play_pending_inputs) {
            if (pend.seq <= acked) continue;
            session.play_world.step_capsule(replay_body, replay_pos, gravity, pend.dt,
                                            pend.jump, pend.delta);
        }
        camera.pos = replay_pos;
        session.player_body = replay_body;
        session.play_last_acked_seq = acked;
        session.play_reconcile_active = true;
        while (!session.play_pending_inputs.empty() &&
               session.play_pending_inputs.front().seq <= acked) {
            session.play_pending_inputs.pop_front();
        }
        const crumblt::math::Vec3 corr = camera.pos - before;
        if (corr.length() > 1e-6f) camera.target = camera.target + corr;
        return true;
    }
    if (session.play_reconcile_active) session.play_reconcile_active = false;
    // Legacy fallback (no ack yet): gentle capped blend toward server,
    // preserving camera.target offset. Never snap.
    crumblt::math::Vec3 correction = (mine->transform.position - before) * 0.10f;
    const float len = correction.length();
    constexpr float kMaxCorrection = 0.5f;
    if (len > kMaxCorrection && len > 1e-5f) correction = correction * (kMaxCorrection / len);
    if (correction.length() <= 1e-5f) return false;
    camera.pos = before + correction;
    camera.target = camera.target + correction;
    return true;
}

void push_play_interp_transform(PlaySession& session, const crumblt::WorldSnapshot& snap,
                                std::chrono::steady_clock::time_point when) {
    for (const auto& e : snap.entities) {
        if (e.id == session.my_avatar_id || !e.has_transform) continue;
        auto& state = session.play_entity_interp[e.id];
        PlaySession::PlayInterpSample sample{when, e.transform.position,
                                             e.transform.rotation, e.transform.scale};
        if (!state.has_prev) {
            state.prev = sample;
            state.curr = sample;
            state.has_prev = true;
        } else {
            state.prev = state.curr;
            state.curr = sample;
        }
    }
}

bool play_interp_transform(PlaySession& session, uint32_t entity_id,
                           crumblt::ecs::Transform& out,
                           std::chrono::steady_clock::time_point now) {
    const auto it = session.play_entity_interp.find(entity_id);
    if (it == session.play_entity_interp.end() || !it->second.has_prev) return false;
    const auto& state = it->second;
    const auto sample_time = now - std::chrono::milliseconds(50);
    float alpha = 0.0f;
    const auto span = state.curr.time - state.prev.time;
    if (span > std::chrono::steady_clock::duration::zero()) {
        const double elapsed = std::chrono::duration<double, std::milli>(sample_time - state.prev.time).count();
        const double total = std::chrono::duration<double, std::milli>(span).count();
        alpha = static_cast<float>(std::max(0.0, std::min(1.0, elapsed / total)));
    }
    out.position = state.prev.position + (state.curr.position - state.prev.position) * alpha;
    out.rotation = crumblt::physics::nlerp_rotation(state.prev.rotation, state.curr.rotation, alpha);
    out.scale = state.prev.scale + (state.curr.scale - state.prev.scale) * alpha;
    return true;
}

void stop_play_mode(PlaySession& session, crumblt::Registry* registry) {
    if (!session.is_playing && !session.server_thread.joinable() && !session.client_host) return;
    if (session.server_peer) {
        enet_peer_disconnect_now(session.server_peer, 0);
        if (session.client_host) {
            enet_host_flush(session.client_host);
        }
        session.server_peer = nullptr;
    }
    if (session.client_host) {
        enet_host_destroy(session.client_host);
        session.client_host = nullptr;
    }
    session.client_connected = false;
    session.server_should_run = false;
    if (session.server_thread.joinable()) {
        session.server_thread.join();
    }
    // Tear down Play host client scripts and their local entities before the
    // edit snapshot restores the scene.
    stop_play_client_scripts(session);
    if (registry && session.has_edit_snapshot) {
        session.edit_snapshot.apply_to(*registry);
    }
    session.has_edit_snapshot = false;
    session.edit_snapshot = crumblt::WorldSnapshot{};
    crumblt::avatar::shared_renderer().clear();
    session.is_playing = false;
    session.script_specs.clear();
    session.preserved_play_entity_ids.clear();
    {
        std::lock_guard<std::mutex> lock(session.inline_update_mutex);
        session.inline_source_updates.clear();
    }
    session.script_loaded_count = 0;
    session.script_reload_requested = false;
    session.player_body = crumblt::physics::PlayerBody{};
    session.play_world.reset();
    session.play_pending_inputs.clear();
    session.play_input_seq = 0;
    session.play_last_acked_seq = 0;
    session.play_reconcile_active = false;
    std::cout << "[Studio] Play Mode stopped: Headless server thread terminated cleanly.\n";
}


} // namespace crumblt::studio_play


namespace crumblt::studio_types::studio_play_fwd {
std::string resolve_script_path_studio(const std::string& raw) { return crumblt::studio_play::resolve_script_path_studio(raw); }
}
