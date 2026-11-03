#include "crumblt/core/ecs/snapshot.hpp"
#include <sstream>
#include <fstream>
#include <iomanip>
#include <iostream>

namespace crumblt::ecs {

static std::string trim(const std::string& str) {
    size_t first = str.find_first_not_of(" \t\n\r");
    if (first == std::string::npos) return "";
    size_t last = str.find_last_not_of(" \t\n\r");
    return str.substr(first, (last - first + 1));
}

std::string WorldSnapshot::to_json() const {
    std::ostringstream ss;
    ss << "{\n";
    ss << "  \"tick\": " << tick << ",\n";
    ss << "  \"room_name\": \"" << room_name << "\",\n";
    ss << "  \"entities\": [\n";

    for (size_t i = 0; i < entities.size(); ++i) {
        const auto& e = entities[i];
        ss << "    {\n";
        ss << "      \"id\": " << e.id;

        if (e.has_transform) {
            ss << ",\n      \"transform\": {\n";
            ss << "        \"position\": [" << e.transform.position.x << ", " << e.transform.position.y << ", " << e.transform.position.z << "],\n";
            ss << "        \"rotation\": [" << e.transform.rotation.x << ", " << e.transform.rotation.y << ", " << e.transform.rotation.z << ", " << e.transform.rotation.w << "],\n";
            ss << "        \"scale\": [" << e.transform.scale.x << ", " << e.transform.scale.y << ", " << e.transform.scale.z << "]\n";
            ss << "      }";
        }

        if (e.has_mesh) {
            ss << ",\n      \"mesh\": {\n";
            ss << "        \"asset\": \"" << e.mesh.mesh_asset << "\",\n";
            ss << "        \"material\": \"" << e.mesh.material_id << "\",\n";
            ss << "        \"tint\": [" << e.mesh.tint_color.x << ", " << e.mesh.tint_color.y << ", " << e.mesh.tint_color.z << "],\n";
            ss << "        \"visible\": " << (e.mesh.is_visible ? "true" : "false") << "\n";
            ss << "      }";
        }

        if (e.has_avatar) {
            ss << ",\n      \"avatar\": {\n";
            ss << "        \"user_id\": \"" << e.avatar.user_id << "\",\n";
            ss << "        \"username\": \"" << e.avatar.username << "\",\n";
            ss << "        \"peer_id\": " << e.avatar.peer_id << ",\n";
            ss << "        \"eye_height\": " << e.avatar.eye_height << "\n";
            ss << "      }";
        }

        if (e.has_script) {
            ss << ",\n      \"script\": {\n";
            ss << "        \"module_path\": \"" << e.script.module_path << "\",\n";
            ss << "        \"fuel_limit\": " << e.script.fuel_limit << ",\n";
            ss << "        \"is_active\": " << (e.script.is_active ? "true" : "false") << "\n";
            ss << "      }";
        }

        if (e.has_space) {
            ss << ",\n      \"space\": {\n";
            ss << "        \"space_id\": \"" << e.space.space_id << "\",\n";
            ss << "        \"name\": \"" << e.space.name << "\"\n";
            ss << "      }";
        }

        ss << "\n    }" << (i + 1 < entities.size() ? "," : "") << "\n";
    }

    ss << "  ]\n";
    ss << "}\n";
    return ss.str();
}

bool WorldSnapshot::from_json(const std::string& json_str, WorldSnapshot& out_snapshot) {
    WorldSnapshot result;
    result.entities.clear();

    // Parse tick
    size_t tick_pos = json_str.find("\"tick\"");
    if (tick_pos != std::string::npos) {
        size_t colon = json_str.find(':', tick_pos);
        if (colon != std::string::npos) {
            size_t end = json_str.find_first_of(",}\n", colon);
            std::string val = trim(json_str.substr(colon + 1, end - colon - 1));
            try {
                result.tick = std::stoull(val);
            } catch (...) {}
        }
    }

    // Parse room_name
    size_t name_pos = json_str.find("\"room_name\"");
    if (name_pos != std::string::npos) {
        size_t colon = json_str.find(':', name_pos);
        if (colon != std::string::npos) {
            size_t q1 = json_str.find('\"', colon);
            if (q1 != std::string::npos) {
                size_t q2 = json_str.find('\"', q1 + 1);
                if (q2 != std::string::npos) {
                    result.room_name = json_str.substr(q1 + 1, q2 - q1 - 1);
                }
            }
        }
    }

    // Parse entities
    size_t entities_pos = json_str.find("\"entities\"");
    if (entities_pos != std::string::npos) {
        size_t arr_start = json_str.find('[', entities_pos);
        size_t arr_end = json_str.rfind(']');
        if (arr_start != std::string::npos && arr_end != std::string::npos && arr_end > arr_start) {
            std::string arr_str = json_str.substr(arr_start + 1, arr_end - arr_start - 1);

            size_t entity_cursor = 0;
            while (true) {
                size_t obj_start = arr_str.find('{', entity_cursor);
                if (obj_start == std::string::npos) break;

                int depth = 0;
                size_t obj_end = std::string::npos;
                for (size_t i = obj_start; i < arr_str.size(); ++i) {
                    if (arr_str[i] == '{') depth++;
                    else if (arr_str[i] == '}') {
                        depth--;
                        if (depth == 0) {
                            obj_end = i;
                            break;
                        }
                    }
                }
                if (obj_end == std::string::npos) break;

                std::string obj_content = arr_str.substr(obj_start, obj_end - obj_start + 1);
                EntitySnapshot entity_snap;

                // parse id
                size_t id_p = obj_content.find("\"id\"");
                if (id_p != std::string::npos) {
                    size_t c = obj_content.find(':', id_p);
                    size_t e = obj_content.find_first_of(",}\n", c);
                    try {
                        entity_snap.id = static_cast<uint32_t>(std::stoul(trim(obj_content.substr(c + 1, e - c - 1))));
                    } catch (...) {}
                }

                auto parse_float_array = [&](const std::string& parent_str, const std::string& field_name, std::vector<float>& out_floats) {
                    size_t fp = parent_str.find("\"" + field_name + "\"");
                    if (fp == std::string::npos) return;
                    size_t b_open = parent_str.find('[', fp);
                    size_t b_close = parent_str.find(']', b_open);
                    if (b_open == std::string::npos || b_close == std::string::npos) return;
                    std::string nums = parent_str.substr(b_open + 1, b_close - b_open - 1);
                    std::stringstream num_stream(nums);
                    std::string item;
                    while (std::getline(num_stream, item, ',')) {
                        try {
                            out_floats.push_back(std::stof(trim(item)));
                        } catch (...) {}
                    }
                };

                // transform
                size_t tf_pos = obj_content.find("\"transform\"");
                if (tf_pos != std::string::npos) {
                    entity_snap.has_transform = true;
                    std::vector<float> pos_vals;
                    parse_float_array(obj_content, "position", pos_vals);
                    if (pos_vals.size() >= 3) {
                        entity_snap.transform.position = math::Vec3(pos_vals[0], pos_vals[1], pos_vals[2]);
                    }

                    std::vector<float> rot_vals;
                    parse_float_array(obj_content, "rotation", rot_vals);
                    if (rot_vals.size() >= 4) {
                        entity_snap.transform.rotation = math::Quat(rot_vals[0], rot_vals[1], rot_vals[2], rot_vals[3]);
                    }

                    std::vector<float> scl_vals;
                    parse_float_array(obj_content, "scale", scl_vals);
                    if (scl_vals.size() >= 3) {
                        entity_snap.transform.scale = math::Vec3(scl_vals[0], scl_vals[1], scl_vals[2]);
                    }
                }

                // mesh
                size_t mesh_pos = obj_content.find("\"mesh\"");
                if (mesh_pos != std::string::npos) {
                    entity_snap.has_mesh = true;
                    size_t asset_p = obj_content.find("\"asset\"");
                    if (asset_p != std::string::npos) {
                        size_t c = obj_content.find(':', asset_p);
                        size_t q1 = obj_content.find('\"', c);
                        size_t q2 = obj_content.find('\"', q1 + 1);
                        if (q1 != std::string::npos && q2 != std::string::npos) {
                            entity_snap.mesh.mesh_asset = obj_content.substr(q1 + 1, q2 - q1 - 1);
                        }
                    }

                    size_t mat_p = obj_content.find("\"material\"");
                    if (mat_p != std::string::npos) {
                        size_t c = obj_content.find(':', mat_p);
                        size_t q1 = obj_content.find('\"', c);
                        size_t q2 = obj_content.find('\"', q1 + 1);
                        if (q1 != std::string::npos && q2 != std::string::npos) {
                            entity_snap.mesh.material_id = obj_content.substr(q1 + 1, q2 - q1 - 1);
                        }
                    }

                    std::vector<float> tint_vals;
                    parse_float_array(obj_content, "tint", tint_vals);
                    if (tint_vals.size() >= 3) {
                        entity_snap.mesh.tint_color = math::Vec3(tint_vals[0], tint_vals[1], tint_vals[2]);
                    }

                    size_t vis_p = obj_content.find("\"visible\"");
                    if (vis_p != std::string::npos) {
                        size_t c = obj_content.find(':', vis_p);
                        size_t end_v = obj_content.find_first_of(",}\n", c);
                        std::string v_str = trim(obj_content.substr(c + 1, end_v - c - 1));
                        entity_snap.mesh.is_visible = (v_str == "true");
                    }
                }

                // avatar
                size_t avatar_pos = obj_content.find("\"avatar\"");
                if (avatar_pos != std::string::npos) {
                    entity_snap.has_avatar = true;
                    size_t uid_p = obj_content.find("\"user_id\"", avatar_pos);
                    if (uid_p != std::string::npos) {
                        size_t c = obj_content.find(':', uid_p);
                        size_t q1 = obj_content.find('\"', c);
                        size_t q2 = obj_content.find('\"', q1 + 1);
                        if (q1 != std::string::npos && q2 != std::string::npos) {
                            entity_snap.avatar.user_id = obj_content.substr(q1 + 1, q2 - q1 - 1);
                        }
                    }
                    size_t uname_p = obj_content.find("\"username\"", avatar_pos);
                    if (uname_p != std::string::npos) {
                        size_t c = obj_content.find(':', uname_p);
                        size_t q1 = obj_content.find('\"', c);
                        size_t q2 = obj_content.find('\"', q1 + 1);
                        if (q1 != std::string::npos && q2 != std::string::npos) {
                            entity_snap.avatar.username = obj_content.substr(q1 + 1, q2 - q1 - 1);
                        }
                    }
                    size_t peer_p = obj_content.find("\"peer_id\"", avatar_pos);
                    if (peer_p != std::string::npos) {
                        size_t c = obj_content.find(':', peer_p);
                        size_t end_v = obj_content.find_first_of(",}\n", c);
                        try { entity_snap.avatar.peer_id = std::stoul(trim(obj_content.substr(c + 1, end_v - c - 1))); } catch (...) {}
                    }
                    size_t eye_p = obj_content.find("\"eye_height\"", avatar_pos);
                    if (eye_p != std::string::npos) {
                        size_t c = obj_content.find(':', eye_p);
                        size_t end_v = obj_content.find_first_of(",}\n", c);
                        try { entity_snap.avatar.eye_height = std::stof(trim(obj_content.substr(c + 1, end_v - c - 1))); } catch (...) {}
                    }
                }

                // script
                size_t script_pos = obj_content.find("\"script\"");
                if (script_pos != std::string::npos) {
                    entity_snap.has_script = true;
                    size_t mod_p = obj_content.find("\"module_path\"", script_pos);
                    if (mod_p != std::string::npos) {
                        size_t c = obj_content.find(':', mod_p);
                        size_t q1 = obj_content.find('\"', c);
                        size_t q2 = obj_content.find('\"', q1 + 1);
                        if (q1 != std::string::npos && q2 != std::string::npos) {
                            entity_snap.script.module_path = obj_content.substr(q1 + 1, q2 - q1 - 1);
                        }
                    }
                    size_t fuel_p = obj_content.find("\"fuel_limit\"", script_pos);
                    if (fuel_p != std::string::npos) {
                        size_t c = obj_content.find(':', fuel_p);
                        size_t end_v = obj_content.find_first_of(",}\n", c);
                        try { entity_snap.script.fuel_limit = std::stoull(trim(obj_content.substr(c + 1, end_v - c - 1))); } catch (...) {}
                    }
                    size_t act_p = obj_content.find("\"is_active\"", script_pos);
                    if (act_p != std::string::npos) {
                        size_t c = obj_content.find(':', act_p);
                        size_t end_v = obj_content.find_first_of(",}\n", c);
                        entity_snap.script.is_active = (trim(obj_content.substr(c + 1, end_v - c - 1)) == "true");
                    }
                }

                // space
                size_t space_pos = obj_content.find("\"space\"");
                if (space_pos != std::string::npos) {
                    entity_snap.has_space = true;
                    size_t sid_p = obj_content.find("\"space_id\"", space_pos);
                    if (sid_p != std::string::npos) {
                        size_t c = obj_content.find(':', sid_p);
                        size_t q1 = obj_content.find('\"', c);
                        size_t q2 = obj_content.find('\"', q1 + 1);
                        if (q1 != std::string::npos && q2 != std::string::npos) {
                            entity_snap.space.space_id = obj_content.substr(q1 + 1, q2 - q1 - 1);
                        }
                    }
                    size_t sname_p = obj_content.find("\"name\"", space_pos);
                    if (sname_p != std::string::npos) {
                        size_t c = obj_content.find(':', sname_p);
                        size_t q1 = obj_content.find('\"', c);
                        size_t q2 = obj_content.find('\"', q1 + 1);
                        if (q1 != std::string::npos && q2 != std::string::npos) {
                            entity_snap.space.name = obj_content.substr(q1 + 1, q2 - q1 - 1);
                        }
                    }
                }

                result.entities.push_back(entity_snap);
                entity_cursor = obj_end + 1;
            }
        }
    }

    out_snapshot = result;
    return true;
}

WorldSnapshot WorldSnapshot::capture(const entt::registry& registry, uint64_t tick, const std::string& room_name) {
    WorldSnapshot snap;
    snap.tick = tick;
    snap.room_name = room_name;

    // Iterate all entities with a Transform component
    auto view = registry.view<const Transform>();
    for (auto [entity, transform] : view.each()) {
        EntitySnapshot e_snap;
        e_snap.id = static_cast<uint32_t>(entity);
        e_snap.has_transform = true;
        e_snap.transform = transform;

        if (auto* mesh = registry.try_get<Mesh>(entity)) {
            e_snap.has_mesh = true;
            e_snap.mesh = *mesh;
        }

        if (auto* avatar = registry.try_get<Avatar>(entity)) {
            e_snap.has_avatar = true;
            e_snap.avatar = *avatar;
        }

        if (auto* script = registry.try_get<Script>(entity)) {
            e_snap.has_script = true;
            e_snap.script = *script;
        }

        if (auto* space = registry.try_get<Space>(entity)) {
            e_snap.has_space = true;
            e_snap.space = *space;
        }

        snap.entities.push_back(e_snap);
    }

    return snap;
}

void WorldSnapshot::apply_to(entt::registry& registry) const {
    for (const auto& e_snap : entities) {
        auto entity = static_cast<entt::entity>(e_snap.id);

        if (!registry.valid(entity)) {
            entity = registry.create(entity);
        }

        if (e_snap.has_transform) {
            registry.emplace_or_replace<Transform>(entity, e_snap.transform);
        }
        if (e_snap.has_mesh) {
            registry.emplace_or_replace<Mesh>(entity, e_snap.mesh);
        }
        if (e_snap.has_avatar) {
            registry.emplace_or_replace<Avatar>(entity, e_snap.avatar);
        }
        if (e_snap.has_script) {
            registry.emplace_or_replace<Script>(entity, e_snap.script);
        }
        if (e_snap.has_space) {
            registry.emplace_or_replace<Space>(entity, e_snap.space);
        }
    }
}

bool WorldSnapshot::save_to_file(const std::string& filepath) const {
    std::ofstream file(filepath);
    if (!file.is_open()) {
        std::cerr << "[WorldSnapshot] Failed to open file for writing: " << filepath << "\n";
        return false;
    }
    file << to_json();
    return true;
}

bool WorldSnapshot::load_from_file(const std::string& filepath, WorldSnapshot& out_snapshot) {
    std::ifstream file(filepath);
    if (!file.is_open()) {
        return false;
    }
    std::stringstream buffer;
    buffer << file.rdbuf();
    return from_json(buffer.str(), out_snapshot);
}

WorldSnapshot WorldSnapshot::create_default() {
    WorldSnapshot snap;
    snap.tick = 0;
    snap.room_name = "Room-Alpha-Authoritative";

    // 1. WorldOrigin
    EntitySnapshot e0;
    e0.id = 0;
    e0.has_transform = true;
    e0.transform = Transform(math::Vec3(0.0f, 0.0f, 0.0f));
    e0.has_mesh = true;
    e0.mesh = Mesh("models/WorldOrigin.obj", "materials/default.mat");
    e0.has_space = true;
    e0.space = Space("space_alpha", "Main Plaza World");
    snap.entities.push_back(e0);

    // 2. SpawnPoint
    EntitySnapshot e1;
    e1.id = 1;
    e1.has_transform = true;
    e1.transform = Transform(math::Vec3(0.0f, 1.0f, -5.0f));
    e1.has_mesh = true;
    e1.mesh = Mesh("models/SpawnPoint.obj", "materials/default.mat");
    snap.entities.push_back(e1);

    // 3. Prop_Crate_A
    EntitySnapshot e2;
    e2.id = 2;
    e2.has_transform = true;
    e2.transform = Transform(math::Vec3(2.5f, 0.5f, 3.0f));
    e2.has_mesh = true;
    e2.mesh = Mesh("models/Prop_Crate_A.obj", "materials/wood.mat");
    snap.entities.push_back(e2);

    // 4. Prop_Crate_B
    EntitySnapshot e3;
    e3.id = 3;
    e3.has_transform = true;
    e3.transform = Transform(math::Vec3(-2.5f, 0.5f, 3.0f));
    e3.has_mesh = true;
    e3.mesh = Mesh("models/Prop_Crate_B.obj", "materials/wood.mat");
    snap.entities.push_back(e3);

    // 5. SpinningCube with Script
    EntitySnapshot e4;
    e4.id = 4;
    e4.has_transform = true;
    e4.transform = Transform(math::Vec3(1.5f, 2.0f, -2.0f));
    e4.has_mesh = true;
    e4.mesh = Mesh("models/SpinningCube.obj", "materials/shiny.mat");
    e4.has_script = true;
    e4.script = Script("scripts/spin.wasm", 50000ULL);
    snap.entities.push_back(e4);

    return snap;
}

void WorldSnapshot::print_summary() const {
    std::cout << "\n=======================================================\n";
    std::cout << " ECS REGISTRY SNAPSHOT: Room '" << room_name << "' @ Tick " << tick << "\n";
    std::cout << " Total Entities: " << entities.size() << "\n";
    std::cout << "-------------------------------------------------------\n";
    for (const auto& e : entities) {
        std::cout << " Entity [" << e.id << "]:\n";
        if (e.has_transform) {
            std::cout << "   - Transform: Pos(" << e.transform.position.x << ", " << e.transform.position.y << ", " << e.transform.position.z
                      << ") Rot(" << e.transform.rotation.x << ", " << e.transform.rotation.y << ", " << e.transform.rotation.z << ", " << e.transform.rotation.w
                      << ") Scale(" << e.transform.scale.x << ", " << e.transform.scale.y << ", " << e.transform.scale.z << ")\n";
        }
        if (e.has_mesh) {
            std::cout << "   - Mesh: Asset='" << e.mesh.mesh_asset << "', Material='" << e.mesh.material_id
                      << "', Visible=" << (e.mesh.is_visible ? "true" : "false")
                      << ", Tint=(" << e.mesh.tint_color.x << ", " << e.mesh.tint_color.y << ", " << e.mesh.tint_color.z << ")\n";
        }
        if (e.has_avatar) {
            std::cout << "   - Avatar: UserID='" << e.avatar.user_id << "', Name='" << e.avatar.username
                      << "', PeerID=" << e.avatar.peer_id << ", EyeHeight=" << e.avatar.eye_height << "\n";
        }
        if (e.has_script) {
            std::cout << "   - Script: Module='" << e.script.module_path << "', FuelLimit=" << e.script.fuel_limit
                      << ", Active=" << (e.script.is_active ? "true" : "false") << "\n";
        }
        if (e.has_space) {
            std::cout << "   - Space: ID='" << e.space.space_id << "', Name='" << e.space.name
                      << "', Occupants=" << e.space.max_occupants << "\n";
        }
    }
    std::cout << "=======================================================\n\n";
}

} // namespace crumblt::ecs
