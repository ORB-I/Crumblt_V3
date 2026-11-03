#include "crumblt/core/room_state.hpp"
#include <fstream>
#include <sstream>
#include <iostream>
#include <iomanip>
#include <cctype>

namespace crumblt {

RoomState RoomState::create_default() {
    RoomState state;
    state.room_name = "Room-Alpha";
    state.tick = 1;

    state.entities = {
        {1, "WorldOrigin", math::Transform(math::Vec3(0.0f, 0.0f, 0.0f), math::Quat::identity(), math::Vec3(1.0f, 1.0f, 1.0f))},
        {2, "SpawnPoint",  math::Transform(math::Vec3(0.0f, 1.0f, -5.0f), math::Quat::identity(), math::Vec3(1.0f, 1.0f, 1.0f))},
        {3, "Prop_Crate_A", math::Transform(math::Vec3(2.5f, 0.5f, 3.0f), math::Quat::identity(), math::Vec3(1.0f, 1.0f, 1.0f))},
        {4, "Prop_Crate_B", math::Transform(math::Vec3(-2.5f, 0.5f, 3.0f), math::Quat::identity(), math::Vec3(1.0f, 1.0f, 1.0f))},
        {5, "SpinningCube", math::Transform(math::Vec3(0.0f, 2.0f, 0.0f), math::Quat::identity(), math::Vec3(0.5f, 0.5f, 0.5f))}
    };

    return state;
}

std::string RoomState::to_json() const {
    std::ostringstream ss;
    ss << "{\n";
    ss << "  \"room_name\": \"" << room_name << "\",\n";
    ss << "  \"tick\": " << tick << ",\n";
    ss << "  \"entities\": [\n";

    for (size_t i = 0; i < entities.size(); ++i) {
        const auto& e = entities[i];
        ss << "    {\n";
        ss << "      \"id\": " << e.id << ",\n";
        ss << "      \"name\": \"" << e.name << "\",\n";
        ss << "      \"transform\": {\n";
        ss << "        \"position\": [" << e.transform.position.x << ", " << e.transform.position.y << ", " << e.transform.position.z << "],\n";
        ss << "        \"rotation\": [" << e.transform.rotation.x << ", " << e.transform.rotation.y << ", " << e.transform.rotation.z << ", " << e.transform.rotation.w << "],\n";
        ss << "        \"scale\": [" << e.transform.scale.x << ", " << e.transform.scale.y << ", " << e.transform.scale.z << "]\n";
        ss << "      }\n";
        ss << "    }" << (i + 1 < entities.size() ? "," : "") << "\n";
    }

    ss << "  ]\n";
    ss << "}\n";
    return ss.str();
}

static std::string trim(const std::string& str) {
    size_t first = str.find_first_not_of(" \t\n\r");
    if (first == std::string::npos) return "";
    size_t last = str.find_last_not_of(" \t\n\r");
    return str.substr(first, (last - first + 1));
}

bool RoomState::from_json(const std::string& json_str, RoomState& out_state) {
    RoomState result;
    result.entities.clear();

    // Simple and robust parser for our RoomState schema
    size_t pos = 0;

    auto find_key = [&](const std::string& key) -> size_t {
        std::string pattern = "\"" + key + "\"";
        return json_str.find(pattern, pos);
    };

    // Parse room_name
    size_t name_pos = json_str.find("\"room_name\"");
    if (name_pos != std::string::npos) {
        size_t colon = json_str.find(':', name_pos);
        size_t q1 = json_str.find('\"', colon);
        if (q1 != std::string::npos) {
            size_t q2 = json_str.find('\"', q1 + 1);
            if (q2 != std::string::npos) {
                result.room_name = json_str.substr(q1 + 1, q2 - q1 - 1);
            }
        }
    }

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

    // Parse entities array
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
                
                // Find matching closing brace for this entity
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
                EntityState entity;

                // id
                size_t id_p = obj_content.find("\"id\"");
                if (id_p != std::string::npos) {
                    size_t c = obj_content.find(':', id_p);
                    size_t e = obj_content.find_first_of(",}\n", c);
                    try {
                        entity.id = static_cast<uint32_t>(std::stoul(trim(obj_content.substr(c + 1, e - c - 1))));
                    } catch (...) {}
                }

                // name
                size_t n_p = obj_content.find("\"name\"");
                if (n_p != std::string::npos) {
                    size_t c = obj_content.find(':', n_p);
                    size_t q1 = obj_content.find('\"', c);
                    if (q1 != std::string::npos) {
                        size_t q2 = obj_content.find('\"', q1 + 1);
                        if (q2 != std::string::npos) {
                            entity.name = obj_content.substr(q1 + 1, q2 - q1 - 1);
                        }
                    }
                }

                auto parse_float_array = [&](const std::string& field_name, std::vector<float>& out_floats) {
                    size_t fp = obj_content.find("\"" + field_name + "\"");
                    if (fp == std::string::npos) return;
                    size_t b_open = obj_content.find('[', fp);
                    size_t b_close = obj_content.find(']', b_open);
                    if (b_open == std::string::npos || b_close == std::string::npos) return;
                    std::string nums = obj_content.substr(b_open + 1, b_close - b_open - 1);
                    std::stringstream num_stream(nums);
                    std::string item;
                    while (std::getline(num_stream, item, ',')) {
                        try {
                            out_floats.push_back(std::stof(trim(item)));
                        } catch (...) {}
                    }
                };

                std::vector<float> pos_vals;
                parse_float_array("position", pos_vals);
                if (pos_vals.size() >= 3) {
                    entity.transform.position = math::Vec3(pos_vals[0], pos_vals[1], pos_vals[2]);
                }

                std::vector<float> rot_vals;
                parse_float_array("rotation", rot_vals);
                if (rot_vals.size() >= 4) {
                    entity.transform.rotation = math::Quat(rot_vals[0], rot_vals[1], rot_vals[2], rot_vals[3]);
                }

                std::vector<float> scl_vals;
                parse_float_array("scale", scl_vals);
                if (scl_vals.size() >= 3) {
                    entity.transform.scale = math::Vec3(scl_vals[0], scl_vals[1], scl_vals[2]);
                }

                result.entities.push_back(entity);
                entity_cursor = obj_end + 1;
            }
        }
    }

    out_state = result;
    return true;
}

bool RoomState::save_to_file(const std::string& filepath) const {
    std::ofstream file(filepath, std::ios::out | std::ios::trunc);
    if (!file.is_open()) {
        std::cerr << "[Persistence] Failed to open " << filepath << " for writing.\n";
        return false;
    }
    file << to_json();
    file.close();
    return true;
}

bool RoomState::load_from_file(const std::string& filepath, RoomState& out_state) {
    std::ifstream file(filepath, std::ios::in);
    if (!file.is_open()) {
        return false;
    }
    std::stringstream buffer;
    buffer << file.rdbuf();
    file.close();
    return from_json(buffer.str(), out_state);
}

void RoomState::print() const {
    std::cout << "Room: " << room_name << " (Tick: " << tick << ")\n";
    std::cout << "Entities (" << entities.size() << "):\n";
    for (const auto& e : entities) {
        std::cout << "  - [ID: " << e.id << "] " << std::setw(15) << std::left << e.name << " | Pos: ["
                  << e.transform.position.x << ", "
                  << e.transform.position.y << ", "
                  << e.transform.position.z << "] | Scale: ["
                  << e.transform.scale.x << ", "
                  << e.transform.scale.y << ", "
                  << e.transform.scale.z << "]\n";
    }
}

} // namespace crumblt
