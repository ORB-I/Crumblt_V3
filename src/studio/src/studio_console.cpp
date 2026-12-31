#include "studio_all.hpp"
#include "crumblt/core/studio_plugins.hpp"
#include "crumblt/core/avatar_animation.hpp"
#include "crumblt/core/avatar_render.hpp"
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <psapi.h>
#endif
#ifndef CRUMBLT_UI_QT
#include "ImGuizmo.h"
#endif
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <iostream>
namespace fs = std::filesystem;
namespace crumblt::studio_types {
// --- Developer Console (Phase 2a) ---------------------------------------

;

;

;

;


void DeveloperConsole::emit_help(const std::string& topic) {
    static const std::vector<std::pair<std::string, std::string>> entries = {
        {"help [command]", "Show command list or detail for one command."},
        {"clear", "Clear the console output."},
        {"history", "Show recent console command history."},
        {"echo <text>", "Print text to the console."},
        {"version", "Show Studio version."},
        {"quit", "Request Studio shutdown."},
        {"space / space info", "Show active Space ID/name, gravity, bounds, occupants, tick rate, persistence."},
        {"entities / ls", "List entities with ID, name, components, and position."},
        {"inspect <name|id>", "Dump full component state for an entity."},
        {"components <name|id>", "List attached component types."},
        {"spawn <mesh> [name] [pos]", "Create an entity with Transform + Mesh."},
        {"delete <name|id> [--force] / rm", "Delete an entity (asks for confirmation without --force)."},
        {"rename <name|id> <new>", "Rename an entity."},
        {"move <name|id> <x> <y> <z>", "Set entity world position."},
        {"rotate <name|id> <x> <y> <z>", "Set entity Euler rotation in degrees."},
        {"scale <name|id> <x> <y> <z>", "Set entity scale."},
        {"attach <name|id> <component>", "Attach Name/Transform/Mesh/Avatar/Script/Space."},
        {"detach <name|id> <component>", "Detach Mesh/Avatar/Script/Space/Name/Transform (containers only)."},
        {"select <name|id>", "Select an entity."},
        {"deselect", "Clear the current selection."},
        {"selection", "Show current selection."},
        {"focus <name|id>", "Move the editor camera to an entity."},
        {"gizmo [move|rotate|scale|world|local|on|off|snap on|off]", "Inspect or configure the transform gizmo."},
        {"script list", "List validated/loaded modules and entity Script components in the room."},
        {"script load <path>", "Compile/validate and register a WAT/WASM module."},
        {"script unload <name>", "Remove a module from the module registry."},
        {"script reload", "Re-validate modules and request a Play Mode script swap."},
        {"script attach <name|id> <module>", "Attach a module to an entity."},
        {"script detach <name|id>", "Detach the Script component from an entity."},
        {"script validate <path>", "Compile/link/validate a module without running it."},
        {"script info <name>", "Show module ABI, exports, limits, path, and status."},
        {"script run <inline...>", "Inline evaluation is not supported; use load + attach + tick/play."},
        {"room / room info", "Show current room/project details."},
        {"room <name>", "Switch/load a saved room from rooms/<name>.json."},
        {"save <path>.json", "Save the current room to <path>.json (any folder, relative or absolute; .json auto-added). No path: current file or rooms/<name>.json."},
        {"load <path> [--force]", "Load a saved room (asks for confirmation without --force)."},
        {"new [--force]", "Create a new starter project (asks for confirmation without --force)."},
        {"autosave [on|off]", "Inspect or toggle 60-second autosave for saved projects."},
        {"play / stop / restart", "Control Studio Play Mode."},
        {"tick", "Step one active script on_tick in edit mode (debug)."},
        {"time", "Show runtime, frame count, FPS, and Play Mode ticks."},
        {"gravity <x> <y> <z>", "Update gravity on all Space components."},
        {"perf", "Show frame stats, entity count, draw calls, memory, and WASM activity."},
        {"nancheck [name|id]", "Detect NaN/inf Transform values."},
        {"validate", "Sanity-check bounds, gravity, transforms, and script paths."},
        {"room package [name]", "Write a portable room package (room JSON + avatar GLBs + hash manifest)."},
        {"avatar info <name|id>", "Show Avatar/Appearance/Animator state, model asset/hash, clips and preview state."},
        {"avatar clips <asset>", "List animation clip names in a rigged glTF/GLB avatar asset."},
        {"avatar play <name|id> <clip> [speed]", "Pin and play an animation clip on an avatar (edit-mode preview)."},
        {"avatar stop <name|id>", "Clear an avatar's preview pin and animator clip override."},
        {"avatar bones <name|id>", "Toggle the skeleton/bone overlay for an avatar."},
        {"gui tree [player] [--json]", "Show the GUI hierarchy (edit StarterGui or Play Mode PlayerGui)."},
        {"gui inspect <path>", "Show class, owner and properties of one GUI node."},
        {"gui dump", "Dump the 2D GUI display list as JSON with draw stats."},
        {"gui click <player> <path>", "Send a left click to a GUI node (Play Mode pumps script events)."},
        {"gui type <player> <path> <text>", "Focus a TextBox and type/replace its text."},
        {"gui validate", "Validate the StarterGui/PlayerGui document and image asset paths."},
        {"plugins list|enable <id>|disable <id>|reload <id>|consent <id>|install <path>|package <dir>|remove <id>|undo|notifications|logs",
         "Manage Studio plugins (user/project scope, consent, packaging)."}
    };
    std::string key = lower_copy(trim_copy(topic));
    if (key.empty()) {
        info("Commands (use 'help <command>' for detail; aliases: ls, rm, del, cls, ?):");
        for (const auto& entry : entries) {
            info("  " + entry.first + " - " + entry.second);
        }
        for (const auto& entry : custom_help) {
            info("  " + entry.first + " - " + entry.second);
        }
        return;
    }
    if (key == "ls") key = "entities";
    if (key == "rm" || key == "del") key = "delete";
    if (key == "cls") key = "clear";
    if (key == "?") key = "help";
    auto custom = custom_help.find(key);
    if (custom != custom_help.end()) {
        info(custom->first + " - " + custom->second);
        return;
    }
    for (const auto& entry : entries) {
        std::string first_word = entry.first.substr(0, entry.first.find(' '));
        if (first_word == key || entry.first == key) {
            info(entry.first + " - " + entry.second);
            return;
        }
    }
    warn("No help entry for '" + key + "'. Type 'help' for all commands.");
}

void DeveloperConsole::execute(const std::string& raw_line) {
    const std::string trimmed = trim_copy(raw_line);
    if (trimmed.empty()) return;
    std::vector<std::string> tokens = tokenize(trimmed);
    if (tokens.empty()) return;

    bool json = false;
    bool force = false;
    std::vector<std::string> filtered;
    filtered.push_back(tokens[0]);
    for (size_t i = 1; i < tokens.size(); ++i) {
        if (tokens[i] == "--json") {
            json = true;
        } else if (tokens[i] == "--force") {
            force = true;
        } else {
            filtered.push_back(tokens[i]);
        }
    }
    tokens = std::move(filtered);

    for (int guard = 0; guard < 8; ++guard) {
        const std::string key = lower_copy(tokens[0]);
        auto alias_it = aliases.find(key);
        if (alias_it == aliases.end()) break;
        std::vector<std::string> replacement = tokenize(alias_it->second);
        if (replacement.empty()) break;
        replacement.insert(replacement.end(), tokens.begin() + 1, tokens.end());
        tokens = std::move(replacement);
    }

    const std::string cmd = lower_copy(tokens[0]);
    json_mode = json;
    active_command = cmd;

    if (cmd == "confirm") {
        if (pending_command.empty()) {
            warn("Nothing is waiting for confirmation.");
            return;
        }
        const std::string pending = pending_command;
        pending_command.clear();
        execute(pending);
        return;
    }
    if (cmd == "cancel") {
        if (pending_command.empty()) {
            info("No pending command.");
        } else {
            pending_command.clear();
            info("Cancelled pending command.");
        }
        return;
    }

    auto require_edit = [&]() -> bool {
        if (session && session->is_playing) {
            error("Stop Play Mode first with 'stop'.");
            return false;
        }
        return true;
    };
    auto confirm_destructive = [&](const std::string& prompt) -> bool {
        if (force) return true;
        pending_command = trimmed + " --force";
        warn("Confirmation required: " + prompt +
             ". Type 'confirm' to proceed, 'cancel' to abort, or re-run with --force.");
        return false;
    };

    if (cmd == "help") {
        emit_help(tokens.size() > 1 ? tokens[1] : "");
        return;
    }
    if (cmd == "clear") {
        lines.clear();
        scroll_to_bottom = false;
        return;
    }
    if (cmd == "history") {
        if (history.empty()) {
            info("History is empty.");
        } else {
            for (size_t i = 0; i < history.size(); ++i) {
                output(std::to_string(i + 1) + ": " + history[i]);
            }
        }
        return;
    }
    if (cmd == "echo") {
        std::string text;
        for (size_t i = 1; i < tokens.size(); ++i) {
            if (i > 1) text += ' ';
            text += tokens[i];
        }
        output(text);
        return;
    }
    if (cmd == "version") {
        info(std::string("Crumblt Studio ") + kStudioVersion);
        return;
    }
    if (cmd == "quit" || cmd == "exit") {
        info("Shutting down Studio...");
        crumblt::studio_types::g_running = false;
        return;
    }
    if (cmd == "alias") {
        if (tokens.size() == 1) {
            info("Aliases:");
            std::vector<std::string> keys;
            for (const auto& kv : aliases) keys.push_back(kv.first);
            std::sort(keys.begin(), keys.end());
            for (const auto& k : keys) info("  " + k + " -> " + aliases[k]);
        } else if (tokens.size() == 3) {
            const std::string name = lower_copy(tokens[1]);
            const std::string target = tokens[2];
            if (name == target || custom_commands.count(name) || aliases.count(name)) {
                warn("Alias '" + name + "' already exists or would recurse.");
            } else {
                aliases[name] = target;
                info("Alias added: " + name + " -> " + target);
            }
        } else {
            error("Usage: alias <name> <command>");
        }
        return;
    }

    // --- World / Space Inspection ------------------------------------------
    if (cmd == "space") {
        // Space rules live on the Workspace service (room_settings); the
        // legacy Baseplate Space component is migrated on load.
        const auto rs = crumblt::ecs::room_settings_or_default(*registry);
        size_t occupants = 0;
        for (auto e : registry->view<const crumblt::ecs::Avatar>()) { (void)e; ++occupants; }
        const std::string persistence = project->current_path.empty()
            ? "unsaved project" : ("saved to " + project->current_path);
        info("Space: " + rs.name + " (" + rs.space_id + ") in Workspace");
        info("  Gravity: " + fmt_vec(rs.gravity));
        info("  Bounds: min " + fmt_vec(rs.bounds_min) + " max " + fmt_vec(rs.bounds_max));
        info("  Max Occupants: " + std::to_string(rs.max_occupants) + ", current occupant entities: " + std::to_string(occupants));
        info("  Interest Radius: " + std::to_string(rs.interest_radius));
        info("  Tick Rate: 20 Hz server simulation / 60 Hz editor");
        info("  Persistence: " + persistence + " (room_name=" + project->room_name + ")");
        return;
    }
    if (cmd == "entities" || cmd == "list") {
        auto view = registry->view<const crumblt::ecs::Transform>();
        if (view.size() == 0) {
            output("No entities.");
            return;
        }
        std::vector<entt::entity> entities(view.begin(), view.end());
        std::sort(entities.begin(), entities.end(), [](entt::entity a, entt::entity b) {
            return static_cast<uint32_t>(a) < static_cast<uint32_t>(b);
        });
        for (auto entity : entities) {
            const auto* tf = registry->try_get<crumblt::ecs::Transform>(entity);
            const std::string comps = join_strings(components_of(*registry, entity));
            output("#" + std::to_string(static_cast<uint32_t>(entity)) + " " +
                   entity_display_name(*registry, entity) + " [" + comps + "] @ " +
                   fmt_vec(tf ? tf->position : crumblt::math::Vec3{}));
        }
        return;
    }
    if (cmd == "inspect") {
        if (tokens.size() < 2) { error("Usage: inspect <name|id>"); return; }
        const entt::entity entity = find_entity(tokens[1]);
        if (entity == entt::null) { error("Entity not found: " + tokens[1]); return; }
        info("Entity #" + std::to_string(static_cast<uint32_t>(entity)) + " " +
             entity_display_name(*registry, entity));
        info("  Components: " + join_strings(components_of(*registry, entity)));
        if (const auto* n = registry->try_get<crumblt::ecs::Name>(entity)) {
            info("  Name: " + n->value);
        }
        if (const auto* tf = registry->try_get<crumblt::ecs::Transform>(entity)) {
            const auto euler = quat_to_euler_deg(tf->rotation);
            info("  Transform: pos=" + fmt_vec(tf->position) + " euler_deg=" + fmt_vec(euler) +
                 " quat=(" + fmt_float(tf->rotation.x, 4) + ", " + fmt_float(tf->rotation.y, 4) + ", " +
                 fmt_float(tf->rotation.z, 4) + ", " + fmt_float(tf->rotation.w, 4) + ") scale=" +
                 fmt_vec(tf->scale));
        }
        if (const auto* m = registry->try_get<crumblt::ecs::Mesh>(entity)) {
            info("  Mesh: asset=" + m->mesh_asset + " material=" + m->material_id +
                 " tint=" + fmt_vec(m->tint_color) +
                 " visible=" + (m->is_visible ? "true" : "false") +
                 " cast_shadows=" + (m->cast_shadows ? "true" : "false"));
        }
        if (const auto* a = registry->try_get<crumblt::ecs::Avatar>(entity)) {
            info("  Avatar: user_id=" + a->user_id + " username=" + a->username +
                 " peer_id=" + std::to_string(a->peer_id) + " eye_height=" + fmt_float(a->eye_height) +
                 " grounded=" + (a->is_grounded ? "true" : "false"));
        }
        if (const auto* s = registry->try_get<crumblt::ecs::Script>(entity)) {
            std::string source = s->script_source;
            std::string one_line;
            for (char c : source) one_line += (c == '\n' ? ' ' : (c == '\r' ? ' ' : c));
            info("  Script: module=" + s->module_path + " source_bytes=" + std::to_string(source.size()) +
                 " fuel_limit=" + std::to_string(s->fuel_limit) +
                 " active=" + (s->is_active ? "true" : "false") +
                 " tick_interval=" + std::to_string(s->tick_interval));
            if (!source.empty()) info("    source: " + one_line);
        }
        if (const auto* sp = registry->try_get<crumblt::ecs::Space>(entity)) {
            info("  Space: id=" + sp->space_id + " name=" + sp->name + " gravity=" + fmt_vec(sp->gravity) +
                 " bounds_min=" + fmt_vec(sp->bounds_min) + " bounds_max=" + fmt_vec(sp->bounds_max) +
                 " max_occupants=" + std::to_string(sp->max_occupants));
        }
        return;
    }
    if (cmd == "components") {
        if (tokens.size() < 2) { error("Usage: components <name|id>"); return; }
        const entt::entity entity = find_entity(tokens[1]);
        if (entity == entt::null) { error("Entity not found: " + tokens[1]); return; }
        output("Components: " + join_strings(components_of(*registry, entity)));
        return;
    }

    // --- Selection / Gizmo ------------------------------------------------
    if (cmd == "select") {
        if (tokens.size() < 2) { error("Usage: select <name|id>"); return; }
        const entt::entity entity = find_entity(tokens[1]);
        if (entity == entt::null) { error("Entity not found: " + tokens[1]); return; }
        *selected_entity = entity;
        if (hovered_entity) *hovered_entity = entt::null;
        info("Selected #" + std::to_string(static_cast<uint32_t>(entity)) + " " +
             entity_display_name(*registry, entity));
        return;
    }
    if (cmd == "deselect") {
        *selected_entity = entt::null;
        if (hovered_entity) *hovered_entity = entt::null;
        info("Selection cleared.");
        return;
    }
    if (cmd == "selection") {
        if (*selected_entity != entt::null && registry->valid(*selected_entity)) {
            info("Selected: #" + std::to_string(static_cast<uint32_t>(*selected_entity)) + " " +
                 entity_display_name(*registry, *selected_entity));
        } else {
            info("No entity selected.");
        }
        return;
    }
    if (cmd == "focus") {
        if (tokens.size() < 2) { error("Usage: focus <name|id>"); return; }
        const entt::entity entity = find_entity(tokens[1]);
        if (entity == entt::null) { error("Entity not found: " + tokens[1]); return; }
        const auto* tf = registry->try_get<crumblt::ecs::Transform>(entity);
        if (!tf) { error("Entity has no Transform: " + tokens[1]); return; }
        crumblt::math::Vec3 offset = camera->pos - camera->target;
        if (offset.length() < 0.1f) offset = crumblt::math::Vec3(5.0f, 3.5f, 7.0f);
        camera->target = tf->position;
        camera->pos = tf->position + offset;
        info("Focused camera on " + entity_display_name(*registry, entity) + " at " + fmt_vec(tf->position));
        return;
    }
    if (cmd == "gizmo") {
        if (tokens.size() == 1) {
            const char* op = gizmo->operation == ImGuizmo::TRANSLATE ? "move" :
                (gizmo->operation == ImGuizmo::ROTATE ? "rotate" : "scale");
            const char* mode = gizmo->mode == ImGuizmo::WORLD ? "world" : "local";
            info(std::string("Gizmo: operation=") + op + " mode=" + mode +
                 " enabled=" + (gizmo->enabled ? "true" : "false") +
                 " snap=" + (gizmo->snap ? "true" : "false"));
            return;
        }
        const std::string arg = lower_copy(tokens[1]);
        if (arg == "move" || arg == "translate") gizmo->operation = ImGuizmo::TRANSLATE;
        else if (arg == "rotate") gizmo->operation = ImGuizmo::ROTATE;
        else if (arg == "scale") gizmo->operation = ImGuizmo::SCALE;
        else if (arg == "world" || arg == "global") gizmo->mode = ImGuizmo::WORLD;
        else if (arg == "local") gizmo->mode = ImGuizmo::LOCAL;
        else if (arg == "on") gizmo->enabled = true;
        else if (arg == "off") gizmo->enabled = false;
        else if (arg == "snap") {
            if (tokens.size() >= 3) {
                const std::string v = lower_copy(tokens[2]);
                if (v == "on" || v == "true" || v == "1") gizmo->snap = true;
                else if (v == "off" || v == "false" || v == "0") gizmo->snap = false;
                else { error("Usage: gizmo snap on|off"); return; }
            } else {
                gizmo->snap = !gizmo->snap;
            }
        } else {
            error("Usage: gizmo [move|rotate|scale|world|local|on|off|snap on|off]");
            return;
        }
        const char* op = gizmo->operation == ImGuizmo::TRANSLATE ? "move" :
            (gizmo->operation == ImGuizmo::ROTATE ? "rotate" : "scale");
        const char* mode = gizmo->mode == ImGuizmo::WORLD ? "world" : "local";
        info(std::string("Gizmo set: operation=") + op + " mode=" + mode +
             " enabled=" + (gizmo->enabled ? "true" : "false") +
             " snap=" + (gizmo->snap ? "true" : "false"));
        return;
    }

    // --- Mutation / Editing -----------------------------------------------
    if (cmd == "spawn") {
        if (!require_edit()) return;
        if (tokens.size() < 2) { error("Usage: spawn <mesh> [name] [pos]"); return; }
        const std::string mesh_spec = tokens[1];
        const std::string lower_mesh = lower_copy(mesh_spec);
        std::string mesh_path = mesh_spec;
        if (lower_mesh == "cube" || lower_mesh == "box") mesh_path = "models/primitive_cube.obj";
        else if (lower_mesh == "orb" || lower_mesh == "sphere") mesh_path = "models/orb.obj";
        else if (lower_mesh == "pyramid") mesh_path = "models/pyramid.obj";
        else if (lower_mesh == "capsule") mesh_path = "models/capsule.obj";

        std::string requested_name;
        size_t idx = 2;
        crumblt::math::Vec3 position(camera->target.x, 0.5f, camera->target.z);
        if (idx < tokens.size()) {
            crumblt::math::Vec3 parsed;
            size_t consumed = 0;
            const bool first_is_pos = parse_vec3_tokens(tokens, idx, parsed, consumed);
            if (first_is_pos) {
                position = parsed;
                idx += consumed;
            } else {
                requested_name = tokens[idx++];
                if (idx < tokens.size()) {
                    if (!parse_vec3_tokens(tokens, idx, parsed, consumed)) {
                        error("Invalid position. Use x y z or \"x,y,z\".");
                        return;
                    }
                    position = parsed;
                    idx += consumed;
                }
            }
        }
        if (idx < tokens.size()) warn("Ignoring extra spawn arguments.");

        entt::entity entity = entt::null;
        if (crumblt::assets::is_model_path(mesh_path)) {
            AssetCache::ModelEntry* entry = assets->get_model(mesh_path);
            if (!entry || !entry->loaded) {
                error("Model not found or not loadable: " + mesh_path);
                return;
            }
            entity = place_model_entity(*registry, *assets, mesh_path, position, *project, *selected_entity);
            if (entity != entt::null && !requested_name.empty()) {
                rename_entity(*registry, entity, requested_name);
            }
        } else {
            std::string base = std::filesystem::path(mesh_path).stem().string();
            if (base.empty()) base = "Entity";
            const std::string name = requested_name.empty()
                ? unique_entity_name(*registry, base) : sanitize_entity_name(requested_name);
            entity = create_named_entity(*registry, name, position);
            registry->emplace<crumblt::ecs::Mesh>(entity, mesh_path, "materials/default.mat");
            registry->emplace<crumblt::ecs::BoxCollider>(entity);
            *selected_entity = entity;
            project->dirty = true;
            project->status_message = "Spawned " + name;
        }
        if (entity == entt::null) {
            error("Failed to spawn entity.");
            return;
        }
        if (hovered_entity) *hovered_entity = entt::null;
        info("Spawned #" + std::to_string(static_cast<uint32_t>(entity)) + " " +
             entity_display_name(*registry, entity) + " mesh=" + mesh_path + " at " + fmt_vec(position));
        return;
    }
    if (cmd == "delete") {
        if (!require_edit()) return;
        if (tokens.size() < 2) { error("Usage: delete <name|id> [--force]"); return; }
        const entt::entity entity = find_entity(tokens[1]);
        if (entity == entt::null) { error("Entity not found: " + tokens[1]); return; }
        const std::string name = entity_display_name(*registry, entity);
        if (!confirm_destructive("delete entity '" + name + "'")) return;
        if (*selected_entity == entity) *selected_entity = entt::null;
        if (hovered_entity && *hovered_entity == entity) *hovered_entity = entt::null;
        delete_entity(*registry, entity);
        project->dirty = true;
        project->status_message = "Deleted " + name;
        info("Deleted #" + std::to_string(static_cast<uint32_t>(entity)) + " " + name);
        return;
    }
    if (cmd == "rename") {
        if (!require_edit()) return;
        if (tokens.size() < 3) { error("Usage: rename <name|id> <new>"); return; }
        const entt::entity entity = find_entity(tokens[1]);
        if (entity == entt::null) { error("Entity not found: " + tokens[1]); return; }
        std::string new_name;
        for (size_t i = 2; i < tokens.size(); ++i) {
            if (i > 2) new_name += ' ';
            new_name += tokens[i];
        }
        new_name = sanitize_entity_name(new_name);
        if (new_name.empty()) { error("New name is empty."); return; }
        const std::string before = entity_display_name(*registry, entity);
        rename_entity(*registry, entity, new_name);
        project->dirty = true;
        info("Renamed '" + before + "' -> '" + new_name + "'");
        return;
    }
    if (cmd == "move" || cmd == "rotate" || cmd == "scale") {
        if (!require_edit()) return;
        if (tokens.size() < 5) {
            error("Usage: " + cmd + " <name|id> <x> <y> <z>");
            return;
        }
        const entt::entity entity = find_entity(tokens[1]);
        if (entity == entt::null) { error("Entity not found: " + tokens[1]); return; }
        auto* tf = registry->try_get<crumblt::ecs::Transform>(entity);
        if (!tf) { error("Entity has no Transform."); return; }
        crumblt::math::Vec3 v;
        size_t consumed = 0;
        if (!parse_vec3_tokens(tokens, 2, v, consumed)) {
            error("Invalid vector. Use x y z.");
            return;
        }
        if (cmd == "move") tf->position = v;
        else if (cmd == "rotate") tf->rotation = euler_deg_to_quat(v);
        else tf->scale = v;
        project->dirty = true;
        info("Updated " + entity_display_name(*registry, entity) + " " + cmd + " -> " + fmt_vec(v));
        return;
    }
    if (cmd == "attach") {
        if (!require_edit()) return;
        if (tokens.size() < 3) { error("Usage: attach <name|id> <component>"); return; }
        const entt::entity entity = find_entity(tokens[1]);
        if (entity == entt::null) { error("Entity not found: " + tokens[1]); return; }
        const std::string comp = lower_copy(tokens[2]);
        bool already = false;
        if (comp == "name") {
            if (registry->try_get<crumblt::ecs::Name>(entity)) already = true;
            else registry->emplace<crumblt::ecs::Name>(entity, entity_display_name(*registry, entity));
            {
                // Slice 3.5: placement matrix on attach (no silent fallback).
                const auto* pl0 = registry->try_get<crumblt::ecs::Placement>(entity);
                const std::string svc0 = pl0 ? crumblt::ecs::canonical_service_name(pl0->service) : std::string("Workspace");
                const std::string path0 = "entities/" + entity_display_name(*registry, entity);
                const bool want_mesh = comp == "mesh";
                const bool want_avatar = comp == "avatar";
                const bool has_sun0 = registry->try_get<crumblt::ecs::SunField>(entity) != nullptr;
                const bool has_post0 = registry->try_get<crumblt::ecs::PostEffect>(entity) != nullptr;
                const std::string perr = crumblt::ecs::validate_service_placement(
                    svc0, comp == "transform", want_mesh, want_avatar, comp == "script", path0, has_sun0, has_post0);
                if (!perr.empty()) { error(perr + " (attach rejected)"); return; }
                if (comp == "script") {
                    const std::string cerr = crumblt::ecs::validate_script_context_placement(
                        crumblt::ecs::ScriptContext::Server, svc0, path0, true);
                    if (!cerr.empty()) { error(cerr + " (attach rejected; Server default)"); return; }
                }
            }
        } else if (comp == "transform") {
            if (registry->try_get<crumblt::ecs::Transform>(entity)) already = true;
            else registry->emplace<crumblt::ecs::Transform>(entity, crumblt::math::Vec3(0.0f, 0.5f, 0.0f));
        } else if (comp == "mesh") {
            if (registry->try_get<crumblt::ecs::Mesh>(entity)) already = true;
            else {
                registry->emplace<crumblt::ecs::Mesh>(entity);
                if (!registry->try_get<crumblt::ecs::BoxCollider>(entity)) {
                    registry->emplace<crumblt::ecs::BoxCollider>(entity);
                }
            }
        } else if (comp == "avatar") {
            if (registry->try_get<crumblt::ecs::Avatar>(entity)) already = true;
            else registry->emplace<crumblt::ecs::Avatar>(entity, "user-local", "Creator", 0);
        } else if (comp == "script") {
            if (registry->try_get<crumblt::ecs::Script>(entity)) already = true;
            else registry->emplace<crumblt::ecs::Script>(entity);
        } else if (comp == "space") {
            if (registry->try_get<crumblt::ecs::Space>(entity)) already = true;
            else registry->emplace<crumblt::ecs::Space>(entity);
        } else {
            error("Unknown component '" + tokens[2] + "'. Use Name/Transform/Mesh/Avatar/Script/Space.");
            return;
        }
        if (already) {
            info(entity_display_name(*registry, entity) + " already has " + tokens[2]);
        } else {
            project->dirty = true;
            info("Attached " + tokens[2] + " to " + entity_display_name(*registry, entity));
        }
        return;
    }
    if (cmd == "detach") {
        if (!require_edit()) return;
        if (tokens.size() < 3) { error("Usage: detach <name|id> <component>"); return; }
        const entt::entity entity = find_entity(tokens[1]);
        if (entity == entt::null) { error("Entity not found: " + tokens[1]); return; }
        const std::string comp = lower_copy(tokens[2]);
        if (comp == "transform") {
            // Amendment §4(a): a container (no Mesh, or parent of others) may
            // drop its Transform and pass its parent's world transform through.
            // A Workspace leaf prop keeps its Transform.
            const bool has_mesh = registry->try_get<crumblt::ecs::Mesh>(entity) != nullptr;
            bool is_parent = false;
            if (const auto* pl = registry->try_get<crumblt::ecs::Placement>(entity)) (void)pl;
            registry->view<const crumblt::ecs::Placement>().each([&](const crumblt::ecs::Placement& p){ if (p.has_parent && p.parent_id == static_cast<uint32_t>(entity)) is_parent = true; });
            if (has_mesh && !is_parent) {
                error("Transform is required on a Workspace leaf prop; detach Transform is containers only.");
                return;
            }
            if (registry->remove<crumblt::ecs::Transform>(entity) == 0) { warn(entity_display_name(*registry, entity) + " has no Transform component."); return; }
            project->dirty = true;
            info("Detached Transform from " + entity_display_name(*registry, entity) + " (container passthrough).");
            return;
        }
        bool removed = false;
        if (comp == "name") { removed = registry->remove<crumblt::ecs::Name>(entity) > 0; }
        else if (comp == "mesh") {
            removed = registry->remove<crumblt::ecs::Mesh>(entity) > 0;
            registry->remove<crumblt::ecs::BoxCollider>(entity);
        }
        else if (comp == "avatar") { removed = registry->remove<crumblt::ecs::Avatar>(entity) > 0; }
        else if (comp == "script") { removed = registry->remove<crumblt::ecs::Script>(entity) > 0; }
        else if (comp == "space") { removed = registry->remove<crumblt::ecs::Space>(entity) > 0; }
        else {
            error("Unknown component '" + tokens[2] + "'. Use Name/Mesh/Avatar/Script/Space.");
            return;
        }
        if (!removed) {
            warn(entity_display_name(*registry, entity) + " has no " + tokens[2] + " component.");
        } else {
            project->dirty = true;
            info("Detached " + tokens[2] + " from " + entity_display_name(*registry, entity));
        }
        return;
    }


    // --- Animated Avatars (M4) ----------------------------------------------
    if (cmd == "avatar") {
        const std::string sub = tokens.size() > 1 ? lower_copy(tokens[1]) : std::string("info");
        if (sub == "clips") {
            if (tokens.size() < 3) { error("Usage: avatar clips <asset>"); return; }
            const std::string asset = tokens[2];
            std::vector<std::string> names = crumblt::avatar::AvatarRenderer::model_clip_names(asset);
            bool used_alt = false;
            if (names.empty() && asset.rfind("assets/", 0) != 0 && asset.rfind("models/", 0) != 0) {
                names = crumblt::avatar::AvatarRenderer::model_clip_names("assets/models/" + asset);
                used_alt = !names.empty();
            } else if (names.empty() && asset.rfind("models/", 0) == 0) {
                names = crumblt::avatar::AvatarRenderer::model_clip_names("assets/" + asset);
                used_alt = !names.empty();
            }
            if (names.empty()) { error("No rigged clips for asset: " + asset); return; }
            info("Clips (" + std::to_string(names.size()) + ") for " + (used_alt ? std::string("assets/models/") + asset : asset) + ":");
            for (const auto& n : names) info("  " + n);
            return;
        }
        if (sub == "info" || sub == "bones" || sub == "play" || sub == "stop") {
            if (tokens.size() < 3 || (sub == "play" && tokens.size() < 4)) {
                error("Usage: avatar " + sub + " <name|id>" + (sub == "play" ? " <clip> [speed]" : ""));
                return;
            }
            const entt::entity entity = find_entity(tokens[2]);
            if (entity == entt::null) { error("Entity not found: " + tokens[2]); return; }
            const uint32_t eid = static_cast<uint32_t>(entity);
            const std::string ename = entity_display_name(*registry, entity);
            auto* avatar = registry->try_get<crumblt::ecs::Avatar>(entity);
            auto* ap = registry->try_get<crumblt::ecs::AvatarAppearance>(entity);
            auto* an = registry->try_get<crumblt::ecs::AvatarAnimator>(entity);
            if (!avatar && !ap && !an) {
                error("Entity has no Avatar/AvatarAppearance/AvatarAnimator: " + ename);
                return;
            }
            if (sub == "info") {
                const std::string asset = ap ? ap->model_asset : std::string{};
                const std::string hash = ap ? ap->model_hash : std::string{};
                std::string err;
                std::vector<std::string> clips;
                const bool ok = !asset.empty() &&
                    crumblt::avatar::AvatarRenderer::model_available(asset, hash, &err, &clips);
                info("Avatar #" + std::to_string(eid) + " '" + ename + "'");
                info("  model_asset: " + (asset.empty() ? std::string("(capsule fallback)") : asset));
                info("  model_hash: " + (hash.empty() ? std::string("(none)") : hash));
                if (!asset.empty()) info(std::string("  asset: ") + (ok ? std::string("ok") : ("ERROR: " + err)));
                if (ap) {
                    info("  scale: " + std::to_string(ap->scale) + " height: " + std::to_string(ap->height));
                }
                if (an) {
                    info("  animator.current_clip: " + (an->current_clip.empty() ? std::string("(locomotion)") : an->current_clip));
                    info("  animator.locomotion_state: " + std::to_string(an->locomotion_state) +
                         " speed: " + std::to_string(an->speed) + (an->loop ? " loop" : " once") +
                         (an->paused ? " paused" : ""));
                    info("  animator.queued_one_shot: " + (an->queued_one_shot.empty() ? std::string("(none)") : an->queued_one_shot));
                }
                if (auto* rt = crumblt::avatar::shared_renderer().runtime_for(eid)) {
                    info("  runtime.active_clip: " + rt->active_clip_name() +
                         " time: " + std::to_string(rt->active_clip_time()) +
                         " state: " + std::string(crumblt::avatar::locomotion_state_name(rt->locomotion_state())) +
                         (rt->preview_active() ? " [preview pinned]" : ""));
                }
                if (project) {
                    const auto& pv = project->avatar_preview;
                    if (static_cast<uint32_t>(pv.preview_entity) == eid) {
                        info("  preview: clip=" + pv.clip + " time=" + std::to_string(pv.time) +
                             (pv.playing ? " playing" : " paused") + (pv.loop ? " loop" : " once") +
                             (pv.show_bones && static_cast<uint32_t>(pv.bones_entity) == eid ? " bones" : ""));
                    }
                }
                if (!clips.empty()) info("  clips (" + std::to_string(clips.size()) + "): " + join_strings(clips));
                return;
            }
            if (!require_edit()) return;
            if (sub == "play") {
                if (!ap || ap->model_asset.empty()) {
                    error("Entity has no animated AvatarAppearance model: " + ename);
                    return;
                }
                const std::string clip = tokens[3];
                float speed = 1.0f;
                if (tokens.size() > 4) {
                    try { speed = std::stof(tokens[4]); } catch (...) { speed = 1.0f; }
                }
                if (!std::isfinite(speed) || speed <= 0.0f) speed = 1.0f;
                speed = std::max(0.1f, std::min(5.0f, speed));
                const std::vector<std::string> names = crumblt::avatar::AvatarRenderer::model_clip_names(ap->model_asset);
                if (!names.empty()) {
                    bool known = false;
                    for (const auto& n : names) {
                        if (lower_copy(n) == lower_copy(clip)) { known = true; break; }
                    }
                    if (!known) {
                        warn("Clip '" + clip + "' not found in " + ap->model_asset + "; play refused.");
                        return;
                    }
                }
                if (!an) an = &registry->emplace<crumblt::ecs::AvatarAnimator>(entity, crumblt::avatar::default_avatar_animator());
                an->current_clip = clip;
                an->speed = speed;
                an->loop = true;
                an->paused = false;
                an->clip_time = 0.0f;
                if (project) {
                    auto& pv = project->avatar_preview;
                    pv.preview_entity = entity;
                    pv.clip = clip;
                    pv.time = 0.0f;
                    pv.speed = speed;
                    pv.loop = true;
                    pv.playing = true;
                }
                project->dirty = true;
                info("Playing clip '" + clip + "' on #" + std::to_string(eid) + " " + ename +
                     " at " + std::to_string(speed) + "x (preview pinned).");
                return;
            }
            if (sub == "stop") {
                if (an) { an->current_clip.clear(); an->clip_time = 0.0f; }
                if (project) {
                    auto& pv = project->avatar_preview;
                    if (static_cast<uint32_t>(pv.preview_entity) == eid) {
                        pv.clip = "Idle";
                        pv.time = 0.0f;
                        pv.playing = true;
                    }
                }
                project->dirty = true;
                info("Stopped preview/override on #" + std::to_string(eid) + " " + ename + ".");
                return;
            }
            if (sub == "bones") {
                if (!project) { error("No project state available."); return; }
                auto& pv = project->avatar_preview;
                if (pv.show_bones && static_cast<uint32_t>(pv.bones_entity) == eid) {
                    pv.show_bones = false;
                    pv.bones_entity = entt::null;
                    info("Bones overlay off.");
                } else {
                    pv.bones_entity = entity;
                    pv.show_bones = true;
                    if (static_cast<uint32_t>(pv.preview_entity) != eid) {
                        pv.preview_entity = entity;
                        pv.time = 0.0f;
                    }
                    info("Bones overlay on for #" + std::to_string(eid) + " " + ename + ".");
                }
                return;
            }
        }
        error("Usage: avatar <info|clips|play|stop|bones> ...");
        return;
    }

    // --- Scripting / WASM --------------------------------------------------
    if (cmd == "script") {
        cmd_script(tokens, force, trimmed);
        return;
    }
    if (cmd == "tick") {
        cmd_tick(tokens);
        return;
    }

    // --- Room / Persistence -------------------------------------------------
    if (cmd == "room") {
        if (tokens.size() > 1 && lower_copy(tokens[1]) == "package") {
            std::string name;
            for (size_t i = 2; i < tokens.size(); ++i) {
                if (!name.empty()) name += ' ';
                name += tokens[i];
            }
            if (name.empty()) name = project->room_name.empty() ? project->project_name : project->room_name;
            if (name.empty()) name = "Room-Alpha";
            const std::string stem = sanitize_file_stem(name);
            const std::string out_dir = std::string(kRoomsDirectory) + "/packages/" + (stem.empty() ? std::string("room") : stem);
            std::vector<crumblt::studio_publish::RoomPackageAsset> assets;
            std::string err;
            if (!crumblt::studio_publish::write_room_package(
                    *registry, name, out_dir, &assets, err,
                    project ? &project->starter_gui : nullptr)) {
                error("Room package failed: " + err);
                return;
            }
            info("Packaged room '" + name + "' -> " + out_dir);
            info("  room: " + stem + ".json");
            for (const auto& a : assets) info("  asset " + a.path + " sha256=" + a.sha256);
            if (assets.empty()) info("  (no avatar assets referenced)");
            return;
        }
        if (tokens.size() > 1 && lower_copy(tokens[1]) != "info") {
            if (!require_edit()) return;
            std::string raw;
            for (size_t i = 1; i < tokens.size(); ++i) {
                if (i > 1) raw += ' ';
                raw += tokens[i];
            }
            std::error_code ec;
            std::string resolved;
            std::filesystem::path candidates[4] = {
                std::filesystem::path(raw),
                std::filesystem::path(kRoomsDirectory) / raw,
                std::filesystem::path(kRoomsDirectory) / (raw + ".json"),
                std::filesystem::path(raw + ".json")
            };
            for (const auto& candidate : candidates) {
                if (std::filesystem::exists(candidate, ec) && std::filesystem::is_regular_file(candidate, ec)) {
                    resolved = candidate.generic_string();
                    break;
                }
            }
            if (resolved.empty()) {
                error("Room not found: " + raw);
            } else if (confirm_destructive("load room '" + resolved + "' and replace the current scene")) {
                std::string err;
                if (load_project_from_file(*project, *registry, *selected_entity, resolved, err)) {
                    *selected_entity = entt::null;
                    if (hovered_entity) *hovered_entity = entt::null;
                    info("Loaded room " + resolved);
                } else {
                    error(err);
                }
            }
            return;
        }
        info("Project: " + project->project_name + " (" + project->room_name + ")");
        info("Path: " + (project->current_path.empty() ? std::string("<unsaved>") : project->current_path));
        info("Dirty: " + std::string(project->dirty ? "true" : "false"));
        info("Entities: " + std::to_string(registry->storage<crumblt::ecs::Transform>().size()));
        info("Autosave: " + std::string(autosave_enabled ? "on" : "off") + " (60s interval for saved projects)");
        const std::vector<std::string> files = list_project_files();
        info("Saved rooms (" + std::to_string(files.size()) + "):");
        for (const auto& file : files) info("  " + file);
        return;
    }
    if (cmd == "save") {
        if (!require_edit()) return;
        std::string path;
        if (tokens.size() > 1) {
            for (size_t i = 1; i < tokens.size(); ++i) {
                if (i > 1) path += ' ';
                path += tokens[i];
            }
        }
        if (path.empty()) {
            if (!project->current_path.empty()) {
                path = project->current_path;
            } else {
                std::string stem = sanitize_file_stem(project->project_name);
                if (stem.empty() || stem == "Untitled Project") stem = "my_room";
                path = std::string(kRoomsDirectory) + "/" + stem + ".json";
            }
        } else if (std::filesystem::path(path).extension().empty()) {
            path += ".json";
        }
        // Any folder is fine now (mirrors the Save modal's choosable
        // folder); the only hard rule is .json, matching the format
        // `save <path>.json`. Parent folders are created on save.
        if (!std::filesystem::path(path).has_filename() ||
            std::filesystem::path(path).extension().string() != ".json") {
            error("Save blocked: path must end with .json (e.g. save myroom.json or save C:/rooms/myroom.json).");
            return;
        }
        std::string err;
        if (save_project_to_file(*project, *registry, path, err)) {
            info("Saved " + path);
        } else {
            error(err);
        }
        return;
    }
    if (cmd == "load") {
        if (!require_edit()) return;
        if (tokens.size() < 2) { error("Usage: load <path> [--force]"); return; }
        std::string raw;
        for (size_t i = 1; i < tokens.size(); ++i) {
            if (i > 1) raw += ' ';
            raw += tokens[i];
        }
        std::string resolved = raw;
        std::error_code ec;
        if (!std::filesystem::exists(resolved, ec)) {
            std::filesystem::path candidate = std::filesystem::path(kRoomsDirectory) / raw;
            if (std::filesystem::exists(candidate, ec)) resolved = candidate.generic_string();
            else if (std::filesystem::exists(candidate.string() + ".json", ec)) resolved = candidate.string() + ".json";
        }
        if (!confirm_destructive("load '" + resolved + "' and replace the current scene")) return;
        std::string err;
        if (load_project_from_file(*project, *registry, *selected_entity, resolved, err)) {
            *selected_entity = entt::null;
            if (hovered_entity) *hovered_entity = entt::null;
            info("Loaded " + resolved);
        } else {
            error(err);
        }
        return;
    }
    if (cmd == "new") {
        if (!require_edit()) return;
        if (!confirm_destructive("create a new starter project and discard the current scene")) return;
        create_new_project(*project, *registry, *selected_entity);
        *selected_entity = entt::null;
        if (hovered_entity) *hovered_entity = entt::null;
        info("New project created (starter room template).");
        return;
    }
    if (cmd == "autosave") {
        if (tokens.size() == 1) {
            info(std::string("Autosave is ") + (autosave_enabled ? "on" : "off") +
                 " (60s interval for saved projects).");
            return;
        }
        const std::string value = lower_copy(tokens[1]);
        if (value == "on" || value == "true" || value == "1") {
            autosave_enabled = true;
            autosave_timer = 0.0;
            info("Autosave enabled (60s interval for saved projects).");
        } else if (value == "off" || value == "false" || value == "0") {
            autosave_enabled = false;
            autosave_timer = 0.0;
            info("Autosave disabled.");
        } else {
            error("Usage: autosave [on|off]");
        }
        return;
    }

    // --- Play / Server Controls --------------------------------------------
    if (cmd == "play") {
        if (session->is_playing) {
            warn("Play Mode is already active.");
            return;
        }
        if (project) {
            session->starter_gui_json = serialize_starter_gui(*project);
            session->starter_gui_revision = project->gui_revision;
        }
        start_play_mode(*session, *registry, script_capabilities);
        if (session->is_playing) {
            std::string script_desc = "none";
            if (session->script_specs.size() == 1) {
                const auto& spec = session->script_specs[0];
                script_desc = spec.inline_script ? "inline script_source"
                    : spec.source_path;
            } else if (session->script_specs.size() > 1) {
                script_desc = std::to_string(session->script_specs.size()) + " scripts (";
                for (size_t i = 0; i < session->script_specs.size(); ++i) {
                    if (i > 0) script_desc += ", ";
                    const auto& spec = session->script_specs[i];
                    script_desc += spec.inline_script ? "inline script_source"
                        : spec.source_path;
                }
                script_desc += ")";
            }
            info("Play Mode started on port " + std::to_string(session->port) +
                 " (WASM script: " + script_desc + ").");
        } else {
            error("Play Mode failed to start.");
        }
        return;
    }
    if (cmd == "stop") {
        if (!session->is_playing && !session->server_thread.joinable() && !session->client_host) {
            warn("Play Mode is not active.");
            return;
        }
        stop_play_mode(*session, registry);
        if (*selected_entity != entt::null && !registry->valid(*selected_entity)) {
            *selected_entity = entt::null;
        }
        if (hovered_entity) *hovered_entity = entt::null;
        info("Play Mode stopped; edit scene restored.");
        return;
    }
    if (cmd == "restart") {
        if (session->is_playing) stop_play_mode(*session, registry);
        if (project) {
            session->starter_gui_json = serialize_starter_gui(*project);
            session->starter_gui_revision = project->gui_revision;
        }
        start_play_mode(*session, *registry, script_capabilities);
        if (session->is_playing) info("Play Mode restarted on port " + std::to_string(session->port) + ".");
        else error("Play Mode restart failed.");
        return;
    }
    if (cmd == "time") {
        const double uptime = std::chrono::duration<double>(
            std::chrono::steady_clock::now() - start_time).count();
        info("Uptime: " + fmt_float(static_cast<float>(uptime), 1) + " s");
        info("Frames: " + std::to_string(frame_count) + ", FPS: " + fmt_float(fps, 1) +
             ", frame_ms: " + fmt_float(frame_ms, 2));
        info(std::string("Play Mode: ") + (session->is_playing ? "active" : "inactive") +
             ", server_tick=" + std::to_string(session->server_tick.load()) +
             ", script_ticks=" + std::to_string(session->script_ticks.load()) +
             ", script_errors=" + std::to_string(session->script_errors.load()));
        return;
    }
    if (cmd == "gravity") {
        if (!require_edit()) return;
        if (tokens.size() < 5) { error("Usage: gravity <x> <y> <z>"); return; }
        crumblt::math::Vec3 g;
        size_t consumed = 0;
        if (!parse_vec3_tokens(tokens, 2, g, consumed) || !is_finite_vec(g)) {
            error("Invalid gravity vector. Use x y z.");
            return;
        }
        auto& rs = crumblt::ecs::room_settings_ctx(*registry);
        rs.gravity = g;
        if (project) project->room_settings.gravity = g;
        for (auto [entity, space] : registry->view<crumblt::ecs::Space>().each()) {
            (void)entity;
            space.gravity = g;
        }
        if (project) project->dirty = true;
        info("Updated gravity to " + fmt_vec(g) + " in Workspace space settings.");
        return;
    }
    if (cmd == "perf") {
        size_t memory_bytes = 0;
#ifdef _WIN32
        PROCESS_MEMORY_COUNTERS pmc{};
        if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) {
            memory_bytes = static_cast<size_t>(pmc.WorkingSetSize);
        }
#endif
        info("Perf: fps=" + fmt_float(fps, 1) + " frame_ms=" + fmt_float(frame_ms, 2) +
             " frames=" + std::to_string(frame_count) +
             " draw_calls=" + std::to_string(draw_calls) +
             " entities=" + std::to_string(registry->storage<crumblt::ecs::Transform>().size()));
        info("  memory_mb=" + fmt_float(static_cast<float>(memory_bytes) / (1024.0f * 1024.0f), 2) +
             " script_modules=" + std::to_string(script_modules.size()) +
             " wasm_fuel_limit=" + std::to_string(session->script_fuel_limit) +
             " wasm_ticks=" + std::to_string(session->script_ticks.load()) +
             " wasm_errors=" + std::to_string(session->script_errors.load()) +
             " playing=" + (session->is_playing ? "true" : "false"));
        return;
    }

    // --- Validation ----------------------------------------------------------
    if (cmd == "validate") {
        cmd_validate();
        return;
    }
    if (cmd == "nancheck") {
        cmd_nancheck(tokens);
        return;
    }
    if (cmd == "gui") {
        cmd_gui(tokens, trimmed);
        return;
    }
    if (cmd == "plugins" || cmd == "plugin") {
        cmd_plugins(trimmed);
        return;
    }

    auto custom = custom_commands.find(cmd);
    if (custom != custom_commands.end()) {
        custom->second(*this, tokens);
        return;
    }
    error("Unknown command '" + tokens[0] + "'. Type 'help' for commands.");
}

void DeveloperConsole::cmd_script(const std::vector<std::string>& args, bool force, const std::string& raw_line) {
    (void)force;
    (void)raw_line;
    if (args.size() < 2) {
        error("Usage: script <list|load|unload|reload|attach|detach|validate|info|run> ...");
        return;
    }
    const std::string sub = lower_copy(args[1]);
    auto find_module = [&](const std::string& key) -> ScriptModuleInfo* {
        const std::string lower_key = lower_copy(key);
        for (auto& kv : script_modules) {
            if (lower_copy(kv.first) == lower_key ||
                lower_copy(kv.second.name) == lower_key ||
                kv.second.source_path == key || kv.second.path == key ||
                lower_copy(kv.second.source_path) == lower_key ||
                lower_copy(kv.second.path) == lower_key) {
                return &kv.second;
            }
        }
        return nullptr;
    };
    auto join_from = [&](size_t start) {
        std::string out;
        for (size_t i = start; i < args.size(); ++i) {
            if (i > start) out += ' ';
            out += args[i];
        }
        return out;
    };

    if (sub == "list") {
        if (script_modules.empty()) {
            info("No validated/loaded script modules.");
        } else {
            std::vector<std::string> keys;
            for (const auto& kv : script_modules) keys.push_back(kv.first);
            std::sort(keys.begin(), keys.end());
            for (const auto& key : keys) {
                const auto& info = script_modules.at(key);
                output("module " + info.name + " path=" + info.path +
                       " status=" + (info.validate_ok ? (info.loaded ? "loaded" : "validated") : "invalid") +
                       " exports=[" + join_strings(info.exports) + "]" +
                       (info.error.empty() ? "" : (" error=" + info.error)));
            }
        }
        size_t attached = 0;
        for (auto [entity, script] : registry->view<const crumblt::ecs::Script>().each()) {
            ++attached;
            output("entity #" + std::to_string(static_cast<uint32_t>(entity)) + " " +
                   entity_display_name(*registry, entity) +
                   " script=" + (script.module_path.empty() ? std::string("<inline>") : script.module_path) +
                   " active=" + (script.is_active ? "true" : "false") +
                   " tick_interval=" + std::to_string(script.tick_interval) +
                   " source_bytes=" + std::to_string(script.script_source.size()));
        }
        if (attached == 0) info("No entity Script components attached.");
        return;
    }
    if (sub == "load" || sub == "validate") {
        if (args.size() < 3) { error("Usage: script " + sub + " <path>"); return; }
        const std::string path = join_from(2);
        ScriptModuleInfo mod_info;
        const bool ok = validate_script_file(path, mod_info, sub == "load");
        drain_luau_output(mod_info);
        if (!ok) {
            error("Script validation failed for " + path + ": " + mod_info.error);
            return;
        }
        script_modules[mod_info.name] = mod_info;
        if (sub == "load") {
            info("Loaded module " + mod_info.name + " (" + mod_info.path + ") exports=[" +
                 join_strings(mod_info.exports) + "] fuel_limit=" + std::to_string(mod_info.fuel_limit));
        } else {
            info("Validated module " + mod_info.name + " (" + mod_info.path + ") exports=[" +
                 join_strings(mod_info.exports) + "] (not run)");
        }
        return;
    }
    if (sub == "unload") {
        if (args.size() < 3) { error("Usage: script unload <name>"); return; }
        ScriptModuleInfo* mod = find_module(args[2]);
        if (!mod) { error("Module not found: " + args[2]); return; }
        const std::string name = mod->name;
        const std::string mod_path = mod->source_path;
        size_t attached = 0;
        for (auto [entity, script] : registry->view<const crumblt::ecs::Script>().each()) {
            (void)entity;
            if (script.module_path == mod_path || script.module_path == mod->path) ++attached;
        }
        if (attached > 0) warn("Module is still attached to " + std::to_string(attached) + " entity(s).");
        script_modules.erase(name);
        info("Unloaded module " + name + ".");
        return;
    }
    if (sub == "reload") {
        if (script_modules.empty()) {
            for (auto [entity, script] : registry->view<const crumblt::ecs::Script>().each()) {
                (void)entity;
                if (script.module_path.empty()) continue;
                ScriptModuleInfo info;
                if (validate_script_file(script.module_path, info, true)) {
                    drain_luau_output(info);
                    script_modules[info.name] = info;
                }
            }
        }
        if (script_modules.empty()) {
            warn("No file-backed script modules to reload.");
        } else {
            std::vector<std::string> keys;
            for (const auto& kv : script_modules) keys.push_back(kv.first);
            for (const auto& key : keys) {
                ScriptModuleInfo old = script_modules[key];
                ScriptModuleInfo fresh;
                if (validate_script_file(old.source_path, fresh, old.loaded)) {
                    drain_luau_output(fresh);
                    script_modules[key] = fresh;
                    info("Reloaded module " + fresh.name + " exports=[" + join_strings(fresh.exports) + "]");
                } else {
                    fresh.source_path = old.source_path;
                    fresh.path = old.path;
                    fresh.name = old.name;
                    fresh.loaded = false;
                    script_modules[key] = fresh;
                    error("Reload failed for " + old.source_path + ": " + fresh.error);
                }
            }
        }
        if (session && session->is_playing) {
            queue_play_script_reload(*session, *registry);
            info("Play Mode script reload requested.");
        }
        return;
    }
    if (sub == "attach") {
        if (args.size() < 4) { error("Usage: script attach <name|id> <module>"); return; }
        if (session && session->is_playing) { error("Stop Play Mode first with 'stop'."); return; }
        const entt::entity entity = find_entity(args[2]);
        if (entity == entt::null) { error("Entity not found: " + args[2]); return; }
        const std::string module_arg = join_from(3);
        ScriptModuleInfo* mod = find_module(module_arg);
        if (!mod) {
            std::error_code ec;
            if (std::filesystem::exists(resolve_script_path_studio(module_arg), ec)) {
                ScriptModuleInfo mod_info;
                if (validate_script_file(module_arg, mod_info, true)) {
                    drain_luau_output(mod_info);
                    script_modules[mod_info.name] = mod_info;
                    mod = &script_modules[mod_info.name];
                } else {
                    error("Module validation failed: " + mod_info.error);
                    return;
                }
            } else {
                error("Module not found: " + module_arg + ". Use script load <path> first.");
                return;
            }
        }
        auto* script = registry->try_get<crumblt::ecs::Script>(entity);
        if (!script) script = &registry->emplace<crumblt::ecs::Script>(entity);
        script->module_path = mod->source_path;
        script->runtime = mod->runtime.empty() ? std::string("wasm") : mod->runtime;
        script->script_source.clear();
        script->is_active = true;
        script->tick_interval = std::max<uint32_t>(1u, script->tick_interval);
        if (script->fuel_limit < 10000) script->fuel_limit = 10000;
        project->dirty = true;
        info("Attached module " + mod->name + " to #" + std::to_string(static_cast<uint32_t>(entity)) +
             " " + entity_display_name(*registry, entity));
        return;
    }
    if (sub == "detach") {
        if (args.size() < 3) { error("Usage: script detach <name|id>"); return; }
        if (session && session->is_playing) { error("Stop Play Mode first with 'stop'."); return; }
        const entt::entity entity = find_entity(args[2]);
        if (entity == entt::null) { error("Entity not found: " + args[2]); return; }
        if (!registry->try_get<crumblt::ecs::Script>(entity)) {
            warn(entity_display_name(*registry, entity) + " has no Script component.");
            return;
        }
        registry->remove<crumblt::ecs::Script>(entity);
        project->dirty = true;
        info("Detached Script from " + entity_display_name(*registry, entity));
        return;
    }
    if (sub == "info") {
        if (args.size() < 3) { error("Usage: script info <name>"); return; }
        ScriptModuleInfo* mod = find_module(args[2]);
        if (!mod) {
            error("Module not registered: " + args[2] + ". Try script validate <path>.");
            return;
        }
        info("Module: " + mod->name);
        info("  Path: " + mod->path + " (requested: " + mod->source_path + ")");
        info("  Status: " + std::string(mod->validate_ok ? (mod->loaded ? "loaded" : "validated") : "invalid"));
        info("  ABI: " + std::string(mod->runtime == "luau" ? "Crumblt Luau host API (env.*)" : "Crumblt WASM host ABI v1"));
        info("  Entry points/exports: [" + join_strings(mod->exports) + "]");
        info("  Lifecycle: init=" + std::string(mod->has_init ? "yes" : "no") +
             " on_tick=" + std::string(mod->has_on_tick ? "yes" : "no") +
             " on_user_enter=" + std::string(mod->has_on_user_enter ? "yes" : "no") +
             " on_user_leave=" + std::string(mod->has_on_user_leave ? "yes" : "no"));
        info("  Limits: fuel_limit=" + std::to_string(mod->fuel_limit) +
             " memory_limit=" + std::to_string(mod->memory_limit) + " bytes" +
             " module_bytes=" + std::to_string(mod->byte_size));
        info("  Capabilities: [" + join_strings(std::vector<std::string>(
             script_capabilities.begin(), script_capabilities.end())) + "]");
        if (!mod->error.empty()) info("  Error: " + mod->error);
        return;
    }
    if (sub == "run") {
        warn("Inline script evaluation is not supported. Use script load + script attach + tick/play for WAT/WASM modules.");
        return;
    }
    error("Unknown script subcommand '" + args[1] + "'. Use list/load/unload/reload/attach/detach/validate/info/run.");
}

void DeveloperConsole::cmd_tick(const std::vector<std::string>& args) {
    (void)args;
    if (session->is_playing) {
        error("Stop Play Mode before single-stepping ('tick').");
        return;
    }
    entt::entity chosen_entity = entt::null;
    std::string module_path;
    std::string inline_source;
    std::string runtime = "wasm";
    uint64_t fuel = 10000;
    for (auto [entity, script] : registry->view<const crumblt::ecs::Script>().each()) {
        if (!script.is_active) continue;
        if (script.script_source.empty() && script.module_path.empty()) continue;
        chosen_entity = entity;
        module_path = script.module_path;
        inline_source = script.script_source;
        runtime = script.runtime.empty() ? "wasm" : script.runtime;
        fuel = std::max<uint64_t>(10000ULL, script.fuel_limit);
        break;
    }
    if (chosen_entity == entt::null) {
        error("No active Script component with a module_path or inline script_source.");
        return;
    }
    std::unordered_map<uint32_t, entt::entity> id_map;
    uint32_t next_ugc_id = 500;
    for (auto entity : registry->view<const crumblt::ecs::Transform>()) {
        const uint32_t id = static_cast<uint32_t>(entity);
        id_map[id] = entity;
        if (id >= next_ugc_id) next_ugc_id = id + 1;
    }
    std::vector<uint32_t> online_users;
    const std::string tick_label = entity_display_name(*registry, chosen_entity);
    if (runtime == "luau") {
        crumblt::luau::LuauSandbox sandbox;
        if (!sandbox.init(nullptr, crumblt::luau::kDefaultInstructionBudget,
                          crumblt::luau::kDefaultMemoryLimitBytes, registry, &id_map,
                          &next_ugc_id, &script_capabilities, &online_users,
                          "console:" + std::to_string(static_cast<uint32_t>(chosen_entity)),
                          1, false, static_cast<uint32_t>(chosen_entity), 256)) {
            error("Tick failed: sandbox init error: " + sandbox.last_error);
            sandbox.cleanup();
            return;
        }
        const bool loaded = !inline_source.empty()
            ? sandbox.load_source(inline_source, "StudioConsoleTick")
            : sandbox.load_file(resolve_script_path_studio(module_path), "StudioConsoleTick");
        drain_luau_output(sandbox, tick_label);
        if (!loaded) {
            error("Tick failed: script load error: " + sandbox.last_error);
            sandbox.cleanup();
            return;
        }
        if (!sandbox.has_on_tick) {
            error("Tick failed: module has no on_tick export.");
            sandbox.cleanup();
            return;
        }
        if (!sandbox.execute_on_tick(0.05)) {
            drain_luau_output(sandbox, tick_label);
            error("Tick failed: " + sandbox.last_error);
            sandbox.cleanup();
            return;
        }
        drain_luau_output(sandbox, tick_label);
        sandbox.cleanup();
        project->dirty = true;
        info("Stepped one script tick: " + tick_label + " on_tick=ok (runtime=luau)");
        return;
    }
    crumblt::wasm::WasmSandbox sandbox;
    if (!sandbox.init(nullptr, fuel, 16 * 1024 * 1024, registry, &id_map,
                      &next_ugc_id, &script_capabilities, &online_users,
                      "console:" + std::to_string(static_cast<uint32_t>(chosen_entity)),
                      1, false, static_cast<uint32_t>(chosen_entity), 256)) {
        error("Tick failed: sandbox init error: " + sandbox.last_error);
        sandbox.cleanup();
        return;
    }
    bool loaded = false;
    if (!inline_source.empty()) {
        loaded = sandbox.load_wat(inline_source, "StudioConsoleTick");
    } else {
        loaded = sandbox.load_file(resolve_script_path_studio(module_path), "StudioConsoleTick");
    }
    if (!loaded) {
        error("Tick failed: script load error: " + sandbox.last_error);
        sandbox.cleanup();
        return;
    }
    if (!sandbox.has_on_tick) {
        error("Tick failed: module has no on_tick export.");
        sandbox.cleanup();
        return;
    }
    if (!sandbox.execute_on_tick(fuel)) {
        error("Tick failed: " + sandbox.last_error);
        sandbox.cleanup();
        return;
    }
    sandbox.cleanup();
    project->dirty = true;
    info("Stepped one script tick: " + entity_display_name(*registry, chosen_entity) +
         " on_tick=ok (fuel_limit=" + std::to_string(fuel) + ")");
}

void DeveloperConsole::cmd_validate() {
    std::vector<std::string> issues;
    size_t entities = 0;
    auto push_issue = [&](const std::string& entity_name, const std::string& message) {
        issues.push_back(entity_name + ": " + message);
    };
    {
        const auto rs = crumblt::ecs::room_settings_or_default(*registry);
        if (!is_finite_vec(rs.gravity)) push_issue("Workspace", "non-finite space gravity");
        if (!is_finite_vec(rs.bounds_min) || !is_finite_vec(rs.bounds_max)) {
            push_issue("Workspace", "non-finite space bounds");
        } else if (rs.bounds_min.x > rs.bounds_max.x ||
                   rs.bounds_min.y > rs.bounds_max.y ||
                   rs.bounds_min.z > rs.bounds_max.z) {
            push_issue("Workspace", "space bounds_min exceeds bounds_max");
        }
        if (rs.max_occupants == 0) push_issue("Workspace", "space max_occupants is 0");
        if (rs.space_id.empty()) push_issue("Workspace", "space_id is empty");
    }
    for (auto [entity, tf] : registry->view<const crumblt::ecs::Transform>().each()) {
        ++entities;
        const std::string name = entity_display_name(*registry, entity);
        if (!is_finite_vec(tf.position) || !is_finite_quat(tf.rotation) || !is_finite_vec(tf.scale)) {
            push_issue(name, "non-finite Transform value");
        }
        const auto* space = registry->try_get<crumblt::ecs::Space>(entity);
        if (space) {
            if (!is_finite_vec(space->gravity)) push_issue(name, "non-finite Space gravity");
            if (!is_finite_vec(space->bounds_min) || !is_finite_vec(space->bounds_max)) {
                push_issue(name, "non-finite Space bounds");
            } else if (space->bounds_min.x > space->bounds_max.x ||
                       space->bounds_min.y > space->bounds_max.y ||
                       space->bounds_min.z > space->bounds_max.z) {
                push_issue(name, "Space bounds_min exceeds bounds_max");
            }
            if (space->max_occupants == 0) push_issue(name, "Space max_occupants is 0");
        }
        const auto* script = registry->try_get<crumblt::ecs::Script>(entity);
        if (script) {
            if (script->module_path.empty() && script->script_source.empty()) {
                push_issue(name, "Script has neither module_path nor script_source");
            } else if (!script->module_path.empty()) {
                std::error_code ec;
                if (!std::filesystem::exists(resolve_script_path_studio(script->module_path), ec)) {
                    push_issue(name, "Script module_path not found: " + script->module_path);
                }
            }
        }
    }
    if (issues.empty()) {
        info("Validation passed: " + std::to_string(entities) + " entities checked (spaces, gravity, transforms, scripts).");
    } else {
        for (const auto& issue : issues) error("Validate: " + issue);
        error("Validation found " + std::to_string(issues.size()) + " issue(s) across " +
              std::to_string(entities) + " entities.");
    }
}

void DeveloperConsole::cmd_nancheck(const std::vector<std::string>& args) {
    std::vector<entt::entity> entities;
    if (args.size() > 1) {
        const entt::entity entity = find_entity(args[1]);
        if (entity == entt::null) {
            error("Entity not found: " + args[1]);
            return;
        }
        entities.push_back(entity);
    } else {
        for (auto entity : registry->view<const crumblt::ecs::Transform>()) {
            entities.push_back(entity);
        }
    }
    size_t issues = 0;
    for (auto entity : entities) {
        const auto* tf = registry->try_get<crumblt::ecs::Transform>(entity);
        if (!tf) continue;
        std::vector<std::string> bad;
        if (!is_finite_vec(tf->position)) bad.push_back("position");
        if (!is_finite_quat(tf->rotation)) bad.push_back("rotation");
        if (!is_finite_vec(tf->scale)) bad.push_back("scale");
        if (!bad.empty()) {
            ++issues;
            error("nancheck: " + entity_display_name(*registry, entity) + " has non-finite " +
                  join_strings(bad));
        }
    }
    if (issues == 0) {
        info("nancheck clean: " + std::to_string(entities.size()) + " entity(s) have finite Transform values.");
    } else {
        error("nancheck found " + std::to_string(issues) + " entity(s) with NaN/inf Transform values.");
    }
}


static std::string gui_value_text(const crumblt::gui::GuiValue& v) {
    using namespace crumblt::gui;
    char buf[192];
    switch (v.kind) {
        case PropKind::Bool: return v.b ? "true" : "false";
        case PropKind::Number:
            std::snprintf(buf, sizeof(buf), "%.4g", v.n);
            return buf;
        case PropKind::String: return "\"" + v.s + "\"";
        case PropKind::UDim:
            std::snprintf(buf, sizeof(buf), "{%.4g, %.4g}", v.u.scale, v.u.offset);
            return buf;
        case PropKind::UDim2:
            std::snprintf(buf, sizeof(buf), "{{%.4g, %.4g}, {%.4g, %.4g}}",
                          v.u2.x.scale, v.u2.x.offset, v.u2.y.scale, v.u2.y.offset);
            return buf;
        case PropKind::Vector2:
            std::snprintf(buf, sizeof(buf), "(%.4g, %.4g)", v.v2.x, v.v2.y);
            return buf;
        case PropKind::Color3:
            std::snprintf(buf, sizeof(buf), "rgb(%.4g, %.4g, %.4g)", v.color.r, v.color.g, v.color.b);
            return buf;
        default: return "(none)";
    }
}

void DeveloperConsole::cmd_gui(const std::vector<std::string>& args, const std::string& raw_line) {
    (void)raw_line;
    using namespace crumblt::gui;
    auto join_from = [&](size_t start) {
        std::string out;
        for (size_t i = start; i < args.size(); ++i) {
            if (i > start) out += ' ';
            out += args[i];
        }
        return out;
    };
    auto is_local_player = [&](const std::string& tok) {
        const std::string l = lower_copy(tok);
        if (l == "me" || l == "self" || l == "local" || l == "localplayer" || l == "player" ||
            l == "players.localplayer") return true;
        if (session && !tok.empty() && tok.find_first_not_of("0123456789") == std::string::npos) {
            try {
                return static_cast<uint32_t>(std::stoul(tok)) == session->my_avatar_id;
            } catch (...) {
                return false;
            }
        }
        return false;
    };
    if (args.size() < 2) {
        error("Usage: gui <tree|inspect|dump|click|type|validate> ...");
        return;
    }
    const std::string sub = lower_copy(args[1]);
    const bool playing = session && session->is_playing && session->client_scripts;
    if (!playing && !project) {
        error("gui: no project or Play session available.");
        return;
    }
    auto active_runtime = [&]() -> GuiRuntime* {
        if (playing) {
            play_set_gui_view(*session, session->gui_view_w, session->gui_view_h);
            return &session->client_scripts->gui_runtime();
        }
        if (!project) return nullptr;
        GuiRuntime& rt = ensure_gui_preview_runtime(*project);
        rt.set_viewport(1600.0f, 900.0f, 1.0f);
        return &rt;
    };

    if (sub == "tree") {
        for (size_t i = 2; i < args.size(); ++i) {
            if (playing && !is_local_player(args[i])) {
                error("Player not found: " + args[i] + " (Studio Play has only the local player).");
                return;
            }
            if (!playing) {
                const std::string l = lower_copy(args[i]);
                if (!is_local_player(args[i]) && l != "editor" && l != "starter" && l != "startergui" &&
                    l != "playergui") {
                    error("gui tree: not in Play Mode, so only the edit StarterGui is available (got '" +
                          args[i] + "').");
                    return;
                }
            }
        }
        GuiRuntime* rt = active_runtime();
        const GuiDocument& doc = rt->document();
        if (json_mode) {
            output(doc.to_json());
            return;
        }
        info(std::string(playing ? "PlayerGui" : "StarterGui (edit preview)") + ": " +
             std::to_string(doc.node_count()) + " node(s)");
        for (uint32_t id : doc.preorder()) {
            const GuiNode* n = doc.find(id);
            if (!n) continue;
            std::string name = doc.get_string(id, "Name");
            if (name.empty()) name = gui_class_name(n->cls);
            std::string line(static_cast<size_t>(doc.depth_of(id)) * 2, ' ');
            line += name + " [" + gui_class_name(n->cls) + " #" + std::to_string(id) + "]";
            if (n->owner_script != 0) line += " owner=" + std::to_string(n->owner_script);
            output(line);
        }
        return;
    }

    if (sub == "inspect") {
        if (args.size() < 3) { error("Usage: gui inspect <path>"); return; }
        size_t pi = 2;
        if (args.size() >= 4 && is_local_player(args[2])) pi = 3;
        const std::string path = join_from(pi);
        GuiRuntime* rt = active_runtime();
        const GuiDocument& doc = rt->document();
        const uint32_t id = gui_resolve_path(doc, path);
        const GuiNode* n = doc.find(id);
        if (id == 0 || !n) {
            error("GUI node not found: " + path);
            return;
        }
        if (json_mode) {
            std::string j = "{\"id\":" + std::to_string(id) + ",\"class\":\"" +
                json_escape(gui_class_name(n->cls)) + "\",\"path\":\"" +
                json_escape(gui_node_path(doc, id)) + "\",\"owner\":" +
                std::to_string(n->owner_script) + ",\"parent\":" + std::to_string(n->parent) +
                ",\"children\":" + std::to_string(n->children.size()) + ",\"properties\":{";
            bool first = true;
            for (const auto& kv : n->props) {
                if (!first) j += ",";
                first = false;
                j += "\"" + json_escape(kv.first) + "\":\"" + json_escape(gui_value_text(kv.second)) + "\"";
            }
            j += "}}";
            output(j);
            return;
        }
        info("Node: " + gui_node_path(doc, id));
        info("  Class: " + std::string(gui_class_name(n->cls)) + " (id " + std::to_string(id) + ")");
        info("  Owner: " + (n->owner_script == 0
                               ? std::string("room/authoring")
                               : ("script " + std::to_string(n->owner_script))));
        info("  Parent: " + std::to_string(n->parent) + "  Children: " + std::to_string(n->children.size()));
        if (n->props.empty()) info("  Properties: (all defaults)");
        for (const auto& kv : n->props) info("  " + kv.first + " = " + gui_value_text(kv.second));
        return;
    }

    if (sub == "dump") {
        GuiRuntime* rt = active_runtime();
        const GuiDisplayList list = build_gui_display_list(*rt);
        output(list.to_json());
        if (!json_mode) {
            info("Display list: primitives=" + std::to_string(list.primitives.size()) +
                 " drawn=" + std::to_string(list.stats.elements_drawn) +
                 " glyphs=" + std::to_string(list.stats.glyphs) +
                 " images=" + std::to_string(list.stats.images) +
                 " draw_calls=" + std::to_string(count_gui_draw_calls(list)));
        }
        return;
    }

    if (sub == "click") {
        size_t pi = 2;
        if (playing) {
            if (args.size() < 4) { error("Usage: gui click <player> <path>"); return; }
            if (!is_local_player(args[2])) {
                error("Player not found: " + args[2] + " (Studio Play has only the local player).");
                return;
            }
            pi = 3;
        } else if (args.size() >= 4 && is_local_player(args[2])) {
            pi = 3;
        }
        if (pi >= args.size()) { error("Usage: gui click <player> <path>"); return; }
        const std::string path = join_from(pi);
        GuiRuntime* rt = active_runtime();
        GuiDocument& doc = rt->document();
        const uint32_t id = gui_resolve_path(doc, path);
        if (id == 0) { error("GUI node not found: " + path); return; }
        const GuiLayout& ly = rt->layout();
        const GuiLayoutEntry* e = ly.find(id);
        if (!e || !e->visible || e->rect.w <= 0.0f || e->rect.h <= 0.0f) {
            error("GUI node is hidden or has zero size: " + path);
            return;
        }
        const float cx = e->rect.x + e->rect.w * 0.5f;
        const float cy = e->rect.y + e->rect.h * 0.5f;
        const std::string node_desc = gui_node_path(doc, id);
        rt->pointer_down(1, cx, cy);
        const uint32_t hit = rt->pressed();
        rt->pointer_up(1, cx, cy);
        if (playing) tick_play_client_scripts(*session, 0.0);
        const std::string hit_desc = hit != 0 ? gui_node_path(doc, hit) : std::string("(none)");
        info("Clicked " + node_desc + " at (" + fmt_float(cx, 1) + ", " + fmt_float(cy, 1) +
             "); hit=" + hit_desc);
        return;
    }

    if (sub == "type") {
        size_t pi = 2;
        if (playing) {
            if (args.size() < 5) { error("Usage: gui type <player> <path> <text>"); return; }
            if (!is_local_player(args[2])) {
                error("Player not found: " + args[2] + " (Studio Play has only the local player).");
                return;
            }
            pi = 3;
        } else if (args.size() >= 4 && is_local_player(args[2])) {
            pi = 3;
        }
        if (pi + 2 > args.size()) { error("Usage: gui type <player> <path> <text>"); return; }
        const std::string path = args[pi];
        const std::string text = join_from(pi + 1);
        GuiRuntime* rt = active_runtime();
        GuiDocument& doc = rt->document();
        const uint32_t id = gui_resolve_path(doc, path);
        if (id == 0) { error("GUI node not found: " + path); return; }
        const GuiNode* n = doc.find(id);
        if (!n || n->cls != GuiClass::TextBox) {
            error("gui type requires a TextBox node: " + path);
            return;
        }
        const std::string node_desc = gui_node_path(doc, id);
        rt->focus_node(id);
        rt->key_text(text);
        const std::string new_text = rt->text_box_text(id);
        if (playing) {
            tick_play_client_scripts(*session, 0.0);
        } else if (project) {
            const uint32_t sid = gui_resolve_path(project->starter_gui, path);
            std::string set_err;
            if (sid != 0 && project->starter_gui.set_string(sid, "Text", new_text, &set_err)) {
                project->dirty = true;
                invalidate_gui_preview(*project);
            } else if (sid == 0) {
                warn("gui type: node not found in the authored StarterGui: " + path);
            } else if (!set_err.empty()) {
                warn("gui type: could not update StarterGui Text: " + set_err);
            }
        }
        info("Typed into " + node_desc + ": Text=\"" + new_text + "\"");
        return;
    }

    if (sub == "validate") {
        bool ok = true;
        auto validate_doc = [&](const GuiDocument& doc, const std::string& label) {
            bool doc_ok = true;
            std::string err;
            if (!doc.validate(&err)) {
                error("gui validate: " + label + ": " +
                      (err.empty() ? std::string("invalid document") : err));
                doc_ok = false;
            }
            size_t screens = 0;
            size_t worlds = 0;
            size_t images = 0;
            for (uint32_t id : doc.preorder()) {
                const GuiNode* n = doc.find(id);
                if (!n) continue;
                if (n->cls == GuiClass::ScreenGui) ++screens;
                if (gui_class_is_world(n->cls)) {
                    ++worlds;
                    if (doc.get_string(id, "Adornee").empty()) {
                        warn("gui validate: " + label + ": " + gui_node_path(doc, id) +
                             ": world GUI has no Adornee (will not render)");
                    }
                    float cw = 0.0f, ch = 0.0f;
                    gui_world_canvas_size(doc, id, 1.0f, 1.0f, cw, ch);
                    if (cw < 2.0f || ch < 2.0f) {
                        warn("gui validate: " + label + ": " + gui_node_path(doc, id) +
                             ": world GUI canvas is empty (zero size)");
                    }
                }
                if (doc.depth_of(id) > 16) {
                    warn("gui validate: " + label + ": " + gui_node_path(doc, id) +
                         ": GUI nesting is deeper than 16 levels");
                }
                const auto kind = gui_property_kind(n->cls, "Image");
                if (kind && *kind == PropKind::String) {
                    const std::string img = doc.get_string(id, "Image");
                    if (!img.empty()) {
                        std::string ierr;
                        if (gui_validate_image_path(img, &ierr)) {
                            ++images;
                        } else {
                            error("gui validate: " + label + ": " + gui_node_path(doc, id) +
                                  ": image rejected: " +
                                  (ierr.empty() ? std::string("invalid path") : ierr));
                            doc_ok = false;
                        }
                    }
                }
            }
            if (doc.node_count() > doc.limits.max_elements + 1) {
                error("gui validate: " + label + ": node count exceeds max_elements (" +
                      std::to_string(doc.limits.max_elements) + ")");
                doc_ok = false;
            }
            if (doc_ok) {
                info("gui validate: " + label + " OK (" + std::to_string(doc.node_count()) +
                     " nodes, " + std::to_string(screens) + " ScreenGui(s), " +
                     std::to_string(worlds) + " world GUI(s), " +
                     std::to_string(images) + " image asset(s))");
            }
            return doc_ok;
        };
        if (project) ok = validate_doc(project->starter_gui, "StarterGui") && ok;
        if (playing) ok = validate_doc(session->client_scripts->gui_runtime().document(), "PlayerGui") && ok;
        if (!ok) error("gui validate: validation failed.");
        return;
    }

    error("Unknown gui subcommand '" + args[1] + "'. Use tree/inspect/dump/click/type/validate.");
}

std::string DeveloperConsole::complete(const std::string& line) const {
    const size_t last_space = line.find_last_of(" \t");
    const size_t token_start = (last_space == std::string::npos) ? 0 : last_space + 1;
    const std::string prefix = line.substr(token_start);
    const std::string before = line.substr(0, token_start);
    const std::string lower_prefix = lower_copy(prefix);

    struct Candidate { std::string match; std::string insert; };
    std::vector<Candidate> candidates;
    auto add_candidate = [&](const std::string& value) {
        if (value.empty()) return;
        if (lower_copy(value).rfind(lower_prefix, 0) != 0) return;
        for (const auto& existing : candidates) {
            if (existing.insert == value) return;
        }
        candidates.push_back({value, value});
    };
    auto add_entity_candidates = [&]() {
        std::vector<entt::entity> entities;
        for (auto entity : registry->view<const crumblt::ecs::Transform>()) entities.push_back(entity);
        std::sort(entities.begin(), entities.end(), [](entt::entity a, entt::entity b) {
            return static_cast<uint32_t>(a) < static_cast<uint32_t>(b);
        });
        for (auto entity : entities) {
            const std::string id = std::to_string(static_cast<uint32_t>(entity));
            add_candidate(id);
            const std::string name = entity_display_name(*registry, entity);
            const std::string quoted = "\"" + name + "\"";
            const std::string match = (!prefix.empty() && prefix[0] == '"') ? quoted : name;
            if (lower_copy(match).rfind(lower_prefix, 0) == 0) {
                const std::string insert = (name.find(' ') != std::string::npos) ? quoted : name;
                bool exists = false;
                for (const auto& c : candidates) if (c.insert == insert) exists = true;
                if (!exists) candidates.push_back({match, insert});
            }
        }
    };
    auto add_script_candidates = [&]() {
        for (const auto& kv : script_modules) {
            add_candidate(kv.second.name);
            add_candidate(kv.second.source_path);
            add_candidate(kv.second.path);
        }
        std::error_code ec;
        const std::filesystem::path scripts_dir = resolve_relative_file("scripts");
        if (std::filesystem::is_directory(scripts_dir, ec)) {
            const std::string prefix_path = scripts_dir == std::filesystem::path("scripts")
                ? "scripts/" : (scripts_dir.generic_string() + "/");
            for (const auto& entry : std::filesystem::directory_iterator(scripts_dir, ec)) {
                if (!entry.is_regular_file(ec)) continue;
                const std::string ext = lower_copy(entry.path().extension().string());
                if (ext != ".wat" && ext != ".wasm" && ext != ".wast") continue;
                add_candidate(prefix_path + entry.path().filename().string());
                add_candidate(entry.path().filename().string());
            }
        }
    };

    if (token_start == 0) {
        static const std::vector<std::string> commands = {
            "help", "clear", "history", "echo", "version", "quit", "alias",
            "space", "entities", "inspect", "components",
            "spawn", "delete", "rename", "move", "rotate", "scale", "attach", "detach",
            "select", "deselect", "selection", "focus", "gizmo",
            "script", "tick", "room", "save", "load", "new", "autosave",
            "play", "stop", "restart", "time", "gravity", "perf",
            "avatar", "validate", "nancheck", "confirm", "cancel"
        };
        for (const auto& c : commands) add_candidate(c);
        for (const auto& kv : aliases) add_candidate(kv.first);
        for (const auto& kv : custom_commands) add_candidate(kv.first);
    } else {
        const std::vector<std::string> tokens_before = tokenize(before);
        std::string first = tokens_before.empty() ? std::string() : lower_copy(tokens_before[0]);
        auto alias_it = aliases.find(first);
        if (alias_it != aliases.end()) first = lower_copy(alias_it->second);
        if (first == "script") {
            if (tokens_before.size() == 1) {
                for (const char* sub : {"list", "load", "unload", "reload", "attach", "detach",
                                        "validate", "info", "run"}) {
                    add_candidate(sub);
                }
            } else if (tokens_before.size() >= 2) {
                const std::string sub = lower_copy(tokens_before[1]);
                if (sub == "attach") {
                    if (tokens_before.size() == 2) add_entity_candidates();
                    else add_script_candidates();
                } else if (sub == "detach") {
                    add_entity_candidates();
                } else {
                    add_script_candidates();
                }
            }
        } else if (first == "select" || first == "delete" || first == "rename" ||
                   first == "move" || first == "rotate" || first == "scale" ||
                   first == "attach" || first == "detach" || first == "focus" ||
                   first == "inspect" || first == "components" || first == "nancheck") {
            add_entity_candidates();
            if ((first == "attach" || first == "detach") && tokens_before.size() >= 2) {
                for (const char* comp : {"Name", "Transform", "Mesh", "Avatar", "Script", "Space"}) {
                    add_candidate(comp);
                }
            }
        } else if (first == "gizmo") {
            for (const char* arg : {"move", "rotate", "scale", "world", "local", "on", "off", "snap"}) {
                add_candidate(arg);
            }
        } else if (first == "avatar") {
            if (tokens_before.size() == 1) {
                for (const char* sub : {"info", "clips", "play", "stop", "bones"}) add_candidate(sub);
            } else if (tokens_before.size() == 2) {
                const std::string sub = lower_copy(tokens_before[1]);
                if (sub == "info" || sub == "play" || sub == "stop" || sub == "bones") {
                    add_entity_candidates();
                }
            } else if (tokens_before.size() == 3 && lower_copy(tokens_before[1]) == "play") {
                for (const char* clip : {"Idle", "Walk", "Run", "Jump", "Fall"}) add_candidate(clip);
            }
        } else if (first == "autosave") {
            add_candidate("on");
            add_candidate("off");
        } else if (first == "save" || first == "load" || first == "room") {
            std::error_code ec;
            if (std::filesystem::is_directory(kRoomsDirectory, ec)) {
                for (const auto& entry : std::filesystem::directory_iterator(kRoomsDirectory, ec)) {
                    if (!entry.is_regular_file(ec) || entry.path().extension() != ".json") continue;
                    add_candidate(entry.path().stem().string());
                    add_candidate(entry.path().generic_string());
                }
            }
        }
    }

    if (candidates.empty()) return {};
    if (candidates.size() == 1) {
        const std::string insert = candidates[0].insert;
        // Add closing quote if we completed inside an unterminated quote.
        std::string completed = insert;
        if (!prefix.empty() && prefix[0] == '"' && (completed.empty() || completed.back() != '"')) {
            completed += '"';
        }
        return before + completed + " ";
    }
    std::string lcp = candidates[0].insert;
    for (size_t i = 1; i < candidates.size(); ++i) {
        const std::string& s = candidates[i].insert;
        size_t n = 0;
        while (n < lcp.size() && n < s.size() &&
               std::tolower(static_cast<unsigned char>(lcp[n])) ==
               std::tolower(static_cast<unsigned char>(s[n]))) {
            ++n;
        }
        lcp.resize(n);
        if (lcp.empty()) break;
    }
    if (lcp.size() > prefix.size()) {
        return before + lcp;
    }
    return {};
}

#ifndef CRUMBLT_UI_QT
int DeveloperConsole::input_callback(ImGuiInputTextCallbackData* data) {
    auto* self = static_cast<DeveloperConsole*>(data->UserData);
    if (!self) return 0;
    if (data->EventFlag == ImGuiInputTextFlags_CallbackHistory) {
        if (self->history.empty()) return 0;
        if (data->EventKey == ImGuiKey_UpArrow) {
            if (self->history_pos < 0) self->history_pos = static_cast<int>(self->history.size()) - 1;
            else if (self->history_pos > 0) --self->history_pos;
        } else if (data->EventKey == ImGuiKey_DownArrow) {
            if (self->history_pos >= 0) {
                ++self->history_pos;
                if (self->history_pos >= static_cast<int>(self->history.size())) self->history_pos = -1;
            }
        } else {
            return 0;
        }
        const char* text = (self->history_pos >= 0)
            ? self->history[self->history_pos].c_str() : "";
        data->DeleteChars(0, data->BufTextLen);
        data->InsertChars(0, text);
    } else if (data->EventFlag == ImGuiInputTextFlags_CallbackCompletion) {
        const std::string line(data->Buf, static_cast<size_t>(data->BufTextLen));
        const std::string completed = self->complete(line);
        if (!completed.empty() && completed != line) {
            data->DeleteChars(0, data->BufTextLen);
            data->InsertChars(0, completed.c_str());
        }
    }
    return 0;
}

void DeveloperConsole::render() {
    // Pull any Luau output queued by the Play Mode server thread into
    // the console (also runs while the window is hidden, so lines are
    // waiting when it is opened).
    drain_play_luau_output();
    if (!open) return;
    ImGui::SetNextWindowBgAlpha(0.97f);
    if (!ImGui::Begin("Developer Console", &open, ImGuiWindowFlags_NoCollapse)) {
        ImGui::End();
        return;
    }

    if (ImGui::SmallButton("Clear")) execute("clear");
    ImGui::SameLine();
    if (ImGui::SmallButton("Help")) execute("help");
    ImGui::SameLine();
    ImGui::TextDisabled("| ~ toggles console | Up/Down history | Tab completes");
    if (!pending_command.empty()) {
        ImGui::TextColored(ImVec4(1.0f, 0.78f, 0.25f, 1.0f),
                           "Pending confirmation: %s (type 'confirm', 'cancel', or use --force)",
                           pending_command.c_str());
    }

    const float footer_height = ImGui::GetFrameHeightWithSpacing() + 4.0f;
    if (ImGui::BeginChild("##ConsoleOutput", ImVec2(0.0f, -footer_height), true,
                          ImGuiWindowFlags_HorizontalScrollbar)) {
        for (const auto& line : lines) {
            ImVec4 color(0.86f, 0.89f, 0.94f, 1.0f);
            const char* tag = "[info] ";
            switch (line.level) {
                case ConsoleLevel::Info: color = ImVec4(0.72f, 0.80f, 0.92f, 1.0f); tag = "[info] "; break;
                case ConsoleLevel::Output: color = ImVec4(0.94f, 0.95f, 0.97f, 1.0f); tag = "[out]  "; break;
                case ConsoleLevel::Warn: color = ImVec4(1.0f, 0.80f, 0.30f, 1.0f); tag = "[warn] "; break;
                case ConsoleLevel::Error: color = ImVec4(1.0f, 0.42f, 0.42f, 1.0f); tag = "[error]"; break;
            }
            ImGui::PushStyleColor(ImGuiCol_Text, color);
            ImGui::TextUnformatted((std::string(tag) + " " + line.text).c_str());
            ImGui::PopStyleColor();
        }
        if (scroll_to_bottom) {
            ImGui::SetScrollHereY(1.0f);
            scroll_to_bottom = false;
        }
    }
    ImGui::EndChild();

    if (focus_requested) {
        ImGui::SetKeyboardFocusHere();
        focus_requested = false;
    }
    ImGui::SetNextItemWidth(-1.0f);
    const ImGuiInputTextFlags flags = ImGuiInputTextFlags_EnterReturnsTrue |
        ImGuiInputTextFlags_CallbackHistory | ImGuiInputTextFlags_CallbackCompletion;
    if (ImGui::InputText("##ConsoleInput", input_buffer, sizeof(input_buffer), flags,
                         &DeveloperConsole::input_callback, this)) {
        const std::string command = input_buffer;
        input_buffer[0] = '\0';
        submit(command);
        focus_requested = true;
    }
    ImGui::End();
}
#endif // !CRUMBLT_UI_QT



void DeveloperConsole::cmd_plugins(const std::string& raw_line) {
    if (!plugins) {
        error("Plugin manager is not available in this Studio build.");
        return;
    }
    const std::string out = plugins->handle_command(raw_line);
    if (out.empty()) return;
    size_t start = 0;
    while (start <= out.size()) {
        const size_t nl = out.find('\n', start);
        const std::string line = out.substr(start, nl == std::string::npos ? std::string::npos : nl - start);
        if (!line.empty()) {
            if (line.rfind("error:", 0) == 0) error(line);
            else info(line);
        }
        if (nl == std::string::npos) break;
        start = nl + 1;
    }
}

} // namespace crumblt::studio_types
