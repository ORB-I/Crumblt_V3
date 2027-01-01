#include "studio_all.hpp"
#include "studio_publish.hpp"
#include "crumblt/core/http_client.hpp"
#include "crumblt/core/io.hpp"
#include "crumblt/core/json.hpp"
#include "crumblt/core/room_schema.hpp"
#include "crumblt/core/supabase_client.hpp"
#include "crumblt/core/assets.hpp"
#include "crumblt/core/avatar_render.hpp"
#include "crumblt/core/gui.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <thread>
#include <ctime>
#include <unordered_set>

// Studio room upload + choosable local save location.
//
// Upload: serializes the current registry to the same room JSON the
// supervisor validates (crumblt::room::validate_room_json), then POSTs
// it to /api/v1/rooms/upload with a bearer token carrying room:upload.
// Token source (first hit): remembered Supabase account (shared
// %LOCALAPPDATA%\Crumblt\supabase_session.json with the client/launcher,
// verified bridge /api/v1/auth/account -> (owner,user) token), else a
// persisted per-device guest token (/api/v1/auth/device, user tier) shared
// with the client in %LOCALAPPDATA%\Crumblt\device_token.txt. An explicit
// bearer override in the modal wins over both. Studio also has its own
// account login (File > Log In...): password sign-in saves to this same
// shared session file. The password itself is never stored.
namespace crumblt::studio_publish {
namespace fs = std::filesystem;
using crumblt::studio_types::ProjectState;

namespace {

std::string trim_str(const std::string& s) {
    size_t b = 0; while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    size_t e = s.size(); while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return s.substr(b, e - b);
}


std::string format_expiry_readable(const std::string& iso) {
    const std::string s = trim_str(iso);
    if (s.size() < 16 || s[4] != '-' || s[7] != '-') return s;
    auto num = [&](size_t pos, size_t len) -> int {
        int v = 0;
        for (size_t i = pos; i < pos + len && i < s.size(); ++i) {
            if (s[i] < '0' || s[i] > '9') return -1;
            v = v * 10 + (s[i] - '0');
        }
        return v;
    };
    const int year = num(0, 4), mon = num(5, 2), day = num(8, 2), hour = num(11, 2), min = num(14, 2);
    if (year < 1970 || mon < 1 || mon > 12 || day < 1 || day > 31 || hour < 0 || hour > 23 || min < 0 || min > 59) return s;
    std::tm tmv{};
    tmv.tm_year = year - 1900; tmv.tm_mon = mon - 1; tmv.tm_mday = day;
    tmv.tm_hour = hour; tmv.tm_min = min; tmv.tm_isdst = -1;
#ifdef _WIN32
    const std::time_t utc = _mkgmtime(&tmv);
#else
    const std::time_t utc = timegm(&tmv);
#endif
    std::tm local{};
    localtime_s(&local, &utc);
    char buf[64]{};
    std::strftime(buf, sizeof(buf), "%b %d, %I:%M %p", &local);
    std::string out(buf);
    const size_t comma = out.find(", ");
    if (comma != std::string::npos && comma + 2 < out.size() && out[comma + 2] == '0') out.erase(comma + 2, 1);
    const size_t colon = out.find(':');
    if (colon != std::string::npos && colon >= 2 && out[colon - 2] == '0') out.erase(colon - 2, 1);
    return out;
}

// Shared session location with the client + launcher (remembered login).
std::string shared_session_path_impl() {
#ifdef _WIN32
    char buf[1024]{};
    DWORD n = GetEnvironmentVariableA("LOCALAPPDATA", buf, static_cast<DWORD>(sizeof(buf)));
    if (n > 0 && n < sizeof(buf)) return std::string(buf) + "\\Crumblt\\supabase_session.json";
#endif
    return std::string{};
}

// Shared device-identity token location with the client. Owner-only file;
// sent as Authorization on /api/v1/auth/device to keep the same identity.
std::string shared_device_token_path_impl() {
#ifdef _WIN32
    char buf[1024]{};
    DWORD n = GetEnvironmentVariableA("LOCALAPPDATA", buf, static_cast<DWORD>(sizeof(buf)));
    if (n > 0 && n < sizeof(buf)) return std::string(buf) + "\\Crumblt\\device_token.txt";
#endif
    return std::string{};
}

bool mint_account_token(const std::string& supervisor_base,
                        const std::string& url_override,
                        const std::string& key_override,
                        std::string& token_out, std::string& error,
                        crumblt::supabase::Config* cfg_out = nullptr,
                        crumblt::supabase::Session* session_out = nullptr) {
    crumblt::supabase::Config cfg;
    std::string cfg_err;
    if (!url_override.empty() || !key_override.empty()) {
        cfg.url = url_override; cfg.anon_key = key_override;
    } else if (!crumblt::supabase::load_config_anywhere(cfg, cfg_err)) {
        error = cfg_err; return false;
    }
    const std::string sp = shared_session_path_impl();
    if (sp.empty()) { error = "no local session path"; return false; }
    crumblt::supabase::Session session;
    if (!crumblt::supabase::load_session(session, sp)) {
        error = "no saved account session (use File > Log In... in Studio, or log in via the client/launcher first)"; return false;
    }
    if (session.access_token.empty()) { error = "saved account session is empty"; return false; }
    // Refresh first when stale (rotates the stored session in place).
    if (!crumblt::supabase::session_fresh(session,
                                          crumblt::io::unix_now_seconds())) {
        crumblt::supabase::Session fresh; std::string rerr;
        if (!crumblt::supabase::refresh_session(cfg, session, fresh, rerr)) {
            error = rerr.empty() ? "saved account session expired" : rerr; return false;
        }
        session = fresh;
        std::string serr; crumblt::supabase::save_session(session, sp, serr);
    }
    crumblt::http::Options opts; opts.timeout_ms = 10000;
    crumblt::json::Value body = crumblt::json::Value::make_object();
    body["access_token"] = crumblt::json::Value::make_string(session.access_token);
    auto resp = crumblt::http::request(
        "POST", crumblt::http::join_url(supervisor_base, "/api/v1/auth/account"),
        body.dump(), {{"Content-Type", "application/json"}}, opts);
    if (!resp.ok()) {
        // Punished account: surface the supervisor's reason instead
        // of a bare HTTP code (the publish flow must not then
        // silently downgrade to a guest upload).
        if (resp.status == 403 && !resp.body.empty()) {
            crumblt::json::Value rb; std::string rpe;
            if (crumblt::json::Value::parse(resp.body, rb, rpe) && rb.is_object()
                && (rb["error"].as_string() == "account_banned" || rb["error"].as_string() == "account_suspended")) {
                error = std::string("PUNISHED|") + rb["kind"].as_string()
                    + "|" + rb["expires_at"].as_string()
                    + "|" + rb["reason"].as_string();
                return false;
            }
        }
        error = resp.error.empty() ? "account token mint failed (HTTP " + std::to_string(resp.status) + ")" : resp.error;
        return false;
    }
    crumblt::json::Value root; std::string perr;
    if (!crumblt::json::Value::parse(resp.body, root, perr) || !root.is_object()) {
        error = "account token mint returned invalid JSON"; return false;
    }
    token_out = root["access_token"].as_string();
    if (token_out.empty()) token_out = root["device_token"].as_string();
    if (token_out.empty()) { error = "account token mint returned no token"; return false; }
    if (cfg_out) *cfg_out = cfg;
    if (session_out) *session_out = session;
    return true;
}

bool mint_guest_token(const std::string& supervisor_base, std::string& token_out, std::string& error) {
    crumblt::http::Options opts; opts.timeout_ms = 10000;
    const std::string token_path = shared_device_token_path_impl();
    std::string existing;
    if (!token_path.empty() && crumblt::io::read_file(token_path, existing, nullptr, 512u)) {
        existing = trim_str(existing);
    }
    if (existing.size() < 8 || existing.size() > 256) existing.clear();
    for (unsigned char c : existing) {
        if (c < 0x21 || c > 0x7e) { existing.clear(); break; }
    }
    std::map<std::string, std::string> hdrs{{"Content-Type", "application/json"}};
    if (!existing.empty()) hdrs["Authorization"] = "Bearer " + existing;
    auto resp = crumblt::http::request(
        "POST", crumblt::http::join_url(supervisor_base, "/api/v1/auth/device"),
        "{}", hdrs, opts);
    if (!resp.ok()) {
        error = resp.error.empty() ? "guest token mint failed (HTTP " + std::to_string(resp.status) + ")" : resp.error;
        return false;
    }
    crumblt::json::Value root; std::string perr;
    if (!crumblt::json::Value::parse(resp.body, root, perr) || !root.is_object()) {
        error = "guest token mint returned invalid JSON"; return false;
    }
    token_out = root["access_token"].as_string();
    if (token_out.empty()) token_out = root["device_token"].as_string();
    if (token_out.empty()) { error = "guest token mint returned no token"; return false; }
    if (!token_path.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::path(token_path).parent_path(), ec);
        std::string werr;
        (void)crumblt::io::write_file_owner_only(token_path, token_out + "\n", &werr);
    }
    return true;
}

std::string resolve_supervisor_base(const std::string& raw, std::string& error) {
    crumblt::http::SupervisorEndpoint ep;
    if (crumblt::http::resolve_supervisor_endpoint(raw, ep, error)) return ep.base_url;
    return {};
}

} // namespace

std::string shared_session_path() {
    return shared_session_path_impl();
}

bool sign_in_account(const std::string& email, const std::string& password,
                     AccountInfo& out, std::string& error) {
    out = AccountInfo{};
    crumblt::supabase::Config cfg;
    std::string cfg_err;
    if (!crumblt::supabase::load_config_anywhere(cfg, cfg_err)) { error = cfg_err; return false; }
    const std::string sp = shared_session_path_impl();
    if (sp.empty()) { error = "no local session path"; return false; }
    crumblt::supabase::LoginResult login;
    if (!crumblt::supabase::sign_in(cfg, trim_str(email), password, login)) {
        error = login.error.empty() ? "invalid email/username or password" : login.error;
        return false;
    }
    std::string serr;
    if (!crumblt::supabase::save_session(login.session, sp, serr)) {
        error = serr.empty() ? "could not save your session" : serr; return false;
    }
    out.signed_in = true;
    out.email = login.session.email;
    out.user_id = login.session.user_id;
    out.supervisor_user_id = crumblt::supabase::supervisor_user_id_for(login.session.user_id);
    out.username = login.profile.username;
    out.display_name = login.profile.display_name;
    if (out.display_name.empty() && out.username.empty()) {
        crumblt::supabase::Profile profile; std::string perr;
        if (crumblt::supabase::fetch_profile(cfg, login.session, profile, perr)) {
            out.display_name = profile.display_name;
            out.username = profile.username;
        }
    }
    return true;
}

bool restore_account(AccountInfo& out) {
    out = AccountInfo{};
    const std::string sp = shared_session_path_impl();
    if (sp.empty()) return false;
    crumblt::supabase::Config cfg;
    std::string cfg_err;
    if (!crumblt::supabase::load_config_anywhere(cfg, cfg_err)) return false;
    crumblt::supabase::Session session;
    if (!crumblt::supabase::load_session(session, sp)) return false;
    if (session.access_token.empty()) return false;
    if (!crumblt::supabase::session_fresh(session, crumblt::io::unix_now_seconds())) {
        crumblt::supabase::Session fresh; std::string rerr;
        if (!crumblt::supabase::refresh_session(cfg, session, fresh, rerr)) {
            crumblt::supabase::clear_session(sp); return false;
        }
        session = fresh;
        std::string serr; crumblt::supabase::save_session(session, sp, serr);
    }
    out.signed_in = true;
    out.email = session.email;
    out.user_id = session.user_id;
    out.supervisor_user_id = crumblt::supabase::supervisor_user_id_for(session.user_id);
    crumblt::supabase::Profile profile; std::string perr;
    if (crumblt::supabase::fetch_profile(cfg, session, profile, perr)) {
        out.username = profile.username;
        out.display_name = profile.display_name;
    }
    return true;
}

std::string account_face_name(const AccountInfo& info) {
    if (!info.display_name.empty()) return info.display_name;
    if (!info.username.empty()) return "@" + info.username;
    return info.email;
}

bool sign_out_account() {
    const std::string sp = shared_session_path_impl();
    if (sp.empty()) return false;
    crumblt::supabase::clear_session(sp);
    return true;
}

namespace {
std::string lower_ascii(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}
bool unsafe_logical_asset_path(const std::string& logical) {
    if (logical.empty()) return true;
    if (logical[0] == '/' || logical[0] == '\\') return true;
    if (logical.size() >= 2 && logical[1] == ':') return true;
    if (logical.find("..") != std::string::npos) return true;
    return false;
}
// Checks every avatar rig referenced by room JSON: the asset must resolve
// locally and match its recorded hash. On success fills assets with unique
// (logical path, hash) pairs.
bool validate_room_avatar_assets(const std::string& room_json,
                                 std::vector<std::pair<std::string, std::string>>* out_refs,
                                 std::string& error) {
    if (out_refs) out_refs->clear();
    crumblt::json::Value root;
    std::string perr;
    if (!crumblt::json::Value::parse(room_json, root, perr) || !root.is_object()) return true; // later validation reports parse errors
    const crumblt::json::Value* ents = root.find("entities");
    if (!ents || !ents->is_array()) return true;
    std::unordered_set<std::string> seen;
    for (const auto& ent : ents->as_array()) {
        if (!ent.is_object()) continue;
        const crumblt::json::Value* ap = ent.find("avatar_appearance");
        if (!ap || !ap->is_object()) continue;
        const crumblt::json::Value* ma = ap->find("model_asset");
        if (!ma || !ma->is_string() || ma->as_string().empty()) continue;
        const std::string asset = ma->as_string();
        const crumblt::json::Value* mh = ap->find("model_hash");
        const std::string hash = (mh && mh->is_string()) ? mh->as_string() : std::string();
        // Key by (asset, hash): the same rig referenced by several avatars must
        // still be validated against every recorded hash.
        const std::string key = asset + "\n" + lower_ascii(hash);
        if (seen.insert(key).second) {
            if (out_refs) out_refs->push_back({asset, hash});
            std::string aerr;
            if (!crumblt::avatar::AvatarRenderer::model_available(asset, hash, &aerr)) {
                error = "avatar asset validation failed for " + asset + ": " + aerr;
                return false;
            }
        }
    }
    return true;
}
} // namespace

std::string serialize_room_json(const crumblt::Registry& registry,
                                const std::string& room_name,
                                const std::string& error_out_unused,
                                const crumblt::gui::GuiDocument* ui) {
    (void)error_out_unused;
    const std::string name = room_name.empty() ? "Room-Alpha" : room_name;
    crumblt::WorldSnapshot snap = crumblt::WorldSnapshot::capture(registry, 0, name);
    std::string room_json = snap.to_json();
    if (ui) {
        std::string with_ui = crumblt::gui::gui_room_ui_embed(room_json, ui);
        if (!with_ui.empty()) room_json = std::move(with_ui);
    }
    return room_json;
}

bool write_room_package(const crumblt::Registry& registry,
                        const std::string& room_name,
                        const std::string& out_dir,
                        std::vector<RoomPackageAsset>* assets_out,
                        std::string& error,
                        const crumblt::gui::GuiDocument* ui) {
    error.clear();
    if (assets_out) assets_out->clear();
    namespace fs = std::filesystem;
    const std::string name = room_name.empty() ? std::string("Room-Alpha") : room_name;
    const std::string stem = sanitize_file_stem(name);
    if (stem.empty() || out_dir.empty()) { error = "invalid room package name or output folder"; return false; }
    const fs::path dir(out_dir);
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (ec) { error = "cannot create package folder: " + out_dir; return false; }

    const std::string room_json = serialize_room_json(registry, name, {}, ui);
    std::vector<std::pair<std::string, std::string>> refs;
    if (!validate_room_avatar_assets(room_json, &refs, error)) return false;

    std::vector<RoomPackageAsset> assets;
    std::unordered_set<std::string> copied_paths;
    crumblt::json::Value asset_arr = crumblt::json::Value::make_array();
    for (const auto& ref : refs) {
        const std::string& logical = ref.first;
        if (!copied_paths.insert(logical).second) continue; // already packaged once
        if (unsafe_logical_asset_path(logical)) { error = "invalid avatar asset path: " + logical; return false; }
        const std::string resolved = crumblt::avatar::resolve_avatar_asset_path(logical);
        if (resolved.empty()) { error = "missing avatar asset: " + logical; return false; }
        std::string sha, herr;
        if (!crumblt::assets::compute_model_asset_hash(resolved, sha, herr)) {
            error = "cannot hash avatar asset " + logical + ": " + herr; return false;
        }
        const fs::path src(resolved);
        const fs::path dst = dir / fs::path(logical);
        fs::create_directories(dst.parent_path(), ec);
        if (ec) { error = "cannot create package asset folder: " + dst.parent_path().generic_string(); return false; }
        fs::copy_file(src, dst, fs::copy_options::overwrite_existing, ec);
        if (ec) { error = "cannot copy avatar asset " + logical + ": " + ec.message(); return false; }
        // .gltf models reference sibling buffers/images: copy them alongside.
        if (lower_ascii(src.extension().string()) != ".glb") {
            for (const auto& entry : fs::directory_iterator(src.parent_path(), ec)) {
                if (!entry.is_regular_file(ec)) continue;
                if (entry.path().filename() == src.filename()) continue;
                const fs::path dep_dst = dst.parent_path() / entry.path().filename();
                fs::copy_file(entry.path(), dep_dst, fs::copy_options::overwrite_existing, ec);
                if (ec) { error = "cannot copy avatar asset file " + entry.path().filename().string(); return false; }
            }
        }
        RoomPackageAsset a;
        a.path = logical;
        a.sha256 = sha;
        a.bytes = static_cast<uint64_t>(fs::file_size(dst, ec));
        assets.push_back(a);
        crumblt::json::Value item = crumblt::json::Value::make_object();
        item["path"] = crumblt::json::Value::make_string(logical);
        item["sha256"] = crumblt::json::Value::make_string(sha);
        item["bytes"] = crumblt::json::Value::make_unsigned(a.bytes);
        asset_arr.push_back(item);
    }

    const std::string room_file = stem + ".json";
    {
        std::ofstream out(dir / room_file, std::ios::binary);
        if (!out) { error = "cannot write " + room_file; return false; }
        out << room_json;
        if (!out.good()) { error = "failed writing " + room_file; return false; }
    }
    crumblt::json::Value manifest = crumblt::json::Value::make_object();
    manifest["room"] = crumblt::json::Value::make_string(room_file);
    manifest["assets"] = asset_arr;
    {
        std::ofstream out(dir / "package_manifest.json", std::ios::binary);
        if (!out) { error = "cannot write package_manifest.json"; return false; }
        out << manifest.dump(2);
        if (!out.good()) { error = "failed writing package_manifest.json"; return false; }
    }
    if (assets_out) *assets_out = assets;
    return true;
}

bool upload_room_json(const std::string& supervisor_url,
                      const std::string& room_name,
                      const std::string& room_json,
                      const std::string& bearer_override,
                      bool use_account,
                      const std::string& supabase_url_override,
                      const std::string& supabase_anon_key_override,
                      std::string& room_id_out, std::string& uploader_out, std::string& error,
                      std::string* listing_note_out) {
    room_id_out.clear(); uploader_out.clear();
    if (listing_note_out) listing_note_out->clear();
    // M4: publishing validates that every referenced avatar rig resolves
    // locally and matches its recorded hash before any upload work starts.
    {
        std::string avatar_error;
        if (!validate_room_avatar_assets(room_json, nullptr, avatar_error)) {
            error = avatar_error; return false;
        }
    }
    std::string resolve_error;
    const std::string base = resolve_supervisor_base(supervisor_url, resolve_error);
    if (base.empty()) { error = resolve_error.empty() ? "invalid supervisor URL" : resolve_error; return false; }

    // Validate locally first so the modal can show the exact supervisor
    // rule that would reject us, instead of a round trip.
    std::string verror; crumblt::room::RoomSummary summary;
    if (!crumblt::room::validate_room_json(room_json, verror, &summary)) {
        error = "room JSON failed validation: " + verror; return false;
    }

    // Token: explicit override > remembered account > guest device.
    std::string token = trim_str(bearer_override);
    std::string account_error;
    crumblt::supabase::Config account_cfg;
    crumblt::supabase::Session account_session;
    bool have_account = false;
    if (token.empty() && use_account) {
        std::string t;
        if (mint_account_token(base, supabase_url_override, supabase_anon_key_override, t, account_error, &account_cfg, &account_session)) {
            token = t;
            have_account = true;
        }
    }
    if (token.empty() && use_account && account_error.rfind("PUNISHED|", 0) == 0) {
        const size_t p1 = account_error.find('|', 9);
        const size_t p2 = p1 == std::string::npos ? std::string::npos : account_error.find('|', p1 + 1);
        const std::string kind = account_error.substr(9, p1 - 9);
        const std::string when = p2 == std::string::npos ? "" : account_error.substr(p1 + 1, p2 - p1 - 1);
        const std::string why = p2 == std::string::npos ? "" : account_error.substr(p2 + 1);
        error = std::string("This account is ") + (kind == "ban" ? "banned" : "suspended");
        if (!when.empty()) error += " until " + format_expiry_readable(when);
        else if (kind == "ban") error += " permanently";
        error += ".";
        if (!why.empty()) error += " Reason: " + why;
        error += " It cannot publish rooms.";
        return false;
    }
    if (token.empty() && use_account && !account_error.empty()) {
        // Fail closed: an account-mode publish must never silently downgrade
        // to a guest upload when the verified account bridge fails.
        error = account_error;
        return false;
    }
    if (token.empty()) {
        std::string gerr;
        if (!mint_guest_token(base, token, gerr)) {
            error = gerr;
            if (!account_error.empty()) error += " (account: " + account_error + ")";
            return false;
        }
    }

    const std::string filename = sanitize_file_stem(room_name.empty() ? "room" : room_name) + ".json";
    crumblt::http::Options opts; opts.timeout_ms = 120000;
    std::map<std::string, std::string> hdrs;
    hdrs["Content-Type"] = "application/json";
    hdrs["X-Room-Filename"] = filename;
    hdrs["Authorization"] = "Bearer " + token;
    auto resp = crumblt::http::request("POST",
        crumblt::http::join_url(base, "/api/v1/rooms/upload"), room_json, hdrs, opts);
    if (!resp.ok()) {
        error = resp.error.empty()
            ? "upload failed (HTTP " + std::to_string(resp.status) + ")"
            : resp.error;
        if (resp.status == 401 || resp.status == 403) {
            error += " - the token was rejected; try leaving the bearer override blank,";
            error += " or log in with your account (File > Log In...).";
        }
        return false;
    }
    crumblt::json::Value root; std::string perr;
    if (!crumblt::json::Value::parse(resp.body, root, perr) || !root.is_object()) {
        error = "upload returned invalid JSON"; return false;
    }
    room_id_out = root["room_id"].as_string();
    if (room_id_out.empty()) room_id_out = root["id"].as_string();
    uploader_out = root["uploaded_by"].as_string();
    if (room_id_out.empty()) { error = "upload response is missing a room id"; return false; }

    // Phase 3 #1: with an account token the room is also a website
    // listing. Best-effort - the room is already live on the supervisor;
    // a listing failure is reported, never fatal to the upload.
    if (listing_note_out) {
        if (have_account) {
            std::string gid, lerr;
            if (crumblt::supabase::ensure_published_room(account_cfg, account_session, room_name, room_id_out, gid, lerr)) {
                // Full reconcile too: picks up renames/deletions of
                // other rooms since the last sync.
                int created = 0, updated = 0, deleted = 0; std::string serr;
                (void)crumblt::supabase::sync_rooms_with_supervisor(
                    account_cfg, account_session, base, token, created, updated, deleted, serr);
                *listing_note_out = "Listed on crumblt.com (My Games).";
            } else {
                *listing_note_out = "Room is live, but the website listing failed: " + lerr;
            }
        } else if (use_account) {
            *listing_note_out = "Uploaded with the supplied bearer token - no website listing.";
        } else {
            *listing_note_out = "Uploaded as guest - no website listing (sign in to list it).";
        }
    }
    return true;
}

} // namespace crumblt::studio_publish
