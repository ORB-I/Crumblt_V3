#include "join_menu.hpp"

#include "crumblt/core/http_client.hpp"
#include "crumblt/core/identity.hpp"
#include "crumblt/core/io.hpp"
#include "crumblt/core/json.hpp"

#include <SDL3/SDL_process.h>

#include "imgui.h"
#include "misc/cpp/imgui_stdlib.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <system_error>

#ifndef _WIN32
#include <sys/stat.h>
#endif

namespace fs = std::filesystem;
using crumblt::json::Value;

namespace {

constexpr size_t kMaxRoomIdBytes = 64;
constexpr size_t kMaxDisplayNameBytes = 64;
constexpr size_t kMaxUploaderBytes = 64;
constexpr size_t kMaxRoomListEntries = 10000;
constexpr size_t kMaxTokenFileBytes = 512;

bool token_is_valid(const std::string& token) {
    if (token.size() < 8 || token.size() > 256) return false;
    for (unsigned char c : token) {
        if (c < 0x21 || c > 0x7e) return false;
    }
    return true;
}

bool room_id_is_valid(const std::string& id) {
    if (id.empty() || id.size() > kMaxRoomIdBytes) return false;
    if (id == "." || id == "..") return false;
    for (unsigned char c : id) {
        if (!(std::isalnum(c) || c == '_' || c == '-')) return false;
    }
    return true;
}

std::string bounded_ui_text(const std::string& raw, size_t max_bytes) {
    std::string out;
    out.reserve(std::min(raw.size(), max_bytes));
    for (unsigned char c : raw) {
        if (c < 0x20 || c == 0x7f) continue;
        if (out.size() >= max_bytes) break;
        out.push_back(static_cast<char>(c));
    }
    return out;
}

std::string clean_room_text(const std::string& raw, size_t max_bytes, const char* fallback) {
    std::string cleaned = bounded_ui_text(raw, max_bytes);
    if (cleaned.empty() && fallback) return fallback;
    return cleaned;
}

std::string default_token_path() {
#ifdef _WIN32
    if (const char* local = std::getenv("LOCALAPPDATA"); local && *local) {
        return (fs::path(local) / "Crumblt" / "client_token.txt").generic_string();
    }
#else
    if (const char* xdg = std::getenv("XDG_CONFIG_HOME"); xdg && *xdg) {
        return (fs::path(xdg) / "crumblt" / "client_token.txt").generic_string();
    }
    if (const char* home = std::getenv("HOME"); home && *home) {
        return (fs::path(home) / ".config" / "crumblt" / "client_token.txt").generic_string();
    }
#endif
    // No CWD fallback: a token in the working directory is world-readable
    // and can be planted by other local users. Fail closed (empty path).
    return std::string();
}

bool parse_room_json(const Value& obj, SupervisorRoom& room) {
    if (!obj.is_object()) return false;
    SupervisorRoom parsed;
    parsed.id = obj["id"].as_string();
    if (!room_id_is_valid(parsed.id)) return false;
    parsed.name = clean_room_text(obj["name"].as_string(), 128, "Untitled Room");
    parsed.status = clean_room_text(obj["status"].as_string(), 32, nullptr);
    parsed.uploaded_by = clean_room_text(obj["uploaded_by"].as_string(), kMaxDisplayNameBytes,
                                         "anonymous");
    parsed.last_active = clean_room_text(obj["last_active"].as_string(), 64, nullptr);
    parsed.active = obj["active"].as_bool(false);
    parsed.faulted = obj["faulted"].as_bool(false) || parsed.status == "faulted";
    parsed.quarantined = obj["quarantined"].as_bool(false);
    parsed.players = static_cast<uint32_t>(std::min<uint64_t>(obj["players"].as_uint64(0), 1000000));
    parsed.max_occupants = static_cast<uint32_t>(
        std::min<uint64_t>(obj["max_occupants"].as_uint64(64), 1000000));
    if (parsed.max_occupants == 0) parsed.max_occupants = 64;
    const uint64_t port = obj["port"].as_uint64(0);
    parsed.port = (port > 0 && port <= 65535) ? static_cast<uint16_t>(port) : 0;
    room = std::move(parsed);
    return true;
}

std::string response_error(const crumblt::http::Response& resp) {
    if (!resp.error.empty()) return resp.error;
    std::string msg = resp.error_message();
    if (msg.empty()) msg = "HTTP " + std::to_string(resp.status);
    return msg;
}

std::string http_base(const std::string& raw) {
    crumblt::http::SupervisorEndpoint endpoint;
    std::string error;
    if (crumblt::http::resolve_supervisor_endpoint(raw, endpoint, error)) {
        return endpoint.base_url;
    }
    return crumblt::io::trim_copy(raw);
}

} // namespace

bool fetch_rooms_once(const std::string& supervisor_url,
                      std::vector<SupervisorRoom>& rooms,
                      std::string& error,
                      const std::string& bearer_token) {
    rooms.clear();
    crumblt::http::Options opts;
    opts.timeout_ms = 8000;
    // Listing rooms may include a large registry, allow a generous response.
    opts.max_response_bytes = 64u * 1024u * 1024u;
    std::map<std::string, std::string> hdrs;
    if (!bearer_token.empty()) hdrs["Authorization"] = "Bearer " + bearer_token;
    auto resp = crumblt::http::request("GET",
        crumblt::http::join_url(http_base(supervisor_url), "/rooms"), {}, hdrs, opts);
    if (!resp.ok()) {
        error = response_error(resp);
        return false;
    }
    Value root;
    std::string parse_error;
    if (!Value::parse(resp.body, root, parse_error) || !root.is_array()) {
        error = "supervisor returned invalid room list: " + (parse_error.empty() ? "expected array" : parse_error);
        return false;
    }
    if (root.as_array().size() > kMaxRoomListEntries) {
        error = "supervisor returned too many rooms";
        return false;
    }
    for (const auto& item : root.as_array()) {
        SupervisorRoom room;
        if (parse_room_json(item, room)) rooms.push_back(std::move(room));
    }
    return true;
}

bool supervisor_prepare_room(const std::string& supervisor_url,
                             const std::string& room_id,
                             bool allow_spawn,
                             std::string& host_out,
                             uint16_t& port_out,
                             std::string& error,
                             const std::string& bearer_token) {
    if (!room_id_is_valid(room_id)) {
        error = "invalid room id";
        return false;
    }
    const std::string base = http_base(supervisor_url);
    std::string host;
    uint16_t sup_port = 0;
    if (!crumblt::http::parse_base_url(base, host, sup_port, error)) return false;
    host_out = host;
    port_out = 0;

    std::vector<SupervisorRoom> rooms;
    if (!fetch_rooms_once(base, rooms, error, bearer_token)) return false;
    const SupervisorRoom* found = nullptr;
    for (const auto& room : rooms) {
        if (room.id == room_id) { found = &room; break; }
    }
    if (!found) {
        error = "room not found: " + room_id;
        return false;
    }
    if (found->active && found->port != 0) {
        port_out = found->port;
        return true;
    }
    if (found->quarantined) {
        error = "room is quarantined";
        return false;
    }
    if (!allow_spawn) {
        error = "room is not active";
        return false;
    }
    crumblt::http::Options opts;
    opts.timeout_ms = 10000;
    std::map<std::string, std::string> spawn_hdrs{{"Content-Type", "application/json"}};
    if (!bearer_token.empty()) spawn_hdrs["Authorization"] = "Bearer " + bearer_token;
    auto resp = crumblt::http::request("POST",
        crumblt::http::join_url(base, "/rooms/" + crumblt::http::url_encode_component(room_id) + "/spawn"),
        "{}", spawn_hdrs, opts);
    if (!resp.ok()) {
        // Concurrent spawn by another client may report 409; re-check listing.
        std::vector<SupervisorRoom> again;
        std::string ignored;
        if (fetch_rooms_once(base, again, ignored, bearer_token)) {
            for (const auto& room : again) {
                if (room.id == room_id && room.active && room.port != 0) {
                    port_out = room.port;
                    return true;
                }
            }
        }
        error = response_error(resp);
        return false;
    }
    Value root;
    std::string parse_error;
    if (!Value::parse(resp.body, root, parse_error) || !root.is_object()) {
        error = "spawn returned invalid JSON: " + parse_error;
        return false;
    }
    SupervisorRoom spawned;
    if (!parse_room_json(root, spawned) || spawned.port == 0) {
        error = "spawn did not report a room port";
        return false;
    }
    port_out = spawned.port;
    return true;
}

bool upload_room_file(const std::string& supervisor_url,
                      const std::string& file_path,
                      const std::string& uploader,
                      std::string& room_id_out,
                      std::string& error,
                      const std::function<void(uint64_t, uint64_t)>& progress,
                      const std::string& bearer_token) {
    room_id_out.clear();
    std::error_code ec;
    fs::path path(file_path);
    if (file_path.empty() || !fs::is_regular_file(path, ec)) {
        error = "file not found: " + file_path;
        return false;
    }
    std::string filename = path.filename().generic_string();
    if (filename.empty() || filename.size() > 128) {
        error = "unsafe room filename";
        return false;
    }
    for (unsigned char c : filename) {
        if (c == '/' || c == '\\' || c == ':' || c < 0x20 || c == 0x7f) {
            error = "unsafe room filename";
            return false;
        }
    }
    const std::string clean_uploader = uploader.empty()
        ? std::string("anonymous")
        : bounded_ui_text(uploader, kMaxUploaderBytes);
    crumblt::http::Options opts;
    opts.timeout_ms = 120000;
    std::map<std::string, std::string> headers;
    headers["Content-Type"] = "application/json";
    headers["X-Room-Filename"] = filename;
    headers["X-Uploader"] = clean_uploader.empty() ? std::string("anonymous") : clean_uploader;
    if (!bearer_token.empty()) headers["Authorization"] = "Bearer " + bearer_token;
    auto resp = crumblt::http::upload_file(
        crumblt::http::join_url(http_base(supervisor_url), "/rooms/upload"),
        path, headers, progress, opts);
    if (!resp.ok()) {
        error = response_error(resp);
        return false;
    }
    Value root;
    std::string parse_error;
    if (!Value::parse(resp.body, root, parse_error) || !root.is_object()) {
        error = "upload returned invalid JSON: " + parse_error;
        return false;
    }
    room_id_out = root["room_id"].as_string();
    if (room_id_out.empty()) room_id_out = root["id"].as_string();
    if (!room_id_is_valid(room_id_out)) {
        room_id_out.clear();
        error = "upload response is missing a valid room id";
        return false;
    }
    return true;
}

std::string load_or_create_token(const std::string& explicit_token,
                                 const std::string& token_file_override,
                                 std::string& token_path_out) {
    const std::string token_path = token_file_override.empty()
        ? default_token_path() : token_file_override;
    if (token_path.empty()) return std::string(); // no safe default location
    token_path_out = token_path;
    if (!explicit_token.empty()) {
        // An explicitly supplied malformed token is rejected instead of being
        // silently replaced by a different local token file identity.
        return token_is_valid(explicit_token) ? explicit_token : std::string();
    }

    std::string existing;
    std::string ignored;
    if (crumblt::io::read_file(token_path, existing, &ignored, kMaxTokenFileBytes)) {
        existing = crumblt::io::trim_copy(existing);
        if (token_is_valid(existing)) return existing;
    }
    const std::string generated = crumblt::identity::generate_token();
    if (!token_is_valid(generated)) return {};
    const fs::path p(token_path);
    if (p.has_parent_path()) {
        (void)crumblt::io::ensure_directory(p.parent_path(), &ignored);
    }
    const bool wrote = crumblt::io::write_file_owner_only(p, generated + "\n", &ignored);
    if (!wrote) return std::string();
    return generated;
}

bool launch_studio_process(const std::string& client_exe_dir, std::string& error) {
    if (client_exe_dir.empty()) {
        error = "client executable directory is unknown";
        return false;
    }
    std::vector<fs::path> candidates;
    const fs::path base(client_exe_dir);
#ifdef _WIN32
    const std::string studio_name = "crumblt-studio.exe";
#else
    const std::string studio_name = "crumblt-studio";
#endif
    // Only look next to the client or in the sibling Studio build directory.
    // Never search the current working directory or honor env overrides, which
    // could launch an unrelated executable dropped into a shared directory.
    candidates.push_back(base / studio_name);
    candidates.push_back(base / ".." / "studio" / studio_name);

    std::error_code ec;
    fs::path studio_path;
    for (const auto& candidate : candidates) {
        ec.clear();
        if (!fs::is_regular_file(candidate, ec) || ec) continue;
        fs::path canonical = fs::weakly_canonical(candidate, ec);
        if (ec) {
            ec.clear();
            canonical = fs::absolute(candidate, ec);
        }
        if (!canonical.empty() && fs::is_regular_file(canonical, ec) && !ec) {
            studio_path = std::move(canonical);
            break;
        }
    }
    if (studio_path.empty()) {
        error = "crumblt-studio executable was not found next to the client";
        return false;
    }
    std::string studio_str = studio_path.generic_string();
    const char* args[2] = { studio_str.c_str(), nullptr };
    SDL_PropertiesID props = SDL_CreateProperties();
    if (props == 0) {
        error = std::string("SDL_CreateProperties failed: ") + SDL_GetError();
        return false;
    }
    SDL_SetPointerProperty(props, SDL_PROP_PROCESS_CREATE_ARGS_POINTER, const_cast<char**>(args));
    SDL_SetBooleanProperty(props, SDL_PROP_PROCESS_CREATE_BACKGROUND_BOOLEAN, true);
    SDL_Process* proc = SDL_CreateProcessWithProperties(props);
    SDL_DestroyProperties(props);
    if (!proc) {
        error = std::string("could not launch Studio: ") + SDL_GetError();
        return false;
    }
    SDL_DestroyProcess(proc);
    return true;
}


namespace {
crumblt::http::SecureUrlPolicy join_secure_policy() {
    crumblt::http::SecureUrlPolicy policy;
#ifdef CRUMBLT_ALLOW_PLAINTEXT_REMOTE
    policy.allow_plaintext_remote = true;
#endif
    return policy;
}
} // namespace

JoinMenu::JoinMenu(JoinMenuConfig cfg) : cfg_(std::move(cfg)) {
    std::string host = "127.0.0.1";
    std::string port = "8080";
    bool secure = false;
    crumblt::http::SupervisorEndpoint endpoint;
    std::string endpoint_error;
    if (crumblt::http::resolve_supervisor_endpoint(cfg_.supervisor_url, endpoint, endpoint_error)) {
        host = endpoint.host;
        port = std::to_string(endpoint.port);
        secure = endpoint.tls;
    } else {
        std::string base = crumblt::io::trim_copy(cfg_.supervisor_url);
        const std::string lower_base = crumblt::io::ascii_lower(base);
        if (lower_base.rfind("http://", 0) == 0) base = base.substr(7);
        else if (lower_base.rfind("https://", 0) == 0) { base = base.substr(8); secure = true; }
        else if (lower_base.rfind("ws://", 0) == 0) base = base.substr(5);
        else if (lower_base.rfind("wss://", 0) == 0) { base = base.substr(6); secure = true; }
        while (!base.empty() && base.back() == '/') base.pop_back();
        host = base;
        const size_t colon = base.rfind(':');
        if (colon != std::string::npos && base.find(']') == std::string::npos) {
            host = base.substr(0, colon);
            port = base.substr(colon + 1);
            if (port.empty() || port.size() > 5) port = "8080";
        }
        if (host.empty()) host = "127.0.0.1";
    }
    secure_ = secure;
    host = bounded_ui_text(host, sizeof(host_buf_) - 1);
    port = bounded_ui_text(port, sizeof(port_buf_) - 1);
    std::snprintf(host_buf_, sizeof(host_buf_), "%s", host.c_str());
    std::snprintf(port_buf_, sizeof(port_buf_), "%s", port.c_str());
    name_buf_ = cfg_.display_name.empty()
        ? "Player"
        : bounded_ui_text(cfg_.display_name, kMaxDisplayNameBytes);
    if (name_buf_.empty()) name_buf_ = "Player";
    upload_path_buf_ = bounded_ui_text(cfg_.upload_path, 4096);
    selected_room_ = room_id_is_valid(cfg_.selected_room) ? cfg_.selected_room : std::string();
}

JoinMenu::~JoinMenu() {
    shutdown();
}

void JoinMenu::shutdown() {
    if (worker_.joinable()) worker_.join();
    work_.reset();
    fetching_ = uploading_ = spawning_ = false;
}

std::string JoinMenu::current_base_url() const {
    // SecureUrlPolicy enforced by resolve/derive callers; plaintext remote
    // hosts are refused there with a clear error.
    std::string host = crumblt::io::trim_copy(host_buf_);
    bool secure = secure_;
    const std::string lower_host = crumblt::io::ascii_lower(host);
    if (lower_host.rfind("https://", 0) == 0) {
        secure = true;
        host = host.substr(8);
    } else if (lower_host.rfind("wss://", 0) == 0) {
        secure = true;
        host = host.substr(6);
    } else if (lower_host.rfind("http://", 0) == 0) {
        secure = false;
        host = host.substr(7);
    } else if (lower_host.rfind("ws://", 0) == 0) {
        secure = false;
        host = host.substr(5);
    }
    while (!host.empty() && host.back() == '/') host.pop_back();
    // Allow pasting host:port into the host field.
    if (host.find(':') != std::string::npos && host.find(']') == std::string::npos) {
        return std::string(secure ? "https://" : "http://") + host;
    }
    std::string port = crumblt::io::trim_copy(port_buf_);
    if (port.empty()) port = secure ? "443" : "8080";
    return std::string(secure ? "https://" : "http://") + host + ":" + port;
}

std::string JoinMenu::uploader_name() const {
    std::string name = bounded_ui_text(crumblt::io::trim_copy(name_buf_),
                                      kMaxDisplayNameBytes);
    if (name.empty()) name = "anonymous";
    return name;
}

void JoinMenu::start_fetch() {
    if (fetching_ || uploading_ || spawning_) return;
    if (worker_.joinable()) worker_.join();
    fetching_ = true;
    work_error_.clear();
    auto state = std::make_shared<WorkState>();
    state->action = "fetch";
    work_ = state;
    const std::string base = current_base_url();
    const std::string bearer = cfg_.bearer_token;
    worker_ = std::thread([state, base, bearer]() {
        std::vector<SupervisorRoom> rooms;
        std::string error;
        const bool ok = fetch_rooms_once(base, rooms, error, bearer);
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->ok = ok;
            state->error = error;
            state->rooms = std::move(rooms);
        }
        state->done.store(true);
    });
}

void JoinMenu::start_upload() {
    if (fetching_ || uploading_ || spawning_) return;
    const std::string path = bounded_ui_text(crumblt::io::trim_copy(upload_path_buf_), 4096);
    if (path.empty()) {
        error_ = "choose a room JSON file to upload";
        return;
    }
    if (worker_.joinable()) worker_.join();
    uploading_ = true;
    work_error_.clear();
    message_.clear();
    error_.clear();
    auto state = std::make_shared<WorkState>();
    state->action = "upload";
    work_ = state;
    const std::string base = current_base_url();
    const std::string uploader = uploader_name();
    const std::string bearer = cfg_.bearer_token;
    worker_ = std::thread([state, base, path, uploader, bearer]() {
        std::string room_id;
        std::string error;
        const bool ok = upload_room_file(base, path, uploader, room_id, error,
            [state](uint64_t sent, uint64_t total) {
                state->progress_bytes.store(sent);
                state->total_bytes.store(total);
            }, bearer);
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->ok = ok;
            state->error = error;
            state->uploaded_room_id = room_id;
        }
        state->done.store(true);
    });
}

void JoinMenu::start_spawn(const std::string& room_id) {
    if (fetching_ || uploading_ || spawning_) return;
    if (!room_id_is_valid(room_id)) {
        error_ = "invalid room id";
        return;
    }
    const std::string base = current_base_url();
    std::string host;
    uint16_t sup_port = 0;
    std::string parse_error;
    if (!crumblt::http::parse_base_url(base, host, sup_port, parse_error)) {
        error_ = "invalid supervisor address: " + parse_error;
        return;
    }
    if (worker_.joinable()) worker_.join();
    spawning_ = true;
    pending_join_room_ = room_id;
    work_error_.clear();
    error_.clear();
    auto state = std::make_shared<WorkState>();
    state->action = "spawn";
    work_ = state;
    const std::string bearer = cfg_.bearer_token;
    worker_ = std::thread([state, base, host, room_id, bearer]() {
        std::string error;
        uint16_t port = 0;
        std::string resolved_host;
        const bool ok = supervisor_prepare_room(base, room_id, true, resolved_host, port, error, bearer);
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->ok = ok;
            state->error = error;
            if (ok) {
                state->room.id = room_id;
                state->room.port = port;
            }
        }
        state->done.store(true);
    });
}

void JoinMenu::poll_work() {
    if (!work_ || !work_->done.load()) return;
    if (worker_.joinable()) worker_.join();
    auto state = work_;
    work_.reset();
    std::string action;
    bool ok = false;
    std::string error;
    std::vector<SupervisorRoom> rooms;
    std::string uploaded_id;
    uint16_t spawned_port = 0;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        action = state->action;
        ok = state->ok;
        error = state->error;
        rooms = state->rooms;
        uploaded_id = state->uploaded_room_id;
        spawned_port = state->room.port;
    }

    if (action == "fetch") {
        fetching_ = false;
        fetched_once_ = true;
        if (ok) {
            rooms_ = std::move(rooms);
            error_.clear();
            bool selection_valid = false;
            for (const auto& room : rooms_) {
                if (room.id == selected_room_) { selection_valid = true; break; }
            }
            if (!selection_valid) {
                selected_room_.clear();
                for (const auto& room : rooms_) {
                    if (room.active) { selected_room_ = room.id; break; }
                }
                if (selected_room_.empty() && !rooms_.empty()) selected_room_ = rooms_.front().id;
            }
        } else {
            error_ = "Supervisor error: " + error;
        }
    } else if (action == "upload") {
        uploading_ = false;
        if (ok) {
            message_ = "Uploaded room " + uploaded_id;
            error_.clear();
            selected_room_ = uploaded_id;
            last_fetch_time_ = -1000.0;
        } else {
            error_ = "Upload rejected: " + error;
        }
    } else if (action == "spawn") {
        spawning_ = false;
        if (ok && spawned_port != 0) {
            JoinMenuResult result;
            result.action = JoinMenuResult::Action::JoinRoom;
            result.room_id = pending_join_room_;
            const std::string base = current_base_url();
            std::string host;
            uint16_t sup_port = 0;
            std::string parse_error;
            if (crumblt::http::parse_base_url(base, host, sup_port, parse_error)) {
                result.host = host;
                result.port = sup_port;
                result.ws_path = "/room/" + pending_join_room_;
                std::string ws_error;
                if (!crumblt::http::derive_ws_url(
                        base, result.ws_path, result.ws_url, ws_error, join_secure_policy()))
                    result.error = ws_error;
            } else {
                // Never guess a ws:// fallback from an unparsable supervisor
                // address; leave ws_url empty so the join fails visibly instead
                // of silently downgrading a TLS endpoint.
                result.host = crumblt::io::trim_copy(host_buf_);
                result.port = spawned_port;
                result.ws_path = "/room/" + pending_join_room_;
                result.error = "invalid supervisor address: " + parse_error;
            }
            result.username = uploader_name();
            ready_result_ = result;
        } else {
            error_ = "Could not start room: " + error;
        }
        pending_join_room_.clear();
    }
}

JoinMenuResult JoinMenu::draw(float dt) {
    (void)dt;
    if (ready_result_) {
        JoinMenuResult result = std::move(*ready_result_);
        ready_result_.reset();
        return result;
    }
    poll_work();
    if (ready_result_) {
        JoinMenuResult result = std::move(*ready_result_);
        ready_result_.reset();
        return result;
    }

    now_time_ = ImGui::GetTime();
    if (!fetching_ && !uploading_ && !spawning_ &&
        (now_time_ - last_fetch_time_ > 3.0 || !fetched_once_)) {
        last_fetch_time_ = now_time_;
        start_fetch();
    }

    JoinMenuResult result;
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const ImVec2 center = viewport->GetCenter();
    ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(720, 620), ImGuiCond_FirstUseEver);
    ImGui::Begin("Crumblt - Join a Room", nullptr, ImGuiWindowFlags_NoCollapse);

    ImGui::TextUnformatted("Host a room with crumblt-supervisor, pick an active room, and join.");
    ImGui::Separator();

    // --- Connection settings ---
    ImGui::TextUnformatted("Supervisor");
    ImGui::SetNextItemWidth(240);
    if (ImGui::InputText("Host", host_buf_, sizeof(host_buf_))) {
        fetched_once_ = false;
        last_fetch_time_ = -1000.0;
    }
    ImGui::SameLine();
    ImGui::SetNextItemWidth(90);
    if (ImGui::InputText("Port", port_buf_, sizeof(port_buf_))) {
        fetched_once_ = false;
        last_fetch_time_ = -1000.0;
    }
    ImGui::SameLine();
    if (ImGui::Checkbox("TLS (https + wss)", &secure_)) {
        fetched_once_ = false;
        last_fetch_time_ = -1000.0;
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("https:// supervisors use HTTPS API calls and derive wss:// join URLs.\n"
                          "Never downgrades wss:// to plain ws://.");
    }
    ImGui::SameLine();
    const bool can_refresh = !fetching_ && !uploading_ && !spawning_;
    ImGui::BeginDisabled(!can_refresh);
    if (ImGui::Button(fetching_ ? "Refreshing..." : "Refresh")) {
        start_fetch();
    }
    ImGui::EndDisabled();
    ImGui::SetNextItemWidth(240);
    if (ImGui::InputText("Display name", &name_buf_)) {
        name_buf_ = bounded_ui_text(name_buf_, kMaxDisplayNameBytes);
    } else if (name_buf_.size() > kMaxDisplayNameBytes) {
        name_buf_ = bounded_ui_text(name_buf_, kMaxDisplayNameBytes);
    }
    ImGui::SameLine();
    ImGui::TextDisabled("id: %s", cfg_.token.empty() ? "(pending)" : crumblt::identity::token_tag(cfg_.token).substr(0, 8).c_str());
    if (!error_.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.45f, 0.40f, 1.0f));
        ImGui::TextWrapped("%s", error_.c_str());
        ImGui::PopStyleColor();
    }
    if (!message_.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.45f, 0.95f, 0.55f, 1.0f));
        ImGui::TextWrapped("%s", message_.c_str());
        ImGui::PopStyleColor();
    }

    ImGui::Separator();
    // --- Room list ---
    int active_count = 0;
    for (const auto& room : rooms_) if (room.active) ++active_count;
    ImGui::Text("Rooms (%d active / %d total)", active_count, static_cast<int>(rooms_.size()));
    if (fetched_once_ && rooms_.empty() && error_.empty()) {
        ImGui::TextDisabled("No rooms have been uploaded yet.");
    }
    if (active_count == 0 && fetched_once_ && !rooms_.empty()) {
        ImGui::TextDisabled("No active rooms. Start an uploaded room below or upload a room JSON.");
    }
    ImGui::BeginChild("RoomList", ImVec2(0, 220), ImGuiChildFlags_Borders);
    if (rooms_.empty()) {
        ImGui::TextDisabled(fetching_ ? "Fetching rooms from supervisor..." : "No rooms available.");
    } else {
        // Active rooms first, then inactive/faulted rooms.
        std::vector<const SupervisorRoom*> ordered;
        ordered.reserve(rooms_.size());
        for (const auto& room : rooms_) if (room.active) ordered.push_back(&room);
        for (const auto& room : rooms_) if (!room.active) ordered.push_back(&room);
        for (const SupervisorRoom* rp : ordered) {
            const SupervisorRoom& room = *rp;
            ImGui::PushID(room.id.c_str());
            std::string label = room.name + "  [" + room.id + "]";
            const bool selected = (room.id == selected_room_);
            if (ImGui::Selectable(label.c_str(), selected, ImGuiSelectableFlags_SpanAllColumns)) {
                selected_room_ = room.id;
            }
            ImGui::SameLine();
            std::string badge = room.active ? "ACTIVE"
                : (room.quarantined ? "QUARANTINED" : (room.faulted ? "FAULTED" : room.status));
            ImVec4 color = room.active ? ImVec4(0.45f, 0.95f, 0.55f, 1.0f)
                : (room.faulted ? ImVec4(1.0f, 0.45f, 0.40f, 1.0f) : ImVec4(0.75f, 0.75f, 0.80f, 1.0f));
            ImGui::TextColored(color, "%s", badge.c_str());
            ImGui::SameLine();
            ImGui::TextDisabled("players %u/%u  by %s",
                room.players, room.max_occupants, room.uploaded_by.c_str());
            if (room.active) {
                std::string room_join_url;
                std::string url_error;
                if (crumblt::http::derive_ws_url(current_base_url(),
                        "/room/" + room.id, room_join_url, url_error, join_secure_policy())) {
                    ImGui::TextDisabled("  %s", room_join_url.c_str());
                }
            }
            ImGui::PopID();
        }
    }
    ImGui::EndChild();

    const SupervisorRoom* selected = nullptr;
    for (const auto& room : rooms_) {
        if (room.id == selected_room_) { selected = &room; break; }
    }
    bool join_disabled = !selected || spawning_ || fetching_ || uploading_ ||
                         selected->quarantined || (selected->active && selected->port == 0);
    if (selected && selected->active && selected->port != 0) {
        join_disabled = spawning_ || fetching_ || uploading_;
    }
    ImGui::BeginDisabled(join_disabled);
    const char* join_label = spawning_ ? "Starting room..."
        : (selected && !selected->active ? "Start & Join" : "Join");
    bool join_now = false;
    if (ImGui::Button(join_label, ImVec2(160, 0))) {
        if (selected) {
            if (selected->active && selected->port != 0) {
                result.action = JoinMenuResult::Action::JoinRoom;
                result.room_id = selected->id;
                std::string host;
                uint16_t sup_port = 0;
                std::string parse_error;
                if (crumblt::http::parse_base_url(current_base_url(), host, sup_port, parse_error)) {
                    result.host = host;
                    result.port = sup_port;
                    result.ws_path = "/room/" + selected->id;
                    std::string ws_error;
                    if (!crumblt::http::derive_ws_url(
                            current_base_url(), result.ws_path, result.ws_url, ws_error, join_secure_policy()))
                        result.error = ws_error;
                } else {
                    result.host = crumblt::io::trim_copy(host_buf_);
                    result.port = 0;
                    result.ws_path = "/room/" + selected->id;
                    result.error = "invalid supervisor address: " + parse_error;
                }
                result.username = uploader_name();
                join_now = true;
            } else {
                start_spawn(selected->id);
            }
        }
    }
    ImGui::EndDisabled();
    if (join_now) {
        ImGui::End();
        return result;
    }
    if (selected) {
        ImGui::SameLine();
        ImGui::TextDisabled("Selected: %s (%s)", selected->name.c_str(), selected->id.c_str());
        if (selected->quarantined) {
            ImGui::SameLine();
            ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.40f, 1.0f), "quarantined - cannot start");
        }
        std::string selected_url;
        std::string url_error;
        if (crumblt::http::derive_ws_url(current_base_url(),
                "/room/" + selected->id, selected_url, url_error, join_secure_policy())) {
            ImGui::Text("Join URL: %s", selected_url.c_str());
        } else {
            ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.40f, 1.0f),
                               "Join URL error: %s", url_error.c_str());
        }
    }

    ImGui::Separator();
    // --- Local room upload ---
    ImGui::TextUnformatted("Upload a local room JSON");
    if (active_count == 0) {
        ImGui::TextDisabled("No active rooms: upload a room file, then Start & Join.");
    }
    ImGui::SetNextItemWidth(-150);
    if (ImGui::InputTextWithHint("##room_json_path", "path to room.json (e.g. rooms/Test_Room.json)", &upload_path_buf_)) {
        upload_path_buf_ = bounded_ui_text(upload_path_buf_, 4096);
    } else if (upload_path_buf_.size() > 4096) {
        upload_path_buf_ = bounded_ui_text(upload_path_buf_, 4096);
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(uploading_ || fetching_ || spawning_ || crumblt::io::trim_copy(upload_path_buf_).empty());
    if (ImGui::Button(uploading_ ? "Uploading..." : "Upload", ImVec2(120, 0))) {
        start_upload();
    }
    ImGui::EndDisabled();
    if (uploading_) {
        const uint64_t sent = work_ ? work_->progress_bytes.load() : 0;
        const uint64_t total = work_ ? work_->total_bytes.load() : 0;
        const float frac = total > 0 ? static_cast<float>(static_cast<double>(sent) / static_cast<double>(total)) : 0.0f;
        char overlay[96];
        std::snprintf(overlay, sizeof(overlay), "%llu / %llu bytes",
                      static_cast<unsigned long long>(sent), static_cast<unsigned long long>(total));
        ImGui::ProgressBar(frac, ImVec2(-1.0f, 0.0f), overlay);
    }

    ImGui::Separator();
    if (ImGui::Button("Play Local / Studio", ImVec2(220, 0))) {
        result.action = JoinMenuResult::Action::PlayLocal;
        result.username = uploader_name();
    }
    ImGui::SameLine();
    if (ImGui::Button("Quit", ImVec2(100, 0))) {
        result.action = JoinMenuResult::Action::Quit;
    }
    ImGui::SameLine();
    ImGui::TextDisabled("Local editor loop, no network required.");

    ImGui::End();
    return result;
}
