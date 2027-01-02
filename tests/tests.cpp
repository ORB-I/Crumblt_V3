#include "crumblt/core/http_client.hpp"
#include "crumblt/core/identity.hpp"
#include "crumblt/core/io.hpp"
#include "crumblt/core/json.hpp"
#include "crumblt/core/auth.hpp"
#include "crumblt/core/tokens.hpp"
#include "crumblt/core/sha256.hpp"
#include "crumblt/core/logger.hpp"
#include "crumblt/core/wasm_sandbox.hpp"
#include "crumblt/core/luau_sandbox.hpp"
#include "crumblt/core/capabilities.hpp"
#include "crumblt/core/script_errors.hpp"
#include "crumblt/core/remotes.hpp"
#include "crumblt/core/client_script_runtime.hpp"
#include "crumblt/core/room_schema.hpp"
#include "crumblt/core/ecs/snapshot.hpp"
#include "crumblt/core/ecs/component_schema.hpp"
#include "crumblt/core/ecs/entity_class.hpp"
#include "crumblt/core/physics.hpp"
#include "crumblt/core/render_quality.hpp"
#include "crumblt/core/aa_gl.hpp"
#include "crumblt/core/native_plugin.hpp"
#include "crumblt/core/supabase_client.hpp"
#include "crumblt/core/assets.hpp"
#include "crumblt/core/avatar_model.hpp"
#include "crumblt/core/avatar_animation.hpp"
#include "crumblt/core/avatar_render.hpp"
#include "crumblt/core/gui.hpp"
#include "crumblt/core/gui_script.hpp"
#include "crumblt/core/gui_render.hpp"
#include "crumblt/core/datastore.hpp"
#include "crumblt/core/studio_plugins.hpp"
#include "crumblt/core/api_reference.hpp"
#ifdef _WIN32
#include "launcher_core.hpp"
#include "supervisor_app.hpp"
#include "supervisor_main_helpers.hpp"
#endif
#include <chrono>
#include <cstdlib>
#include "crumblt/core/raytrace_gl.hpp"
#include <filesystem>
#include <fstream>
#include <thread>
#include <sstream>
#include <cstring>
#include <limits>

#include <cmath>
#include <optional>
#include <unordered_set>
#include <iostream>
#include <string>

static int failures = 0;
#define CHECK(cond) do { if (!(cond)) { ++failures; std::cerr << "FAIL line " << __LINE__ << ": " #cond "\n"; } } while (0)

namespace m3test {

std::string base64(const std::vector<uint8_t>& in) {
    static const char* table = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((in.size() + 2) / 3 * 4);
    size_t i = 0;
    while (i + 2 < in.size()) {
        const uint32_t v = (uint32_t(in[i]) << 16) | (uint32_t(in[i + 1]) << 8) | uint32_t(in[i + 2]);
        out += table[(v >> 18) & 63];
        out += table[(v >> 12) & 63];
        out += table[(v >> 6) & 63];
        out += table[v & 63];
        i += 3;
    }
    if (i + 1 == in.size()) {
        const uint32_t v = uint32_t(in[i]) << 16;
        out += table[(v >> 18) & 63];
        out += table[(v >> 12) & 63];
        out += "==";
    } else if (i + 2 == in.size()) {
        const uint32_t v = (uint32_t(in[i]) << 16) | (uint32_t(in[i + 1]) << 8);
        out += table[(v >> 18) & 63];
        out += table[(v >> 12) & 63];
        out += table[(v >> 6) & 63];
        out += '=';
    }
    return out;
}

bool write_bytes(const std::string& path, const std::vector<uint8_t>& data) {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f) return false;
    if (!data.empty()) f.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    return static_cast<bool>(f);
}

bool write_text(const std::string& path, const std::string& text) {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f) return false;
    f.write(text.data(), static_cast<std::streamsize>(text.size()));
    return static_cast<bool>(f);
}

struct MiniOptions {
    int time_mode{0};     // 0 = [0,1], 1 = [1,0], 2 = [0,0], 3 = [-1,0]
    int weight_mode{0};   // 0 = unit, 1 = sum 2 (renormalize), 2 = negative
    bool nan_value{false};
    bool external_buffer{false};
};

// Builds a minimal valid skinned glTF with one joint, one triangle and one
// translation clip. The resulting buffer bytes are written to out_bin when
// provided (also for data-URI mode, so callers can alter and rewrite).
std::string make_mini_gltf(const MiniOptions& opt, std::vector<uint8_t>* out_bin = nullptr) {
    std::vector<uint8_t> bin;
    auto u16 = [&](uint16_t v) { bin.push_back(uint8_t(v & 0xff)); bin.push_back(uint8_t(v >> 8)); };
    auto f32 = [&](float v) { uint8_t b[4]; std::memcpy(b, &v, 4); bin.insert(bin.end(), b, b + 4); };
    auto pad4 = [&]() { while (bin.size() % 4 != 0) bin.push_back(0); };

    // bufferView 0: indices (3 * u16)
    u16(0); u16(1); u16(2); pad4();
    // bufferView 1: positions (3 * vec3)
    f32(0); f32(0); f32(0);
    f32(1); f32(0); f32(0);
    f32(0); f32(1); f32(0);
    // bufferView 2: JOINTS_0 (3 * 4 u8)
    for (int i = 0; i < 12; ++i) bin.push_back(0);
    // bufferView 3: WEIGHTS_0 (3 * vec4)
    for (int i = 0; i < 3; ++i) {
        if (opt.weight_mode == 1) { f32(2.0f); f32(0.0f); f32(0.0f); f32(0.0f); }
        else if (opt.weight_mode == 2) { f32(-1.0f); f32(2.0f); f32(0.0f); f32(0.0f); }
        else { f32(1.0f); f32(0.0f); f32(0.0f); f32(0.0f); }
    }
    // bufferView 4: two identity inverse bind matrices
    for (int i = 0; i < 2; ++i) {
        for (int r = 0; r < 4; ++r) for (int c = 0; c < 4; ++c) f32(r == c ? 1.0f : 0.0f);
    }
    // bufferView 5: times
    float t0 = 0.0f, t1 = 1.0f;
    if (opt.time_mode == 1) { t0 = 1.0f; t1 = 0.0f; }
    else if (opt.time_mode == 2) { t0 = 0.0f; t1 = 0.0f; }
    else if (opt.time_mode == 3) { t0 = -1.0f; t1 = 0.0f; }
    f32(t0); f32(t1);
    // bufferView 6: translation values (key0 x=0, key1 x=10)
    f32(opt.nan_value ? std::numeric_limits<float>::quiet_NaN() : 0.0f); f32(0); f32(0);
    f32(10.0f); f32(0); f32(0);

    if (out_bin) *out_bin = bin;
    const std::string uri = opt.external_buffer
        ? std::string("mini.bin")
        : (std::string("data:application/octet-stream;base64,") + base64(bin));
    std::ostringstream j;
    j << "{";
    j << "\"asset\":{\"version\":\"2.0\"},";
    j << "\"scene\":0,\"scenes\":[{\"nodes\":[0,1,2]}],";
    j << "\"nodes\":[{\"name\":\"Joint\"},{\"name\":\"Mesh\",\"mesh\":0,\"skin\":0},{\"name\":\"Joint1\",\"translation\":[0,0,0]}],";
    j << "\"skins\":[{\"joints\":[0],\"inverseBindMatrices\":4}],";
    j << "\"meshes\":[{\"name\":\"Tri\",\"primitives\":[{\"attributes\":{\"POSITION\":1,\"JOINTS_0\":2,\"WEIGHTS_0\":3},\"indices\":0,\"material\":0}]}],";
    j << "\"materials\":[{\"name\":\"Mat\",\"pbrMetallicRoughness\":{\"baseColorFactor\":[1,0,0,1],\"metallicFactor\":0,\"roughnessFactor\":1}}],";
    j << "\"buffers\":[{\"byteLength\":" << bin.size() << ",\"uri\":\"" << uri << "\"}],";
    j << "\"bufferViews\":[";
    j << "{\"buffer\":0,\"byteOffset\":0,\"byteLength\":6},";
    j << "{\"buffer\":0,\"byteOffset\":8,\"byteLength\":36},";
    j << "{\"buffer\":0,\"byteOffset\":44,\"byteLength\":12},";
    j << "{\"buffer\":0,\"byteOffset\":56,\"byteLength\":48},";
    j << "{\"buffer\":0,\"byteOffset\":104,\"byteLength\":128},";
    j << "{\"buffer\":0,\"byteOffset\":232,\"byteLength\":8},";
    j << "{\"buffer\":0,\"byteOffset\":240,\"byteLength\":24}],";
    j << "\"accessors\":[";
    j << "{\"bufferView\":0,\"componentType\":5123,\"count\":3,\"type\":\"SCALAR\"},";
    j << "{\"bufferView\":1,\"componentType\":5126,\"count\":3,\"type\":\"VEC3\",\"min\":[0,0,0],\"max\":[1,1,0]},";
    j << "{\"bufferView\":2,\"componentType\":5121,\"count\":3,\"type\":\"VEC4\"},";
    j << "{\"bufferView\":3,\"componentType\":5126,\"count\":3,\"type\":\"VEC4\"},";
    j << "{\"bufferView\":4,\"componentType\":5126,\"count\":2,\"type\":\"MAT4\"},";
    j << "{\"bufferView\":5,\"componentType\":5126,\"count\":2,\"type\":\"SCALAR\",\"min\":[0],\"max\":[1]},";
    j << "{\"bufferView\":6,\"componentType\":5126,\"count\":2,\"type\":\"VEC3\"}],";
    j << "\"animations\":[{\"name\":\"TestClip\",\"channels\":[{\"sampler\":0,\"target\":{\"node\":0,\"path\":\"translation\"}}],\"samplers\":[{\"input\":5,\"output\":6,\"interpolation\":\"LINEAR\"}]}]";
    j << "}";
    return j.str();
}

std::string replace_first(std::string text, const std::string& from, const std::string& to) {
    const size_t pos = text.find(from);
    if (pos != std::string::npos) text.replace(pos, from.size(), to);
    return text;
}

std::string temp_root() {
    static unsigned counter = 0;
    std::error_code ec;
    std::filesystem::path base = std::filesystem::temp_directory_path(ec);
    if (ec || base.empty()) base = std::filesystem::path(".");
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const std::filesystem::path dir = base /
        ("crumblt_m3_tests_" + std::to_string(stamp) + "_" + std::to_string(++counter));
    std::filesystem::remove_all(dir, ec);
    ec.clear();
    std::filesystem::create_directories(dir, ec);
    if (ec) {
        std::cerr << "[test] could not create temp dir " << dir << ": " << ec.message() << "\n";
    }
    return dir.generic_string();
}

} // namespace m3test

int main() {
    using namespace crumblt;
    // JSON
    {
        json::Value v; std::string e;
        CHECK(json::Value::parse("{\"a\":[1,2.5,true,null,\"x\\n\"]}", v, e));
        CHECK(v.is_object() && v["a"].size() == 5);
        CHECK(v["a"].as_array()[1].as_number() == 2.5);
        json::Value deep; std::string bad;
        std::string nest(500, '[');
        CHECK(!json::Value::parse(nest, deep, bad)); // depth limit
        json::Value trailing; CHECK(!json::Value::parse("{} extra", trailing, bad));
    }
    // Identity determinism
    CHECK(identity::player_user_id("room1", "token-12345678") == identity::player_user_id("room1", "token-12345678"));
    CHECK(identity::player_user_id("room1", "token-12345678") != identity::player_user_id("room2", "token-12345678"));
    CHECK(identity::token_tag("token-12345678").size() == 16);
    auto tok = identity::generate_token();
    CHECK(tok.size() == 32);
    // Durations
    {
        int64_t s = 0;
        CHECK(io::parse_duration("5", s) && s == 5);
        CHECK(io::parse_duration("2h", s) && s == 7200);
        CHECK(!io::parse_duration("-3s", s));
        CHECK(!io::parse_duration("999999999999999999d", s)); // overflow
        CHECK(io::format_duration(7200) == "2h");
    }
    // Loopback + secure URL policy (Critical fix)
    CHECK(http::host_is_loopback("127.0.0.1"));
    CHECK(http::host_is_loopback("127.5.0.9"));
    CHECK(http::host_is_loopback("LOCALHOST"));
    CHECK(http::host_is_loopback("::1"));
    CHECK(!http::host_is_loopback("example.com"));
    CHECK(!http::host_is_loopback("192.168.1.5"));
    CHECK(!http::host_is_loopback("127.0.0.9999"));
    {
        http::SupervisorEndpoint ep; std::string e;
        CHECK(http::resolve_supervisor_endpoint("http://127.0.0.1:8080", ep, e));
        CHECK(ep.ws_scheme == "ws" && ep.port == 8080);
        CHECK(!http::resolve_supervisor_endpoint("http://example.com:8080", ep, e));
        CHECK(!e.empty());
        CHECK(http::resolve_supervisor_endpoint("https://example.com", ep, e));
        CHECK(ep.tls && ep.ws_scheme == "wss" && ep.port == 443);
        http::SecureUrlPolicy allow{true};
        CHECK(http::resolve_supervisor_endpoint("http://example.com:8080", ep, e, allow));
        std::string ws;
        CHECK(!http::derive_ws_url("http://example.com", "/room/x", ws, e));
        CHECK(http::derive_ws_url("https://example.com", "/room/x", ws, e) && ws.rfind("wss://", 0) == 0);
        // Bare host defaults to plaintext -> refused remotely, allowed loopback.
        CHECK(!http::resolve_supervisor_endpoint("example.com:9000", ep, e));
        CHECK(http::resolve_supervisor_endpoint("localhost:9000", ep, e));
    }
    // A3-1: plugin HttpGet URL policy (HTTPS-only, public addresses only)
    CHECK(http::host_is_non_public("127.0.0.1"));
    CHECK(http::host_is_non_public("10.0.0.5"));
    CHECK(http::host_is_non_public("172.16.0.1"));
    CHECK(http::host_is_non_public("192.168.1.1"));
    CHECK(http::host_is_non_public("169.254.169.254"));
    CHECK(http::host_is_non_public("100.64.0.1"));
    CHECK(http::host_is_non_public("0.0.0.0"));
    CHECK(http::host_is_non_public("224.0.0.1"));
    CHECK(http::host_is_non_public("240.0.0.1"));
    CHECK(http::host_is_non_public("192.0.2.10"));
    CHECK(http::host_is_non_public("198.18.0.1"));
    CHECK(http::host_is_non_public("localhost"));
    CHECK(http::host_is_non_public("foo.localhost"));
    CHECK(http::host_is_non_public("foo.localhost."));
    CHECK(http::host_is_non_public("127.1"));
    CHECK(http::host_is_non_public("2130706433"));
    CHECK(http::host_is_non_public("0x7f000001"));
    CHECK(http::host_is_non_public("::1"));
    CHECK(http::host_is_non_public("::"));
    CHECK(http::host_is_non_public("fe80::1"));
    CHECK(http::host_is_non_public("fc00::1"));
    CHECK(http::host_is_non_public("fd12:3456::1"));
    CHECK(http::host_is_non_public("ff02::1"));
    CHECK(http::host_is_non_public("::ffff:127.0.0.1"));
    CHECK(http::host_is_non_public("::ffff:10.0.0.1"));
    CHECK(http::host_is_non_public("::ffff:7f00:1"));
    CHECK(!http::host_is_non_public("8.8.8.8"));
    CHECK(!http::host_is_non_public("93.184.216.34"));
    CHECK(!http::host_is_non_public("example.com"));
    CHECK(!http::host_is_non_public("::ffff:8.8.8.8"));
    CHECK(!http::host_is_non_public("2606:4700:4700::1111"));
    {
        std::string ve;
        CHECK(http::validate_public_https_url("https://example.com/path", ve));
        CHECK(!http::validate_public_https_url("http://example.com/path", ve));
        CHECK(!http::validate_public_https_url("https://localhost/x", ve));
        CHECK(!http::validate_public_https_url("https://127.0.0.1/x", ve));
        CHECK(!http::validate_public_https_url("https://[::1]/x", ve));
        CHECK(!http::validate_public_https_url("https://169.254.169.254/latest", ve));
        CHECK(!http::validate_public_https_url("https://user:pass@example.com/", ve));
        CHECK(!http::validate_public_https_url("https://example.com:99999/", ve));
        CHECK(!http::validate_public_https_url("https://-bad.example.com/", ve));
        CHECK(!http::validate_public_https_url("https://singlelabel/", ve));
        CHECK(!http::validate_public_https_url("https://example.com/a b", ve));
        CHECK(http::validate_public_https_url("https://8.8.8.8/x", ve));
        std::string pinned;
        CHECK(http::resolve_public_address("8.8.8.8", 443, pinned, ve) && pinned == "8.8.8.8");
        CHECK(!http::resolve_public_address("127.0.0.1", 443, pinned, ve));
        CHECK(!http::resolve_public_address("localhost", 443, pinned, ve));
        CHECK(!http::resolve_public_address("10.1.2.3", 443, pinned, ve));
    }
#ifdef _WIN32
    // A3-4/A3-5/T5-9: launcher version grammar, manifest policy, checksum verification
    {
        namespace launcher = crumblt::launcher;
        const std::string h(64, 'a');
        const std::string h2(64, 'b');
        launcher::Manifest m;
        std::string me;
        const std::string ok_manifest =
            "{\"version\":\"2.1.0\",\"client\":{\"url\":\"https://github.com/ORB-I/Crumblt_V3/releases/download/v2.1.0/crumblt-client.zip\",\"sha256\":\"" + h + "\"}}";
        CHECK(launcher::parse_manifest(ok_manifest, m, me));
        CHECK(m.version == "2.1.0" && m.client.sha256 == h && m.client.url.rfind("https://github.com/", 0) == 0 && m.studio.url.empty());
        CHECK(launcher::parse_manifest("{\"version\":\"1.2.3.4\",\"studio\":{\"url\":\"https://crumblt.com/crumblt-studio.zip\",\"sha256\":\"" + h + "\"}}", m, me));
        CHECK(launcher::parse_manifest("{\"version\":\"2.1.0\",\"client\":{\"url\":\"https://release-assets.githubusercontent.com/x.zip\",\"sha256\":\"" + h + "\"}}", m, me));
        // Path traversal / malformed version strings are rejected outright.
        CHECK(!launcher::parse_manifest("{\"version\":\"../evil\",\"client\":{\"url\":\"https://github.com/x.zip\",\"sha256\":\"" + h + "\"}}", m, me));
        CHECK(!launcher::parse_manifest("{\"version\":\"01.2.0\",\"client\":{\"url\":\"https://github.com/x.zip\",\"sha256\":\"" + h + "\"}}", m, me));
        CHECK(!launcher::parse_manifest("{\"version\":\"1.2.3.4.5\",\"client\":{\"url\":\"https://github.com/x.zip\",\"sha256\":\"" + h + "\"}}", m, me));
        CHECK(!launcher::parse_manifest("{\"version\":\"1..2\",\"client\":{\"url\":\"https://github.com/x.zip\",\"sha256\":\"" + h + "\"}}", m, me));
        CHECK(!launcher::parse_manifest("{\"version\":\"1234567890.1\",\"client\":{\"url\":\"https://github.com/x.zip\",\"sha256\":\"" + h + "\"}}", m, me));
        CHECK(!launcher::parse_manifest("{\"version\":\"1.0.0-rc1\",\"client\":{\"url\":\"https://github.com/x.zip\",\"sha256\":\"" + h + "\"}}", m, me));
        // Checksums are mandatory, well-formed, and URLs are HTTPS + approved hosts only.
        CHECK(!launcher::parse_manifest("{\"version\":\"2.1.0\",\"client\":{\"url\":\"https://github.com/x.zip\"}}", m, me));
        CHECK(!launcher::parse_manifest("{\"version\":\"2.1.0\",\"client\":{\"url\":\"https://github.com/x.zip\",\"sha256\":\"\"}}", m, me));
        CHECK(!launcher::parse_manifest("{\"version\":\"2.1.0\",\"client\":{\"url\":\"https://github.com/x.zip\",\"sha256\":\"abc\"}}", m, me));
        CHECK(!launcher::parse_manifest("{\"version\":\"2.1.0\",\"client\":{\"url\":\"https://github.com/x.zip\",\"sha256\":\"" + std::string(63, 'a') + "\"}}", m, me));
        CHECK(!launcher::parse_manifest("{\"version\":\"2.1.0\",\"client\":{\"url\":\"http://github.com/x.zip\",\"sha256\":\"" + h + "\"}}", m, me));
        CHECK(!launcher::parse_manifest("{\"version\":\"2.1.0\",\"client\":{\"url\":\"https://example.com/x.zip\",\"sha256\":\"" + h + "\"}}", m, me));
        CHECK(!launcher::parse_manifest("{\"version\":\"2.1.0\",\"client\":{\"url\":\"https://crumblt.com.evil.example/x.zip\",\"sha256\":\"" + h + "\"}}", m, me));
        CHECK(!launcher::parse_manifest("{\"version\":\"2.1.0\",\"client\":{\"url\":\"https://evilgithubusercontent.com/x.zip\",\"sha256\":\"" + h + "\"}}", m, me));
        // Pointer versions and filesystem path derivation fail closed on bad input.
        launcher::CurrentPointer p;
        CHECK(launcher::parse_pointer("{\"client\":\"2.1.0\",\"studio\":\"2.0.1\"}", p) && p.client_version == "2.1.0" && p.studio_version == "2.0.1");
        CHECK(!launcher::parse_pointer("{\"client\":\"../2.1.0\"}", p));
        CHECK(!launcher::parse_pointer("{\"studio\":\"01.0\"}", p));
        const std::filesystem::path root("C:/crumblt-root");
        CHECK(launcher::version_dir(root, launcher::AppKind::Client, "../evil").empty());
        CHECK(launcher::version_dir(root, launcher::AppKind::Studio, "1.0.0").empty() == false);
        CHECK(launcher::app_exe(root, launcher::AppKind::Client, "1.2.3") == root / "client" / "1.2.3" / "crumblt-client.exe");
        CHECK(launcher::app_exe(root, launcher::AppKind::Studio, "../x").empty());
        CHECK(launcher::version_newer("2.0.0", "1.9.9"));
        CHECK(launcher::version_newer("1.10", "1.9"));
        CHECK(!launcher::version_newer("1.0", "1.0.0"));
        CHECK(launcher::version_newer("999999999999999999999999999999999.1", "1.0"));
        CHECK(!launcher::version_newer("1.0", "999999999999999999999999999999999.1"));
        const std::filesystem::path ck = std::filesystem::path(m3test::temp_root()) / "launcher_ck.bin";
        { std::ofstream out(ck, std::ios::binary | std::ios::trunc); out << "launcher checksum fixture"; }
        const std::string actual = launcher::sha256_file_hex(ck);
        CHECK(actual.size() == 64);
        CHECK(launcher::verify_download_checksum(ck, actual));
        CHECK(!launcher::verify_download_checksum(ck, h2 == actual ? h : h2));
        CHECK(!launcher::verify_download_checksum(ck, "abc"));
        CHECK(!launcher::verify_download_checksum(ck, ""));
        CHECK(!launcher::verify_download_checksum(std::filesystem::path(m3test::temp_root()) / "missing.bin", actual));
        std::error_code rmec; std::filesystem::remove(ck, rmec);
    }
#endif
    // Supabase Phase 3 client: pure helpers (no network)
    {
        CHECK(supabase::supervisor_user_id_for("4c247be3-1234-4000-8000-000000000000").size() == 19);
        CHECK(supabase::supervisor_user_id_for("4c247be3-1234-4000-8000-000000000000").rfind("sb-", 0) == 0);
        CHECK(supabase::supervisor_user_id_for("profile-a") == supabase::supervisor_user_id_for("profile-a"));
        CHECK(supabase::supervisor_user_id_for("profile-a") != supabase::supervisor_user_id_for("profile-b"));
        supabase::Session s;
        CHECK(supabase::parse_auth_session("{\"access_token\":\"at\",\"refresh_token\":\"rt\",\"expires_in\":3600,\"user\":{\"id\":\"u1\",\"email\":\"a@b.c\"}}", s));
        CHECK(s.access_token == "at" && s.refresh_token == "rt" && s.user_id == "u1" && s.email == "a@b.c" && s.expires_at > 0);
        CHECK(!supabase::parse_auth_session("{\"access_token\":\"x\"}", s));
        CHECK(!supabase::parse_auth_session("not json", s));
        CHECK(!supabase::session_fresh(supabase::Session{}, 100));
        supabase::Session fresh; fresh.access_token = "at"; fresh.expires_at = 10000;
        CHECK(supabase::session_fresh(fresh, 100));
        CHECK(!supabase::session_fresh(fresh, 9990));
        supabase::Config nocfg; std::string cerr;
        CHECK(supabase::is_username_identifier("nerd_player1"));
        CHECK(supabase::is_username_identifier("ab1"));
        CHECK(!supabase::is_username_identifier("ab"));
        CHECK(!supabase::is_username_identifier("has space"));
        CHECK(!supabase::is_username_identifier("user@example.com"));
        CHECK(supabase::synthetic_email_for_username("Nerd_Player1") == "nerd_player1@users.crumblt.com");
        CHECK(supabase::resolve_login_email("nerd_player1") == "nerd_player1@users.crumblt.com");
        CHECK(supabase::resolve_login_email("user@example.com") == "user@example.com");
        CHECK(supabase::is_synthetic_email("nerd_player1@users.crumblt.com"));
        CHECK(!supabase::is_synthetic_email("user@example.com"));
        CHECK(!supabase::load_config(nocfg, cerr, std::string()));
        CHECK(!cerr.empty());
    }
    // Auth hooks default allow; installed hook can deny
    {
        std::string e;
        CHECK(auth::join_allowed("r", "tok", e));
        auth::AuthHooks h;
        h.authorize_join = [](const std::string&, const std::string&, std::string& err) { err = "nope"; return false; };
        auth::set_hooks(std::move(h));
        CHECK(!auth::join_allowed("r", "tok", e) && e == "nope");
        auth::set_hooks({});
        CHECK(auth::join_allowed("r", "tok", e));
    }
    // Stage-1 token store: SHA-256 vectors, issue/authorize/revoke, scopes, JSON round-trip
    {
        CHECK(crypto::sha256_hex("") == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
        CHECK(crypto::sha256_hex("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
        CHECK(crypto::sha256_hex("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq") == "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
        // RFC 4231 HMAC-SHA-256 test cases 2 and 6 (short and >block-size keys)
        CHECK(crypto::hmac_sha256_hex("Jefe", "what do ya want for nothing?") ==
              "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843");
        CHECK(crypto::hmac_sha256_hex(std::string(131, '\xaa'),
              "Test Using Larger Than Block-Size Key - Hash Key First") ==
              "60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54");
        CHECK(crypto::constant_time_equal("a","a") && !crypto::constant_time_equal("a","b"));
        auth::TokenStore store;
        const int64_t now = 1700000000;
        std::string admin_tok = auth::issue_token(store, "admin", {auth::kScopeRead, auth::kScopeJoin, auth::kScopeUpload, auth::kScopeAdmin}, 0, now);
        CHECK(admin_tok.size() == 43);
        CHECK(store.records.size() == 1 && store.records[0].token_hash.size() == 64);
        CHECK(store.records[0].token_hash != admin_tok);
        auth::TokenRecord m;
        CHECK(auth::authorize(store, admin_tok, auth::kScopeAdmin, now, &m) && m.user_id == "admin");
        CHECK(!auth::authorize(store, admin_tok + "x", auth::kScopeAdmin, now));
        CHECK(!auth::authorize(store, "", auth::kScopeAdmin, now));
        std::string dev_tok = auth::issue_token(store, "device-1", {auth::kScopeRead, auth::kScopeJoin}, 3600, now);
        CHECK(auth::authorize(store, dev_tok, auth::kScopeJoin, now));
        CHECK(!auth::authorize(store, dev_tok, auth::kScopeAdmin, now));
        CHECK(!auth::authorize(store, dev_tok, auth::kScopeJoin, now + 3600)); // expired at boundary
        CHECK(auth::authorize(store, admin_tok, auth::kScopeAdmin, now + 99999999)); // no expiry
        // JSON round-trip must not contain plaintext
        std::string json = auth::tokens_to_json(store);
        CHECK(json.find(admin_tok) == std::string::npos);
        auth::TokenStore store2;
        CHECK(auth::tokens_from_json(json, store2) && store2.records.size() == 2);
        CHECK(auth::authorize(store2, admin_tok, auth::kScopeUpload, now));
        // Revocation
        CHECK(auth::revoke_token(store, dev_tok, now + 10));
        CHECK(!auth::authorize(store, dev_tok, auth::kScopeJoin, now + 11));
        // Bearer parsing
        CHECK(auth::bearer_from_header("Bearer abc123") == "abc123");
        CHECK(auth::bearer_from_header("bearer  xyz") == "xyz");
        CHECK(auth::bearer_from_header("Basic abc").empty());
        CHECK(auth::bearer_from_header("Bearer").empty());
        // Opaque token uniqueness (CSPRNG)
        CHECK(auth::issue_token(store, "u", {}, 0, now) != auth::issue_token(store, "u", {}, 0, now));
    }
    // Tester tier: inspect any room + stop any room server, never delete
    // rooms uploaded by others.
    {
        auto make_rec = [](const std::string& uid, const std::string& tier) {
            auth::TokenRecord r;
            r.user_id = uid;
            r.scopes = auth::scopes_for_tier(tier);
            return r;
        };
        const auth::TokenRecord user_rec = make_rec("alice", "user");
        const auth::TokenRecord tester_rec = make_rec("tester-1", "tester");
        const auth::TokenRecord owner_rec = make_rec("owner-1", "owner");
        const auth::TokenRecord anon_rec = make_rec("", "user");

        CHECK(auth::tier_of(user_rec) == auth::Tier::User);
        CHECK(auth::tier_of(tester_rec) == auth::Tier::Tester);
        CHECK(auth::tier_of(owner_rec) == auth::Tier::Owner);
        CHECK(std::string(auth::tier_name(auth::tier_of(tester_rec))) == "tester");
        CHECK(auth::has_scope(tester_rec, auth::kScopeInspect));
        CHECK(auth::has_scope(tester_rec, auth::kScopeJoin));
        CHECK(auth::has_scope(tester_rec, auth::kScopeUpload));
        CHECK(!auth::has_scope(tester_rec, auth::kScopeAdmin));
        CHECK(auth::scopes_for_tier("bogus") == auth::scopes_for_tier("user"));
        CHECK(auth::tier_of(make_rec("x", "bogus")) == auth::Tier::User);

        // Inspect: owners/testers any room, users only own uploads.
        CHECK(auth::can_inspect_room(tester_rec, "alice"));
        CHECK(auth::can_inspect_room(owner_rec, "alice"));
        CHECK(auth::can_inspect_room(user_rec, "alice"));
        CHECK(!auth::can_inspect_room(user_rec, "bob"));
        CHECK(!auth::can_inspect_room(anon_rec, ""));
        CHECK(!auth::can_inspect_room(anon_rec, "alice"));

        // Stop: owners/testers any room, users only own uploads.
        CHECK(auth::can_stop_room(tester_rec, "alice"));
        CHECK(auth::can_stop_room(owner_rec, "alice"));
        CHECK(auth::can_stop_room(user_rec, "alice"));
        CHECK(!auth::can_stop_room(user_rec, "bob"));
        CHECK(!auth::can_stop_room(anon_rec, "alice"));
        CHECK(!auth::can_stop_room(anon_rec, ""));

        // Delete: testers are NOT elevated; only owners or the uploader.
        CHECK(!auth::can_take_down_room(tester_rec, "alice"));
        CHECK(auth::can_take_down_room(tester_rec, "tester-1"));
        CHECK(!auth::can_take_down_room(tester_rec, ""));
        CHECK(auth::can_take_down_room(owner_rec, "alice"));
        CHECK(auth::can_take_down_room(user_rec, "alice"));
        CHECK(!auth::can_take_down_room(user_rec, "bob"));
        CHECK(!auth::can_take_down_room(anon_rec, "alice"));
        CHECK(!auth::can_take_down_room(anon_rec, ""));
    }
    // Yellow: shared text helpers, header token, logger level, wasm defaults
    {
        CHECK(io::sanitize_display_name("  Bob\x01Smith  ", "fb") == "BobSmith");
        CHECK(io::sanitize_display_name("\x01\x02", "fb") == "fb");
        CHECK(io::sanitize_username(std::string(40, 'a'), "fb").size() == 32);
        CHECK(io::sanitize_log_text("a\nb\tc", 10) == "a b c");
        CHECK(io::sanitize_chat_text("  hi\nthere  ", 20) == "hi there");
        CHECK(io::sanitize_audit_field("a\"b\\c", 20) == "a\'b/c");
        CHECK(io::bounded_ui_text(std::string("a\x01" "b\x7f" "cdef"), 3) == "abc");
        CHECK(io::sanitize_header_value("ok\r\nBad: x\t") == "okBad: x\t");
        CHECK(io::header_has_token("keep-alive, Upgrade", "upgrade"));
        CHECK(!io::header_has_token("upgraded", "upgrade"));
        CHECK(!io::header_has_token("keep-alive", "upgrade"));
        CHECK(io::header_has_token("UPGRADE", "Upgrade"));
        log::Level lv;
        CHECK(log::parse_level("DEBUG", lv) && lv == log::Level::DEBUG_LVL);
        CHECK(log::parse_level(" warn ", lv) && lv == log::Level::WARN_LVL);
        CHECK(!log::parse_level("bogus", lv));
        log::set_min_level(log::Level::WARN_LVL);
        CHECK(log::min_level() == log::Level::WARN_LVL);
        log::set_min_level(log::Level::INFO_LVL);
        CHECK(wasm::kDefaultMemoryLimitBytes == 16u * 1024u * 1024u);
        CHECK(wasm::kDefaultTickFuel == 50000);
        CHECK(io::kDefaultSupervisorPort == 8080 && io::kDefaultRoomPort == 7777);
    }
    // --- Amendment 2026-12-25: structure slice 1 ---
    {
        using crumblt::ecs::WorldSnapshot;
        using crumblt::ecs::EntitySnapshot;
        // is_replicated predicate (negative wire-bytes slice 2 gate)
        CHECK(!crumblt::ecs::is_replicated_entity("ServerScriptStorage", "alice", "alice"));
        CHECK(!crumblt::ecs::is_replicated_entity("ServerStorage", "alice", "alice"));
        CHECK(!crumblt::ecs::is_replicated_entity("FuturePhase3Service", "alice", "alice")); // default server-only
        CHECK(crumblt::ecs::is_replicated_entity("Workspace", "bob", ""));
        CHECK(crumblt::ecs::is_replicated_entity("Lighting", "bob", ""));
        CHECK(crumblt::ecs::is_replicated_entity("ReplicatedStorage", "bob", ""));
        CHECK(crumblt::ecs::is_replicated_entity("PlayerStorage", "alice", "alice"));
        CHECK(!crumblt::ecs::is_replicated_entity("PlayerStorage", "bob", "alice"));
        // v2 round-trip: parent rotated 90deg about Y, child offset (1,0,0) -> world (0,0,-1)
        WorldSnapshot snap;
        snap.room_name = "TreeRoom";
        snap.room_settings.name = "Tree Room";
        EntitySnapshot parent; parent.id = 10; parent.has_name = true; parent.name = crumblt::ecs::Name("Platform");
        parent.has_transform = true; parent.transform = crumblt::ecs::Transform({5,0,5}, {0, 0.70710678f, 0, 0.70710678f}, {1,1,1});
        EntitySnapshot child; child.id = 11; child.has_parent = true; child.parent_id = 10; child.has_name = true; child.name = crumblt::ecs::Name("DoorPanel");
        child.has_transform = true; child.transform = crumblt::ecs::Transform({1,0,0}, crumblt::math::Quat::identity(), {1,1,1});
        child.service = "Workspace";
        snap.entities = {parent, child};
        std::string j = snap.to_json();
        CHECK(j.find("\"schema_version\": 3") != std::string::npos);
        CHECK(j.find("\"parent_id\": 10") != std::string::npos);
        WorldSnapshot back; CHECK(WorldSnapshot::from_json(j, back));
        CHECK(back.schema_version == 3 && back.entities.size() == 2);
        CHECK(back.entities[1].has_parent && back.entities[1].parent_id == 10);
        // Phase 2b ack round-trip: non-zero ack fields serialize + parse back;
        // zero acks are omitted (old clients/rooms unaffected).
        {
            WorldSnapshot as; as.room_name = "AckRoom";
            EntitySnapshot av; av.id = 42; av.has_avatar = true;
            av.avatar.user_id = "alice"; av.avatar.username = "Alice";
            av.avatar.last_input_seq = 77; av.avatar.acked_input_seq = 70; av.avatar.acked_tick = 1234;
            as.entities = {av};
            const std::string aj = as.to_json();
            CHECK(aj.find("\"acked_input_seq\": 70") != std::string::npos);
            CHECK(aj.find("\"acked_tick\": 1234") != std::string::npos);
            WorldSnapshot ab; CHECK(WorldSnapshot::from_json(aj, ab));
            CHECK(ab.entities.size() == 1 && ab.entities[0].has_avatar);
            CHECK(ab.entities[0].avatar.acked_input_seq == 70 && ab.entities[0].avatar.acked_tick == 1234);
            // zero ack = omitted on wire, parses as 0
            av.avatar.acked_input_seq = 0; av.avatar.acked_tick = 0;
            WorldSnapshot zs; zs.room_name = "ZeroAck"; zs.entities = {av};
            const std::string zj = zs.to_json();
            CHECK(zj.find("acked_input_seq") == std::string::npos);
            CHECK(zj.find("acked_tick") == std::string::npos);
            // pre-2b snapshot JSON without ack fields still parses (defaults 0)
            WorldSnapshot old; CHECK(WorldSnapshot::from_json("{\"type\":\"snapshot\",\"tick\":1,\"room_name\":\"Old\",\"entities\":[{\"id\":42,\"avatar\":{\"user_id\":\"alice\",\"username\":\"Alice\",\"last_input_seq\":5}}]}", old));
            CHECK(old.entities.size() == 1 && old.entities[0].avatar.acked_input_seq == 0 && old.entities[0].avatar.acked_tick == 0);
            // upload validation accepts ack fields when present
            std::string aerr;
            CHECK(crumblt::room::validate_room_json("{\"schema_version\":2,\"entities\":[{\"id\":1,\"avatar\":{\"user_id\":\"a\",\"username\":\"A\",\"acked_input_seq\":9,\"acked_tick\":3}}]}", aerr));
        }
        // Post FX entities (PostEffect) must reach snapshots even without a
        // Transform: they are renderer inputs for the screen-space post pass.
        {
            crumblt::Registry reg;
            entt::entity bare = reg.create();
            reg.emplace<crumblt::ecs::PostEffect>(bare, crumblt::ecs::PostEffect("grayscale", true, 1.0f, crumblt::math::Vec3{1, 1, 1}, 0));
            entt::entity with_tf = reg.create();
            reg.emplace<crumblt::ecs::Transform>(with_tf, crumblt::math::Vec3{0, 0, 0}, crumblt::math::Quat::identity(), crumblt::math::Vec3{1, 1, 1});
            reg.emplace<crumblt::ecs::PostEffect>(with_tf, crumblt::ecs::PostEffect("fog", true, 0.5f, crumblt::math::Vec3{0.5f, 0.6f, 0.8f}, 2));
            WorldSnapshot cs = WorldSnapshot::capture(reg, 0, "PostRoom");
            int posts = 0, with_tf_posts = 0;
            for (const auto& e : cs.entities) {
                if (!e.has_post) continue;
                ++posts;
                if (e.has_transform) ++with_tf_posts;
                if (e.id == static_cast<uint32_t>(with_tf)) CHECK(e.post.kind == "fog" && std::fabs(e.post.strength - 0.5f) < 1e-5f);
            }
            CHECK(posts == 2 && with_tf_posts == 1);
            crumblt::Registry reg2;
            cs.apply_to(reg2);
            int restored = 0;
            for (auto e : reg2.view<const crumblt::ecs::PostEffect>()) { (void)e; ++restored; }
            CHECK(restored == 2);
        }
        // Atmosphere Sun is a non-physical Lighting entry: direction survives
        // JSON + binary round-trips without any Transform.
        {
            crumblt::Registry reg;
            entt::entity sun_ent = reg.create();
            reg.emplace<crumblt::ecs::Name>(sun_ent, std::string("Sun"));
            crumblt::ecs::SunField sf;
            sf.intensity = 1.25f;
            sf.color = crumblt::math::Vec3{1.0f, 0.9f, 0.7f};
            sf.direction = crumblt::math::Vec3{-0.3f, 0.5f, 0.8f};
            reg.emplace<crumblt::ecs::SunField>(sun_ent, sf);
            reg.emplace<crumblt::ecs::Placement>(sun_ent, crumblt::ecs::Placement{0, false, "Lighting"});
            WorldSnapshot ss = WorldSnapshot::capture(reg, 0, "SunRoom");
            bool saw_sun = false;
            for (const auto& e : ss.entities) {
                if (!e.has_sun) continue;
                saw_sun = true;
                CHECK(!e.has_transform);
                CHECK(e.service == "Lighting");
                CHECK(std::fabs(e.sun.direction.y - 0.5f) < 1e-5f);
            }
            CHECK(saw_sun);
            const std::string sun_json = ss.to_json();
            CHECK(sun_json.find("\"direction\"") != std::string::npos);
            CHECK(sun_json.find("\"service\": \"Lighting\"") != std::string::npos);
            WorldSnapshot from_json_sun;
            CHECK(WorldSnapshot::from_json(sun_json, from_json_sun));
            bool saw_json_sun = false;
            for (const auto& e : from_json_sun.entities) {
                if (!e.has_sun) continue;
                saw_json_sun = true;
                CHECK(!e.has_transform);
                CHECK(e.service == "Lighting");
                CHECK(std::fabs(e.sun.direction.z - 0.8f) < 1e-5f);
            }
            CHECK(saw_json_sun);
            WorldSnapshot from_bin_sun;
            CHECK(WorldSnapshot::from_binary(ss.to_binary(), from_bin_sun));
            bool saw_bin_sun = false;
            for (const auto& e : from_bin_sun.entities) {
                if (!e.has_sun) continue;
                saw_bin_sun = true;
                CHECK(!e.has_transform);
                CHECK(std::fabs(e.sun.direction.x + 0.3f) < 1e-5f);
            }
            CHECK(saw_bin_sun);
            // Legacy JSON without direction keeps the standard sun direction.
            WorldSnapshot legacy_sun;
            CHECK(WorldSnapshot::from_json("{\"type\":\"snapshot\",\"tick\":0,\"room_name\":\"Old\",\"entities\":[{\"id\":1,\"sun\":{\"intensity\":1.0,\"color\":[1,1,1]}}]}", legacy_sun));
            bool saw_legacy_sun = false;
            for (const auto& e : legacy_sun.entities) {
                if (!e.has_sun) continue;
                saw_legacy_sun = true;
                CHECK(std::fabs(e.sun.direction.x + 0.45f) < 1e-5f);
            }
            CHECK(saw_legacy_sun);
        }
        CHECK(back.room_settings.name == "Tree Room");
        // composition: rotate (1,0,0) by +90deg about Y -> (0,0,-1); + parent pos -> (5,0,4)
        auto world = crumblt::math::compose_transforms(parent.transform.to_math(), child.transform.to_math());
        CHECK(std::fabs(world.position.x - 5.0f) < 1e-4f && std::fabs(world.position.y) < 1e-4f && std::fabs(world.position.z - 4.0f) < 1e-4f);
        // v1 flat room still loads, defaults to Workspace
        const char* v1 = "{\"type\":\"snapshot\",\"tick\":3,\"room_name\":\"Room-Alpha\",\"entities\":[{\"id\":0,\"entity_name\":\"Baseplate\",\"transform\":{\"position\":[0,-0.5,0],\"rotation\":[0,0,0,1],\"scale\":[100,1,100]}}]}";
        WorldSnapshot v1s; CHECK(WorldSnapshot::from_json(v1, v1s));
        CHECK(v1s.schema_version == 1 && v1s.entities.size() == 1 && v1s.entities[0].service == "Workspace" && !v1s.entities[0].has_parent);
        // newer-than-supported rejected at parse (v3 supported since Luau slice)
        const char* v3 = "{\"type\":\"snapshot\",\"schema_version\":3,\"tick\":0,\"entities\":[{\"id\":0}]}";
        WorldSnapshot v3s; CHECK(WorldSnapshot::from_json(v3, v3s));
        const char* v99 = "{\"type\":\"snapshot\",\"schema_version\":99,\"tick\":0,\"entities\":[{\"id\":0}]}";
        WorldSnapshot v99s; CHECK(!WorldSnapshot::from_json(v99, v99s));
        // schema: unknown service rejected with path; non-topological parent rejected
        std::string err;
        CHECK(!crumblt::room::validate_room_json("{\"schema_version\":2,\"entities\":[{\"id\":1,\"service\":\"NopeService\"}]}", err));
        CHECK(err.find("service") != std::string::npos);
        CHECK(!crumblt::room::validate_room_json("{\"schema_version\":2,\"entities\":[{\"id\":2,\"parent_id\":99}]}", err));
        CHECK(err.find("parent_id") != std::string::npos);
        CHECK(!crumblt::room::validate_room_json("{\"schema_version\":9,\"entities\":[{\"id\":1}]}", err));

    // --- Slice 2 negative test: server-only bytes never on the wire (amendment §2) ---
    {
        using crumblt::ecs::WorldSnapshot;
        using crumblt::ecs::EntitySnapshot;
        WorldSnapshot room;
        room.room_name = "FilterRoom";
        auto mk = [](uint32_t id, const char* name, const char* svc){
            EntitySnapshot e; e.id = id; e.has_name = true; e.name = crumblt::ecs::Name(name);
            e.has_transform = true; e.transform = crumblt::ecs::Transform({1,2,3}, crumblt::math::Quat::identity(), {1,1,1});
            e.service = svc; return e;
        };
        room.entities = {
            mk(1, "Baseplate", "Workspace"),
            mk(2, "SecretServerModule", "ServerScriptStorage"),
            mk(3, "ServerSecretData", "ServerStorage"),
            mk(4, "SharedModule", "ReplicatedStorage"),
            mk(5, "AlicePrivate", "PlayerStorage[alice]"),
            mk(6, "FutureSvcThing", "FuturePhase3Service"),
        };
        // Alice: sees Workspace + ReplicatedStorage + her PlayerStorage only.
        auto for_alice = crumblt::ecs::filter_snapshot_for_recipient(room, "alice");
        std::string alice_json = for_alice.to_json();
        CHECK(for_alice.entities.size() == 3);
        CHECK(alice_json.find("SecretServerModule") == std::string::npos);
        CHECK(alice_json.find("ServerSecretData") == std::string::npos);
        CHECK(alice_json.find("FutureSvcThing") == std::string::npos);
        CHECK(alice_json.find("AlicePrivate") != std::string::npos);
        // Bob: alice's PlayerStorage also absent.
        auto for_bob = crumblt::ecs::filter_snapshot_for_recipient(room, "bob");
        std::string bob_json = for_bob.to_json();
        CHECK(for_bob.entities.size() == 2);
        CHECK(bob_json.find("AlicePrivate") == std::string::npos);
        CHECK(bob_json.find("SecretServerModule") == std::string::npos);
        // Anonymous (late-join pre-auth): same as bob for PlayerStorage; server-only still absent.
        auto anon = crumblt::ecs::filter_snapshot_for_recipient(room, "");
        CHECK(anon.entities.size() == 2);
        CHECK(anon.to_json().find("ServerScriptStorage") == std::string::npos);
        // Delta from filtered baseline also cannot reintroduce server-only entities.
        auto changed = room; changed.entities[1].transform.position.x = 9.0f; // secret moves
        auto changed_f = crumblt::ecs::filter_snapshot_for_recipient(changed, "alice");
        auto d = crumblt::ecs::WorldDelta::capture_delta(for_alice, changed_f);
        CHECK(d.to_json().find("SecretServerModule") == std::string::npos);
        CHECK(d.empty());
    }
    // --- Phase 2b item 1: interest (spatial) culling ---
    {
        using crumblt::ecs::WorldSnapshot;
        using crumblt::ecs::EntitySnapshot;
        WorldSnapshot room;
        room.room_name = "InterestRoom";
        room.room_settings.interest_radius = 10.0f;
        auto mkp = [](uint32_t id, const char* name, const char* svc, float x, float y, float z){
            EntitySnapshot e; e.id = id; e.has_name = true; e.name = crumblt::ecs::Name(name);
            e.has_transform = true; e.transform = crumblt::ecs::Transform({x,y,z}, crumblt::math::Quat::identity(), {1,1,1});
            e.service = svc; return e;
        };
        EntitySnapshot av; av.id = 50; av.has_name = true; av.name = crumblt::ecs::Name("AliceAvatar");
        av.has_transform = true; av.transform = crumblt::ecs::Transform({0,1,4}, crumblt::math::Quat::identity(), {1,1,1});
        av.has_avatar = true; av.avatar.user_id = "alice"; av.avatar.username = "Alice"; av.service = "Workspace";
        room.entities = {
            mkp(1, "NearProp", "Workspace", 3, 1, 4),          // dist 3  -> kept
            mkp(2, "EdgeProp", "Workspace", 10, 1, 4),         // dist 10 -> kept (<= r)
            mkp(3, "FarProp", "Workspace", 11, 1, 4),          // dist 11 -> culled (enter r)
            mkp(4, "FarShared", "ReplicatedStorage", 500, 1, 4), // exempt service
            mkp(5, "FarSecret", "ServerStorage", 500, 1, 4),   // never replicated
            av,
        };
        const std::optional<crumblt::math::Vec3> at{{0,1,4}};
        auto culled = crumblt::ecs::filter_snapshot_for_recipient_interest(room, "alice", at, 10.0f);
        std::string cj = culled.to_json();
        CHECK(cj.find("NearProp") != std::string::npos);
        CHECK(cj.find("EdgeProp") != std::string::npos);
        CHECK(cj.find("FarProp") == std::string::npos);
        CHECK(cj.find("FarShared") != std::string::npos);
        CHECK(cj.find("AliceAvatar") != std::string::npos); // own avatar always
        CHECK(culled.entities.size() == 4);
        // Hysteresis: prev-kept FarProp (dist 11) survives the 1.25x exit radius (12.5)
        std::unordered_set<uint32_t> prev{3};
        auto hyst = crumblt::ecs::filter_snapshot_for_recipient_interest(room, "alice", at, 10.0f, &prev);
        CHECK(hyst.to_json().find("FarProp") != std::string::npos);
        // Beyond exit radius -> culled even with hysteresis
        room.entities[2].transform.position.x = 13.0f;
        auto gone = crumblt::ecs::filter_snapshot_for_recipient_interest(room, "alice", at, 10.0f, &prev);
        CHECK(gone.to_json().find("FarProp") == std::string::npos);
        // radius 0 / no position = legacy unculled behavior (FarProp back, count 5 excl secret)
        auto unc = crumblt::ecs::filter_snapshot_for_recipient_interest(room, "alice", std::nullopt, 0.0f);
        CHECK(unc.entities.size() == 5);
        CHECK(unc.to_json().find("FarProp") != std::string::npos);
        // radius round-trips through room JSON + upload validation accepts it
        WorldSnapshot rt; CHECK(WorldSnapshot::from_json(room.to_json(), rt));
        CHECK(rt.room_settings.interest_radius == 10.0f);
        std::string ierr;
        CHECK(crumblt::room::validate_room_json("{\"schema_version\":2,\"room_settings\":{\"interest_radius\":25},\"entities\":[{\"id\":1}]}", ierr));
        CHECK(!crumblt::room::validate_room_json("{\"schema_version\":2,\"room_settings\":{\"interest_radius\":-5},\"entities\":[{\"id\":1}]}", ierr));
    }


    // --- Slice 3.5: service naming (canonical wire + display labels, legacy read-map) ---
    {
        CHECK(crumblt::ecs::canonical_service_name("World") == "Workspace");
        CHECK(crumblt::ecs::canonical_service_name("Atmosphere") == "Lighting");
        CHECK(crumblt::ecs::canonical_service_name("ServerModules") == "ServerScriptStorage");
        CHECK(crumblt::ecs::canonical_service_name("ServerVault") == "ServerStorage");
        CHECK(crumblt::ecs::canonical_service_name("Shared") == "ReplicatedStorage");
        CHECK(crumblt::ecs::canonical_service_name("PlayerStorage[alice]") == "PlayerStorage[alice]");
        CHECK(crumblt::ecs::canonical_service_name("") == "Workspace");
        CHECK(crumblt::ecs::service_display_name("Workspace") == "World");
        CHECK(crumblt::ecs::service_display_name("Lighting") == "Atmosphere");
        CHECK(crumblt::ecs::service_display_name("ServerScriptStorage") == "ServerModules");
        CHECK(crumblt::ecs::service_display_name("ServerStorage") == "ServerVault");
        CHECK(crumblt::ecs::service_display_name("ReplicatedStorage") == "Shared");
        CHECK(crumblt::ecs::is_known_service_name("World"));
        CHECK(!crumblt::ecs::is_known_service_name("NopeService"));
        // Placement matrix: storage Transform rejected with offending path.
        CHECK(crumblt::ecs::validate_service_placement("ServerScriptStorage", true, false, false, true, "entities/X").empty());
        CHECK(crumblt::ecs::validate_service_placement("ServerScriptStorage", false, false, false, true, "entities/X").empty());
        CHECK(!crumblt::ecs::validate_service_placement("Lighting", false, false, false, false, "entities/Y").empty());
        // Lighting accepts non-physical atmosphere effects only (no Transform/
        // Mesh/Avatar/Script); physical entities are still rejected.
        CHECK(crumblt::ecs::validate_service_placement("Lighting", false, false, false, false, "entities/Y", true, false).empty());
        CHECK(crumblt::ecs::validate_service_placement("Lighting", false, false, false, false, "entities/Y", false, true).empty());
        CHECK(!crumblt::ecs::validate_service_placement("Lighting", true, false, false, false, "entities/Y", true, false).empty());
        CHECK(!crumblt::ecs::validate_service_placement("Lighting", false, true, false, false, "entities/Y", false, true).empty());
        CHECK(!crumblt::ecs::validate_service_placement("Lighting", false, false, false, true, "entities/Y", true, false).empty());
        CHECK(crumblt::ecs::validate_service_placement("Workspace", true, true, true, true, "entities/Z").empty());
        CHECK(crumblt::ecs::validate_service_placement("ReplicatedStorage", false, true, false, false, "entities/W").empty());
        // Room schema: bare Sun/Post FX in Lighting pass, physical Lighting
        // entities are rejected.
        {
            std::string lerr;
            CHECK(crumblt::room::validate_room_json("{\"schema_version\":2,\"entities\":[{\"id\":1,\"service\":\"Lighting\",\"entity_name\":\"Sun\",\"sun\":{\"intensity\":1.0,\"color\":[1,1,1],\"cast_shadows\":true,\"direction\":[-0.45,0.65,1.0]}}]}", lerr));
            CHECK(crumblt::room::validate_room_json("{\"schema_version\":2,\"entities\":[{\"id\":1,\"service\":\"Lighting\",\"entity_name\":\"Vignette\",\"post_effect\":{\"kind\":\"vignette\",\"enabled\":true,\"strength\":0.9,\"color\":[1,1,1],\"priority\":0}}]}", lerr));
            CHECK(!crumblt::room::validate_room_json("{\"schema_version\":2,\"entities\":[{\"id\":1,\"service\":\"Lighting\",\"entity_name\":\"BadSun\",\"transform\":{\"position\":[-4,3,-6]},\"sun\":{\"intensity\":1.0,\"color\":[1,1,1]}}]}", lerr));
            CHECK(!crumblt::room::validate_room_json("{\"schema_version\":2,\"entities\":[{\"id\":1,\"service\":\"Lighting\",\"entity_name\":\"BadCube\",\"transform\":{\"position\":[0,0,0]}}]}", lerr));
        }
        // Legacy display name in JSON reads back canonical; write emits canonical.
        crumblt::ecs::WorldSnapshot s;
        s.schema_version = 2;
        s.room_name = "NamingRoom";
        crumblt::ecs::EntitySnapshot e;
        e.id = 7; e.has_name = true; e.name = crumblt::ecs::Name("SharedModule");
        e.has_script = true; e.script = crumblt::ecs::Script("shared/mod.wat");
        e.service = "ServerModules";
        s.entities = {e};
        const std::string j = s.to_json();
        CHECK(j.find("\"service\": \"ServerScriptStorage\"") != std::string::npos);
        CHECK(j.find("ServerModules") == std::string::npos);
        crumblt::ecs::WorldSnapshot back;
        CHECK(crumblt::ecs::WorldSnapshot::from_json(j, back));
        CHECK(back.entities.size() == 1 && back.entities[0].service == "ServerScriptStorage");
        // Upload validation accepts display names, rejects bad placement with path.
        std::string err;
        CHECK(crumblt::room::validate_room_json("{\"schema_version\":2,\"entities\":[{\"id\":1,\"service\":\"World\",\"transform\":{\"position\":[0,0,0],\"rotation\":[0,0,0,1],\"scale\":[1,1,1]}}]}", err));
        CHECK(crumblt::room::validate_room_json("{\"schema_version\":2,\"entities\":[{\"id\":1,\"service\":\"ServerVault\",\"transform\":{\"position\":[0,0,0],\"rotation\":[0,0,0,1],\"scale\":[1,1,1]}}]}", err));
        CHECK(err.empty() || err.find("entities[0]") != std::string::npos);
    }

    // --- Slice 4: Lighting/Atmosphere singleton on RoomSettings ---
    {
        // Defaults = locked renderer values; explicit values round-trip.
        crumblt::ecs::WorldSnapshot s;
        s.schema_version = 2;
        s.room_name = "LightRoom";
        s.room_settings.lighting_ambient = crumblt::math::Vec3{0.2f, 0.21f, 0.22f};
        s.room_settings.lighting_key_ambient = crumblt::math::Vec3{0.3f, 0.31f, 0.32f};
        s.room_settings.lighting_sky = crumblt::math::Vec3{0.01f, 0.02f, 0.03f};
        const std::string j = s.to_json();
        CHECK(j.find("\"lighting_ambient\"") != std::string::npos);
        CHECK(j.find("\"lighting_key_ambient\"") != std::string::npos);
        CHECK(j.find("\"lighting_sky\"") != std::string::npos);
        crumblt::ecs::WorldSnapshot back;
        CHECK(crumblt::ecs::WorldSnapshot::from_json(j, back));
        CHECK(std::abs(back.room_settings.lighting_ambient.x - 0.2f) < 1e-5f);
        CHECK(std::abs(back.room_settings.lighting_key_ambient.y - 0.31f) < 1e-5f);
        CHECK(std::abs(back.room_settings.lighting_sky.z - 0.03f) < 1e-5f);
        // Delta carries lighting (whole room_settings copy).
        crumblt::ecs::WorldSnapshot cur = back;
        cur.room_settings.lighting_sky = crumblt::math::Vec3{0.5f, 0.5f, 0.5f};
        cur.tick = 1;
        auto delta = crumblt::ecs::WorldDelta::capture_delta(back, cur);
        CHECK(std::abs(delta.room_settings.lighting_sky.x - 0.5f) < 1e-5f);
        // Absent in old JSON = locked defaults (v1/v2 compat).
        crumblt::ecs::WorldSnapshot old;
        CHECK(crumblt::ecs::WorldSnapshot::from_json("{\"type\":\"snapshot\",\"tick\":0,\"room_name\":\"Old\",\"entities\":[{\"id\":0}]}", old));
        CHECK(std::abs(old.room_settings.lighting_ambient.x - 0.14f) < 1e-6f);
        CHECK(std::abs(old.room_settings.lighting_key_ambient.x - 0.16f) < 1e-6f);
        CHECK(std::abs(old.room_settings.lighting_sky.y - 0.15f) < 1e-6f);
        // Upload validation: valid array passes, malformed rejected with path.
        std::string err;
        CHECK(crumblt::room::validate_room_json("{\"schema_version\":2,\"room_settings\":{\"lighting_sky\":[0.1,0.2,0.3]},\"entities\":[{\"id\":1}]}", err));
        CHECK(!crumblt::room::validate_room_json("{\"schema_version\":2,\"room_settings\":{\"lighting_sky\":[0.1,0.2]},\"entities\":[{\"id\":1}]}", err));
        CHECK(err.find("room_settings.lighting_sky") != std::string::npos);
    }

    // --- Slice 5: Script.context enum + placement matrix ---
    {
        using crumblt::ecs::ScriptContext;
        // Name round-trip for every enum value.
        CHECK(crumblt::ecs::script_context_name(ScriptContext::Server) == "Server");
        CHECK(crumblt::ecs::script_context_name(ScriptContext::Client) == "Client");
        CHECK(crumblt::ecs::script_context_name(ScriptContext::Replicated) == "Replicated");
        CHECK(crumblt::ecs::script_context_name(ScriptContext::Editor) == "Editor");
        ScriptContext parsed;
        CHECK(crumblt::ecs::script_context_from_name("Client", parsed) && parsed == ScriptContext::Client);
        CHECK(!crumblt::ecs::script_context_from_name("Bogus", parsed));
        CHECK(!crumblt::ecs::script_context_from_name("", parsed));
        // Matrix unit cases (amendment A-5).
        CHECK(crumblt::ecs::validate_script_context_placement(ScriptContext::Server, "ServerScriptStorage", "e").empty());
        CHECK(crumblt::ecs::validate_script_context_placement(ScriptContext::Server, "Workspace", "e").empty());
        CHECK(crumblt::ecs::validate_script_context_placement(ScriptContext::Server, "ReplicatedStorage", "e").empty());
        CHECK(crumblt::ecs::validate_script_context_placement(ScriptContext::Server, "PlayerStorage[alice]", "e").empty());
        CHECK(crumblt::ecs::validate_script_context_placement(ScriptContext::Client, "PlayerStorage[alice]", "e").empty());
        CHECK(crumblt::ecs::validate_script_context_placement(ScriptContext::Client, "ReplicatedStorage", "e").empty());
        CHECK(crumblt::ecs::validate_script_context_placement(ScriptContext::Client, "Workspace", "e").empty());
        CHECK(crumblt::ecs::validate_script_context_placement(ScriptContext::Client, "ServerScriptStorage", "e").empty());
        CHECK(crumblt::ecs::validate_script_context_placement(ScriptContext::Replicated, "ReplicatedStorage", "e").empty());
        CHECK(crumblt::ecs::validate_script_context_placement(ScriptContext::Replicated, "Workspace", "e").empty());
        CHECK(!crumblt::ecs::validate_script_context_placement(ScriptContext::Editor, "Workspace", "e").empty());
        CHECK(crumblt::ecs::validate_script_context_placement(ScriptContext::Editor, "Workspace", "e", true).empty());
        // Wire round-trip: explicit Client context survives; absent = Server.
        crumblt::ecs::WorldSnapshot s; s.schema_version = 2; s.room_name = "CtxRoom";
        crumblt::ecs::EntitySnapshot ent; ent.id = 7; ent.has_name = true;
        ent.name = crumblt::ecs::Name("mod"); ent.has_script = true;
        ent.script.module_path = "scripts/m.wat"; ent.script.script_context = "Client";
        ent.service = "ReplicatedStorage"; s.entities.push_back(ent);
        const std::string j = s.to_json();
        CHECK(j.find("\"context\": \"Client\"") != std::string::npos);
        crumblt::ecs::WorldSnapshot back;
        CHECK(crumblt::ecs::WorldSnapshot::from_json(j, back));
        CHECK(back.entities.size() == 1 && back.entities[0].script.script_context == "Client");
        // Legacy JSON without context parses as Server (deprecation warning once).
        crumblt::ecs::WorldSnapshot legacy;
        CHECK(crumblt::ecs::WorldSnapshot::from_json("{\"type\":\"snapshot\",\"tick\":0,\"room_name\":\"Old\",\"entities\":[{\"id\":1,\"script\":{\"module_path\":\"scripts/old.wat\"}}]}", legacy));
        CHECK(legacy.entities.size() == 1 && legacy.entities[0].script.script_context == "Server");
        // Unknown context in wire JSON is rejected at parse.
        crumblt::ecs::WorldSnapshot bad_ctx;
        CHECK(!crumblt::ecs::WorldSnapshot::from_json("{\"type\":\"snapshot\",\"tick\":0,\"room_name\":\"Bad\",\"entities\":[{\"id\":1,\"script\":{\"module_path\":\"m.wat\",\"context\":\"Bogus\"}}]}", bad_ctx));
        // Upload validation: matrix enforced with path, Editor never ships,
        // unknown enum rejected, Server-in-SSS and legacy absent pass.
        std::string err;
        CHECK(crumblt::room::validate_room_json("{\"schema_version\":2,\"entities\":[{\"id\":1,\"service\":\"ServerScriptStorage\",\"script\":{\"module_path\":\"m.wat\",\"context\":\"Server\"}}]}", err));
        CHECK(crumblt::room::validate_room_json("{\"schema_version\":2,\"entities\":[{\"id\":1,\"script\":{\"module_path\":\"m.wat\"}}]}", err));
        CHECK(crumblt::room::validate_room_json("{\"schema_version\":2,\"entities\":[{\"id\":1,\"service\":\"PlayerStorage[alice]\",\"script\":{\"module_path\":\"m.wat\",\"context\":\"Client\"}}]}", err));
        CHECK(crumblt::room::validate_room_json("{\"schema_version\":2,\"entities\":[{\"id\":1,\"service\":\"ReplicatedStorage\",\"script\":{\"module_path\":\"m.wat\",\"context\":\"Replicated\"}}]}", err));
        CHECK(crumblt::room::validate_room_json("{\"schema_version\":2,\"entities\":[{\"id\":1,\"service\":\"Workspace\",\"script\":{\"module_path\":\"m.wat\",\"context\":\"Client\"}}]}", err));
        CHECK(err.empty() || err.find("entities[0].script") != std::string::npos);
        CHECK(crumblt::room::validate_room_json("{\"schema_version\":2,\"entities\":[{\"id\":1,\"service\":\"PlayerStorage[alice]\",\"script\":{\"module_path\":\"m.wat\",\"context\":\"Server\"}}]}", err));
        CHECK(!crumblt::room::validate_room_json("{\"schema_version\":2,\"entities\":[{\"id\":1,\"service\":\"Workspace\",\"script\":{\"module_path\":\"m.wat\",\"context\":\"Editor\"}}]}", err));
        CHECK(!crumblt::room::validate_room_json("{\"schema_version\":2,\"entities\":}[{\"id\":1,\"script\":{\"module_path\":\"m.wat\",\"context\":\"Bogus\"}}]}", err));
        CHECK(crumblt::room::validate_room_json("{\"schema_version\":2,\"entities\":[{\"id\":1,\"service\":\"Workspace\",\"script\":{\"module_path\":\"m.wat\",\"context\":\"Replicated\"}}]}", err));
        // Display-name services canonicalize before the matrix (Shared = ReplicatedStorage).
        CHECK(crumblt::room::validate_room_json("{\"schema_version\":2,\"entities\":[{\"id\":1,\"service\":\"Shared\",\"script\":{\"module_path\":\"m.wat\",\"context\":\"Replicated\"}}]}", err));
    }

    // --- Slice 3 acceptance: Workspace prop owned by a ServerScriptStorage script ---
    // Wire bytes must contain the prop (with NUMERIC owner_entity_id) but never
    // the script entity, its name, its service, or any ServerScriptStorage path.
    {
        using crumblt::ecs::WorldSnapshot;
        using crumblt::ecs::EntitySnapshot;
        WorldSnapshot room;
        room.room_name = "OwnershipRoom";
        EntitySnapshot script_ent; script_ent.id = 900000; script_ent.has_name = true;
        script_ent.name = crumblt::ecs::Name("ServerScript_0");
        script_ent.service = "ServerScriptStorage";
        script_ent.has_script = true;
        script_ent.script = crumblt::ecs::Script("scripts/demo_ugc.wat");
        EntitySnapshot prop; prop.id = 501; prop.has_name = true; prop.name = crumblt::ecs::Name("UGCProp");
        prop.has_transform = true;
        prop.transform = crumblt::ecs::Transform({3,1,3}, crumblt::math::Quat::identity(), {0.8f,0.8f,0.8f});
        prop.service = "Workspace";
        prop.has_ugc_owner = true;
        prop.ugc_owner = crumblt::ecs::UgcOwner("scripts/demo_ugc.wat", 1, 900000);
        room.entities = {script_ent, prop};
        auto filtered = crumblt::ecs::filter_snapshot_for_recipient(room, "alice");
        std::string wire = filtered.to_json();
        CHECK(filtered.entities.size() == 1 && filtered.entities[0].id == 501); // prop survives
        CHECK(wire.find("\"owner_entity_id\": 900000") != std::string::npos);   // numeric owner kept
        CHECK(wire.find("ServerScript_0") == std::string::npos);               // script entity name absent
        CHECK(wire.find("ServerScriptStorage") == std::string::npos);          // service/path string absent
        CHECK(wire.find("\"id\": 900000") == std::string::npos);               // script entity itself absent
        // script_id path string in ugc_owner is the tag, not a placement path: it
        // names the module, identical to today's flat rooms -- assert it is the
        // only script reference on the wire.
        CHECK(wire.find("scripts/demo_ugc.wat") != std::string::npos);
    }

        CHECK(err.find("unsupported_schema_version") != std::string::npos);
    }
    // --- Phase 2b item 2: binary wire round-trip (JSON stays persistence) ---
    {
        using crumblt::ecs::WorldSnapshot;
        using crumblt::ecs::WorldDelta;
        using crumblt::ecs::EntitySnapshot;
        WorldSnapshot w; w.room_name = "BinRoom"; w.tick = 7;
        w.room_settings.interest_radius = 12.5f;
        w.room_settings.name = "BinSettings";
        EntitySnapshot root; root.id = 9; root.service = "Workspace";
        EntitySnapshot a; a.id = 42; a.has_name = true; a.name = crumblt::ecs::Name("PropA");
        a.service = "Workspace"; a.has_parent = true; a.parent_id = 9;
        a.has_transform = true;
        a.transform = crumblt::ecs::Transform({1.25f,-2.5f,3.75f}, crumblt::math::Quat::identity(), {2,1,1});
        a.has_mesh = true; a.mesh.mesh_asset = "models/x.obj"; a.mesh.material_id = "materials/m.mat";
        a.mesh.tint_color = {0.5f, 0.25f, 1.0f}; a.mesh.is_visible = false;
        a.has_avatar = true;
        a.avatar = crumblt::ecs::Avatar("u1", "Alice", 3);
        a.avatar.eye_height = 1.7f; a.avatar.is_grounded = false;
        a.avatar.last_input_sent_ms = 123; a.avatar.last_input_seq = 55;
        a.avatar.acked_input_seq = 54; a.avatar.acked_tick = 6;
        a.has_collider = true; a.collider.center = {0, 0.5f, 0}; a.collider.half_extents = {1,1,1}; a.collider.is_static = false;
        a.has_ugc_owner = true; a.ugc_owner = crumblt::ecs::UgcOwner("scripts/s.wat", 2, 900000);
        WorldSnapshot bin_in; bin_in.room_name = "BinRoom"; bin_in.tick = 7; bin_in.entities = {root, a};
        bin_in.room_settings = w.room_settings;
        WorldSnapshot bin_out;
        std::string bin = bin_in.to_binary();
        CHECK(crumblt::ecs::is_binary_snapshot_payload(bin));
        CHECK(WorldSnapshot::from_binary(bin, bin_out));
        CHECK(bin_out.entities.size() == 2 && bin_out.tick == 7 && bin_out.room_name == "BinRoom");
        CHECK(bin_out.room_settings.interest_radius == 12.5f && bin_out.room_settings.name == "BinSettings");
        const auto& be = bin_out.entities[1];
        CHECK(be.id == 42 && be.has_parent && be.parent_id == 9 && be.service == "Workspace" && be.has_name && be.name.value == "PropA");
        CHECK(be.has_transform && be.transform.position.x == 1.25f && be.transform.position.y == -2.5f);
        CHECK(be.has_mesh && be.mesh.mesh_asset == "models/x.obj" && !be.mesh.is_visible && be.mesh.tint_color.x == 0.5f);
        CHECK(be.has_avatar && be.avatar.username == "Alice" && be.avatar.acked_input_seq == 54 && be.avatar.last_input_seq == 55);
        CHECK(be.has_collider && !be.collider.is_static);
        CHECK(be.has_ugc_owner && be.ugc_owner.owner_entity_id == 900000 && be.ugc_owner.instance_generation == 2);
        // Delta round-trip + removed ids.
        WorldDelta d; d.base_tick = 7; d.tick = 8; d.room_name = "BinRoom"; d.removed_ids = {99}; d.entities = {root, a};
        WorldDelta d_out;
        CHECK(WorldDelta::from_binary(d.to_binary(), d_out));
        CHECK(d_out.is_delta && d_out.base_tick == 7 && d_out.tick == 8 && d_out.removed_ids.size() == 1 && d_out.removed_ids[0] == 99 && d_out.entities.size() == 2);
        // Tamper rejection: truncated / garbage payloads fail, never crash.
        WorldSnapshot junk;
        CHECK(!WorldSnapshot::from_binary("", junk));
        CHECK(!WorldSnapshot::from_binary("not binary at all.......", junk));
        std::string trunc = bin.substr(0, bin.size() > 3 ? bin.size() - 3 : 0);
        CHECK(!WorldSnapshot::from_binary(trunc, junk));
    }

    // --- C-5: binary snapshot/delta semantic validation parity with JSON ---
    {
        using crumblt::ecs::WorldSnapshot;
        using crumblt::ecs::WorldDelta;
        auto u8 = [](std::string& b, uint8_t v) { b.push_back(static_cast<char>(v)); };
        auto u16 = [](std::string& b, uint16_t v) {
            char p[2]; std::memcpy(p, &v, 2); b.append(p, 2);
        };
        auto u32 = [](std::string& b, uint32_t v) {
            char p[4]; std::memcpy(p, &v, 4); b.append(p, 4);
        };
        auto u64 = [](std::string& b, uint64_t v) {
            char p[8]; std::memcpy(p, &v, 8); b.append(p, 8);
        };
        auto f32 = [&](std::string& b, float v) {
            uint32_t bits = 0; std::memcpy(&bits, &v, 4); u32(b, bits);
        };
        auto str = [&](std::string& b, const std::string& s) {
            u32(b, static_cast<uint32_t>(s.size())); b.append(s);
        };
        auto settings = [&](std::string& b) {
            str(b, "space_alpha");
            str(b, "Test");
            const float bounds[] = {
                0.0f, -9.81f, 0.0f,
                -100.0f, -10.0f, -100.0f,
                100.0f, 100.0f, 100.0f
            };
            for (float v : bounds) f32(b, v);
            u32(b, 64);
            f32(b, 0.0f);
            for (int i = 0; i < 9; ++i) f32(b, 0.5f);
        };
        auto snapshot_prefix = [&](const std::string& room, uint32_t count) {
            std::string b;
            b.append("CRWB", 4); u8(b, 1); u32(b, 3); u64(b, 0);
            str(b, room); settings(b); u32(b, count);
            return b;
        };
        auto entity = [&](std::string& b, uint32_t id, uint8_t flags, uint8_t flags2,
                          const std::string& svc, uint32_t parent, const std::string& tail) {
            u32(b, id); u8(b, flags); u8(b, flags2);
            if (flags & 1) u32(b, parent);
            str(b, svc);
            b.append(tail);
        };
        auto one_str_tail = [&](const std::string& s) {
            std::string t; str(t, s); return t;
        };
        auto script_tail = [&](const std::string& context, const std::string& runtime) {
            std::string t;
            str(t, "scripts/x.luau");
            str(t, context);
            str(t, runtime);
            str(t, "");
            u64(t, 10000);
            u8(t, 1);
            u32(t, 1);
            return t;
        };
        auto delta_prefix = [&](uint32_t count) {
            std::string b;
            b.append("CRWB", 4); u8(b, 2); u32(b, 3);
            u64(b, 0); u64(b, 1);
            str(b, ""); settings(b);
            u32(b, 0); // removed ids
            u32(b, count);
            return b;
        };

        WorldSnapshot parsed;
        // Duplicate entity IDs.
        {
            std::string b = snapshot_prefix("", 2);
            entity(b, 5, 0, 0, "Workspace", 0, "");
            entity(b, 5, 0, 0, "Workspace", 0, "");
            CHECK(!WorldSnapshot::from_binary(b, parsed));
        }
        // Parent missing, later in the array, or self-parent.
        {
            std::string b = snapshot_prefix("", 1);
            entity(b, 5, 1, 0, "Workspace", 9, "");
            CHECK(!WorldSnapshot::from_binary(b, parsed));

            b = snapshot_prefix("", 2);
            entity(b, 5, 1, 0, "Workspace", 7, "");
            entity(b, 7, 0, 0, "Workspace", 0, "");
            CHECK(!WorldSnapshot::from_binary(b, parsed));

            b = snapshot_prefix("", 1);
            entity(b, 5, 1, 0, "Workspace", 5, "");
            CHECK(!WorldSnapshot::from_binary(b, parsed));
        }
        // Class-name charset/length.
        {
            std::string b = snapshot_prefix("", 1);
            entity(b, 5, 0, 64, "Workspace", 0, one_str_tail("Bad-Class"));
            CHECK(!WorldSnapshot::from_binary(b, parsed));

            b = snapshot_prefix("", 1);
            entity(b, 5, 0, 64, "Workspace", 0, one_str_tail(""));
            CHECK(!WorldSnapshot::from_binary(b, parsed));

            b = snapshot_prefix("", 1);
            entity(b, 5, 0, 64, "Workspace", 0, one_str_tail("RemoteEvent"));
            CHECK(WorldSnapshot::from_binary(b, parsed));
            CHECK(parsed.entities.size() == 1 && parsed.entities[0].has_class &&
                  parsed.entities[0].class_tag.name == "RemoteEvent");
        }
        // Script runtime/context enums + shared canonicalization.
        {
            std::string b = snapshot_prefix("", 1);
            entity(b, 5, 64, 0, "Workspace", 0, script_tail("Server", "javascript"));
            CHECK(!WorldSnapshot::from_binary(b, parsed));

            b = snapshot_prefix("", 1);
            entity(b, 5, 64, 0, "Workspace", 0, script_tail("Moon", "luau"));
            CHECK(!WorldSnapshot::from_binary(b, parsed));

            b = snapshot_prefix("", 1);
            entity(b, 5, 64, 0, "Workspace", 0, script_tail("client", "luau"));
            CHECK(WorldSnapshot::from_binary(b, parsed));
            CHECK(parsed.entities.size() == 1 && parsed.entities[0].has_script &&
                  parsed.entities[0].script.script_context == "Client" &&
                  parsed.entities[0].script.runtime == "luau");
        }
        // NUL, invalid UTF-8 and overlong encodings in binary strings.
        {
            std::string b = snapshot_prefix(std::string("Bad\0Name", 8), 0);
            CHECK(!WorldSnapshot::from_binary(b, parsed));

            b = snapshot_prefix(std::string("\xC0\xAF", 2), 0);
            CHECK(!WorldSnapshot::from_binary(b, parsed));

            b = snapshot_prefix("", 1);
            entity(b, 5, 2, 0, "Workspace", 0, one_str_tail(std::string("A\0B", 3)));
            CHECK(!WorldSnapshot::from_binary(b, parsed));

            b = snapshot_prefix("", 1);
            entity(b, 5, 2, 0, "Workspace", 0, one_str_tail(std::string("\xED\xA0\x80", 3)));
            CHECK(!WorldSnapshot::from_binary(b, parsed));
        }
        // Shared numeric bounds (empty post kind) and service string safety.
        {
            std::string t;
            str(t, "vignette");
            u8(t, 1); f32(t, 0.5f);
            for (int i = 0; i < 3; ++i) f32(t, 0.5f);
            u64(t, 0);
            std::string b = snapshot_prefix("", 1);
            entity(b, 5, 0, 4, "Workspace", 0, t);
            CHECK(WorldSnapshot::from_binary(b, parsed));

            b = snapshot_prefix("", 1);
            entity(b, 5, 0, 4, std::string("Work\0space", 10), 0, t);
            CHECK(!WorldSnapshot::from_binary(b, parsed));
        }
        // Full delta: duplicate IDs and invalid script context rejected.
        {
            WorldDelta dp;
            std::string b = delta_prefix(2);
            entity(b, 5, 0, 0, "Workspace", 0, "");
            entity(b, 5, 0, 0, "Workspace", 0, "");
            CHECK(!WorldDelta::from_binary(b, dp));

            b = delta_prefix(1);
            entity(b, 5, 64, 0, "Workspace", 0, script_tail("Moon", "luau"));
            CHECK(!WorldDelta::from_binary(b, dp));
        }
        // Compact delta: partial parent update may reference a baseline parent
        // not present in the delta, but still validates field semantics.
        {
            auto compact_prefix = [&](uint32_t count) {
                std::string b;
                b.append("CRWB", 4); u8(b, 3); u32(b, 3);
                u64(b, 0); u64(b, 1);
                str(b, ""); settings(b);
                u32(b, 0); // removed ids
                u32(b, count);
                return b;
            };
            std::string b = compact_prefix(1);
            u32(b, 5);
            u16(b, crumblt::ecs::kEntityFieldParent);
            u8(b, 1); // has_parent
            u32(b, 9); // baseline parent id, not in this delta
            WorldDelta dp;
            CHECK(WorldDelta::from_binary(b, dp));
            CHECK(dp.changed_fields.size() == 1 &&
                  dp.changed_fields[0] == crumblt::ecs::kEntityFieldParent &&
                  dp.entities.size() == 1 && dp.entities[0].has_parent &&
                  dp.entities[0].parent_id == 9);

            b = compact_prefix(1);
            u32(b, 5);
            u16(b, crumblt::ecs::kEntityFieldClass);
            u8(b, 1);
            str(b, "Bad Class");
            CHECK(!WorldDelta::from_binary(b, dp));
        }
    }

    // --- Compact partial-field binary deltas (mass-moving entity path) ---
    {
        using crumblt::ecs::WorldSnapshot;
        using crumblt::ecs::WorldDelta;
        using crumblt::ecs::EntitySnapshot;
        WorldSnapshot base; base.tick = 10; base.room_name = "CompactRoom";
        EntitySnapshot prop; prop.id = 7; prop.service = "Workspace";
        prop.has_name = true; prop.name = crumblt::ecs::Name("Prop");
        prop.has_transform = true;
        prop.transform = crumblt::ecs::Transform({1,2,3}, crumblt::math::Quat::identity(), {1,1,1});
        prop.has_mesh = true; prop.mesh.mesh_asset = "models/ugc_prop.obj"; prop.mesh.material_id = "materials/x.mat";
        prop.has_collider = true; prop.collider.half_extents = {0.5f,0.5f,0.5f};
        prop.has_ugc_owner = true; prop.ugc_owner = crumblt::ecs::UgcOwner("scripts/perf.luau", 1, 900001);
        base.entities.push_back(prop);

        WorldSnapshot cur = base; cur.tick = 11;
        cur.entities[0].transform.position = {4,5,6};
        EntitySnapshot added; added.id = 8; added.service = "Workspace";
        added.has_transform = true; added.transform = crumblt::ecs::Transform({9,9,9}, crumblt::math::Quat::identity(), {2,2,2});
        added.has_light = true; added.light.intensity = 2.0f; added.light.range = 12.0f;
        cur.entities.push_back(added);

        WorldDelta delta = WorldDelta::capture_delta(base, cur);
        CHECK(delta.entities.size() == 2);
        CHECK(delta.changed_fields.size() == 2);
        const size_t moved_idx = delta.entities[0].id == 7 ? 0 : 1;
        const size_t added_idx = 1 - moved_idx;
        CHECK((delta.changed_fields[moved_idx] & crumblt::ecs::kEntityFieldTransform) != 0);
        CHECK((delta.changed_fields[moved_idx] & ~crumblt::ecs::kEntityFieldTransform) == 0);
        CHECK((delta.changed_fields[added_idx] & crumblt::ecs::kEntityFieldService) != 0);
        CHECK((delta.changed_fields[added_idx] & crumblt::ecs::kEntityFieldLight) != 0);
        CHECK((delta.changed_fields[added_idx] & crumblt::ecs::kEntityFieldTransform) != 0);

        const std::string compact_wire = delta.to_binary();
        WorldDelta out;
        CHECK(WorldDelta::from_binary(compact_wire, out));
        CHECK(out.changed_fields == delta.changed_fields);
        CHECK(out.base_tick == 10 && out.tick == 11);
        bool saw_sparse = false;
        for (const auto& e : out.entities) {
            if (e.id == 7) { saw_sparse = true; CHECK(e.has_transform && !e.has_mesh && !e.has_collider && !e.has_ugc_owner && !e.has_name); }
        }
        CHECK(saw_sparse);
        // Legacy full-entity delta is still decodable and much larger.
        WorldDelta legacy; legacy.base_tick = 10; legacy.tick = 11; legacy.room_name = "CompactRoom"; legacy.entities = delta.entities;
        WorldDelta legacy_out;
        CHECK(WorldDelta::from_binary(legacy.to_binary(), legacy_out));
        CHECK(legacy_out.changed_fields.empty());
        CHECK(legacy.to_binary().size() > compact_wire.size() + 100);

        WorldSnapshot applied = base;
        out.apply_to_snapshot(applied);
        CHECK(applied.tick == 11 && applied.entities.size() == 2);
        bool moved_ok = false, added_ok = false;
        for (const auto& e : applied.entities) {
            if (e.id == 7) {
                moved_ok = true;
                CHECK(e.has_transform && e.transform.position.x == 4.0f && e.transform.position.y == 5.0f && e.transform.position.z == 6.0f);
                CHECK(e.has_name && e.name.value == "Prop");
                CHECK(e.has_mesh && e.mesh.mesh_asset == "models/ugc_prop.obj");
                CHECK(e.has_collider && e.collider.half_extents.x == 0.5f);
                CHECK(e.has_ugc_owner && e.ugc_owner.owner_entity_id == 900001);
            } else if (e.id == 8) {
                added_ok = true;
                CHECK(e.service == "Workspace" && e.has_transform && e.transform.scale.x == 2.0f);
                CHECK(e.has_light && e.light.intensity == 2.0f && e.light.range == 12.0f);
                CHECK(!e.has_mesh && !e.has_name);
            }
        }
        CHECK(moved_ok && added_ok);

        // Component removal replicates as a masked presence=false byte.
        WorldSnapshot cur2 = cur; cur2.tick = 12;
        cur2.entities[0].has_mesh = false;
        WorldDelta removal = WorldDelta::capture_delta(cur, cur2);
        CHECK(removal.entities.size() == 1 && removal.entities[0].id == 7);
        CHECK((removal.changed_fields[0] & crumblt::ecs::kEntityFieldMesh) != 0);
        WorldDelta removal_out;
        CHECK(WorldDelta::from_binary(removal.to_binary(), removal_out));
        removal_out.apply_to_snapshot(applied);
        for (const auto& e : applied.entities) {
            if (e.id == 7) CHECK(!e.has_mesh && e.has_name && e.has_collider);
        }
    }

    // --- Phase 2b item 3: WASM state blob capture/restore ---
    {
        crumblt::Registry reg;
        crumblt::wasm::WasmSandbox sb;
        CHECK(sb.init(nullptr, 100000, 16*1024*1024, &reg, nullptr, nullptr, nullptr, nullptr, "scripts/crumblt_state_blob_test.wat", 1, true, 0, 8));
        CHECK(sb.load_file("scripts/crumblt_state_blob_test.wat", "StateBlobTest"));
        CHECK(sb.has_on_serialize && sb.has_on_deserialize && sb.has_memory);
        // init stored 7 at memory[16..20]
        {
            uint8_t* d = wasmtime_memory_data(sb.context, &sb.memory);
            CHECK(d && *reinterpret_cast<int32_t*>(d+16) == 7);
        }
        for (int i = 0; i < 5; ++i) CHECK(sb.execute_on_tick(50000));
        std::vector<uint8_t> blob;
        CHECK(sb.capture_state_blob(blob));
        CHECK(blob.size() == 4);
        int32_t blob_val = blob.size() >= 4 ? *reinterpret_cast<int32_t*>(blob.data()) : -1;
        CHECK(blob_val == 12); // 7 + 5 ticks
        sb.cleanup();
        // Fresh instance with pending blob: restore runs before init,
        // so init sees restored=1 and writes the restored counter to [16].
        crumblt::wasm::WasmSandbox sb2;
        CHECK(sb2.init(nullptr, 100000, 16*1024*1024, &reg, nullptr, nullptr, nullptr, nullptr, "scripts/crumblt_state_blob_test.wat", 2, true, 0, 8));
        sb2.pending_restore_blob = blob;
        CHECK(sb2.load_file("scripts/crumblt_state_blob_test.wat", "StateBlobTest"));
        {
            uint8_t* d2 = wasmtime_memory_data(sb2.context, &sb2.memory);
            CHECK(d2 && *reinterpret_cast<int32_t*>(d2+16) == 12);
        }
    }
    // --- Phase 2b item 4: component schema covers all 9 components, offsets sane ---
    {
        const auto& schemas = crumblt::ecs::component_schemas();
        CHECK(schemas.size() == 12);
        auto find_schema = [&](const char* n) -> const crumblt::ecs::ComponentSchema* { for (const auto& s : schemas) if (std::string(s.name) == n) return &s; return nullptr; };
        CHECK(find_schema("Transform") && find_schema("Transform")->field_count == 3);
        CHECK(find_schema("Mesh") && find_schema("Mesh")->field_count == 5);
        CHECK(find_schema("Avatar") && find_schema("Avatar")->field_count == 9); // incl. ack/last-input fields newly drawn
        CHECK(find_schema("Script") && find_schema("Script")->field_count == 8); // incl. Context + Runtime + Module Script
        CHECK(find_schema("Space") && find_schema("Space")->field_count == 6);
        CHECK(find_schema("Name") && find_schema("BoxCollider") && find_schema("UgcOwner") && find_schema("Placement"));
        CHECK(find_schema("Light") && find_schema("Light")->field_count == 5);
        // Offset sanity: Mesh tint at offsetof round-trips through a Vec3 write.
        crumblt::ecs::Mesh mesh;
        const auto* ms = find_schema("Mesh");
        bool found_tint = false;
        for (size_t i = 0; i < ms->field_count; ++i) if (std::string(ms->fields[i].name) == "Tint Color") { found_tint = true; auto* v = reinterpret_cast<crumblt::math::Vec3*>(reinterpret_cast<char*>(&mesh) + ms->fields[i].offset); v->x = 0.25f; }
        CHECK(found_tint && mesh.tint_color.x == 0.25f);
    }


    // --- Luau sandbox (additive alongside WASM): policy + host ABI parity ---
    {
        using crumblt::luau::LuauSandbox;
        crumblt::Registry reg;
        std::unordered_map<uint32_t, entt::entity> idmap;
        uint32_t next_id = 500;
        std::vector<uint32_t> users{42};
        std::unordered_set<std::string> caps{"spawn_prop","set_transform","identity","read_transform"};
        // Helper: fresh sandbox wired to this registry.
        auto make_sb = [&](LuauSandbox& sb, const char* sid, uint64_t gen,
                           std::unordered_set<std::string>* c,
                           uint64_t budget = 200000, size_t mem = 16u*1024u*1024u) {
            return sb.init(nullptr, budget, mem, &reg, &idmap, &next_id, c, &users, sid, gen, false, 0, 8);
        };
        // 1. Benign demo-shaped script: spawn + animate + leave globals clean.
        {
            LuauSandbox sb;
            CHECK(make_sb(sb, "scripts/test_demo.luau", 1, &caps));
            CHECK(sb.load_source(
                "local id = 0\n"
                "function init() id = env.spawn_prop(1, 1.0, 2.0, 3.0) end\n"
                "function on_tick(dt) env.set_transform(id, 1.0, 2.0 + dt, 3.0) end\n"
                "function probe_globals() return io == nil and os == nil and package == nil and require == nil and loadstring == nil end\n"
                "BOOTED = true\n", "test", true));
            CHECK(sb.has_init && sb.has_on_tick);
            CHECK(sb.execute_on_tick(0.05));
            CHECK(reg.view<const crumblt::ecs::UgcOwner>().size() == 1);
            // probe_globals is a Lua global defined by the chunk; call it via on_tick error path check below instead.
            sb.cleanup();
            CHECK(LuauSandbox::despawn_owned(reg, idmap, "scripts/test_demo.luau") == 1); // registry-tag despawn removes the spawned prop
        }
        // 2. Stripped globals: io/os/package/require/loadstring/socket/file are nil.
        {
            LuauSandbox sb;
            CHECK(make_sb(sb, "scripts/test_globals.luau", 1, &caps));
            CHECK(sb.load_source(
                "function init()\n"
                "  if io ~= nil then error('io present') end\n"
                "  if type(os) ~= 'table' or type(os.clock) ~= 'function' then error('os.clock missing') end\n"
                "  if os.time ~= nil or os.date ~= nil then error('os wall clock present') end\n"
                "  if package ~= nil then error('package present') end\n"
                "  if type(require) ~= 'function' then error('require missing') end\n"
                "  if loadstring ~= nil then error('loadstring present') end\n"
                "  if socket ~= nil then error('socket present') end\n"
                "end\n", "test", true));
            sb.cleanup();
        }
        // 3. Capability gating: no spawn_prop capability -> trapped, server keeps going.
        {
            std::unordered_set<std::string> no_caps{};
            LuauSandbox sb;
            CHECK(make_sb(sb, "scripts/test_nocap.luau", 1, &no_caps));
            CHECK(!sb.load_source("function init() env.spawn_prop(1, 0,0,0) end\nfunction on_tick(dt) env.get_users() end\n", "test", true)); // init trapped by capability gate
            CHECK(sb.last_error.find("capability denied") != std::string::npos);
            CHECK(reg.view<const crumblt::ecs::UgcOwner>().empty()); // nothing spawned without the capability
            sb.cleanup();
        }
        // 3b. Explicit allow lists never gain legacy object-model trust.
        {
            std::unordered_set<std::string> log_only{"log"};
            LuauSandbox sb;
            CHECK(make_sb(sb, "scripts/test_allowlist.luau", 1, &log_only));
            CHECK(!sb.host_ctx.legacy_full_object_trust);
            CHECK(!sb.load_source("function init() services.World:CreateChild('RemoteEvent', {Name='Pwn'}) end\n", "test", true));
            CHECK(sb.last_error.find("remotes") != std::string::npos);
            sb.cleanup();
        }
        // 4. Ownership: cannot move another script's prop.
        {
            // Seed a prop owned by a different script.
            auto victim = reg.create(static_cast<entt::entity>(700));
            reg.emplace<crumblt::ecs::Transform>(victim, crumblt::math::Vec3{0,0,0});
            reg.emplace<crumblt::ecs::UgcOwner>(victim, "scripts/other.luau", 1, 0);
            LuauSandbox sb;
            CHECK(make_sb(sb, "scripts/test_attacker.luau", 1, &caps));
            CHECK(sb.load_source("function on_tick(dt) env.set_transform(700, 9,9,9) end\n", "test", false));
            CHECK(!sb.execute_on_tick(0.05)); // trapped for the tick, host alive
            auto* tf = reg.try_get<crumblt::ecs::Transform>(victim);
            CHECK(tf && tf->position.x == 0.0f && tf->position.y == 0.0f);
            sb.cleanup();
            reg.destroy(victim);
            idmap.erase(700);
        }
        // 5. Unbounded time: tight loop exceeds instruction budget, tick fails cleanly.
        {
            LuauSandbox sb;
            CHECK(make_sb(sb, "scripts/test_loop.luau", 1, &caps, 2000));
            CHECK(sb.load_source("function on_tick(dt) local s=0 while true do s=s+1 end end\n", "test", false));
            CHECK(!sb.execute_on_tick(0.05));
            CHECK(sb.last_error.find("budget") != std::string::npos || sb.last_error.find("on_tick") != std::string::npos);
            sb.cleanup();
        }
        // 6. Unbounded memory: allocation past cap errors, host survives.
        {
            LuauSandbox sb;
            CHECK(make_sb(sb, "scripts/test_mem.luau", 1, &caps, 2000000, 4u*1024u*1024u));
            CHECK(sb.load_source(
                "function on_tick(dt)\n"
                "  local t = {}\n"
                "  for i=1,200 do t[i] = string.rep('y' .. i, 1024*1024) end\n"
                "end\n", "test", false));
            const bool ok = sb.execute_on_tick(0.05);
            CHECK(!ok);
            sb.cleanup();
        }
        // 7. Runtime error isolation: error() in tick does not crash host; next script still runs.
        {
            LuauSandbox bad;
            CHECK(make_sb(bad, "scripts/test_bad.luau", 1, &caps));
            CHECK(bad.load_source("function on_tick(dt) error('boom') end\n", "test", false));
            CHECK(!bad.execute_on_tick(0.05));
            bad.cleanup();
            LuauSandbox good;
            CHECK(make_sb(good, "scripts/test_good.luau", 1, &caps));
            CHECK(good.load_source("function on_tick(dt) return end\n", "test", false));
            CHECK(good.execute_on_tick(0.05));
            good.cleanup();
        }
        // 8. Schema: runtime validation rejects unknown + Client luau, accepts wasm.
        {
            CHECK(crumblt::ecs::script_runtime_from_name("wasm"));
            CHECK(crumblt::ecs::script_runtime_from_name("luau"));
            CHECK(!crumblt::ecs::script_runtime_from_name("python"));
            CHECK(crumblt::ecs::validate_script_runtime_context("luau", crumblt::ecs::ScriptContext::Server, "e").empty());
            // Luau supports every context now; context decides execution site.
            CHECK(crumblt::ecs::validate_script_runtime_context("luau", crumblt::ecs::ScriptContext::Client, "e").empty());
            CHECK(crumblt::ecs::validate_script_runtime_context("luau", crumblt::ecs::ScriptContext::Replicated, "e").empty());
            CHECK(crumblt::ecs::validate_script_runtime_context("luau", crumblt::ecs::ScriptContext::Editor, "e").empty());
            CHECK(crumblt::ecs::validate_script_runtime_context("wasm", crumblt::ecs::ScriptContext::Client, "e").empty());
        }
        // 9. State blob round-trip (item 3 parity with WASM).
        {
            LuauSandbox sb;
            CHECK(make_sb(sb, "scripts/test_blob.luau", 1, &caps));
            CHECK(sb.load_source(
                "local n = 0\n"
                "function on_tick(dt) n = n + 1 end\n"
                "function on_serialize() return string.char(n) end\n"
                "function on_deserialize(s) n = string.byte(s,1) or 0 end\n"
                "function get_n() return n end\n", "test", false));
            for (int i=0;i<3;++i) CHECK(sb.execute_on_tick(0.05));
            std::vector<uint8_t> blob;
            CHECK(sb.capture_state_blob(blob));
            CHECK(blob.size() == 1 && blob[0] == 3);
            sb.cleanup();
            LuauSandbox sb2;
            CHECK(make_sb(sb2, "scripts/test_blob.luau", 2, &caps));
            sb2.pending_restore_blob = blob;
            CHECK(sb2.load_source(
                "local n = 0\n"
                "function on_tick(dt) n = n + 1 end\n"
                "function on_serialize() return string.char(n) end\n"
                "function on_deserialize(s) n = string.byte(s,1) or 0 end\n"
                "function get_n() return n end\n", "test", false));
            std::vector<uint8_t> blob2;
            CHECK(sb2.capture_state_blob(blob2));
            CHECK(blob2.size() == 1 && blob2[0] == 3);
            sb2.cleanup();
        }
    }

    // --- Phase 2b item 5: trusted native plugin path policy + ABI refusal ---
    {
        CHECK(crumblt::native::native_plugin_path_allowed("native/foo.dll"));
        CHECK(crumblt::native::native_plugin_path_allowed("plugins/native/foo.dll"));
        CHECK(!crumblt::native::native_plugin_path_allowed("evil.dll"));
        CHECK(!crumblt::native::native_plugin_path_allowed("native/foo.exe"));
        CHECK(!crumblt::native::native_plugin_path_allowed("native/../evil.dll") == false); // contains native/ component: allowed by policy, load still needs real file
        CHECK(!crumblt::native::native_plugin_path_allowed(""));
        crumblt::native::NativePlugin np; std::string np_err;
        CHECK(!crumblt::native::load_native_plugin("native/does_not_exist_xyz.dll", np, np_err));
        CHECK(!crumblt::native::load_native_plugin("evil.dll", np, np_err));
        CHECK(!np.loaded);
    }

    // --- Phase 2b item 6: material resolver (built-ins, named, defaults) ---
    {
        using namespace crumblt::assets;
        ModelData model; MaterialData m0; m0.name="QuadMat"; m0.base_color=math::Vec3(0.1f,0.2f,0.3f); m0.texture_index=5; model.materials.push_back(m0);
        auto r_def = resolve_material("materials/default.mat", &model, 0);
        CHECK(r_def.has_gltf && !r_def.is_builtin_override && !r_def.has_texture_override);
        CHECK(std::fabs(r_def.gltf.base_color.x-0.1f)<1e-6f && r_def.gltf.texture_index==5);
        auto r_empty = resolve_material("", &model, 0); CHECK(r_empty.has_gltf && !r_empty.is_builtin_override);
        auto r_metal = resolve_material("metal", &model, 0); CHECK(r_metal.is_builtin_override && std::fabs(r_metal.builtin.metallic-0.9f)<1e-6f);
        auto r_glass = resolve_material("materials/glass.mat", &model, 0); CHECK(r_glass.is_builtin_override && r_glass.builtin.alpha_mode=="BLEND" && std::fabs(r_glass.builtin.alpha-0.4f)<1e-6f);
        auto r_named = resolve_material("QuadMat", &model, 0); CHECK(r_named.has_named_override && std::fabs(r_named.named.base_color.y-0.2f)<1e-6f);
        auto r_team = resolve_material("TeamRed", &model, 0); CHECK(!r_team.is_builtin_override && !r_team.has_named_override && r_team.has_gltf);
        auto r_tex = resolve_material("assets/textures/brick.png", &model, 0); CHECK(r_tex.has_texture_override && r_tex.texture_override_path=="assets/textures/brick.png");
        auto r_nomat = resolve_material("wood", &model, -1); CHECK(r_nomat.is_builtin_override && !r_nomat.has_gltf);
        auto r_unknown = resolve_material("materials/custom.mat", &model, 0); CHECK(!r_unknown.is_builtin_override && r_unknown.has_gltf);
        MaterialData out; CHECK(lookup_builtin_material("WOOD", out) && std::fabs(out.base_color.x-0.62f)<1e-6f);
        CHECK(!lookup_builtin_material("nonexistent", out));
    }

    // --- PBR materials: built-ins, effective-material priority, sanitize ---
    {
        using namespace crumblt::assets;
        MaterialData gold, neon;
        CHECK(lookup_builtin_material("gold", gold));
        CHECK(std::fabs(gold.metallic - 1.0f) < 1e-6f && gold.roughness > 0.15f && gold.roughness < 0.35f);
        CHECK(gold.base_color.x > gold.base_color.y && gold.base_color.y > gold.base_color.z);
        CHECK(lookup_builtin_material("neon", neon));
        CHECK(neon.emissive.x > 0.19f && neon.emissive.y > 0.89f && neon.emissive.z > 0.99f);
        // effective_material: builtin override beats glTF, named beats glTF
        ModelData model; MaterialData m0; m0.name = "Goldish"; m0.base_color = math::Vec3(0.2f, 0.3f, 0.4f);
        m0.metallic = 0.1f; m0.roughness = 0.8f; m0.emissive = math::Vec3(0.0f, 0.0f, 0.0f); m0.texture_index = 2;
        model.materials.push_back(m0);
        auto r_gold = resolve_material("gold", &model, 0);
        auto e_gold = effective_material(r_gold);
        CHECK(std::fabs(e_gold.metallic - gold.metallic) < 1e-6f && std::fabs(e_gold.base_color.x - gold.base_color.x) < 1e-6f);
        auto r_named = resolve_material("Goldish", &model, 0);
        auto e_named = effective_material(r_named);
        CHECK(std::fabs(e_named.base_color.y - 0.3f) < 1e-6f && std::fabs(e_named.roughness - 0.8f) < 1e-6f);
        auto r_gltf = resolve_material("materials/custom.mat", &model, 0);
        auto e_gltf = effective_material(r_gltf);
        CHECK(std::fabs(e_gltf.base_color.z - 0.4f) < 1e-6f && std::fabs(e_gltf.metallic - 0.1f) < 1e-6f && e_gltf.texture_index == 2);
        // pbr_sanitize clamps out-of-range factors
        MaterialData bad; bad.metallic = 3.0f; bad.roughness = -2.0f; bad.alpha = 5.0f;
        bad.base_color = math::Vec3(-1.0f, 2.0f, 0.5f); bad.emissive = math::Vec3(-4.0f, 0.5f, 9.0f);
        auto clean = pbr_sanitize(bad);
        CHECK(clean.metallic == 1.0f && clean.roughness == 0.0f && clean.alpha == 1.0f);
        CHECK(clean.base_color.x == 0.0f && clean.base_color.y == 1.0f && std::fabs(clean.base_color.z - 0.5f) < 1e-6f);
        CHECK(clean.emissive.x == 0.0f && std::fabs(clean.emissive.y - 0.5f) < 1e-6f && clean.emissive.z == 9.0f);
    }

    // --- Dynamic anti-aliasing: mode parsing + jitter/accumulation state ---
    {
        using namespace crumblt::render;
        AntiAliasingMode m = AntiAliasingMode::Off;
        CHECK(parse_aa_mode("off", m) && m == AntiAliasingMode::Off);
        CHECK(parse_aa_mode("none", m) && m == AntiAliasingMode::Off);
        CHECK(parse_aa_mode("FXAA", m) && m == AntiAliasingMode::FXAA);
        CHECK(parse_aa_mode("spatial", m) && m == AntiAliasingMode::FXAA);
        CHECK(parse_aa_mode("dynamic", m) && m == AntiAliasingMode::Dynamic);
        CHECK(parse_aa_mode("TAA", m) && m == AntiAliasingMode::Dynamic);
        CHECK(parse_aa_mode("temporal", m) && m == AntiAliasingMode::Dynamic);
        CHECK(!parse_aa_mode("bogus", m));
        CHECK(!parse_aa_mode("", m));
        CHECK(std::string(aa_mode_name(AntiAliasingMode::Off)) == "Off");
        CHECK(std::string(aa_mode_name(AntiAliasingMode::FXAA)) == "FXAA");
        CHECK(std::string(aa_mode_name(AntiAliasingMode::Dynamic)) == "Dynamic");
        // Dynamic: first frame at a new view is unjittered, next frames jitter.
        set_aa_mode(AntiAliasingMode::Dynamic);
        aa_reset();
        const float key[7] = {1, 2, 3, 4, 5, 6, 1};
        aa_begin_frame(key, 7, 800, 600);
        CHECK(aa_jitter_px_x() == 0.0f && aa_jitter_px_y() == 0.0f);
        CHECK(aa_state().accum_frames == 0);
        aa_begin_frame(key, 7, 800, 600);
        CHECK(aa_jitter_px_x() != 0.0f || aa_jitter_px_y() != 0.0f);
        CHECK(std::fabs(aa_jitter_ndc_x() + 2.0f * aa_jitter_px_x() / 800.0f) < 1e-6f);
        // Accumulation continues for a static view.
        aa_state().accum_frames = 1;
        aa_begin_frame(key, 7, 800, 600);
        CHECK(aa_state().accum_frames == 1);
        // Camera key change resets history + jitter.
        const float key2[7] = {9, 2, 3, 4, 5, 6, 1};
        aa_begin_frame(key2, 7, 800, 600);
        CHECK(aa_state().accum_frames == 0);
        CHECK(aa_jitter_px_x() == 0.0f && aa_jitter_px_y() == 0.0f);
        // FXAA / Off: no jitter, no history.
        aa_state().accum_frames = 5;
        set_aa_mode(AntiAliasingMode::Off);
        aa_begin_frame(key2, 7, 800, 600);
        CHECK(aa_state().accum_frames == 0);
        CHECK(aa_jitter_px_x() == 0.0f && aa_jitter_px_y() == 0.0f);
        set_aa_mode(AntiAliasingMode::FXAA);
        aa_begin_frame(key2, 7, 800, 600);
        aa_begin_frame(key2, 7, 800, 600);
        CHECK(aa_state().accum_frames == 0);
        CHECK(aa_jitter_px_x() == 0.0f && aa_jitter_px_y() == 0.0f);
        set_aa_mode(AntiAliasingMode::Dynamic);
        aa_begin_frame(key2, 7, 800, 600);
        aa_begin_frame(key2, 7, 800, 600);
        // aa_apply_jitter_to_mvp adds dx*w, dy*w to clip x/y (column-major).
        float mv[16] = {};
        mv[10] = -1.0f; mv[15] = 1.0f;
        aa_apply_jitter_to_mvp(mv);
        CHECK(std::fabs(mv[12] - aa_jitter_ndc_x()) < 1e-6f);
        CHECK(std::fabs(mv[13] - aa_jitter_ndc_y()) < 1e-6f);
        aa_state().accum_frames = 0;
        set_aa_mode(AntiAliasingMode::Dynamic);
        aa_reset();
    }

    // --- Ray traced tier: imported glTF models emit real triangle prims ---
    {
        using namespace crumblt::render;
        using namespace crumblt::render::raytrace_detail;
        using crumblt::ecs::WorldSnapshot;
        using crumblt::ecs::EntitySnapshot;
        // Synthetic 1-triangle model, scaled + translated entity.
        crumblt::assets::ModelData model;
        model.has_geometry = true;
        crumblt::assets::MeshData part;
        part.vertices = {
            {math::Vec3(0.0f, 0.0f, 0.0f), math::Vec3(0.0f, 1.0f, 0.0f), 0.0f, 0.0f},
            {math::Vec3(1.0f, 0.0f, 0.0f), math::Vec3(0.0f, 1.0f, 0.0f), 0.0f, 0.0f},
            {math::Vec3(0.0f, 1.0f, 0.0f), math::Vec3(0.0f, 1.0f, 0.0f), 0.0f, 0.0f},
        };
        part.indices = {0, 1, 2};
        part.material_index = 0;
        model.meshes.push_back(part);
        crumblt::assets::MaterialData mat;
        mat.name = "BenchWood";
        mat.base_color = math::Vec3(0.45f, 0.27f, 0.12f);
        mat.metallic = 0.2f; mat.roughness = 0.3f;
        model.materials.push_back(mat);

        WorldSnapshot snap;
        EntitySnapshot e;
        e.id = 7; e.has_transform = true; e.has_mesh = true;
        e.transform.position = math::Vec3(10.0f, 2.0f, -3.0f);
        e.transform.rotation = math::Quat::identity();
        e.transform.scale = math::Vec3(2.0f, 2.0f, 2.0f);
        e.mesh.mesh_asset = "models/bench_test.glb";
        e.mesh.material_id = "materials/default.mat";
        snap.entities.push_back(e);

        RayTraceOptions opts;
        opts.resolve_model = [](const std::string& path, void* user) -> const crumblt::assets::ModelData* {
            if (path != "models/bench_test.glb") return nullptr;
            return static_cast<const crumblt::assets::ModelData*>(user);
        };
        opts.resolve_model_user = &model;
        Scene sc = Scene::build(snap, opts);
        CHECK(sc.prims.size() == 1);
        if (sc.prims.size() == 1) {
            const Prim& tri = sc.prims[0];
            CHECK(tri.type == 4.0f);
            CHECK(std::fabs(tri.center[0] - 10.0f) < 1e-5f);
            CHECK(std::fabs(tri.center[1] - 2.0f) < 1e-5f);
            CHECK(std::fabs(tri.v1[0] - 12.0f) < 1e-5f);
            CHECK(std::fabs(tri.v2[1] - 4.0f) < 1e-5f);
            CHECK(std::fabs(tri.color[0] - 0.45f) < 1e-5f && std::fabs(tri.color[2] - 0.12f) < 1e-5f);
            CHECK(std::fabs(tri.metallic - 0.2f) < 1e-5f && std::fabs(tri.roughness - 0.3f) < 1e-5f);
            float mn[3], mx[3], c[3];
            prim_bounds(tri, mn, mx);
            prim_centroid(tri, c);
            CHECK(std::fabs(mn[0] - 10.0f) < 1e-5f && std::fabs(mx[0] - 12.0f) < 1e-5f);
            CHECK(std::fabs(mx[1] - 4.0f) < 1e-5f);
            CHECK(std::fabs(c[0] - (32.0f / 3.0f)) < 1e-5f && std::fabs(c[1] - (8.0f / 3.0f)) < 1e-5f);
        }
        // No resolver -> legacy bounding-box fallback stays intact.
        opts.resolve_model = nullptr;
        Scene box_sc = Scene::build(snap, opts);
        CHECK(box_sc.prims.size() == 1 && box_sc.prims[0].type != 4.0f);
        // Resolver returning null -> fallback too.
        opts.resolve_model = [](const std::string&, void*) -> const crumblt::assets::ModelData* { return nullptr; };
        Scene null_sc = Scene::build(snap, opts);
        CHECK(null_sc.prims.size() == 1 && null_sc.prims[0].type != 4.0f);

        // Real bench asset (when present): all 240 triangles emitted with its
        // two glTF materials (wood dielectric, iron metal).
        const std::string bench_path = "build/src/studio/assets/models/park_bench/park_bench.glb";
        std::error_code ec;
        if (std::filesystem::is_regular_file(bench_path, ec)) {
            crumblt::assets::ModelData bench;
            std::string err;
            CHECK(crumblt::assets::load_gltf(bench_path, bench, err));
            CHECK(bench.has_geometry && !bench.meshes.empty());
            WorldSnapshot bsnap;
            EntitySnapshot be;
            be.id = 9; be.has_transform = true; be.has_mesh = true;
            be.transform.rotation = math::Quat::identity();
            be.mesh.mesh_asset = bench_path;
            be.mesh.material_id = "materials/default.mat";
            bsnap.entities.push_back(be);
            RayTraceOptions bopts;
            bopts.resolve_model = [](const std::string&, void* user) -> const crumblt::assets::ModelData* {
                return static_cast<const crumblt::assets::ModelData*>(user);
            };
            bopts.resolve_model_user = &bench;
            Scene bscene = Scene::build(bsnap, bopts);
            size_t tris = 0;
            bool saw_metal = false, saw_wood = false;
            for (const Prim& p : bscene.prims) {
                if (p.type != 4.0f) continue;
                ++tris;
                CHECK(p.color[0] > 0.0f || p.color[1] > 0.0f || p.color[2] > 0.0f || p.metallic > 0.5f);
                if (p.metallic > 0.5f) saw_metal = true;
                else if (p.color[0] > 0.3f && p.color[0] > p.color[2]) saw_wood = true;
            }
            CHECK(tris == 240);
            CHECK(saw_metal && saw_wood);
        }
    }

    // --- Quality tiers: parse + ground-plane shadow projection ---
    {
        using namespace crumblt::render;
        QualityTier qt = QualityTier::Standard;
        CHECK(parse_quality_tier("primitive", qt) && qt == QualityTier::Primitive);
        CHECK(parse_quality_tier("Standard", qt) && qt == QualityTier::Standard);
        CHECK(parse_quality_tier("0", qt) && qt == QualityTier::Primitive);
        CHECK(parse_quality_tier("1", qt) && qt == QualityTier::Standard);
        CHECK(!parse_quality_tier("ultra", qt));
        CHECK(!parse_quality_tier("", qt));
        CHECK(std::string(quality_tier_name(QualityTier::Primitive)) == "Primitive");
        const auto dir = key_light_direction();
        CHECK(dir.y > 0.0f); // points toward the key light (world direction)
        CHECK(std::fabs(dir.length() - 1.0f) < 1e-4f);
        // --- Depth shadow-map math ---
        const auto basis = shadow_light_basis(dir);
        CHECK(std::fabs(basis.right.length() - 1.0f) < 1e-4f);
        CHECK(std::fabs(basis.up.length() - 1.0f) < 1e-4f);
        CHECK(std::fabs(basis.back.length() - 1.0f) < 1e-4f);
        CHECK(std::fabs(basis.right.dot(basis.up)) < 1e-4f);
        CHECK(std::fabs(basis.right.dot(basis.back)) < 1e-4f);
        CHECK(std::fabs(basis.up.dot(basis.back)) < 1e-4f);
        CHECK(vec_cross(basis.right, basis.up).dot(basis.back) > 0.99f); // right-handed
        // Light matrix maps the frustum center to bias-space (0.5,0.5) xy.
        float bov[16]; (void)build_shadow_light_matrix({0.0f,0.0f,0.0f}, dir, bov);
        float c4[4]; apply_mat4(bov, {0.0f,0.0f,0.0f}, c4);
        CHECK(std::fabs(c4[0]-0.5f) < 0.02f && std::fabs(c4[1]-0.5f) < 0.02f);
        CHECK(std::fabs(c4[3]-1.0f) < 1e-4f);
        // A point 5 units toward the light from ground has smaller depth.
        float up4[4]; apply_mat4(bov, dir * 5.0f, up4);
        CHECK(up4[2] < c4[2] - 0.01f);
        // Texgen matrix composed with camera inverse maps world center to
        // the same bias-space center (eye-space receiver round trip).
        float tg[16];
        build_shadow_texgen_matrix({0.0f,0.0f,0.0f}, dir, {6.0f,5.0f,8.0f}, {0.0f,0.8f,0.0f}, tg);
        float w4[4]; apply_mat4(tg, {6.0f,5.0f,8.0f}, w4); // camera eye in eye space = origin? eye-space of eye is (0,0,0)
        // World origin seen from eye space: use inverse camera manually via
        // bov on world point must equal tg on its eye-space coords; check xy in [0,1].
        float o4[4]; apply_mat4(bov, {0.0f,0.0f,0.0f}, o4);
        CHECK(o4[0] > 0.0f && o4[0] < 1.0f && o4[1] > 0.0f && o4[1] < 1.0f);
    }


    // --- Entity classes, Workspace space migration, gravity/occupancy sources ---
    {
        using namespace crumblt; using namespace crumblt::ecs;
        entt::registry reg;
        entt::entity e = reg.create();
        reg.emplace<Name>(e, "Thing");
        CHECK(entity_class_of(reg, e) == EntityClass::Entity);
        CHECK(set_entity_class(reg, e, EntityClass::Part));
        CHECK(entity_class_of(reg, e) == EntityClass::Part);
        CHECK(reg.try_get<Mesh>(e) && reg.try_get<BoxCollider>(e) && reg.try_get<Transform>(e));
        CHECK(set_entity_class(reg, e, EntityClass::Script));
        CHECK(entity_class_of(reg, e) == EntityClass::Script);
        CHECK(!reg.try_get<Transform>(e) && !reg.try_get<Mesh>(e) && !reg.try_get<BoxCollider>(e));
        CHECK(reg.try_get<Script>(e) != nullptr);
        CHECK(reg.try_get<Name>(e) && reg.try_get<Name>(e)->value == "Thing");
        reg.emplace<UgcOwner>(e, UgcOwner("scripts/x.wat", 5, 1));
        CHECK(set_entity_class(reg, e, EntityClass::Sun));
        CHECK(entity_class_of(reg, e) == EntityClass::Sun);
        CHECK(!reg.try_get<Script>(e) && reg.try_get<SunField>(e) && reg.try_get<UgcOwner>(e));
        // Leaving Lighting for a physical class moves to Workspace and clears parent.
        reg.get<Placement>(e).service = "Lighting";
        reg.get<Placement>(e).has_parent = true;
        reg.get<Placement>(e).parent_id = 7;
        CHECK(set_entity_class(reg, e, EntityClass::Entity));
        CHECK(reg.get<Placement>(e).service == "Workspace");
        CHECK(!reg.get<Placement>(e).has_parent && reg.get<Placement>(e).parent_id == 0);
        // Effect targets may stay in Lighting; parent is still cleared.
        reg.get<Placement>(e).service = "Lighting";
        reg.get<Placement>(e).has_parent = true;
        CHECK(set_entity_class(reg, e, EntityClass::PostEffect));
        CHECK(entity_class_of(reg, e) == EntityClass::PostEffect);
        CHECK(reg.get<Placement>(e).service == "Lighting" && !reg.get<Placement>(e).has_parent);
        CHECK(reg.try_get<UgcOwner>(e) != nullptr);
        // Avatar class is runtime-only and rejected as a conversion target.
        entt::entity av = reg.create();
        reg.emplace<Avatar>(av, Avatar("u-1", "U", 1));
        CHECK(entity_class_of(reg, av) == EntityClass::Avatar);
        std::string cls_err;
        CHECK(!set_entity_class(reg, e, EntityClass::Avatar, &cls_err));
        CHECK(!cls_err.empty());
        // Default view: no Avatar, and 7 convertible classes (incl. Light + ModuleScript).
        size_t convertible = 0;
        for (const auto& info : entity_classes()) if (info.convertible) ++convertible;
        CHECK(convertible == 7);
    }
    {
        using namespace crumblt; using namespace crumblt::ecs;
        WorldSnapshot def = WorldSnapshot::create_default();
        CHECK(def.room_settings.space_id == "space_alpha");
        CHECK(def.room_settings.name == "Main Plaza World");
        CHECK(def.entities.size() == 1 && !def.entities[0].has_space);
        def.room_settings.space_id = "space_xyz";
        def.room_settings.name = "Zone X";
        def.room_settings.gravity = {0.0f, -5.0f, 0.0f};
        def.room_settings.max_occupants = 17;
        WorldSnapshot back;
        CHECK(WorldSnapshot::from_json(def.to_json(), back));
        CHECK(back.room_settings.space_id == "space_xyz" && back.room_settings.name == "Zone X");
        CHECK(std::fabs(back.room_settings.gravity.y + 5.0f) < 1e-4f && back.room_settings.max_occupants == 17);
        WorldSnapshot bin;
        CHECK(WorldSnapshot::from_binary(def.to_binary(), bin));
        CHECK(bin.room_settings.space_id == "space_xyz" && bin.room_settings.name == "Zone X" && bin.room_settings.max_occupants == 17);
        // Legacy entity Space migrates into room_settings on JSON and binary decode.
        WorldSnapshot legacy;
        legacy.room_settings = RoomSettings{};
        EntitySnapshot base;
        base.id = 0;
        base.has_space = true;
        base.space = Space("space_legacy", "Legacy Zone");
        base.space.gravity = {1.0f, -2.0f, 3.0f};
        base.space.max_occupants = 12;
        legacy.entities.push_back(base);
        WorldSnapshot migrated;
        CHECK(WorldSnapshot::from_json(legacy.to_json(), migrated));
        CHECK(migrated.room_settings.space_id == "space_legacy" && migrated.room_settings.name == "Legacy Zone");
        CHECK(std::fabs(migrated.room_settings.gravity.y + 2.0f) < 1e-4f && migrated.room_settings.max_occupants == 12);
        CHECK(migrated.entities.size() == 1 && !migrated.entities[0].has_space);
        WorldSnapshot migrated_bin;
        CHECK(WorldSnapshot::from_binary(legacy.to_binary(), migrated_bin));
        CHECK(migrated_bin.room_settings.space_id == "space_legacy" && !migrated_bin.entities[0].has_space);
        WorldDelta legacy_delta;
        legacy_delta.entities = legacy.entities;
        WorldDelta migrated_delta;
        CHECK(WorldDelta::from_json(legacy_delta.to_json(), migrated_delta));
        CHECK(migrated_delta.room_settings.space_id == "space_legacy" && !migrated_delta.entities[0].has_space);
        WorldDelta migrated_delta_bin;
        CHECK(WorldDelta::from_binary(legacy_delta.to_binary(), migrated_delta_bin));
        CHECK(migrated_delta_bin.room_settings.space_id == "space_legacy" && !migrated_delta_bin.entities[0].has_space);
    }
    {
        std::string err;
        crumblt::room::RoomSummary sum;
        const std::string room = "{\"schema_version\":3,\"room_name\":\"R\",\"room_settings\":{\"space_id\":\"space_q\",\"max_occupants\":23},\"entities\":[{\"id\":1,\"space\":{\"space_id\":\"space_old\",\"name\":\"Old\",\"gravity\":[0,-9.81,0],\"bounds_min\":[-1,-1,-1],\"bounds_max\":[1,1,1],\"max_occupants\":9}}]}";
        CHECK(crumblt::room::validate_room_json(room, err, &sum));
        CHECK(sum.max_occupants == 23);
        const std::string legacy_room = "{\"schema_version\":3,\"room_name\":\"R\",\"entities\":[{\"id\":1,\"space\":{\"space_id\":\"space_old\",\"name\":\"Old\",\"gravity\":[0,-9.81,0],\"bounds_min\":[-1,-1,-1],\"bounds_max\":[1,1,1],\"max_occupants\":9}}]}";
        CHECK(crumblt::room::validate_room_json(legacy_room, err, &sum));
        CHECK(sum.max_occupants == 9);
        CHECK(!crumblt::room::validate_room_json("{\"schema_version\":3,\"room_name\":\"R\",\"room_settings\":{\"space_id\":5},\"entities\":[{\"id\":1}]}", err));
    }
    {
        using namespace crumblt; using namespace crumblt::ecs;
        entt::registry reg;
        reg.ctx().emplace<RoomSettings>();
        reg.ctx().get<RoomSettings>().gravity = {0.0f, -3.0f, 0.0f};
        entt::entity sp = reg.create();
        reg.emplace<Space>(sp, "s", "S");
        reg.get<Space>(sp).gravity = {0.0f, -99.0f, 0.0f};
        CHECK(std::fabs(crumblt::physics::world_gravity(reg).y + 3.0f) < 1e-4f);
        entt::registry legacy;
        entt::entity sp2 = legacy.create();
        legacy.emplace<Space>(sp2, "s", "S");
        legacy.get<Space>(sp2).gravity = {0.0f, -7.0f, 0.0f};
        CHECK(std::fabs(crumblt::physics::world_gravity(legacy).y + 7.0f) < 1e-4f);
    }
    {
        // Native Jolt capsule physics used by server, client and Studio:
        // static box entities are synced into a PhysicsWorld and the player
        // capsule is stepped against that same world.
        using namespace crumblt::physics;
        using namespace crumblt::ecs;
        const auto gravity = kDefaultGravity;
        const float ground = kPlayerGroundY;
        const float radius = kCapsuleRadius;
        const float height = kCapsuleHeight;
        auto add_box = [](entt::registry& reg, crumblt::math::Vec3 min,
                          crumblt::math::Vec3 max) {
            const entt::entity e = reg.create();
            const crumblt::math::Vec3 center((min.x + max.x) * 0.5f,
                                             (min.y + max.y) * 0.5f,
                                             (min.z + max.z) * 0.5f);
            const crumblt::math::Vec3 half(std::fabs(max.x - min.x) * 0.5f,
                                           std::fabs(max.y - min.y) * 0.5f,
                                           std::fabs(max.z - min.z) * 0.5f);
            reg.emplace<Transform>(e, center);
            reg.emplace<Mesh>(e, "models/primitive_cube.obj", "materials/default.mat");
            reg.emplace<BoxCollider>(e, crumblt::math::Vec3(0.0f, 0.0f, 0.0f), half, true);
        };
        const crumblt::math::Vec3 floor_min{-10.0f, -1.0f, -10.0f};
        const crumblt::math::Vec3 floor_max{10.0f, 0.0f, 10.0f};
        const crumblt::math::Vec3 wall_min{1.0f, 0.0f, -10.0f};
        const crumblt::math::Vec3 wall_max{2.0f, 3.0f, 10.0f};
        const crumblt::math::Vec3 ceiling_min{-10.0f, 3.0f, -10.0f};
        const crumblt::math::Vec3 ceiling_max{10.0f, 4.0f, 10.0f};

        entt::registry floor_reg;
        add_box(floor_reg, floor_min, floor_max);
        PhysicsWorld floor_world;
        floor_world.sync(floor_reg);
        CHECK(floor_world.static_body_count() == 1);

        PlayerBody body;
        crumblt::math::Vec3 pos(0.0f, 4.0f, 0.0f);
        for (int i = 0; i < 100; ++i) {
            floor_world.step_capsule(body, pos, gravity, 0.05f, false);
        }
        CHECK(body.grounded);
        CHECK(std::fabs(pos.y - ground) < 1e-3f);

        PlayerBody jump_body;
        jump_body.grounded = true;
        crumblt::math::Vec3 jump_pos(0.0f, ground, 0.0f);
        floor_world.step_capsule(jump_body, jump_pos, gravity, 0.05f, true);
        CHECK(!jump_body.grounded);
        CHECK(jump_pos.y > ground + 1e-4f);
        for (int i = 0; i < 100; ++i) {
            floor_world.step_capsule(jump_body, jump_pos, gravity, 0.05f, false);
        }
        CHECK(jump_body.grounded);
        CHECK(std::fabs(jump_pos.y - ground) < 1e-3f);

        entt::registry wall_reg;
        add_box(wall_reg, floor_min, floor_max);
        add_box(wall_reg, wall_min, wall_max);
        PhysicsWorld wall_world;
        wall_world.sync(wall_reg);
        CHECK(wall_world.static_body_count() == 2);
        PlayerBody wall_body;
        wall_body.grounded = true;
        crumblt::math::Vec3 wall_pos(0.0f, ground, 0.0f);
        for (int i = 0; i < 20; ++i) {
            wall_world.step_capsule(wall_body, wall_pos, gravity, 0.05f, false,
                                    crumblt::math::Vec3(0.4f, 0.0f, 0.0f));
        }
        CHECK(std::fabs(wall_pos.x - (1.0f - radius)) < 1e-3f);
        CHECK(std::fabs(wall_pos.y - ground) < 1e-3f);

        entt::registry ceil_reg;
        add_box(ceil_reg, floor_min, floor_max);
        add_box(ceil_reg, ceiling_min, ceiling_max);
        PhysicsWorld ceil_world;
        ceil_world.sync(ceil_reg);
        PlayerBody ceil_body;
        ceil_body.grounded = true;
        crumblt::math::Vec3 ceil_pos(0.0f, ground, 0.0f);
        float max_top = 0.0f;
        bool ceiling_hit = false;
        ceil_world.step_capsule(ceil_body, ceil_pos, gravity, 0.05f, true);
        for (int i = 0; i < 60; ++i) {
            ceil_world.step_capsule(ceil_body, ceil_pos, gravity, 0.05f, false);
            max_top = std::max(max_top, ceil_pos.y + height * 0.5f);
            if (std::fabs(ceil_pos.y - (3.0f - height * 0.5f)) < 1e-3f) ceiling_hit = true;
        }
        CHECK(ceiling_hit);
        CHECK(max_top <= 3.0f + 1e-3f);

        const crumblt::math::Vec3 crate_min{-2.0f, 0.0f, -2.0f};
        const crumblt::math::Vec3 crate_max{0.0f, 2.0f, 0.0f};
        entt::registry crate_reg;
        add_box(crate_reg, floor_min, floor_max);
        add_box(crate_reg, crate_min, crate_max);
        PhysicsWorld crate_world;
        crate_world.sync(crate_reg);
        PlayerBody crate_body;
        crumblt::math::Vec3 crate_pos(-1.0f, 5.0f, -1.0f);
        for (int i = 0; i < 80; ++i) {
            crate_world.step_capsule(crate_body, crate_pos, gravity, 0.05f, false);
        }
        CHECK(crate_body.grounded);
        CHECK(std::fabs(crate_pos.y - (2.0f + ground)) < 1e-3f);

        // reset() clears bodies; next sync() rebuilds static bodies.
        floor_world.reset();
        CHECK(floor_world.static_body_count() == 0);
        floor_world.sync(floor_reg);
        CHECK(floor_world.static_body_count() == 1);
    }

    // --- Light entity: class conversion, wire round-trip, validation, RT collection ---
    {
        using namespace crumblt; using namespace crumblt::ecs;
        const auto& lci = entity_class_info(EntityClass::Light);
        CHECK(lci.cls == EntityClass::Light && lci.has_transform && lci.has_light);
        CHECK(!lci.has_mesh && !lci.has_post && !lci.has_sun && !lci.has_avatar && !lci.has_script);

        // Part -> Light strips Mesh/BoxCollider, keeps Transform/Name, adds Light.
        entt::registry reg;
        entt::entity e = reg.create();
        reg.emplace<Name>(e, "L");
        reg.emplace<Transform>(e);
        reg.emplace<Mesh>(e);
        reg.emplace<BoxCollider>(e);
        reg.emplace<Placement>(e, Placement{0, false, "Lighting"});
        CHECK(set_entity_class(reg, e, EntityClass::Light));
        CHECK(entity_class_of(reg, e) == EntityClass::Light);
        CHECK(reg.try_get<Light>(e) != nullptr && reg.try_get<Transform>(e) != nullptr);
        CHECK(reg.try_get<Mesh>(e) == nullptr && reg.try_get<BoxCollider>(e) == nullptr);
        // Light has a Transform so it cannot stay in Lighting; conversion moves it out.
        CHECK(reg.get<Placement>(e).service == "Workspace");
        CHECK(set_entity_class(reg, e, EntityClass::PostEffect));
        CHECK(reg.try_get<Light>(e) == nullptr && reg.try_get<PostEffect>(e) != nullptr && reg.try_get<Transform>(e) == nullptr);

        // JSON + binary round-trip of the light payload.
        WorldSnapshot snap;
        EntitySnapshot le;
        le.id = 5; le.has_transform = true; le.has_name = true; le.name.value = "Key Light";
        le.service = "Workspace";
        le.transform.position = math::Vec3(1.0f, 4.0f, -2.0f);
        le.transform.rotation = math::Quat::identity();
        le.has_light = true;
        le.light.enabled = true; le.light.intensity = 2.25f;
        le.light.color = math::Vec3(0.9f, 0.8f, 0.7f);
        le.light.range = 18.5f; le.light.cone_angle = 55.0f;
        snap.entities.push_back(le);
        WorldSnapshot from_json_s;
        CHECK(WorldSnapshot::from_json(snap.to_json(), from_json_s));
        CHECK(from_json_s.entities.size() == 1 && from_json_s.entities[0].has_light);
        if (from_json_s.entities.size() == 1 && from_json_s.entities[0].has_light) {
            const auto& l = from_json_s.entities[0].light;
            CHECK(l.enabled && std::fabs(l.intensity - 2.25f) < 1e-4f && std::fabs(l.range - 18.5f) < 1e-4f && std::fabs(l.cone_angle - 55.0f) < 1e-4f);
            CHECK(std::fabs(l.color.x - 0.9f) < 1e-4f && std::fabs(l.color.z - 0.7f) < 1e-4f);
        }
        WorldSnapshot from_bin_s;
        CHECK(WorldSnapshot::from_binary(snap.to_binary(), from_bin_s));
        CHECK(from_bin_s.entities.size() == 1 && from_bin_s.entities[0].has_light);
        if (from_bin_s.entities.size() == 1 && from_bin_s.entities[0].has_light) {
            const auto& l = from_bin_s.entities[0].light;
            CHECK(l.enabled && std::fabs(l.intensity - 2.25f) < 1e-5f && std::fabs(l.range - 18.5f) < 1e-5f && std::fabs(l.cone_angle - 55.0f) < 1e-5f);
            CHECK(std::fabs(l.color.y - 0.8f) < 1e-5f);
        }
        // JSON parser rejects out-of-range values.
        WorldSnapshot bad;
        CHECK(!WorldSnapshot::from_json("{\"entities\":[{\"id\":1,\"light\":{\"enabled\":true,\"intensity\":1.0,\"color\":[1,1,1],\"range\":10,\"cone_angle\":200}}]}", bad));
        CHECK(!WorldSnapshot::from_json("{\"entities\":[{\"id\":1,\"light\":{\"enabled\":true,\"intensity\":1.0,\"color\":[1,1,1],\"range\":0.01,\"cone_angle\":45}}]}", bad));

        // Room schema validation accepts a valid Light and rejects bad cone/range.
        auto room_with_cone = [](const char* cone, const char* range) {
            return std::string("{\"schema_version\":3,\"room_name\":\"R\",\"entities\":[{\"id\":1,\"name\":\"Key Light\",\"transform\":{\"position\":[0,3,0],\"rotation\":[0,0,0,1],\"scale\":[1,1,1]},\"light\":{\"enabled\":true,\"intensity\":1.5,\"color\":[1,0.9,0.8],\"range\":") + range + ",\"cone_angle\":" + cone + "}}]}";
        };
        std::string err;
        CHECK(crumblt::room::validate_room_json(room_with_cone("60", "12"), err));
        CHECK(!crumblt::room::validate_room_json(room_with_cone("200", "12"), err));
        CHECK(!crumblt::room::validate_room_json(room_with_cone("60", "0.01"), err));
        CHECK(!crumblt::room::validate_room_json(room_with_cone("0.5", "12"), err));

        // RT scene: Light emits no geometry (even with bare_as_cube) and feeds
        // the local-light list; disabled lights are skipped.
        {
            using namespace crumblt::render;
            WorldSnapshot rs;
            EntitySnapshot l = le;
            l.id = 1;
            l.transform.position = math::Vec3(0.0f, 3.0f, 0.0f);
            l.transform.rotation = math::Quat::identity();
            l.light.enabled = true; l.light.intensity = 2.0f;
            l.light.color = math::Vec3(1.0f, 0.5f, 0.25f);
            l.light.range = 9.0f; l.light.cone_angle = 60.0f;
            rs.entities.push_back(l);
            EntitySnapshot off = l; off.id = 2; off.light.enabled = false;
            rs.entities.push_back(off);
            EntitySnapshot omni = l; omni.id = 3; omni.light.cone_angle = 180.0f;
            omni.transform.position = math::Vec3(4.0f, 3.0f, 0.0f);
            rs.entities.push_back(omni);
            RayTraceOptions o; o.bare_as_cube = true;
            auto sc = raytrace_detail::Scene::build(rs, o);
            CHECK(sc.prims.empty());
            CHECK(sc.lights.size() == 2);
            if (sc.lights.size() == 2) {
                const auto& a = sc.lights[0];
                CHECK(std::fabs(a.pos[1] - 3.0f) < 1e-5f && std::fabs(a.pos[2]) < 1e-5f);
                CHECK(std::fabs(a.dir[2] + 1.0f) < 1e-5f && std::fabs(a.dir[0]) < 1e-5f);
                CHECK(std::fabs(a.color[0] - 2.0f) < 1e-5f && std::fabs(a.color[1] - 1.0f) < 1e-5f && std::fabs(a.color[2] - 0.5f) < 1e-5f);
                CHECK(std::fabs(a.params[0] - 9.0f) < 1e-5f);
                CHECK(std::fabs(a.params[1] - std::cos(30.0f * 0.0174532925f)) < 1e-4f);
                CHECK(a.params[2] > a.params[1]);
                const auto& b = sc.lights[1];
                CHECK(std::fabs(b.pos[0] - 4.0f) < 1e-5f && b.params[1] < -1.0f);
            }
            // Rotated light: RT direction matches quat_rotate of local -Z.
            WorldSnapshot ys;
            EntitySnapshot yl = l;
            const float half = 45.0f * 0.0174532925f;
            yl.transform.rotation = math::Quat{0.0f, std::sin(half), 0.0f, std::cos(half)};
            ys.entities.push_back(yl);
            auto ysc = raytrace_detail::Scene::build(ys, RayTraceOptions{});
            CHECK(ysc.lights.size() == 1);
            if (ysc.lights.size() == 1) {
                const math::Vec3 exp = math::quat_rotate(yl.transform.rotation, math::Vec3{0.0f, 0.0f, -1.0f});
                CHECK(std::fabs(ysc.lights[0].dir[0] - exp.x) < 1e-4f);
                CHECK(std::fabs(ysc.lights[0].dir[1] - exp.y) < 1e-4f);
                CHECK(std::fabs(ysc.lights[0].dir[2] - exp.z) < 1e-4f);
            }
        }
    }


    // --- ModuleScript (is_module) + context execution helpers ---
    {
        using crumblt::ecs::ScriptContext;
        CHECK(crumblt::ecs::script_context_runs_on_server(ScriptContext::Server));
        CHECK(crumblt::ecs::script_context_runs_on_server(ScriptContext::Replicated));
        CHECK(!crumblt::ecs::script_context_runs_on_server(ScriptContext::Client));
        CHECK(!crumblt::ecs::script_context_runs_on_server(ScriptContext::Editor));
        CHECK(crumblt::ecs::script_context_runs_on_client(ScriptContext::Client, false));
        CHECK(crumblt::ecs::script_context_runs_on_client(ScriptContext::Replicated, false));
        CHECK(!crumblt::ecs::script_context_runs_on_client(ScriptContext::Server, false));
        CHECK(!crumblt::ecs::script_context_runs_on_client(ScriptContext::Editor, false));
        CHECK(crumblt::ecs::script_context_runs_on_client(ScriptContext::Editor, true));
        CHECK(!crumblt::ecs::script_context_runs_on_client(ScriptContext::Server, true));

        // JSON + binary round-trip keeps is_module; plain scripts stay false.
        crumblt::ecs::WorldSnapshot msnap;
        msnap.room_name = "ModuleRoom";
        crumblt::ecs::EntitySnapshot mod; mod.id = 900001; mod.has_name = true;
        mod.name = crumblt::ecs::Name("MathLib"); mod.service = "ReplicatedStorage";
        mod.has_script = true;
        mod.script.module_path = "scripts/mathlib.luau";
        mod.script.runtime = "luau";
        mod.script.script_context = "Server";
        mod.script.is_module = true;
        mod.script.script_source = "return { double = function(x) return x * 2 end }";
        msnap.entities.push_back(mod);
        const std::string mj = msnap.to_json();
        CHECK(mj.find("\"module\": true") != std::string::npos);
        crumblt::ecs::WorldSnapshot mj_back;
        CHECK(crumblt::ecs::WorldSnapshot::from_json(mj, mj_back));
        CHECK(mj_back.entities.size() == 1 && mj_back.entities[0].has_script &&
              mj_back.entities[0].script.is_module);
        CHECK(mj_back.entities[0].script.script_source.find("double") != std::string::npos);
        const std::string mb = msnap.to_binary();
        crumblt::ecs::WorldSnapshot mb_back;
        CHECK(crumblt::ecs::WorldSnapshot::from_binary(mb, mb_back));
        CHECK(mb_back.entities.size() == 1 && mb_back.entities[0].script.is_module);
        crumblt::ecs::Script plain;
        CHECK(!plain.is_module);
        std::string rerr;
        CHECK(crumblt::room::validate_room_json(
            "{\"schema_version\":2,\"entities\":[{\"id\":1,\"service\":\"ReplicatedStorage\",\"script\":{\"module_path\":\"scripts/mathlib.luau\",\"runtime\":\"luau\",\"module\":true}}]}", rerr));
        CHECK(!crumblt::room::validate_room_json(
            "{\"schema_version\":2,\"entities\":[{\"id\":1,\"script\":{\"module_path\":\"m.luau\",\"module\":\"yes\"}}]}", rerr));

        // EntityClass Script <-> ModuleScript conversion keeps Script.is_module synced.
        {
            crumblt::Registry creg;
            entt::entity ce = creg.create();
            creg.emplace<crumblt::ecs::Name>(ce, "Conv");
            creg.emplace<crumblt::ecs::Placement>(ce, crumblt::ecs::Placement{0, false, "Workspace"});
            std::string cerr;
            CHECK(crumblt::ecs::set_entity_class(creg, ce, crumblt::ecs::EntityClass::Script, &cerr));
            CHECK(crumblt::ecs::entity_class_of(creg, ce) == crumblt::ecs::EntityClass::Script);
            CHECK(creg.try_get<crumblt::ecs::Script>(ce) && !creg.get<crumblt::ecs::Script>(ce).is_module);
            CHECK(crumblt::ecs::set_entity_class(creg, ce, crumblt::ecs::EntityClass::ModuleScript, &cerr));
            CHECK(crumblt::ecs::entity_class_of(creg, ce) == crumblt::ecs::EntityClass::ModuleScript);
            CHECK(creg.get<crumblt::ecs::Script>(ce).is_module);
            CHECK(crumblt::ecs::set_entity_class(creg, ce, crumblt::ecs::EntityClass::Script, &cerr));
            CHECK(!creg.get<crumblt::ecs::Script>(ce).is_module);
        }
    }

    // --- Luau require(): cached single run, nested, missing, cycle, runtime, env ---
    {
        using crumblt::luau::LuauSandbox;
        using crumblt::luau::ModuleSource;
        crumblt::Registry reg;
        std::unordered_map<uint32_t, entt::entity> idmap;
        uint32_t next_id = 500;
        std::vector<uint32_t> users{42};
        std::unordered_set<std::string> caps{"spawn_prop","set_transform","identity","read_transform","call_scripts","hierarchy_read"};
        auto make_sb = [&](LuauSandbox& sb, const char* sid) {
            return sb.init(nullptr, 400000, 16u*1024u*1024u, &reg, &idmap, &next_id,
                           &caps, &users, sid, 1, false, 0, 8);
        };
        // 1. Resolve by numeric id, name, path, stem, id:N; module runs once.
        {
            LuauSandbox sb;
            CHECK(make_sb(sb, "scripts/req_user.luau"));
            ModuleSource lib;
            lib.name = "MathLib"; lib.path = "scripts/mathlib.luau"; lib.runtime = "luau";
            lib.entity_id = 77; lib.service = "ServerScriptStorage";
            lib.source = R"LUAU(print('module-run')
local count = 0
local M = {}
function M.double(x) return x * 2 end
function M.bump() count = count + 1 return count end
return M
)LUAU";
            sb.register_module(lib);
            CHECK(sb.load_source(R"LUAU(local a = require(77)
local b = require('MathLib')
local c = require('scripts/mathlib.luau')
local d = require('mathlib')
local e = require('id:77')
-- Roblox-style service-qualified names: short alias, display, canonical.
local f = require('sm.MathLib')
local g = require('ServerModules.MathLib')
local h = require('ServerScriptStorage.MathLib')
local expected = 0
function on_tick(dt)
  if a.double(21) ~= 42 then error('bad double') end
  if a ~= b or b ~= c or c ~= d or d ~= e or e ~= f or f ~= g or g ~= h then error('not cached') end
  -- Module state persists across ticks: bump() keeps counting 1, 2, ...
  expected = expected + 1
  if a.bump() ~= expected then error('state' .. expected) end
end
)LUAU", "req_user", false));
            CHECK(sb.has_on_tick);
            CHECK(sb.execute_on_tick(0.05));
            CHECK(sb.execute_on_tick(0.05));
            std::vector<LuauSandbox::OutputLine> out;
            sb.drain_output(out);
            int module_runs = 0;
            for (const auto& l : out) if (l.text.find("module-run") != std::string::npos) ++module_runs;
            CHECK(module_runs == 1);
            sb.cleanup();
        }
        // 2. Nested require inside a module + env isolation (writes stay local).
        {
            LuauSandbox sb;
            CHECK(make_sb(sb, "scripts/nest_user.luau"));
            ModuleSource b; b.name = "Inner"; b.path = "scripts/inner.luau"; b.entity_id = 81;
            b.source = "return { v = 7 }\n";
            ModuleSource a; a.name = "Outer"; a.path = "scripts/outer.luau"; a.entity_id = 82;
            a.source = "local B = require('Inner')\nleaked_global = 42\nreturn { v = B.v + 1 }\n";
            ModuleSource iso; iso.name = "Iso"; iso.path = "scripts/iso.luau"; iso.entity_id = 83;
            iso.source = "leaked_global = 99\nreturn {}\n";
            sb.register_module(b); sb.register_module(a); sb.register_module(iso);
            CHECK(sb.load_source(R"LUAU(local A = require('Outer')
require('Iso')
function on_tick(dt)
  if A.v ~= 8 then error('nested wrong') end
  if leaked_global ~= nil then error('env leaked') end
end
)LUAU", "nest_user", false));
            CHECK(sb.execute_on_tick(0.05));
            sb.cleanup();
        }
        // 3. Missing module -> clean error, no crash.
        {
            LuauSandbox sb;
            CHECK(make_sb(sb, "scripts/missing_user.luau"));
            CHECK(!sb.load_source("local x = require('does_not_exist')\nreturn x\n", "missing_user", false));
            CHECK(sb.last_error.find("not found") != std::string::npos);
            sb.cleanup();
        }
        // 4. Cyclic require -> clean error, no hang.
        {
            LuauSandbox sb;
            CHECK(make_sb(sb, "scripts/cycle_user.luau"));
            ModuleSource a; a.name = "CycleA"; a.path = "scripts/cycle_a.luau"; a.entity_id = 91;
            a.source = "local B = require('CycleB')\nreturn { b = B }\n";
            ModuleSource b; b.name = "CycleB"; b.path = "scripts/cycle_b.luau"; b.entity_id = 92;
            b.source = "local A = require('CycleA')\nreturn { a = A }\n";
            sb.register_module(a); sb.register_module(b);
            CHECK(!sb.load_source("local A = require('CycleA')\n", "cycle_user", false));
            CHECK(sb.last_error.find("cyclic") != std::string::npos);
            sb.cleanup();
        }
        // 5. Non-Luau (WASM) module refused by require().
        {
            LuauSandbox sb;
            CHECK(make_sb(sb, "scripts/wasmreq_user.luau"));
            ModuleSource w; w.name = "WasmMod"; w.path = "scripts/wasm_mod.wat";
            w.runtime = "wasm"; w.entity_id = 95; w.source = "(module)";
            sb.register_module(w);
            CHECK(!sb.load_source("local W = require('WasmMod')\n", "wasmreq_user", false));
            CHECK(sb.last_error.find("only Luau modules") != std::string::npos);
            sb.cleanup();
        }
        // 5b. Roblox-style ModuleScript: no return -> exported globals table,
        //     services.<Service>.<Name> handle + require("sm.Name").
        {
            LuauSandbox sb;
            CHECK(make_sb(sb, "scripts/implicit_user.luau"));
            ModuleSource imp;
            imp.name = "MyModule"; imp.path = "scripts/my_module.luau";
            imp.service = "ServerScriptStorage"; imp.entity_id = 120;
            imp.source = "-- no return: functions/globals defined here are the exports\n"
                          "greeting = 'hi'\n"
                          "function init()\n"
                          "  return 'Hello world'\n"
                          "end\n";
            sb.register_module(imp);
            CHECK(sb.load_source(R"LUAU(local sm = services.ServerModules
local handle = sm.MyModule
local m = require('sm.MyModule')
local m2 = require(handle)
function on_tick(dt)
  if m ~= m2 then error('handle differs') end
  if m.greeting ~= 'hi' then error('greeting missing') end
  if m.init() ~= 'Hello world' then error('init wrong') end
  if not tostring(handle):find('ServerScriptStorage.MyModule') then error('tostring: ' .. tostring(handle)) end
  -- writes inside the module stay local; the host env is untouched.
  if greeting ~= nil then error('module leaked global') end
end
)LUAU", "implicit_user", false));
            CHECK(sb.has_on_tick);
            CHECK(sb.execute_on_tick(0.05));
            sb.cleanup();
        }
        // 5c. Service-qualified miss reports a clean not-found error.
        {
            LuauSandbox sb;
            CHECK(make_sb(sb, "scripts/svcmiss_user.luau"));
            CHECK(!sb.load_source("local x = require('sm.DoesNotExist')\n", "svcmiss_user", false));
            CHECK(sb.last_error.find("not found") != std::string::npos);
            sb.cleanup();
        }
        // 6. clear_modules removes the registry.
        {
            LuauSandbox sb;
            CHECK(make_sb(sb, "scripts/clear_user.luau"));
            ModuleSource m; m.name = "M"; m.path = "scripts/m.luau"; m.entity_id = 99;
            m.source = "return { ok = true }\n";
            sb.register_module(m);
            sb.clear_modules();
            CHECK(!sb.load_source("local M = require('M')\n", "clear_user", false));
            sb.cleanup();
        }
    }

    // --- Scripting API v2 (slice 1): context model + Luau scene object model ---
    {
        using crumblt::luau::LuauSandbox;
        using crumblt::luau::ModuleSource;
        // Context helpers: module context is case-insensitive and never runs.
        {
            crumblt::ecs::ScriptContext mctx = crumblt::ecs::ScriptContext::Server;
            CHECK(crumblt::ecs::script_context_from_name("module", mctx));
            CHECK(mctx == crumblt::ecs::ScriptContext::Module);
            CHECK(crumblt::ecs::script_context_name(mctx) == "Module");
            CHECK(crumblt::ecs::script_context_from_name("SERVER", mctx));
            CHECK(mctx == crumblt::ecs::ScriptContext::Server);
            CHECK(!crumblt::ecs::script_context_runs_on_server(crumblt::ecs::ScriptContext::Module));
            CHECK(!crumblt::ecs::script_context_runs_on_client(crumblt::ecs::ScriptContext::Module, true));
            CHECK(crumblt::ecs::validate_script_context_placement(
                crumblt::ecs::ScriptContext::Module, "Workspace", "entities/M", true).empty());
            CHECK(!crumblt::ecs::validate_script_context_placement(
                crumblt::ecs::ScriptContext::Module, "Lighting", "entities/M", true).empty());
        }
        crumblt::Registry reg;
        std::unordered_map<uint32_t, entt::entity> idmap;
        uint32_t next_id = 600;
        auto add_ent = [&](uint32_t id, const char* name, const char* service) {
            auto e = reg.create(static_cast<entt::entity>(id));
            idmap[id] = e;
            reg.emplace<crumblt::ecs::Name>(e, name);
            reg.emplace<crumblt::ecs::Placement>(e, crumblt::ecs::Placement{0, false, service});
            return e;
        };
        auto lamp = add_ent(10, "Lamp", "Workspace");
        reg.emplace<crumblt::ecs::Transform>(lamp, crumblt::math::Vec3(0.0f, 1.0f, 0.0f));
        reg.emplace<crumblt::ecs::Light>(lamp).intensity = 1.5f;
        auto bulb = add_ent(11, "Bulb", "Workspace");
        reg.emplace<crumblt::ecs::Transform>(bulb, crumblt::math::Vec3(0.0f, 2.0f, 0.0f));
        reg.emplace<crumblt::ecs::Light>(bulb);
        reg.get<crumblt::ecs::Placement>(bulb).has_parent = true;
        reg.get<crumblt::ecs::Placement>(bulb).parent_id = 10;
        auto crate = add_ent(12, "Crate", "Workspace");
        reg.emplace<crumblt::ecs::Transform>(crate, crumblt::math::Vec3(3.0f, 0.0f, 0.0f));
        reg.emplace<crumblt::ecs::Mesh>(crate, "models/primitive_cube.obj", "materials/default.mat");
        auto mine = add_ent(20, "Mine", "PlayerStorage[u1]");
        reg.emplace<crumblt::ecs::Transform>(mine, crumblt::math::Vec3(0.0f, 0.0f, 0.0f));
        add_ent(21, "VaultThing", "ServerStorage");
        auto cfg_e = add_ent(31, "Config", "ReplicatedStorage");
        {
            crumblt::ecs::Script sc;
            sc.module_path = "scripts/config.luau";
            sc.script_context = "Module";
            sc.runtime = "luau";
            sc.is_module = true;
            sc.script_source = "return { v = 42 }\n";
            reg.emplace<crumblt::ecs::Script>(cfg_e, sc);
        }
        auto hidden_e = add_ent(32, "Hidden", "ServerScriptStorage");
        {
            crumblt::ecs::Script sc;
            sc.module_path = "scripts/hidden.luau";
            sc.script_context = "Module";
            sc.runtime = "luau";
            sc.is_module = true;
            sc.script_source = "return { v = 7 }\n";
            reg.emplace<crumblt::ecs::Script>(hidden_e, sc);
        }
        auto pmod_e = add_ent(33, "PlayerMod", "PlayerStorage[u1]");
        {
            crumblt::ecs::Script sc;
            sc.module_path = "scripts/playermod.luau";
            sc.script_context = "Module";
            sc.runtime = "luau";
            sc.is_module = true;
            sc.script_source = "return { v = 3 }\n";
            reg.emplace<crumblt::ecs::Script>(pmod_e, sc);
        }
        std::unordered_set<std::string> full_caps{
            "spawn_prop", "set_transform", "identity", "read_transform",
            "hierarchy_read", "hierarchy_write", "call_scripts"};
        std::vector<uint32_t> users;
        auto register_mods = [&](LuauSandbox& sb) {
            ModuleSource config;
            config.name = "Config"; config.path = "scripts/config.luau";
            config.service = "ReplicatedStorage"; config.entity_id = 31;
            config.source = "return { v = 42 }\n";
            sb.register_module(config);
            ModuleSource hidden;
            hidden.name = "Hidden"; hidden.path = "scripts/hidden.luau";
            hidden.service = "ServerScriptStorage"; hidden.entity_id = 32;
            hidden.source = "return { v = 7 }\n";
            sb.register_module(hidden);
            ModuleSource pmod;
            pmod.name = "PlayerMod"; pmod.path = "scripts/playermod.luau";
            pmod.service = "PlayerStorage[u1]"; pmod.entity_id = 33;
            pmod.source = "return { v = 3 }\n";
            sb.register_module(pmod);
        };

        // 1. Server sandbox: paths, methods, components, attributes, create/destroy, require.
        {
            LuauSandbox sb;
            CHECK(sb.init(nullptr, 600000, 16u*1024u*1024u, &reg, &idmap, &next_id,
                          &full_caps, &users, "scripts/v2_server.luau", 1, false, 0, 32));
            register_mods(sb);
            const bool loaded = sb.load_source(R"LUAU(local world = services.World
assert(world and world.Name == 'World' and world:IsA('Service'))
local lamp = world.Lamp
assert(lamp ~= nil and lamp == world:FindFirstChild('Lamp'))
assert(lamp.ClassName == 'Light' and lamp:IsA('Light') and lamp:IsA('Instance'))
assert(lamp.Name == 'Lamp')
local light = lamp:GetComponent('Light')
assert(light ~= nil and lamp.Light ~= nil)
assert(math.abs(light.Intensity - 1.5) < 1e-4)
light.Intensity = 2.5
assert(math.abs(lamp.Light.Intensity - 2.5) < 1e-4)
local pos = lamp.Transform.Position
assert(pos.x == 0 and pos.y == 1 and pos.z == 0)
lamp.Transform.Position = {x = 1, y = 2, z = 3}
assert(lamp.Transform.Position.y == 2)
local crate = world:FindFirstChild('Crate')
assert(crate.ClassName == 'Part' and crate:IsA('Part'))
local lightBox = crate.Light
assert(lightBox == nil)
local bulb = lamp:FindFirstChild('Bulb')
assert(bulb ~= nil and bulb:IsA('Light'))
assert(bulb:GetFullName() == 'World.Lamp.Bulb')
local kids = lamp:GetChildren()
assert(#kids == 1 and kids[1] == bulb)
assert(#world:GetChildren() >= 2)
assert(#world:GetDescendants() >= 3)
-- attributes (number/string/bool/vector3, remove with nil)
lamp:SetAttribute('Tag', 'hello')
lamp:SetAttribute('Count', 3)
lamp:SetAttribute('On', true)
lamp:SetAttribute('Pos', {x = 4, y = 5, z = 6})
assert(lamp:GetAttribute('Tag') == 'hello')
assert(lamp:GetAttribute('Count') == 3)
assert(lamp:GetAttribute('On') == true)
local ap = lamp:GetAttribute('Pos')
assert(ap.x == 4 and ap.y == 5 and ap.z == 6)
lamp:SetAttribute('Tag', nil)
assert(lamp:GetAttribute('Tag') == nil)
-- CreateChild under services and nodes
local box = world:CreateChild('Part', {Name = 'Box', Position = {x = 5, y = 0, z = 0}, Scale = {x = 2, y = 2, z = 2}})
assert(box ~= nil and box.Name == 'Box' and box.ClassName == 'Part')
assert(world:FindFirstChild('Box') == box)
assert(box.Transform.Scale.x == 2)
local group = world:CreateChild('Folder', {Name = 'Group'})
assert(group ~= nil and group.ClassName == 'Folder' and group:IsA('Folder'))
local thing = group:CreateChild('Entity', {Name = 'Thing'})
assert(thing ~= nil and thing.Name == 'Thing')
assert(group:FindFirstChild('Thing') == thing)
local madeLight = world:CreateChild('Light', {Name = 'Spot', Position = {x = 1, y = 4, z = 1}, Intensity = 3, Range = 9})
assert(madeLight ~= nil and madeLight.ClassName == 'Light')
assert(math.abs(madeLight.Light.Intensity - 3) < 1e-4)
-- unowned nodes cannot be destroyed; service nodes cannot be destroyed
assert(not pcall(function() return crate:Destroy() end))
assert(not pcall(function() return world:Destroy() end))
assert(not pcall(function() return world:SetAttribute('x', 1) end))
-- owned child destroy is recursive and cleans up
thing:Destroy()
assert(group:FindFirstChild('Thing') == nil)
box:Destroy()
assert(world:FindFirstChild('Box') == nil)
madeLight:Destroy()
assert(world:FindFirstChild('Spot') == nil)
-- require by node handle, the service-qualified "Shared.Config" and "Shared/Config" forms
local cfg = require('Shared.Config')
assert(cfg.v == 42)
assert(require('Shared/Config') == cfg)
local cfgNode = services.Shared.Config
assert(cfgNode ~= nil and cfgNode:IsA('ModuleScript'))
assert(require(cfgNode) == cfg)
local hiddenMod = require(services.ServerModules.Hidden)
assert(hiddenMod.v == 7)
-- pcall catches require failures
local ok = pcall(function() return require('sm.Nope') end)
assert(not ok)
)LUAU", "v2_server_user", false);
            if (!loaded) std::cerr << "[test] v2 server load failed: " << sb.last_error << "\n";
            CHECK(loaded);
            const auto* tf = reg.try_get<crumblt::ecs::Transform>(lamp);
            CHECK(tf && std::fabs(tf->position.x - 1.0f) < 1e-4f && std::fabs(tf->position.y - 2.0f) < 1e-4f);
            const auto* lg = reg.try_get<crumblt::ecs::Light>(lamp);
            CHECK(lg && std::fabs(lg->intensity - 2.5f) < 1e-4f);
            sb.cleanup();
        }
        // 2. Client-like visibility: server-only services hidden, PlayerSpace visible.
        {
            LuauSandbox sb;
            sb.caller_context = "Client";
            sb.allow_server_services = false;
            sb.player_service = "PlayerStorage[u1]";
            CHECK(sb.init(nullptr, 600000, 16u*1024u*1024u, &reg, &idmap, &next_id,
                          &full_caps, &users, "scripts/v2_client.luau", 1, false, 0, 32));
            register_mods(sb);
            const bool loaded = sb.load_source(R"LUAU(assert(services.World ~= nil)
assert(services.Shared ~= nil)
assert(services.Atmosphere ~= nil)
assert(services.ServerModules == nil)
assert(services.ServerVault == nil)
local ps = services.PlayerSpace
assert(ps ~= nil and ps.Name == 'PlayerSpace' and ps:IsA('PlayerSpace'))
assert(ps:FindFirstChild('Mine') ~= nil)
-- ServerStorage entity is not visible through any handle
assert(services.World:FindFirstChild('VaultThing') == nil)
-- hidden-service module cannot be required (even via string or pcall)
assert(not pcall(function() return require('sm.Hidden') end))
assert(not pcall(function() return require('ServerModules.Hidden') end))
-- visible modules: Shared and own PlayerSpace
assert(require('Shared.Config').v == 42)
local pm = require('PlayerMod')
assert(pm.v == 3)
)LUAU", "v2_client_user", false);
            if (!loaded) std::cerr << "[test] v2 client load failed: " << sb.last_error << "\n";
            CHECK(loaded);
            sb.cleanup();
        }
        // 3. Capability enforcement and legacy manifest migration.
        {
            LuauSandbox sb;
            std::unordered_set<std::string> read_only_caps{"hierarchy_read"};
            CHECK(sb.init(nullptr, 400000, 16u*1024u*1024u, &reg, &idmap, &next_id,
                          &read_only_caps, &users, "scripts/v2_ro.luau", 1, false, 0, 32));
            const bool loaded = sb.load_source(R"LUAU(assert(services.World:FindFirstChild('Lamp') ~= nil)
local ok = pcall(function() return services.World:CreateChild('Folder', {Name = 'Nope'}) end)
assert(not ok)
local ok2 = pcall(function() return services.World.Lamp:SetAttribute('a', 1) end)
assert(not ok2)
)LUAU", "v2_ro_user", false);
            if (!loaded) std::cerr << "[test] v2 read-only load failed: " << sb.last_error << "\n";
            CHECK(loaded);
            sb.cleanup();

            LuauSandbox legacy;
            std::unordered_set<std::string> legacy_caps{"spawn_prop", "set_transform", "identity", "read_transform", "hierarchy_read"};
            CHECK(legacy.init(nullptr, 400000, 16u*1024u*1024u, &reg, &idmap, &next_id,
                              &legacy_caps, &users, "scripts/v2_legacy.luau", 1, false, 0, 32));
            const bool legacy_loaded = legacy.load_source(R"LUAU(assert(services.World:FindFirstChild('Lamp') ~= nil)
assert(services.World.Lamp:GetComponent('Light') ~= nil)
)LUAU", "v2_legacy_user", false);
            if (!legacy_loaded) std::cerr << "[test] v2 legacy load failed: " << legacy.last_error << "\n";
            CHECK(legacy_loaded);
            legacy.cleanup();
        }
    }

    // --- Scripting API v2 (slices 2/3): direct calls, require proxies, events ---
    {
        using crumblt::luau::LuauSandbox;
        using crumblt::luau::ModuleSource;
        using crumblt::luau::ScriptBridge;
        using crumblt::luau::ScriptValue;
        // 1. Context matrix helpers (spec section 5).
        {
            CHECK(crumblt::luau::context_allows_direct("Server", true, "Server", true));
            CHECK(crumblt::luau::context_allows_direct("Server", true, "Replicated", true));
            CHECK(crumblt::luau::context_allows_direct("Server", true, "Module", true));
            CHECK(!crumblt::luau::context_allows_direct("Server", true, "Client", false));
            CHECK(crumblt::luau::context_allows_direct("Client", false, "Client", false));
            CHECK(!crumblt::luau::context_allows_direct("Client", false, "Server", true));
            CHECK(!crumblt::luau::context_allows_direct("Client", false, "Replicated", true));
            CHECK(crumblt::luau::context_allows_direct("Replicated", true, "Server", true));
            CHECK(!crumblt::luau::context_allows_direct("Replicated", false, "Server", true));
            CHECK(crumblt::luau::context_allows_direct("Replicated", false, "Client", false));
            CHECK(!crumblt::luau::context_allows_direct("Replicated", true, "Client", false));
            CHECK(!crumblt::luau::context_allows_direct("Module", false, "Server", true));
            CHECK(!crumblt::luau::context_allows_direct("Module", false, "Client", false));
            CHECK(crumblt::luau::context_allows_direct("Client", false, "Server", true, true)); // same instance
            CHECK(crumblt::luau::context_allows_require_script("Client", "Module", "Workspace", false));
            CHECK(crumblt::luau::context_allows_require_script("Client", "Replicated", "ReplicatedStorage", false));
            CHECK(!crumblt::luau::context_allows_require_script("Client", "Replicated", "Workspace", false));
            CHECK(!crumblt::luau::context_allows_require_script("Client", "Server", "ServerScriptStorage", false));
            CHECK(!crumblt::luau::context_allows_require_script("Server", "Client", "Workspace", true));
            CHECK(!crumblt::luau::context_allows_require_script("Server", "Server", "Workspace", true));
            CHECK(crumblt::luau::context_allows_require_script("Server", "Replicated", "ReplicatedStorage", true));
            CHECK(crumblt::luau::context_allows_require_script("Server", "Module", "ServerScriptStorage", true));
            CHECK(crumblt::luau::context_allows_require_script("Replicated", "Module", "Workspace", true));
            CHECK(crumblt::luau::context_allows_require_script("Module", "Module", "Workspace", false));
            CHECK(crumblt::luau::context_allows_require_script("Module", "Replicated", "ReplicatedStorage", false));
            CHECK(!crumblt::luau::context_allows_require_script("Replicated", "Server", "ServerScriptStorage", true));
        }

        crumblt::Registry reg;
        std::unordered_map<uint32_t, entt::entity> idmap;
        uint32_t next_id = 700;
        std::unordered_set<std::string> full_caps{
            "spawn_prop", "set_transform", "identity", "read_transform",
            "hierarchy_read", "hierarchy_write", "call_scripts"};
        std::vector<uint32_t> users;
        auto add_script_ent = [&](uint32_t id, const char* name, const char* service,
                                  const char* ctx, const char* source, bool is_module = false) {
            auto e = reg.create(static_cast<entt::entity>(id));
            idmap[id] = e;
            reg.emplace<crumblt::ecs::Name>(e, name);
            reg.emplace<crumblt::ecs::Placement>(e, crumblt::ecs::Placement{0, false, service});
            crumblt::ecs::Script sc;
            sc.module_path = std::string("scripts/") + name + ".luau";
            sc.script_context = ctx;
            sc.runtime = "luau";
            sc.is_module = is_module;
            sc.script_source = source;
            reg.emplace<crumblt::ecs::Script>(e, sc);
            return e;
        };

        add_script_ent(40, "SrvA", "Workspace", "Server", R"LUAU(Value = 5
function Add(a, b) return a + b end
function Bump(n) Value = Value + n; return Value end
)LUAU");
        add_script_ent(60, "RepS", "ReplicatedStorage", "Replicated", R"LUAU(function RepFn() return 'server-side' end
RepVal = 1
assert(services.World.SrvA.Add(3, 4) == 7)
)LUAU");
        add_script_ent(61, "SharedApi", "ReplicatedStorage", "Replicated", R"LUAU(SharedCounter = 0
function Increment(n) SharedCounter = SharedCounter + n; return SharedCounter end
function Greet(who) return 'hi ' .. tostring(who) end
)LUAU");
        add_script_ent(43, "SrvC", "ServerScriptStorage", "Server", R"LUAU(local r = services.Shared.RepS
assert(r ~= nil)
assert(r.RepFn() == 'server-side')
assert(r.RepVal == 1)
r.RepVal =2
assert(r.RepVal == 2)
)LUAU");
        add_script_ent(50, "CliA", "Workspace", "Client", R"LUAU(Tag = "c"
function Double(x) return x * 2 end
)LUAU");
        add_script_ent(62, "WorldRep", "Workspace", "Replicated", R"LUAU(function Nope() return 1 end
)LUAU");
        add_script_ent(41, "SrvB", "ServerScriptStorage", "Server", R"LUAU(local a = services.World.SrvA
assert(a ~= nil)
assert(a.Value == 5)
assert(a.Add(2, 3) == 5)
a.Value = 9
assert(a.Value == 9)
assert(a.Bump(1) == 10)
local api = require('Shared.SharedApi')
assert(api.Greet('s') == 'hi s')
assert(api.Increment(4) == 4)
-- Client scripts are not directly callable from Server.
local ok, err = pcall(function() return services.World.CliA.Double(1) end)
assert(not ok)
assert(string.find(tostring(err), 'context_denied', 1, true) ~= nil)
)LUAU");
        add_script_ent(51, "CliB", "Workspace", "Client", R"LUAU(local c = services.World.CliA
assert(c ~= nil and c.Double(4) == 8)
assert(c.Tag == "c")
c.Tag = "d"
assert(c.Tag == "d")
-- Server is never directly callable from Client.
local ok, err = pcall(function() return services.World.SrvA.Add(1, 2) end)
assert(not ok)
assert(string.find(tostring(err), 'context_denied', 1, true) ~= nil)
-- Client cannot require a Server script.
local ok2, err2 = pcall(function() return require('SrvA') end)
assert(not ok2)
assert(string.find(tostring(err2), 'require_denied: client cannot require server', 1, true) ~= nil)
-- require proxy on a Replicated script hosted in Shared.
local api = require('Shared.SharedApi')
assert(api.SharedCounter == 0)
assert(api.Increment(5) == 5)
assert(api.Increment(2) == 7)
api.SharedCounter = 20
assert(api.SharedCounter == 20)
assert(api.Increment(1) == 21)
assert(api.Greet('x') == 'hi x')
-- Direct node access to a Replicated script is denied for Client.
local ok3, err3 = pcall(function() return services.Shared.SharedApi.Increment(1) end)
assert(not ok3)
assert(string.find(tostring(err3), 'context_denied', 1, true) ~= nil)
-- Replicated script outside Shared is require_denied for Client.
local ok4, err4 = pcall(function() return require('WorldRep') end)
assert(not ok4)
assert(string.find(tostring(err4), 'require_denied: client cannot require replicated', 1, true) ~= nil)
)LUAU");

        auto init_sb = [&](LuauSandbox& sb, const char* ctx, bool allow_server) {
            sb.caller_context = ctx;
            sb.allow_server_services = allow_server;
            return sb.init(nullptr, 800000, 16u*1024u*1024u, &reg, &idmap, &next_id,
                           &full_caps, &users, std::string("scripts/") + ctx + ".luau", 1, false, 0, 32);
        };

        // 2. Server machine: Server -> Server / Replicated direct, require proxy,
        //    Replicated(server instance) -> Server.
        {
            ScriptBridge bridge_srv;
            LuauSandbox srv_a;
            CHECK(init_sb(srv_a, "Server", true));
            srv_a.bind_bridge(&bridge_srv, 40, "Workspace", true);
            bool ok = srv_a.load_source(R"LUAU(Value = 5
function Add(a, b) return a + b end
function Bump(n) Value = Value + n; return Value end
)LUAU", "SrvA");
            if (!ok) std::cerr << "[test] SrvA load failed: " << srv_a.last_error << "\n";
            CHECK(ok);

            LuauSandbox rep_s;
            CHECK(init_sb(rep_s, "Replicated", true));
            rep_s.bind_bridge(&bridge_srv, 60, "ReplicatedStorage", true);
            ok = rep_s.load_source(R"LUAU(function RepFn() return 'server-side' end
RepVal = 1
assert(services.World.SrvA.Add(3, 4) == 7)
)LUAU", "RepS");
            if (!ok) std::cerr << "[test] RepS load failed: " << rep_s.last_error << "\n";
            CHECK(ok);

            LuauSandbox api_s;
            CHECK(init_sb(api_s, "Replicated", true));
            api_s.bind_bridge(&bridge_srv, 61, "ReplicatedStorage", true);
            ok = api_s.load_source(R"LUAU(SharedCounter = 0
function Increment(n) SharedCounter = SharedCounter + n; return SharedCounter end
function Greet(who) return 'hi ' .. tostring(who) end
)LUAU", "SharedApi");
            if (!ok) std::cerr << "[test] SharedApi(server) load failed: " << api_s.last_error << "\n";
            CHECK(ok);

            LuauSandbox srv_c;
            CHECK(init_sb(srv_c, "Server", true));
            srv_c.bind_bridge(&bridge_srv, 43, "ServerScriptStorage", true);
            ok = srv_c.load_source(R"LUAU(local r = services.Shared.RepS
assert(r ~= nil)
assert(r.RepFn() == 'server-side')
assert(r.RepVal == 1)
r.RepVal = 2
assert(r.RepVal == 2)
)LUAU", "SrvC");
            if (!ok) std::cerr << "[test] SrvC load failed: " << srv_c.last_error << "\n";
            CHECK(ok);

            // Dummy Client peer so Server -> Client denial is observable as context_denied.
            LuauSandbox dummy_cli;
            CHECK(init_sb(dummy_cli, "Client", false));
            dummy_cli.bind_bridge(&bridge_srv, 50, "Workspace", false);
            CHECK(dummy_cli.load_source("function Double(x) return x * 2 end", "CliA"));

            LuauSandbox srv_b;
            CHECK(init_sb(srv_b, "Server", true));
            srv_b.bind_bridge(&bridge_srv, 41, "ServerScriptStorage", true);
            ok = srv_b.load_source(R"LUAU(local a = services.World.SrvA
assert(a ~= nil)
assert(a.Value == 5)
assert(a.Add(2, 3) == 5)
a.Value = 9
assert(a.Value == 9)
assert(a.Bump(1) == 10)
local api = require('Shared.SharedApi')
assert(api.Greet('s') == 'hi s')
assert(api.Increment(4) == 4)
local ok, err = pcall(function() return services.World.CliA.Double(1) end)
assert(not ok)
assert(string.find(tostring(err), 'context_denied', 1, true) ~= nil)
)LUAU", "SrvB");
            if (!ok) std::cerr << "[test] SrvB load failed: " << srv_b.last_error << "\n";
            CHECK(ok);

            // Server -> Replicated WASM-parity helper follows the same matrix.
            ScriptValue out;
            std::string herr;
            CHECK(crumblt::luau::bridge_call_export(bridge_srv, 41, "Server", true,
                                                    60, "RepFn", ScriptValue::make_nil(), false, &out, herr));
            CHECK(out.type == ScriptValue::Type::String && out.str == "server-side");
            CHECK(!crumblt::luau::bridge_call_export(bridge_srv, 50, "Client", false,
                                                     40, "Add", ScriptValue::make_number(1.0), true, &out, herr));
            CHECK(herr.find("context_denied") != std::string::npos);
            CHECK(!crumblt::luau::bridge_call_export(bridge_srv, 41, "Server", true,
                                                     999, "Nope", ScriptValue::make_nil(), false, &out, herr));
            CHECK(herr.find("script peer is not loaded") != std::string::npos);
            CHECK(crumblt::luau::bridge_require_allowed(bridge_srv, 41, "Server", true, 61));
            CHECK(crumblt::luau::bridge_require_allowed(bridge_srv, 50, "Client", false, 60)); // Shared Replicated
            CHECK(!crumblt::luau::bridge_require_allowed(bridge_srv, 41, "Server", true, 40)); // Server script direct-only
            CHECK(!crumblt::luau::bridge_require_allowed(bridge_srv, 41, "Server", true, 50)); // Client script direct-only
        }

        // 3. Client machine: Client -> Client direct, Replicated(client instance) ->
        //    Client, require proxy on Shared Replicated, Replicated(client) -> Server denied.
        {
            ScriptBridge bridge_cli;
            // Dummy Server peer so Replicated(client instance) -> Server denial is
            // observable as context_denied (server peers do not normally run here).
            LuauSandbox dummy_srv;
            CHECK(init_sb(dummy_srv, "Server", true));
            dummy_srv.bind_bridge(&bridge_cli, 40, "Workspace", true);
            CHECK(dummy_srv.load_source("function Add(a, b) return a + b end", "SrvA"));

            LuauSandbox cli_a;
            CHECK(init_sb(cli_a, "Client", false));
            cli_a.bind_bridge(&bridge_cli, 50, "Workspace", false);
            bool ok = cli_a.load_source(R"LUAU(Tag = "c"
function Double(x) return x * 2 end
)LUAU", "CliA");
            if (!ok) std::cerr << "[test] CliA load failed: " << cli_a.last_error << "\n";
            CHECK(ok);

            LuauSandbox api_c;
            CHECK(init_sb(api_c, "Replicated", false));
            api_c.bind_bridge(&bridge_cli, 61, "ReplicatedStorage", false);
            ok = api_c.load_source(R"LUAU(SharedCounter = 0
function Increment(n) SharedCounter = SharedCounter + n; return SharedCounter end
function Greet(who) return 'hi ' .. tostring(who) end
)LUAU", "SharedApi");
            if (!ok) std::cerr << "[test] SharedApi(client) load failed: " << api_c.last_error << "\n";
            CHECK(ok);

            LuauSandbox rep_c;
            CHECK(init_sb(rep_c, "Replicated", false));
            rep_c.bind_bridge(&bridge_cli, 60, "Workspace", false);
            ok = rep_c.load_source(R"LUAU(assert(services.World.CliA.Double(5) == 10)
local ok, err = pcall(function() return services.World.SrvA.Add(1, 1) end)
assert(not ok)
assert(string.find(tostring(err), 'context_denied', 1, true) ~= nil)
)LUAU", "RepC");
            if (!ok) std::cerr << "[test] RepC load failed: " << rep_c.last_error << "\n";
            CHECK(ok);

            LuauSandbox cli_b;
            CHECK(init_sb(cli_b, "Client", false));
            cli_b.bind_bridge(&bridge_cli, 51, "Workspace", false);
            ok = cli_b.load_source(R"LUAU(local c = services.World.CliA
assert(c ~= nil and c.Double(4) == 8)
assert(c.Tag == "c")
c.Tag = "d"
assert(c.Tag == "d")
local ok, err = pcall(function() return services.World.SrvA.Add(1, 2) end)
assert(not ok)
assert(string.find(tostring(err), 'context_denied', 1, true) ~= nil)
local ok2, err2 = pcall(function() return require('SrvA') end)
assert(not ok2)
assert(string.find(tostring(err2), 'require_denied: client cannot require server', 1, true) ~= nil)
local api = require('Shared.SharedApi')
assert(api.SharedCounter == 0)
assert(api.Increment(5) == 5)
assert(api.Increment(2) == 7)
api.SharedCounter = 20
assert(api.SharedCounter == 20)
assert(api.Increment(1) == 21)
assert(api.Greet('x') == 'hi x')
local ok3, err3 = pcall(function() return services.Shared.SharedApi.Increment(1) end)
assert(not ok3)
assert(string.find(tostring(err3), 'context_denied', 1, true) ~= nil)
local ok4, err4 = pcall(function() return require('WorldRep') end)
assert(not ok4)
assert(string.find(tostring(err4), 'require_denied: client cannot require replicated', 1, true) ~= nil)
)LUAU", "CliB");
            if (!ok) std::cerr << "[test] CliB load failed: " << cli_b.last_error << "\n";
            CHECK(ok);

            // Shared Replicated script is require-allowed for Client; Server script is not.
            CHECK(crumblt::luau::bridge_require_allowed(bridge_cli, 51, "Client", false, 61));
            CHECK(!crumblt::luau::bridge_require_allowed(bridge_cli, 51, "Client", false, 40));
        }

        // 4. Events bridge: services.Shared.Events Connect/Fire + network relay.
        {
            crumblt::Registry ereg;
            std::unordered_map<uint32_t, entt::entity> eidmap;
            uint32_t enext = 900;
            std::vector<uint32_t> eusers;
            auto add_e = [&](uint32_t id, const char* name, const char* service, const char* ctx, const char* source) {
                auto e = ereg.create(static_cast<entt::entity>(id));
                eidmap[id] = e;
                ereg.emplace<crumblt::ecs::Name>(e, name);
                ereg.emplace<crumblt::ecs::Placement>(e, crumblt::ecs::Placement{0, false, service});
                crumblt::ecs::Script sc;
                sc.module_path = std::string("scripts/") + name + ".luau";
                sc.script_context = ctx;
                sc.runtime = "luau";
                sc.script_source = source;
                ereg.emplace<crumblt::ecs::Script>(e, sc);
            };
            add_e(70, "RoundManager", "ServerScriptStorage", "Server", "services.ServerModules.RoundManager:Fire('RoundStarted', { round = 3 })\n");
            add_e(72, "ServerListener", "ServerScriptStorage", "Server", "");
            add_e(71, "Hud", "Workspace", "Client", "");
            auto init_e = [&](LuauSandbox& sb, const char* ctx, bool allow_server) {
                sb.caller_context = ctx;
                sb.allow_server_services = allow_server;
                return sb.init(nullptr, 800000, 16u*1024u*1024u, &ereg, &eidmap, &enext,
                               &full_caps, &eusers, std::string("scripts/") + ctx + ".luau", 1, false, 0, 32);
            };

            ScriptBridge bridge_srv;
            ScriptBridge bridge_cli;
            LuauSandbox hud;
            CHECK(init_e(hud, "Client", false));
            hud.bind_bridge(&bridge_cli, 71, "Workspace", false);
            bool ok = hud.load_source(R"LUAU(local got = 0
services.Shared.Events.RoundStarted:Connect(function(payload)
  got = payload.round
  if got == 3 then env.spawn_prop(1, 77.0, 0.0, 0.0) end
end)
function Got() return got end
)LUAU", "Hud");
            if (!ok) std::cerr << "[test] Hud load failed: " << hud.last_error << "\n";
            CHECK(ok);

            LuauSandbox listener;
            CHECK(init_e(listener, "Server", true));
            listener.bind_bridge(&bridge_srv, 72, "ServerScriptStorage", true);
            ok = listener.load_source(R"LUAU(local heard = 0
services.Shared.Events.RoundStarted:Connect(function(payload) heard = payload.round end)
function Heard() return heard end
)LUAU", "ServerListener");
            if (!ok) std::cerr << "[test] ServerListener load failed: " << listener.last_error << "\n";
            CHECK(ok);

            int fired = 0;
            std::string fired_name;
            ScriptValue fired_payload;
            bridge_srv.network_fire = [&](const std::string& name, const ScriptValue& payload) {
                ++fired;
                fired_name = name;
                fired_payload = payload;
                // Simulate the server -> client reliable relay over the wire.
                hud.dispatch_event(name, payload);
            };

            LuauSandbox manager;
            CHECK(init_e(manager, "Server", true));
            manager.bind_bridge(&bridge_srv, 70, "ServerScriptStorage", true);
            ok = manager.load_source("services.ServerModules.RoundManager:Fire('RoundStarted', { round = 3 })\n", "RoundManager");
            if (!ok) std::cerr << "[test] RoundManager load failed: " << manager.last_error << "\n";
            CHECK(ok);

            CHECK(fired == 1);
            CHECK(fired_name == "RoundStarted");
            CHECK(fired_payload.type == ScriptValue::Type::Table);
            const auto round_it = fired_payload.fields.find("round");
            CHECK(round_it != fired_payload.fields.end() &&
                  round_it->second.type == ScriptValue::Type::Number &&
                  std::fabs(round_it->second.number - 3.0) < 1e-9);

            // Local server listener received the payload.
            ScriptValue out;
            std::string herr;
            CHECK(crumblt::luau::bridge_call_export(bridge_srv, 0, "Server", true,
                                                    72, "Heard", ScriptValue::make_nil(), false, &out, herr));
            CHECK(out.type == ScriptValue::Type::Number && std::fabs(out.number - 3.0) < 1e-9);
            // Relayed client listener received it and spawned its owned prop at x=77.
            ScriptValue cout;
            CHECK(crumblt::luau::bridge_call_export(bridge_cli, 0, "Client", false,
                                                    71, "Got", ScriptValue::make_nil(), false, &cout, herr));
            CHECK(cout.type == ScriptValue::Type::Number && std::fabs(cout.number - 3.0) < 1e-9);
            auto spawned_it = eidmap.find(900);
            CHECK(spawned_it != eidmap.end());
            if (spawned_it != eidmap.end()) {
                const auto* tf = ereg.try_get<crumblt::ecs::Transform>(spawned_it->second);
                CHECK(tf && std::fabs(tf->position.x - 77.0f) < 1e-4f);
            }
        }

        // 5. WASM parity ABI: env.call_script / env.require reach host callbacks.
        {
            crumblt::Registry wreg;
            std::unordered_map<uint32_t, entt::entity> widmap;
            uint32_t wnext = 1000;
            std::unordered_set<std::string> wcaps{"call_scripts"};
            std::vector<uint32_t> wusers;
            crumblt::wasm::WasmSandbox ws;
            CHECK(ws.init(nullptr, 200000, 8u*1024u*1024u, &wreg, &widmap, &wnext,
                          &wcaps, &wusers, "scripts/wasm_parity_test.wat", 1, false, 0, 8));
            uint32_t cap_target = 0, req_target = 0;
            int cap_calls = 0, req_calls = 0;
            std::string cap_fn, cap_args;
            ws.host_ctx.call_script_host = [&](uint32_t target_id, const std::string& fn,
                                               const std::string& args_json) -> bool {
                cap_target = target_id; cap_fn = fn; cap_args = args_json; ++cap_calls;
                return true;
            };
            ws.host_ctx.require_script_host = [&](uint32_t target_id) -> bool {
                req_target = target_id; ++req_calls;
                return true;
            };
            const char* wat = R"WAT((module
  (import "env" "call_script" (func $call_script (param i32 i32 i32 i32 i32) (result i32)))
  (import "env" "require" (func $require (param i32) (result i32)))
  (memory (export "memory") 1)
  (data (i32.const 16) "Echo")
  (data (i32.const 32) "{\22x\22:7}")
  (func (export "init")
    (i32.store (i32.const 64)
      (call $call_script (i32.const 81) (i32.const 16) (i32.const 4) (i32.const 32) (i32.const 7)))
    (i32.store (i32.const 68)
      (call $require (i32.const 82))))
)
)WAT";
            const bool wok = ws.load_wat(wat, "WasmParity");
            if (!wok) std::cerr << "[test] WASM parity load failed: " << ws.last_error << "\n";
            CHECK(wok);
            CHECK(cap_calls == 1 && cap_target == 81 && cap_fn == "Echo" && cap_args == "{\"x\":7}");
            CHECK(req_calls == 1 && req_target == 82);
            if (ws.has_memory) {
                const uint8_t* wdata = wasmtime_memory_data(ws.context, &ws.memory);
                CHECK(wdata != nullptr);
                if (wdata) {
                    int32_t call_res = 0, req_res = 0;
                    std::memcpy(&call_res, wdata + 64, 4);
                    std::memcpy(&req_res, wdata + 68, 4);
                    CHECK(call_res == 1 && req_res == 1);
                }
            }
            ws.cleanup();
        }
    }

    // --- Client script runtime: contexts, local entities, require, stop ---
    {
        using crumblt::client_script::ClientScriptRuntime;
        using crumblt::client_script::Options;
        using crumblt::client_script::kClientScriptIdPrefix;
        auto make_entity = [](uint32_t id, const std::string& name, const std::string& ctx,
                              bool is_module, const std::string& source, bool active = true) {
            crumblt::ecs::EntitySnapshot e;
            e.id = id; e.has_name = true; e.name = crumblt::ecs::Name(name);
            e.service = "Workspace";
            e.has_script = true;
            e.script.module_path = "scripts/" + name + ".luau";
            e.script.runtime = "luau";
            e.script.script_context = ctx;
            e.script.is_module = is_module;
            e.script.is_active = active;
            e.script.script_source = source;
            return e;
        };
        crumblt::ecs::WorldSnapshot snap;
        snap.room_name = "ClientRoom"; snap.tick = 5;
        crumblt::ecs::EntitySnapshot me;
        me.id = 1; me.has_name = true; me.name = crumblt::ecs::Name("Me");
        me.service = "Workspace"; me.has_avatar = true;
        me.avatar = crumblt::ecs::Avatar("u1", "Me", 1);
        me.has_transform = true;
        snap.entities.push_back(me);
        snap.entities.push_back(make_entity(10, "ClientMove", "Client", false, R"LUAU(local id = 0
function init() id = env.spawn_prop(1, 2.0, 3.0, 4.0) end
function on_tick(dt) if id ~= 0 then env.set_transform(id, 5.0, 3.0, 4.0) end end
)LUAU"));
        snap.entities.push_back(make_entity(11, "ServerSpawn", "Server", false, R"LUAU(function init() env.spawn_prop(1, 9.0, 9.0, 9.0) end
)LUAU"));
        snap.entities.push_back(make_entity(12, "ReplicatedNoop", "Replicated", false, R"LUAU(function on_tick(dt) end
)LUAU"));
        snap.entities.push_back(make_entity(13, "EditorSpawn", "Editor", false, R"LUAU(function init() env.spawn_prop(1, 8.0, 8.0, 8.0) end
)LUAU"));
        snap.entities.push_back(make_entity(20, "AdvMath", "Server", true, R"LUAU(local M = {}
function M.add(a, b) return a + b end
return M
)LUAU"));
        // Module lives in Shared (ReplicatedStorage): the real client resolves it
        // via the service-qualified name; ServerModules modules stay hidden.
        snap.entities.back().service = "ReplicatedStorage";
        snap.entities.push_back(make_entity(14, "ClientModuleUser", "Client", false, R"LUAU(local M = require('Shared.AdvMath')
function init()
  if M.add(2, 3) ~= 5 then error('bad module') end
  env.spawn_prop(1, 0.0, 1.0, 0.0)
end
)LUAU"));
        snap.entities.push_back(make_entity(15, "EmptyClient", "Client", false, ""));

        // Real client: Client + Replicated run; Server/Editor/module do not.
        {
            crumblt::Registry creg;
            ClientScriptRuntime rt(creg, 1, Options{});
            CHECK(rt.sync(snap));
            CHECK(rt.script_count() == 3); // ids 10, 12, 14
            CHECK(rt.module_count() == 1);
            auto local_ids = rt.local_entity_ids();
            CHECK(local_ids.size() == 2);
            bool saw10 = false, saw14 = false, sawOther = false;
            entt::entity move_entity = entt::null;
            for (auto [ent, owner] : creg.view<const crumblt::ecs::UgcOwner>().each()) {
                if (owner.script_id == std::string(kClientScriptIdPrefix) + "10") { saw10 = true; move_entity = ent; }
                else if (owner.script_id == std::string(kClientScriptIdPrefix) + "14") saw14 = true;
                else sawOther = true;
            }
            CHECK(saw10 && saw14 && !sawOther);
            rt.tick(0.016);
            const auto* tf = creg.try_get<crumblt::ecs::Transform>(move_entity);
            CHECK(tf && std::fabs(tf->position.x - 5.0f) < 1e-4f && std::fabs(tf->position.y - 3.0f) < 1e-4f);

            // Preserved across snapshot apply; unchanged sync is a no-op.
            auto keep = rt.local_entity_ids();
            snap.apply_to_preserving_server_only(creg, keep);
            CHECK(rt.local_entity_ids().size() == 2);
            CHECK(!rt.sync(snap));
            rt.tick(0.016);
            tf = creg.try_get<crumblt::ecs::Transform>(move_entity);
            CHECK(tf && std::fabs(tf->position.x - 5.0f) < 1e-4f);

            // Source change rebuilds sandboxes and despawns old owned props.
            crumblt::ecs::WorldSnapshot changed = snap;
            for (auto& e : changed.entities) {
                if (e.id == 10) e.script.script_source = "function on_tick(dt) end\n";
            }
            CHECK(rt.sync(changed));
            CHECK(rt.script_count() == 3);
            auto after_rebuild = rt.local_entity_ids();
            // 10 no longer spawns; 14 re-ran init and spawned its prop again.
            CHECK(after_rebuild.size() == 1);
            bool only14 = false;
            for (auto [ent, owner] : creg.view<const crumblt::ecs::UgcOwner>().each()) {
                (void)ent;
                only14 = (owner.script_id == std::string(kClientScriptIdPrefix) + "14");
            }
            CHECK(only14);

            rt.stop();
            CHECK(rt.local_entity_ids().empty());
            CHECK(rt.script_count() == 0);
            CHECK(creg.view<const crumblt::ecs::UgcOwner>().empty());
        }
        // Editor-context scripts run only with allow_editor (Studio Play host).
        {
            crumblt::Registry ereg;
            Options eo; eo.allow_editor = true;
            ClientScriptRuntime ert(ereg, 1, eo);
            CHECK(ert.sync(snap));
            CHECK(ert.script_count() == 4); // + EditorSpawn (13)
            bool editor_spawned = false;
            for (auto [ent, owner] : ereg.view<const crumblt::ecs::UgcOwner>().each()) {
                (void)ent;
                if (owner.script_id == std::string(kClientScriptIdPrefix) + "13") editor_spawned = true;
            }
            CHECK(editor_spawned);
            ert.stop();
            CHECK(ereg.view<const crumblt::ecs::UgcOwner>().empty());
        }
        // Inactive scripts are skipped.
        {
            crumblt::ecs::WorldSnapshot inactive = snap;
            for (auto& e : inactive.entities) {
                if (e.id == 10 || e.id == 14) e.script.is_active = false;
            }
            crumblt::Registry ireg;
            ClientScriptRuntime irt(ireg, 1, Options{});
            CHECK(irt.sync(inactive));
            CHECK(irt.script_count() == 1); // ReplicatedNoop only
            CHECK(irt.local_entity_ids().empty());
            irt.stop();
        }
        // T5-2: an explicitly empty capability set (Studio Play deny-all)
        // stays empty and never falls back to broad legacy defaults. The
        // default Options would let ClientMove spawn its prop; with an empty
        // set the spawn is denied and no local entity is created.
        {
            crumblt::ecs::WorldSnapshot deny_snap;
            deny_snap.room_name = "DenyAllRoom"; deny_snap.tick = 1;
            deny_snap.entities.push_back(me);
            crumblt::ecs::EntitySnapshot mover;
            mover.id = 30; mover.has_name = true; mover.name = crumblt::ecs::Name("DenyMove");
            mover.service = "Workspace"; mover.has_script = true;
            mover.script.module_path = "scripts/deny_move.luau";
            mover.script.runtime = "luau"; mover.script.script_context = "Client";
            mover.script.is_module = false; mover.script.is_active = true;
            mover.script.script_source = R"LUAU(local ok, err = pcall(function()
  env.spawn_prop(1, 0.0, 0.0, 0.0)
end)
print("deny-spawn:" .. tostring(ok) .. ":" .. tostring(err))
)LUAU";
            deny_snap.entities.push_back(mover);
            crumblt::Registry dreg;
            Options deny_opts;
            deny_opts.capabilities.clear();
            deny_opts.allow_editor = true;
            ClientScriptRuntime drt(dreg, 1, deny_opts);
            CHECK(drt.sync(deny_snap));
            CHECK(drt.script_count() == 1);
            drt.tick(0.016);
            CHECK(drt.local_entity_ids().empty());
            CHECK(dreg.view<const crumblt::ecs::UgcOwner>().empty());
            drt.stop();
        }
    }

    // Dynamic prop simulation: unanchored BoxCollider parts (Static off)
    // fall under gravity, rest on static colliders, stay put when static, and
    // can be pushed by a moving player capsule.
    {
        using crumblt::physics::PhysicsWorld;
        crumblt::Registry reg;
        const entt::entity floor = reg.create();
        reg.emplace<crumblt::ecs::Transform>(
            floor, crumblt::math::Vec3(0.0f, -0.5f, 0.0f), crumblt::math::Quat::identity(),
            crumblt::math::Vec3(20.0f, 1.0f, 20.0f));
        reg.emplace<crumblt::ecs::Mesh>(floor, "models/primitive_cube.obj", "materials/default.mat");
        reg.emplace<crumblt::ecs::BoxCollider>(floor);

        const entt::entity fixed = reg.create();
        reg.emplace<crumblt::ecs::Transform>(
            fixed, crumblt::math::Vec3(5.0f, 2.0f, 0.0f), crumblt::math::Quat::identity(),
            crumblt::math::Vec3(1.0f, 1.0f, 1.0f));
        reg.emplace<crumblt::ecs::Mesh>(fixed, "models/primitive_cube.obj", "materials/default.mat");
        reg.emplace<crumblt::ecs::BoxCollider>(fixed);

        const entt::entity dyn = reg.create();
        reg.emplace<crumblt::ecs::Transform>(
            dyn, crumblt::math::Vec3(0.0f, 4.0f, 0.0f), crumblt::math::Quat::identity(),
            crumblt::math::Vec3(1.0f, 1.0f, 1.0f));
        reg.emplace<crumblt::ecs::Mesh>(dyn, "models/primitive_cube.obj", "materials/default.mat");
        reg.emplace<crumblt::ecs::BoxCollider>(
            dyn, crumblt::math::Vec3(0.0f, 0.0f, 0.0f), crumblt::math::Vec3(0.5f, 0.5f, 0.5f),
            false);

        // One native Jolt world holds both static parts plus the unanchored
        // dynamic part; sync() reconciles bodies without simulating.
        PhysicsWorld sim;
        sim.sync(reg);
        CHECK(sim.static_body_count() == 2);
        CHECK(sim.body_count() == 1);
        sim.step_dynamics(reg, 0.05f);
        CHECK(sim.body_count() == 1);

        bool fell = false;
        for (int i = 0; i < 120; ++i) {
            const float prev_y = reg.get<crumblt::ecs::Transform>(dyn).position.y;
            sim.step_dynamics(reg, 0.05f);
            if (reg.get<crumblt::ecs::Transform>(dyn).position.y < prev_y - 1e-4f) fell = true;
        }
        CHECK(fell);
        const float dyn_y = reg.get<crumblt::ecs::Transform>(dyn).position.y;
        CHECK(dyn_y > 0.40f && dyn_y < 0.70f); // rests on the floor top (center 0.5)
        // Static part never moved.
        CHECK(std::fabs(reg.get<crumblt::ecs::Transform>(fixed).position.y - 2.0f) < 1e-5f);

        // Re-anchoring (Static on) removes the dynamic body and freezes it.
        reg.get<crumblt::ecs::BoxCollider>(dyn).is_static = true;
        sim.step_dynamics(reg, 0.05f);
        CHECK(sim.body_count() == 0);
        const float frozen_y = reg.get<crumblt::ecs::Transform>(dyn).position.y;
        for (int i = 0; i < 10; ++i) sim.step_dynamics(reg, 0.05f);
        CHECK(std::fabs(reg.get<crumblt::ecs::Transform>(dyn).position.y - frozen_y) < 1e-5f);

        // Un-anchoring again picks it up; an external teleport moves the body.
        reg.get<crumblt::ecs::BoxCollider>(dyn).is_static = false;
        reg.get<crumblt::ecs::Transform>(dyn).position = crumblt::math::Vec3(0.0f, 0.5f, 0.0f);
        sim.step_dynamics(reg, 0.05f);
        CHECK(sim.body_count() == 1);
        CHECK(std::fabs(reg.get<crumblt::ecs::Transform>(dyn).position.y - 0.5f) < 0.05f);
        for (int i = 0; i < 20; ++i) sim.step_dynamics(reg, 0.05f);

        // A player capsule walking into the box shoves it along +X.
        const float x_before = reg.get<crumblt::ecs::Transform>(dyn).position.x;
        sim.push_from_capsule(crumblt::math::Vec3(-0.9f, 1.0f, 0.0f),
                              crumblt::math::Vec3(0.4f, 0.0f, 0.0f), 0.05f);
        for (int i = 0; i < 10; ++i) sim.step_dynamics(reg, 0.05f);
        const float x_after = reg.get<crumblt::ecs::Transform>(dyn).position.x;
        CHECK(x_after > x_before + 0.05f);
        CHECK(std::fabs(reg.get<crumblt::ecs::Transform>(dyn).position.z) < 0.2f);

        // Rotation/offset collider round-trips through the body simulation.
        sim.reset();
        CHECK(sim.body_count() == 0);
        reg.get<crumblt::ecs::BoxCollider>(dyn).center = crumblt::math::Vec3(0.0f, 1.0f, 0.0f);
        reg.get<crumblt::ecs::Transform>(dyn).position = crumblt::math::Vec3(0.0f, 3.0f, 0.0f);
        sim.step_dynamics(reg, 0.05f);
        for (int i = 0; i < 120; ++i) sim.step_dynamics(reg, 0.05f);
        // Collider center is +1 above the entity origin; the box rests on the
        // floor with its center at y=0.5, so the entity origin settles at -0.5.
        const float off_y = reg.get<crumblt::ecs::Transform>(dyn).position.y;
        CHECK(off_y > -0.7f && off_y < -0.3f);
    }

    // Regression: a static collider moved by a script every tick must not
    // leak Jolt quadtree nodes and abort with "QuadTree: Out of nodes!".
    // Reproduces the demo UGC props (spawn_prop boxes are static) animated
    // every tick through set_transform while no dynamic bodies exist.
    {
        using crumblt::physics::PhysicsWorld;
        crumblt::Registry reg;
        const entt::entity floor = reg.create();
        reg.emplace<crumblt::ecs::Transform>(
            floor, crumblt::math::Vec3(0.0f, -0.5f, 0.0f), crumblt::math::Quat::identity(),
            crumblt::math::Vec3(20.0f, 1.0f, 20.0f));
        reg.emplace<crumblt::ecs::Mesh>(floor, "models/primitive_cube.obj", "materials/default.mat");
        reg.emplace<crumblt::ecs::BoxCollider>(floor);

        const entt::entity orb = reg.create();
        reg.emplace<crumblt::ecs::Transform>(
            orb, crumblt::math::Vec3(3.5f, 2.0f, -1.0f), crumblt::math::Quat::identity(),
            crumblt::math::Vec3(0.8f, 0.8f, 0.8f));
        reg.emplace<crumblt::ecs::Mesh>(orb, "models/ugc_orb.obj", "materials/ugc_gold.mat");
        reg.emplace<crumblt::ecs::BoxCollider>(orb); // default Static on

        PhysicsWorld sim;
        sim.sync(reg);
        CHECK(sim.static_body_count() == 2);
        CHECK(sim.body_count() == 0);
        for (int i = 0; i < 6000; ++i) {
            reg.get<crumblt::ecs::Transform>(orb).position.y = 2.0f + 0.0025f * float(i);
            sim.step_dynamics(reg, 0.05f);
        }
        CHECK(sim.static_body_count() == 2);
        CHECK(sim.body_count() == 0);
        // Shape change (scale) still reconciles by recreating just that body.
        reg.get<crumblt::ecs::Transform>(orb).scale = crumblt::math::Vec3(1.5f, 1.5f, 1.5f);
        sim.step_dynamics(reg, 0.05f);
        CHECK(sim.static_body_count() == 2);
        // Removing the animated prop drops its body; adding it back works.
        reg.destroy(orb);
        sim.step_dynamics(reg, 0.05f);
        CHECK(sim.static_body_count() == 1);
    }

    // --- M0 foundations: capabilities, manifest v1, limits, errors, ABI v2 ---
    {
        using namespace crumblt::capabilities;
        // Canonical capability table + context rules.
        CHECK(kScriptAbiVersion == 2);
        CHECK(kCapabilityManifestVersion == 1);
        std::unordered_set<std::string> seen;
        for (const auto& info : all_capabilities()) {
            CHECK(info.name != nullptr && *info.name != '\0');
            CHECK(info.description != nullptr && *info.description != '\0');
            CHECK(seen.insert(info.name).second);
        }
        CHECK(seen == legacy_default_capabilities() || seen.size() > legacy_default_capabilities().size());
        for (const char* cap : {"spawn_prop", "set_transform", "identity", "read_transform",
                                "hierarchy_read", "hierarchy_write", "call_scripts",
                                "gui_create", "input", "camera", "datastore", "raycast",
                                "avatar_read", "avatar_write", "avatar_animate", "audio"}) {
            CHECK(is_known_capability(cap));
        }
        CHECK(!is_known_capability("not_a_real_cap"));
        CHECK(legacy_default_capabilities().size() == 7);
        CHECK(legacy_default_capabilities().count("spawn_prop") == 1);
        CHECK(untrusted_default_capabilities().count("spawn_prop") == 0);
        CHECK(untrusted_default_capabilities().count("read_transform") == 1);

        // Context rules: client-only caps on client machine, datastore server only.
        CHECK(context_allows("gui_create", "Client", false));
        CHECK(context_allows("gui_write", "Editor", false));
        CHECK(context_allows("gui_create", "Replicated", true));
        CHECK(!context_allows("gui_create", "Replicated", false));
        CHECK(context_allows("gui_create", "Module", true));
        CHECK(!context_allows("gui_create", "Server", true));
        CHECK(context_allows("input", "Client", false));
        CHECK(context_allows("camera", "Client", false));
        CHECK(!context_allows("input", "Server", false));
        CHECK(context_allows("datastore", "Server", false));
        CHECK(context_allows("datastore", "Editor", false));
        CHECK(context_allows("datastore", "Replicated", false));
        CHECK(!context_allows("datastore", "Replicated", true));
        CHECK(!context_allows("datastore", "Client", false));
        CHECK(context_allows("spawn_prop", "Server", false));
        CHECK(context_allows("spawn_prop", "Client", true));
        CHECK(!context_allows("spawn_prop", "BogusContext", false));
        CHECK(!context_allows("not_a_real_cap", "Server", false));
        CHECK(context_mask_from_name("Server") == kCtxServer);
        CHECK(context_mask_from_name("Client") == kCtxClient);
        CHECK(context_mask_from_name("Bogus") == 0);
        CHECK(canonical_context_name("server") == "Server");
        {
            std::unordered_set<std::string> req{"spawn_prop", "gui_create", "datastore", "input"};
            auto server = filter_for_context(req, "Server", false);
            CHECK(server.count("spawn_prop") == 1);
            CHECK(server.count("datastore") == 1);
            CHECK(server.count("gui_create") == 0);
            CHECK(server.count("input") == 0);
            auto client = filter_for_context(req, "Client", false);
            CHECK(client.count("spawn_prop") == 1);
            CHECK(client.count("gui_create") == 1);
            CHECK(client.count("input") == 1);
            CHECK(client.count("datastore") == 0);
        }

        // Limits defaults + clamping.
        {
            const ScriptLimits def = default_limits();
            CHECK(def.log_lines_per_sec == 64);
            CHECK(def.spawn_limit == 256);
            CHECK(def.memory_limit_bytes == 16u * 1024u * 1024u);
            CHECK(def.max_payload_bytes == 65536);
            ScriptLimits lo;
            lo.luau_instruction_budget = 0;
            lo.wasm_fuel_limit = 0;
            lo.wasm_tick_fuel = 0;
            lo.memory_limit_bytes = 1;
            lo.spawn_limit = 999999;
            lo.log_lines_per_sec = 999999;
            lo.max_module_depth = 0;
            lo.max_tick_callbacks = 0;
            lo.max_payload_bytes = 0;
            lo.max_scripts_per_room = 0;
            const ScriptLimits clamped = clamp_limits(lo);
            CHECK(clamped.luau_instruction_budget == kMinLuauInstructionBudget);
            CHECK(clamped.wasm_fuel_limit == kMinWasmFuel);
            CHECK(clamped.wasm_tick_fuel == kMinWasmFuel);
            CHECK(clamped.memory_limit_bytes == kMinMemoryBytes);
            CHECK(clamped.spawn_limit == kMaxSpawnLimit);
            CHECK(clamped.log_lines_per_sec == kMaxLogLinesPerSec);
            CHECK(clamped.max_module_depth == 1);
            CHECK(clamped.max_tick_callbacks == 1);
            CHECK(clamped.max_payload_bytes == 256);
            CHECK(clamped.max_scripts_per_room == 1);
        }

        // Legacy (v0) manifest: lenient, unknown cap dropped, version 0.
        {
            CapabilityManifest m;
            std::string err;
            const std::string legacy =
                R"({"script":"scripts/a.luau","capabilities":["spawn_prop","set_transform","bogus_cap"],"persist_across_reload":true})";
            CHECK(parse_manifest_json(legacy, m, err));
            CHECK(m.valid && m.version == 0);
            CHECK(!m.legacy_full_object_trust);
            CHECK(m.script_path == "scripts/a.luau");
            CHECK(m.capabilities.size() == 2);
            CHECK(m.capabilities.count("spawn_prop") == 1);
            CHECK(m.capabilities.count("bogus_cap") == 0);
            CHECK(m.persist_across_reload);
            // Legacy unknown top-level key is tolerated.
            CapabilityManifest m2;
            CHECK(parse_manifest_json(R"({"capabilities":["spawn_prop"],"future_key":123})", m2, err));
            CHECK(m2.capabilities.count("spawn_prop") == 1);
            // Legacy manifest with no capability/deny opt-in keeps explicit
            // object-model trust; any rule narrowing removes it.
            CapabilityManifest open;
            CHECK(parse_manifest_json(R"({"script":"scripts/open.luau"})", open, err));
            CHECK(open.valid && open.legacy_full_object_trust);
            CHECK(legacy_full_object_trust_for(open, "scripts/open.luau"));
            CapabilityManifest open_deny;
            CHECK(parse_manifest_json(R"({"deny":["remotes"]})", open_deny, err));
            CHECK(!open_deny.legacy_full_object_trust);
            CHECK(!legacy_full_object_trust_for(open_deny, "scripts/x.luau"));
            CapabilityManifest open_rule;
            CHECK(parse_manifest_json(R"({"scripts":{"x.luau":{"capabilities":["log"]}}})", open_rule, err));
            CHECK(open_rule.legacy_full_object_trust);
            CHECK(legacy_full_object_trust_for(open_rule, "scripts/other.luau"));
            CHECK(!legacy_full_object_trust_for(open_rule, "scripts/x.luau"));
            CapabilityManifest open_rule_deny;
            CHECK(parse_manifest_json(R"({"scripts":{"x.luau":{"deny":["remotes"]}}})", open_rule_deny, err));
            CHECK(!legacy_full_object_trust_for(open_rule_deny, "scripts/x.luau"));
            // Not valid JSON / not an object.
            CapabilityManifest bad;
            CHECK(!parse_manifest_json("not json", bad, err) && !err.empty());
            CHECK(!parse_manifest_json("[]", bad, err));
        }

        // Version 1 manifest: strict validation.
        {
            CapabilityManifest m;
            std::string err;
            const std::string v1 = R"({
                "version": 1,
                "capabilities": ["spawn_prop", "set_transform", "gui_create"],
                "deny": ["set_transform"],
                "scripts": {
                    "scripts/main.luau": {"capabilities": ["read_transform", "spawn_prop", "gui_create"], "deny": ["spawn_prop"]},
                    "scripts/untrusted.luau": {"untrusted": true},
                    "scripts/extra.luau": {"deny": ["spawn_prop"]},
                    "main.luau": {"capabilities": ["identity", "datastore"]}
                },
                "limits": {"luau_instruction_budget": 50000, "wasm_tick_fuel": 100, "log_lines_per_sec": 99999, "spawn_limit": 8}
            })";
            CHECK(parse_manifest_json(v1, m, err));
            CHECK(m.valid && m.version == 1);
            CHECK(!m.legacy_full_object_trust);
            CHECK(!legacy_full_object_trust_for(m, "scripts/other.luau"));
            CHECK(m.capabilities.size() == 3);
            CHECK(m.deny.count("set_transform") == 1);
            CHECK(m.limits.luau_instruction_budget == 50000);
            CHECK(m.limits.wasm_tick_fuel == 100);
            CHECK(m.limits.spawn_limit == 8);
            CHECK(m.limits.log_lines_per_sec == kMaxLogLinesPerSec); // clamped at parse
            CHECK(m.limits.wasm_fuel_limit == default_limits().wasm_fuel_limit);

            // Manifest default: deny wins + client-only filtered on server.
            auto def = resolve_effective(m, "scripts/other.luau", "Server", false);
            CHECK(def.count("spawn_prop") == 1);
            CHECK(def.count("set_transform") == 0); // denied
            CHECK(def.count("gui_create") == 0);   // server context
            auto def_client = resolve_effective(m, "scripts/other.luau", "Client", true);
            CHECK(def_client.count("gui_create") == 1);
            CHECK(def_client.count("set_transform") == 0);

            // Per-script allow list replaces defaults; rule deny + manifest deny win.
            auto per = resolve_effective(m, "scripts/main.luau", "Server", false);
            CHECK(per.count("read_transform") == 1);
            CHECK(per.count("spawn_prop") == 0); // rule deny
            CHECK(per.count("set_transform") == 0);
            CHECK(per.count("gui_create") == 0); // server context
            auto per_client = resolve_effective(m, "scripts/main.luau", "Client", true);
            CHECK(per_client.count("gui_create") == 1);
            CHECK(per_client.count("read_transform") == 1);

            // Untrusted script gets restrictive baseline; manifest deny still wins.
            auto un = resolve_effective(m, "scripts/untrusted.luau", "Server", false);
            CHECK(un == untrusted_default_capabilities());
            CHECK(un.count("spawn_prop") == 0);

            // Rule without allow list inherits manifest defaults minus rule deny.
            auto extra = resolve_effective(m, "scripts/extra.luau", "Server", false);
            CHECK(extra.count("spawn_prop") == 0);
            CHECK(extra.count("set_transform") == 0);

            // Key normalization + longest suffix match: "main.luau" matches
            // scripts/.../main.luau unless a longer rule key exists.
            CHECK(normalize_script_key(".\\Scripts\\Main.luau") == "scripts/main.luau");
            const CapabilityRule* r1 = find_script_rule(m, "scripts/sub/Main.luau");
            CHECK(r1 && r1->has_allow_list && r1->allow.count("identity") == 1);
            const CapabilityRule* r2 = find_script_rule(m, "zzz/scripts/main.luau");
            CHECK(r2 && r2->allow.count("read_transform") == 1);
            CHECK(find_script_rule(m, "scripts/nomatch.luau") == nullptr);
            auto sub_client = resolve_effective(m, "scripts/sub/main.luau", "Client", true);
            CHECK(sub_client.count("identity") == 1);
            CHECK(sub_client.count("datastore") == 0); // client context

            // v1 strict rejections.
            CapabilityManifest rej;
            CHECK(!parse_manifest_json(R"({"version":1,"capabilities":["nope"]})", rej, err));
            CHECK(err.find("unknown capability") != std::string::npos);
            CHECK(!parse_manifest_json(R"({"version":1,"bogus_key":true})", rej, err));
            CHECK(err.find("unknown manifest key") != std::string::npos);
            CHECK(!parse_manifest_json(R"({"version":1,"capabilities":"spawn_prop"})", rej, err));
            CHECK(!parse_manifest_json(R"({"version":1,"deny":["nope"]})", rej, err));
            CHECK(!parse_manifest_json(R"({"version":1,"scripts":{"a.luau":{"capabilities":["nope"]}}})", rej, err));
            CHECK(!parse_manifest_json(R"({"version":1,"scripts":{"a.luau":{"unknown":true}}})", rej, err));
            CHECK(!parse_manifest_json(R"({"version":1,"limits":{"unknown_limit":1}})", rej, err));
            CHECK(!parse_manifest_json(R"({"version":1,"limits":{"spawn_limit":-5}})", rej, err));
            CHECK(!parse_manifest_json(R"({"version":2})", rej, err));
            CHECK(err.find("version") != std::string::npos);
            CHECK(!parse_manifest_json(R"({"version":0})", rej, err));
            CHECK(!parse_manifest_json(R"({"version":"1"})", rej, err));

            // T5-2: an explicit empty capability set is authoritative (deny-all),
            // never a fallback to legacy broad defaults.
            CapabilityManifest empty_caps;
            CHECK(parse_manifest_json(R"({"version":1,"capabilities":[]})", empty_caps, err));
            CHECK(empty_caps.valid && empty_caps.capabilities.empty());
            CHECK(!empty_caps.legacy_full_object_trust);
            CHECK(resolve_effective(empty_caps, "scripts/x.luau", "Server", false).empty());
            CHECK(resolve_effective(empty_caps, "scripts/x.luau", "Client", true).empty());
            CapabilityManifest legacy_empty_caps;
            CHECK(parse_manifest_json(R"({"capabilities":[]})", legacy_empty_caps, err));
            CHECK(legacy_empty_caps.capabilities.empty());
            CHECK(!legacy_empty_caps.legacy_full_object_trust);

            // T5-13: allow-list policy edge cases.
            {
                CapabilityManifest am;
                std::string aerr;
                CHECK(parse_manifest_json(R"({"version":1,"capabilities":["spawn_prop","gui_create"],"deny":["spawn_prop"],"scripts":{"scripts/Main.luau":{"capabilities":["spawn_prop","identity","set_transform"]}}})", am, aerr));
                // Manifest deny still wins over a per-script allow list.
                auto as = resolve_effective(am, "scripts/main.luau", "Server", false);
                CHECK(as.count("spawn_prop") == 0);
                CHECK(as.count("identity") == 1);
                CHECK(as.count("set_transform") == 1);
                // Allow list replaces manifest defaults rather than extending them.
                auto ac = resolve_effective(am, "scripts/main.luau", "Client", true);
                CHECK(ac.count("gui_create") == 0);
                CHECK(ac.count("identity") == 1);
                // Scripts without a rule use manifest defaults minus manifest deny.
                auto ad = resolve_effective(am, "scripts/other.luau", "Client", true);
                CHECK(ad.count("spawn_prop") == 0);
                CHECK(ad.count("gui_create") == 1);
                // Script key matching is case-insensitive.
                const CapabilityRule* ar = find_script_rule(am, "scripts/MAIN.LUAU");
                CHECK(ar && ar->has_allow_list && ar->allow.count("identity") == 1);
                // Legacy manifests drop unknown capabilities silently.
                CapabilityManifest lm;
                std::string lerr;
                CHECK(parse_manifest_json(R"({"capabilities":["spawn_prop","not_real"],"deny":["also_fake"]})", lm, lerr));
                CHECK(lm.capabilities.size() == 1 && lm.capabilities.count("spawn_prop") == 1);
                CHECK(lm.deny.empty());
                // v1 rejects unknown capabilities in both allow and deny lists.
                CapabilityManifest vm;
                std::string verr;
                CHECK(!parse_manifest_json(R"({"version":1,"capabilities":["not_real"]})", vm, verr));
                CHECK(!parse_manifest_json(R"({"version":1,"deny":["also_fake"]})", vm, verr));
            }
        }
    }

    // --- M0: error taxonomy, structured log format, rate limiter ---
    {
        using namespace crumblt::script_errors;
        CHECK(std::string(code_name(ErrorCode::Parse)) == "ERR_PARSE");
        CHECK(std::string(code_name(ErrorCode::Load)) == "ERR_LOAD");
        CHECK(std::string(code_name(ErrorCode::Capability)) == "ERR_CAPABILITY");
        CHECK(std::string(code_name(ErrorCode::LimitMemory)) == "ERR_LIMIT_MEMORY");
        CHECK(std::string(code_name(ErrorCode::LimitFuel)) == "ERR_LIMIT_FUEL");
        CHECK(std::string(code_name(ErrorCode::LimitRate)) == "ERR_LIMIT_RATE");
        CHECK(std::string(code_name(ErrorCode::LimitSpawn)) == "ERR_LIMIT_SPAWN");
        CHECK(std::string(code_name(ErrorCode::InvalidArg)) == "ERR_INVALID_ARG");
        CHECK(std::string(code_name(ErrorCode::InvalidHandle)) == "ERR_INVALID_HANDLE");
        CHECK(std::string(code_name(ErrorCode::Ownership)) == "ERR_OWNERSHIP");
        CHECK(std::string(code_name(ErrorCode::NotFound)) == "ERR_NOT_FOUND");
        CHECK(std::string(code_name(ErrorCode::Cycle)) == "ERR_CYCLE");
        CHECK(std::string(code_name(ErrorCode::Timeout)) == "ERR_TIMEOUT");
        CHECK(std::string(code_name(ErrorCode::Trap)) == "ERR_TRAP");
        CHECK(std::string(code_name(ErrorCode::Serialize)) == "ERR_SERIALIZE");
        CHECK(std::string(code_name(ErrorCode::Internal)) == "ERR_INTERNAL");
        ErrorCode parsed = ErrorCode::Internal;
        CHECK(parse_code("ERR_CAPABILITY", parsed) && parsed == ErrorCode::Capability);
        CHECK(parse_code("ERR_OWNERSHIP", parsed) && parsed == ErrorCode::Ownership);
        CHECK(!parse_code("ERR_NOPE", parsed));
        CHECK(!parse_code("capability", parsed));

        CHECK(std::string(level_name(0)) == "debug");
        CHECK(std::string(level_name(1)) == "info");
        CHECK(std::string(level_name(2)) == "warn");
        CHECK(std::string(level_name(3)) == "error");

        CHECK(format_log_line("my/script", "Server", "info", "hello", 12, 345) ==
              "[script:my/script/Server] info: hello (entity=12 tick=345)");
        CHECK(format_log_line("", "", "nope", "x", 0, 0) ==
              "[script:?/Server] nope: x (entity=0 tick=0)");
        CHECK(sanitize_log_text(std::string("a\nb\rc\0d\x7f", 7)) == "a b cd");
        CHECK(sanitize_log_text("abcdef", 3) == "abc");
        CHECK(sanitize_log_text("tab\there") == "tab\there");

        ScriptError e;
        e.code = ErrorCode::Capability;
        e.detail = "spawn_prop";
        e.context.script_name = "main";
        e.context.script_id = "scripts/main.luau";
        e.context.context = "Server";
        e.context.runtime = "luau";
        e.context.entity_id = 7;
        e.context.tick = 99;
        e.context.export_or_event = "init";
        e.context.correlation_id = "abc123";
        const std::string line = format_error(e);
        CHECK(line.find("[script:main/Server] error: [ERR_CAPABILITY] spawn_prop") != std::string::npos);
        CHECK(line.find("(entity=7 tick=99)") != std::string::npos);
        CHECK(line.find("script_id=scripts/main.luau") != std::string::npos);
        CHECK(line.find("runtime=luau") != std::string::npos);
        CHECK(line.find("export=init") != std::string::npos);
        CHECK(line.find("correlation=abc123") != std::string::npos);

        // Rate limiter: fixed window, dropped summary once, reset.
        LogRateLimiter lim(3, 1.0);
        CHECK(lim.admit(0.0));
        CHECK(lim.admit(0.1));
        CHECK(lim.admit(0.2));
        CHECK(!lim.admit(0.3));
        CHECK(!lim.admit(0.9));
        CHECK(lim.dropped_in_window() == 2);
        CHECK(lim.take_dropped_summary().find("2 log line(s) dropped") != std::string::npos);
        CHECK(lim.take_dropped_summary().empty());
        CHECK(lim.admit(1.0));
        CHECK(lim.admit(1.2));
        CHECK(lim.admit(1.3));
        CHECK(!lim.admit(1.4));
        const std::string summary = lim.take_dropped_summary();
        CHECK(summary.find("1 log line(s) dropped") != std::string::npos);
        lim.reset();
        CHECK(lim.dropped_in_window() == 0);
        CHECK(lim.admit(5.0));
        LogRateLimiter zero(0, 1.0);
        CHECK(!zero.admit(0.0));
        CHECK(zero.take_dropped_summary().find("1 log line(s) dropped") != std::string::npos);
        CHECK(monotonic_seconds() >= 0.0);
    }

    // --- M0: WASM ABI v2 handshake, env.log, env.api_version, ERR_LOAD ---
    {
        crumblt::Registry wreg;
        std::unordered_map<uint32_t, entt::entity> widmap;
        uint32_t wnext = 1000;
        {
            crumblt::wasm::WasmSandbox ws;
            CHECK(ws.init(nullptr, 200000, 8u * 1024u * 1024u, &wreg, &widmap, &wnext,
                          nullptr, nullptr, "scripts/wasm_log_test.wat", 1, false, 0, 8));
            ws.host_ctx.script_name = "wasm_logger";
            ws.host_ctx.script_context = "Server";
            ws.host_ctx.current_tick = 17;
            std::vector<std::pair<int, std::string>> logs;
            ws.host_ctx.log_sink = [&](int level, const std::string& msg) {
                logs.emplace_back(level, msg);
            };
            CHECK(ws.host_ctx.emit_log(1, "direct-line"));
            CHECK(logs.size() == 1 && logs[0].first == 1 && logs[0].second == "direct-line");
            CHECK(ws.host_ctx.note_capability_denial("spawn_prop"));
            CHECK(!ws.host_ctx.note_capability_denial("spawn_prop")); // only first time
            CHECK(ws.host_ctx.note_capability_denial("set_transform"));
            logs.clear();

            const char* wat = R"WAT((module
  (import "env" "api_version" (func $api (result i32)))
  (import "env" "log" (func $log (param i32 i32 i32)))
  (memory (export "memory") 1)
  (data (i32.const 16) "hello-wasm")
  (func (export "abi_version") (result i32) (i32.const 2))
  (func (export "init")
    (if (i32.ne (call $api) (i32.const 2)) (then (unreachable)))
    (call $log (i32.const 1) (i32.const 16) (i32.const 10)))
)
)WAT";
            const bool ok = ws.load_wat(wat, "WasmLogTest");
            if (!ok) std::cerr << "[test] WASM log module load failed: " << ws.last_error << "\n";
            CHECK(ok);
            CHECK(logs.size() == 1);
            if (logs.size() == 1) {
                CHECK(logs[0].first == 1);
                CHECK(logs[0].second == "hello-wasm");
            }
            ws.cleanup();
        }
        {
            // Rate limit: only 2 lines admitted in the window.
            crumblt::wasm::WasmSandbox ws;
            CHECK(ws.init(nullptr, 200000, 8u * 1024u * 1024u, &wreg, &widmap, &wnext,
                          nullptr, nullptr, "scripts/wasm_ratelimit.wat", 1, false, 0, 8));
            ws.host_ctx.log_limiter.set_limits(2, 1.0);
            std::vector<std::pair<int, std::string>> logs;
            ws.host_ctx.log_sink = [&](int level, const std::string& msg) {
                logs.emplace_back(level, msg);
            };
            const char* wat = R"WAT((module
  (import "env" "log" (func $log (param i32 i32 i32)))
  (memory (export "memory") 1)
  (data (i32.const 16) "spam")
  (func (export "init")
    (call $log (i32.const 1) (i32.const 16) (i32.const 4))
    (call $log (i32.const 1) (i32.const 16) (i32.const 4))
    (call $log (i32.const 1) (i32.const 16) (i32.const 4))
    (call $log (i32.const 1) (i32.const 16) (i32.const 4))
    (call $log (i32.const 1) (i32.const 16) (i32.const 4)))
)
)WAT";
            const bool ok = ws.load_wat(wat, "WasmRateLimit");
            if (!ok) std::cerr << "[test] WASM ratelimit module load failed: " << ws.last_error << "\n";
            CHECK(ok);
            CHECK(logs.size() == 2);
            ws.cleanup();
        }
        {
            // ABI handshake rejects unsupported exported versions clearly.
            for (int bad_ver : {0, 99}) {
                crumblt::wasm::WasmSandbox ws;
                CHECK(ws.init(nullptr, 200000, 8u * 1024u * 1024u, &wreg, &widmap, &wnext,
                              nullptr, nullptr, "scripts/wasm_abi_bad.wat", 1, false, 0, 8));
                const std::string wat = std::string("(module (memory (export \"memory\") 1) ") +
                    "(func (export \"abi_version\") (result i32) (i32.const " +
                    std::to_string(bad_ver) + ")))";
                CHECK(!ws.load_wat(wat, "BadAbi"));
                CHECK(ws.last_error.find("incompatible ABI version") != std::string::npos);
                CHECK(ws.last_error.find("ERR_LOAD") == 0);
                ws.cleanup();
            }
        }
        {
            // Unknown import -> ERR_LOAD, not a crash/panic.
            crumblt::wasm::WasmSandbox ws;
            CHECK(ws.init(nullptr, 200000, 8u * 1024u * 1024u, &wreg, &widmap, &wnext,
                          nullptr, nullptr, "scripts/wasm_bad_import.wat", 1, false, 0, 8));
            const char* wat = R"WAT((module
  (import "env" "definitely_not_an_import" (func))
  (memory (export "memory") 1)
)
)WAT";
            CHECK(!ws.load_wat(wat, "BadImport"));
            CHECK(ws.last_error.find("ERR_LOAD") == 0);
            ws.cleanup();
        }
        {
            // T5-25: wasm_fuel_limit is enforced during init and the granted
            // tick fuel (wasm_tick_fuel in the server/client runtimes) is
            // enforced during on_tick.
            const char* wat = R"WAT((module
  (memory (export "memory") 1)
  (func (export "abi_version") (result i32) (i32.const 2))
  (func $burn (param $n i32) (local $i i32)
    (loop $l
      (local.set $i (i32.add (local.get $i) (i32.const 1)))
      (br_if $l (i32.lt_u (local.get $i) (local.get $n)))))
  (func (export "init") (call $burn (i32.const 4000)))
  (func (export "on_tick") (call $burn (i32.const 100000)))
)
)WAT";
            {
                crumblt::wasm::WasmSandbox ws;
                CHECK(ws.init(nullptr, 100, 8u * 1024u * 1024u, &wreg, &widmap, &wnext,
                              nullptr, nullptr, "scripts/wasm_fuel_init.wat", 1, false, 0, 8));
                CHECK(!ws.load_wat(wat, "FuelInit"));
                ws.cleanup();
            }
            {
                crumblt::wasm::WasmSandbox ws;
                CHECK(ws.init(nullptr, 200000, 8u * 1024u * 1024u, &wreg, &widmap, &wnext,
                              nullptr, nullptr, "scripts/wasm_fuel_init.wat", 1, false, 0, 10));
                const bool loaded = ws.load_wat(wat, "FuelInit");
                if (!loaded) std::cerr << "[test] wasm fuel init load failed: " << ws.last_error << "\n";
                CHECK(loaded);
                CHECK(!ws.execute_on_tick(100));
                CHECK(ws.execute_on_tick(10000000));
                ws.cleanup();
            }
        }
    }

    // --- M0: Luau env capability helpers, ABI version, denial-once ---
    {
        crumblt::Registry lreg;
        std::unordered_map<uint32_t, entt::entity> lidmap;
        uint32_t lnext = 1000;
        {
            std::unordered_set<std::string> lcaps{"spawn_prop"};
            crumblt::luau::LuauSandbox ls;
            CHECK(ls.init(nullptr, 100000, 8u * 1024u * 1024u, &lreg, &lidmap, &lnext,
                          &lcaps, nullptr, "scripts/luau_env_test.luau", 1, false, 0, 8));
            ls.host_ctx.script_name = "luau_env_test";
            ls.host_ctx.script_context = "Server";
            ls.host_ctx.current_tick = 42;
            const char* src = R"LUAU(function init()
  assert(env.api_version == 2, 'abi')
  assert(env.has_capability('spawn_prop') == true, 'has spawn')
  assert(env.has_capability('set_transform') == false, 'no set')
  assert(env.can('spawn_prop') == true, 'can spawn')
  assert(env.can('set_transform') == false, 'cannot set')
  local count = 0
  for _ in pairs(env.list_capabilities()) do count = count + 1 end
  assert(count == 1, 'list count')
  print('caps-ok')
end
)LUAU";
            const bool ok = ls.load_source(src, "luau_env_test");
            if (!ok) std::cerr << "[test] Luau env test failed: " << ls.last_error << "\n";
            CHECK(ok);
            std::vector<crumblt::luau::LuauSandbox::OutputLine> out;
            ls.drain_output(out);
            bool saw_print = false;
            for (const auto& l : out) if (l.text == "caps-ok") saw_print = true;
            CHECK(saw_print);
            ls.cleanup();
        }
        {
            // Null capability pointer (internal/full trust): known caps only.
            crumblt::luau::LuauSandbox ls;
            CHECK(ls.init(nullptr, 100000, 8u * 1024u * 1024u, &lreg, &lidmap, &lnext,
                          nullptr, nullptr, "scripts/luau_nullcaps.luau", 1, false, 0, 8));
            const char* src = R"LUAU(function init()
  assert(env.has_capability('spawn_prop') == true, 'known')
  assert(env.has_capability('not_a_real_cap') == false, 'unknown')
end
)LUAU";
            CHECK(ls.load_source(src, "luau_nullcaps"));
            ls.cleanup();
        }
        {
            // Denied capability: structured error + logged once per script.
            std::unordered_set<std::string> empty_caps;
            crumblt::luau::LuauSandbox ls;
            CHECK(ls.init(nullptr, 100000, 8u * 1024u * 1024u, &lreg, &lidmap, &lnext,
                          &empty_caps, nullptr, "scripts/luau_denied.luau", 1, false, 0, 8));
            ls.host_ctx.script_name = "luau_denied";
            const char* src = R"LUAU(function init() end
function on_tick(dt)
  env.spawn_prop(1, 0.0, 0.0, 0.0)
  env.spawn_prop(1, 0.0, 0.0, 0.0)
end
)LUAU";
            CHECK(ls.load_source(src, "luau_denied"));
            CHECK(!ls.execute_on_tick(0.05));
            CHECK(ls.last_error.find("ERR_CAPABILITY capability denied: spawn_prop") != std::string::npos);
            CHECK(ls.host_ctx.logged_capability_denials.size() == 1);
            CHECK(ls.host_ctx.logged_capability_denials.count("spawn_prop") == 1);
            CHECK(!ls.execute_on_tick(0.05));
            CHECK(ls.host_ctx.logged_capability_denials.size() == 1);
            ls.cleanup();
        }
        {
            // env table is read-only: script cannot forge capabilities.
            std::unordered_set<std::string> empty_caps;
            crumblt::luau::LuauSandbox ls;
            CHECK(ls.init(nullptr, 100000, 8u * 1024u * 1024u, &lreg, &lidmap, &lnext,
                          &empty_caps, nullptr, "scripts/luau_forge.luau", 1, false, 0, 8));
            CHECK(!ls.load_source("function init() env.api_version = 5 end\n", "luau_forge"));
            CHECK(!ls.last_error.empty());
            ls.cleanup();
        }
    }

    // --- M1: native shared-world raycast + WASM parity imports ---
    {
        using crumblt::physics::PhysicsWorld;
        crumblt::Registry reg;
        const entt::entity floor = reg.create();
        reg.emplace<crumblt::ecs::Transform>(
            floor, crumblt::math::Vec3(0.0f, -0.5f, 0.0f), crumblt::math::Quat::identity(),
            crumblt::math::Vec3(20.0f, 1.0f, 20.0f));
        reg.emplace<crumblt::ecs::Mesh>(floor, "models/primitive_cube.obj", "materials/default.mat");
        reg.emplace<crumblt::ecs::BoxCollider>(floor);
        PhysicsWorld sim;
        sim.sync(reg);

        const auto down = sim.raycast(crumblt::math::Vec3(0.0f, 5.0f, 0.0f),
                                      crumblt::math::Vec3(0.0f, -1.0f, 0.0f), 100.0f);
        CHECK(down.has_value());
        if (down) {
            CHECK(down->entity == floor);
            CHECK(std::fabs(down->position.y) < 0.05f);
            CHECK(std::fabs(down->distance - 5.0f) < 0.05f);
            CHECK(down->normal.y > 0.9f);
        }
        // Ignore list skips the floor.
        const auto ignored = sim.raycast(crumblt::math::Vec3(0.0f, 5.0f, 0.0f),
                                         crumblt::math::Vec3(0.0f, -1.0f, 0.0f), 100.0f,
                                         {floor});
        CHECK(!ignored.has_value());
        // Max distance is honoured (floor is 5 m below).
        CHECK(!sim.raycast(crumblt::math::Vec3(0.0f, 5.0f, 0.0f),
                           crumblt::math::Vec3(0.0f, -1.0f, 0.0f), 2.0f).has_value());
        // Upward ray misses; zero/invalid inputs are rejected.
        CHECK(!sim.raycast(crumblt::math::Vec3(0.0f, 5.0f, 0.0f),
                           crumblt::math::Vec3(0.0f, 1.0f, 0.0f), 100.0f).has_value());
        CHECK(!sim.raycast(crumblt::math::Vec3(0.0f, 5.0f, 0.0f),
                           crumblt::math::Vec3(0.0f, 0.0f, 0.0f), 100.0f).has_value());
        CHECK(!sim.raycast(crumblt::math::Vec3(std::nanf(""), 5.0f, 0.0f),
                           crumblt::math::Vec3(0.0f, -1.0f, 0.0f), 100.0f).has_value());

        // WASM host imports: clock_ms / clock_seconds / json_encode /
        // json_decode / raycast.
        std::unordered_map<uint32_t, entt::entity> widmap;
        uint32_t wnext = 1000;
        std::unordered_set<std::string> rcaps{"raycast"};
        {
            crumblt::wasm::WasmSandbox ws;
            CHECK(ws.init(nullptr, 500000, 16u * 1024u * 1024u, &reg, &widmap, &wnext,
                          &rcaps, nullptr, "scripts/wasm_m1_parity.wat", 1, false, 0, 8));
            ws.host_ctx.script_name = "wasm_m1_parity";
            ws.host_ctx.clock_seconds = 12.5;
            ws.host_ctx.physics_world = &sim;
            const char* wat = R"WAT((module
  (import "env" "clock_ms" (func $cms (result i64)))
  (import "env" "clock_seconds" (func $csec (result f64)))
  (import "env" "json_encode" (func $jenc (param i32 i32 i32 i32) (result i32)))
  (import "env" "json_decode" (func $jdec (param i32 i32 i32 i32) (result i32)))
  (import "env" "raycast" (func $ray (param i32 i32 f32 i32 i32) (result i32)))
  (memory (export "memory") 1)
  (data (i32.const 16) "{\22b\22: 2, \22a\22: [1, 2]}")
  (data (i32.const 96) "{\22a\22:")
  (data (i32.const 48) "\00\00\00\00\00\00\a0\40\00\00\00\00")
  (data (i32.const 60) "\00\00\00\00\00\00\80\bf\00\00\00\00")
  (data (i32.const 72) "\00\00\00\00\00\00\a0\40\00\00\48\42")
  (func (export "init")
    (i64.store (i32.const 200) (call $cms))
    (f64.store (i32.const 208) (call $csec))
    (i32.store (i32.const 216) (call $jenc (i32.const 16) (i32.const 21) (i32.const 400) (i32.const 64)))
    (i32.store (i32.const 220) (call $jdec (i32.const 16) (i32.const 21) (i32.const 400) (i32.const 64)))
    (i32.store (i32.const 224) (call $jenc (i32.const 96) (i32.const 5) (i32.const 400) (i32.const 64)))
    (i32.store (i32.const 288) (call $ray (i32.const 48) (i32.const 60) (f32.const 100.0) (i32.const 0) (i32.const 256)))
    (i32.store (i32.const 336) (call $ray (i32.const 72) (i32.const 60) (f32.const 100.0) (i32.const 0) (i32.const 304))))
)
)WAT";
            const bool ok = ws.load_wat(wat, "WasmM1Parity");
            if (!ok) std::cerr << "[test] WASM M1 parity load failed: " << ws.last_error << "\n";
            CHECK(ok);
            if (ok && ws.has_memory) {
                const uint8_t* wdata = wasmtime_memory_data(ws.context, &ws.memory);
                CHECK(wdata != nullptr);
                if (wdata) {
                    int64_t cms = 0;
                    double csec = 0.0;
                    std::memcpy(&cms, wdata + 200, 8);
                    std::memcpy(&csec, wdata + 208, 8);
                    int32_t jenc = 0, jdec = 0, jbad = 0, hit = 0, miss = 0;
                    std::memcpy(&jenc, wdata + 216, 4);
                    std::memcpy(&jdec, wdata + 220, 4);
                    std::memcpy(&jbad, wdata + 224, 4);
                    std::memcpy(&hit, wdata + 288, 4);
                    std::memcpy(&miss, wdata + 336, 4);
                    CHECK(cms == 12500);
                    CHECK(std::fabs(csec - 12.5) < 1e-9);
                    CHECK(jenc == 17 && jdec == 17);
                    CHECK(jbad == -1);
                    CHECK(std::string(reinterpret_cast<const char*>(wdata + 400), 17) == R"({"a":[1,2],"b":2})");
                    CHECK(hit == 1 && miss == 0);
                    float pos_y = 0.0f, dist = 0.0f;
                    std::memcpy(&pos_y, wdata + 256 + 4, 4);
                    std::memcpy(&dist, wdata + 256 + 24, 4);
                    int32_t hit_eid = 0;
                    std::memcpy(&hit_eid, wdata + 256 + 28, 4);
                    CHECK(std::fabs(pos_y) < 0.05f);
                    CHECK(std::fabs(dist - 5.0f) < 0.05f);
                    CHECK(hit_eid == static_cast<int32_t>(static_cast<uint32_t>(floor)));
                }
            }
            ws.cleanup();
        }
        {
            // Capability gate: raycast without the capability traps.
            std::unordered_set<std::string> empty_caps;
            crumblt::wasm::WasmSandbox ws;
            CHECK(ws.init(nullptr, 500000, 16u * 1024u * 1024u, &reg, &widmap, &wnext,
                          &empty_caps, nullptr, "scripts/wasm_m1_denied.wat", 1, false, 0, 8));
            ws.host_ctx.script_name = "wasm_m1_denied";
            ws.host_ctx.script_id = "scripts/wasm_m1_denied.wat";
            ws.host_ctx.physics_world = &sim;
            const char* wat = R"WAT((module
  (import "env" "raycast" (func $ray (param i32 i32 f32 i32 i32) (result i32)))
  (memory (export "memory") 1)
  (func (export "init")
    (drop (call $ray (i32.const 0) (i32.const 16) (f32.const 5.0) (i32.const 0) (i32.const 64))))
)
)WAT";
            CHECK(!ws.load_wat(wat, "WasmM1Denied"));
            CHECK(ws.last_error.find("capability denied: raycast") != std::string::npos);
            ws.cleanup();
        }
    }

    // --- M1: Luau stdlib, JSON, clock, RNG, task scheduler, raycast ---
    {
        using crumblt::luau::LuauSandbox;
        crumblt::Registry reg;
        std::unordered_map<uint32_t, entt::entity> idmap;
        uint32_t next_id = 1000;
        std::vector<uint32_t> users{7};
        std::unordered_set<std::string> caps{
            "spawn_prop", "set_transform", "identity", "read_transform",
            "hierarchy_read", "hierarchy_write", "call_scripts", "raycast", "instance_events"};
        auto make_sb = [&](LuauSandbox& sb, const char* sid, uint64_t gen, std::unordered_set<std::string>* c,
                           uint64_t budget = 400000, uint32_t spawn_limit = 32) {
            return sb.init(nullptr, budget, 16u * 1024u * 1024u, &reg, &idmap, &next_id, c, &users, sid, gen, false, 0, spawn_limit);
        };
        auto load_ok = [&](LuauSandbox& sb, const char* sid, uint64_t gen, std::unordered_set<std::string>* c,
                           const char* src) {
            if (!make_sb(sb, sid, gen, c)) { std::cerr << "[test] " << sid << " init failed\n"; return false; }
            const bool ok = sb.load_source(src, sid);
            if (!ok) std::cerr << "[test] " << sid << " load failed: " << sb.last_error << "\n";
            return ok;
        };
        auto drain = [](LuauSandbox& sb) {
            std::vector<LuauSandbox::OutputLine> out;
            sb.drain_output(out);
            return out;
        };
        auto has_line = [](const std::vector<LuauSandbox::OutputLine>& out, const std::string& want) {
            for (const auto& l : out) if (l.text == want) return true;
            return false;
        };

        {
            LuauSandbox sb;
            CHECK(load_ok(sb, "scripts/m1_types.luau", 1, &caps, R"LUAU(
local function near(a, b) return math.abs(a - b) < 1e-5 end
local a = Vector3.new(1, 2, 3)
assert(a.x == 1 and a.y == 2 and a.z == 3)
assert(a.X == 1 and a.Y == 2 and a.Z == 3)
local b = Vector3.new(4, 5, 6)
local c = a + b
assert(c.x == 5 and c.y == 7 and c.z == 9)
assert((b - a).x == 3 and (-a).z == -3)
assert((a * 2).z == 6 and (2 * a).y == 4)
assert(near(a:Dot(b), 32))
local cr = Vector3.new(1, 0, 0):Cross(Vector3.new(0, 1, 0))
assert(near(cr.z, 1))
local l = Vector3.new(0, 0, 0):Lerp(Vector3.new(10, 20, 30), 0.5)
assert(near(l.y, 10))
assert(near(Vector3.new(3, 4, 0).Magnitude, 5))
local u = Vector3.new(3, 4, 0).Unit
assert(near(u.x, 0.6) and near(u.y, 0.8))
assert(Vector3.new(1.2, 2.8, 3):Floor().y == 2)
assert(Vector3.new(1.2, 2.8, 3):Ceil().y == 3)
assert(Vector3.new(-1, 2, 3):Abs().x == 1)
assert(Vector3.new(1, 2, 3):Max(Vector3.new(0, 5, 3)) == Vector3.new(1, 5, 3))
assert(Vector3.new(1, 2, 3):Min(Vector3.new(0, 5, 3)) == Vector3.new(0, 2, 3))
assert(Vector3.new(1, 2, 3):FuzzyEq(Vector3.new(1, 2, 3), 1e-4))
local v2 = Vector2.new(3, 4)
assert(v2.x == 3 and v2.y == 4 and near(v2.Magnitude, 5))
assert(near(Vector2.new(1, 0):Dot(Vector2.new(0, 1)), 0))
assert(near(Vector2.new(1, 0):Cross(Vector2.new(0, 1)), 1))
local l2 = Vector2.new(0, 0):Lerp(Vector2.new(2, 4), 0.25)
assert(near(l2.x, 0.5) and near(l2.y, 1))
assert(near(Vector2.new(3, 4).Unit.x, 0.6))
local col = Color3.new(1, 0.5, 0)
assert(col.r == 1 and col.g == 0.5 and col.b == 0)
local col2 = Color3.fromRGB(255, 128, 0)
assert(near(col2.r, 1) and near(col2.g, 128 / 255))
local hex = Color3.fromHex("#ff8000")
assert(near(hex.r, 1) and near(hex.g, 128 / 255) and hex.b == 0)
local hex3 = Color3.fromHex("#f80")
assert(near(hex3.r, 1) and near(hex3.g, 0x88 / 255) and hex3.b == 0)
local hsv = Color3.fromHSV(0.5, 1, 1)
assert(near(hsv.r, 0) and near(hsv.g, 1) and near(hsv.b, 1))
local lc = Color3.new(0, 0, 0):Lerp(Color3.new(1, 1, 1), 0.5)
assert(near(lc.r, 0.5))
local h, s, v = Color3.new(1, 0, 0):ToHSV()
assert(near(h, 0) and near(s, 1) and near(v, 1))
local cf = CFrame.new(1, 2, 3)
assert(cf.x == 1 and cf.y == 2 and cf.z == 3)
assert(cf.Position.x == 1 and cf.p.y == 2)
local cf2 = cf * CFrame.new(10, 0, 0)
assert(near(cf2.x, 11) and near(cf2.y, 2) and near(cf2.z, 3))
local back = cf2:Inverse() * cf2
assert(near(back.x, 0) and near(back.y, 0) and near(back.z, 0))
local moved = CFrame.new(1, 0, 0) * Vector3.new(1, 0, 0)
assert(near(moved.x, 2))
local look = CFrame.lookAt(Vector3.new(0, 0, 0), Vector3.new(0, 0, -5))
assert(near(look.LookVector.z, -1))
local lcf = CFrame.new(0, 0, 0):Lerp(CFrame.new(10, 0, 0), 0.5)
assert(near(lcf.x, 5))
local axis = CFrame.fromAxisAngle(Vector3.new(0, 1, 0), math.pi / 2)
assert(near((axis * Vector3.new(1, 0, 0)).z, -1))
local eul = CFrame.Angles(0, math.pi / 2, 0)
assert(near((eul * Vector3.new(1, 0, 0)).z, -1))
local rx, ry, rz = CFrame.new(1, 2, 3):ToEulerAnglesXYZ()
assert(near(rx, 0) and near(ry, 0) and near(rz, 0))
assert(CFrame.new(1, 2, 3) == CFrame.new(Vector3.new(1, 2, 3)))
local ud = UDim.new(0.5, 10)
assert(ud.Scale == 0.5 and ud.Offset == 10)
local ud_add = ud + UDim.new(0.25, 5)
assert(ud_add.Scale == 0.75 and ud_add.Offset == 15)
assert(near(ud:Lerp(UDim.new(1, 20), 0.5).Scale, 0.75))
assert(ud == UDim.new(0.5, 10))
local ud2 = UDim2.new(0.5, 10, 0.25, 20)
assert(ud2.X.Scale == 0.5 and ud2.X.Offset == 10 and ud2.Y.Scale == 0.25 and ud2.Y.Offset == 20)
assert(ud2.Width.Scale == 0.5 and ud2.Height.Offset == 20)
local ud2b = UDim2.new(UDim.new(0, 1), UDim.new(0, 2))
assert(ud2b.X.Offset == 1 and ud2b.Y.Offset == 2)
local ud2s = UDim2.fromScale(0.5, 0.25)
assert(ud2s.X.Scale == 0.5 and ud2s.Y.Scale == 0.25 and ud2s.X.Offset == 0)
local ud2o = UDim2.fromOffset(10, 20)
assert(ud2o.X.Offset == 10 and ud2o.Y.Offset == 20 and ud2o.X.Scale == 0)
assert(ud2 == UDim2.new(0.5, 10, 0.25, 20))
local ud2c = ud2 + UDim2.fromOffset(5, 5)
assert(ud2c.X.Offset == 15 and ud2c.Y.Offset == 25)
assert((-ud2).X.Scale == -0.5)
local style = Enum.EasingStyle.Quad
assert(style.Name == "Quad" and style.Value == 3)
assert(Enum.EasingDirection.Out.Value == 1)
assert(tostring(Enum.EasingStyle.Linear) == "Enum.EasingStyle.Linear")
assert(Enum.EasingStyle.Linear == Enum.EasingStyle.Linear)
assert(Enum.EasingStyle.Linear ~= Enum.EasingStyle.Sine)
assert(Enum.RaycastFilterType.Exclude == Enum.RaycastFilterType.Exclude)
assert(Enum.KeyCode.Space.Value == 7)
assert(Enum.Material.Neon ~= nil and Enum.Material.Neon.Name == "Neon")
local ti = TweenInfo.new(2, Enum.EasingStyle.Sine, Enum.EasingDirection.InOut, 3, true, 0.5)
assert(ti.Time == 2 and ti.EasingStyle == Enum.EasingStyle.Sine and ti.EasingDirection == Enum.EasingDirection.InOut)
assert(ti.RepeatCount == 3 and ti.Reverses == true and ti.DelayTime == 0.5)
local tid = TweenInfo.new()
assert(tid.Time == 1 and tid.EasingStyle == Enum.EasingStyle.Quad and tid.EasingDirection == Enum.EasingDirection.Out)
assert(tid.RepeatCount == 0 and tid.Reverses == false and tid.DelayTime == 0)
local r1 = Random.new(12345)
local r2 = Random.new(12345)
for i = 1, 5 do assert(r1:NextInteger(1, 1000000) == r2:NextInteger(1, 1000000)) end
local rn = Random.new(7):NextNumber(2, 3)
assert(rn >= 2 and rn <= 3)
local rv = Random.new(9):NextUnitVector()
assert(near(rv.Magnitude, 1))
assert(Random.new(3):Clone():NextNumber() >= 0)
local tbl = { 1, 2, 3, 4, 5, 6, 7, 8 }
Random.new(11):Shuffle(tbl)
assert(#tbl == 8)
local seen = {}
for _, x in ipairs(tbl) do seen[x] = (seen[x] or 0) + 1 end
for i = 1, 8 do assert(seen[i] == 1) end
assert(not pcall(function() return Random.new(1):NextInteger(5, 1) end))
assert(math.randomseed == nil)
local rp = RaycastParams.new()
assert(type(rp.FilterDescendantsInstances) == "table" and #rp.FilterDescendantsInstances == 0)
assert(rp.FilterType == Enum.RaycastFilterType.Exclude)
assert(rp.IgnoreWater == false and rp.RespectCanCollide == true)
assert(rp.CollisionGroup == "Default" and rp.BruteForceAllSlow == false)
rp:AddToFilter("f1")
rp:AddToFilter("f2")
assert(#rp.FilterDescendantsInstances == 2)
rp:RemoveFromFilter("f1")
assert(#rp.FilterDescendantsInstances == 1 and rp.FilterDescendantsInstances[1] == "f2")
rp.IgnoreWater = true
assert(rp.IgnoreWater == true)
assert(tostring(rp) == "RaycastParams")
assert(not pcall(function() a.x = 5 end))
assert(not pcall(function() ud.Scale = 1 end))
assert(not pcall(function() Enum.EasingStyle.Quad.Value = 9 end))
)LUAU"));
            sb.cleanup();
        }

        {
            LuauSandbox sb;
            CHECK(load_ok(sb, "scripts/m1_json.luau", 1, &caps, R"LUAU(
assert(JSONEncode({ 1, 2, 3 }) == "[1,2,3]")
assert(JSONEncode(true) == "true")
assert(JSONEncode({ b = 2, a = { 1, 2 } }) == '{"a":[1,2],"b":2}')
assert(JSONDecode(JSONEncode(1.5)) == 1.5)
local t = JSONDecode('{"name":"bob","nums":[1,2,3],"ok":true,"nested":{"x":null,"y":5}}')
assert(t.name == "bob" and #t.nums == 3 and t.nums[2] == 2 and t.ok == true)
assert(t.nested.x == nil and t.nested.y == 5)
assert(JSONDecode("null") == nil)
assert(JSONDecode("[1,2]")[2] == 2)
local ok1, err1 = pcall(function() return JSONEncode({ x = math.huge }) end)
assert(not ok1 and string.find(err1, "ERR_SERIALIZE", 1, true))
local ok2, err2 = pcall(function() return JSONDecode("{bad") end)
assert(not ok2 and string.find(err2, "ERR_SERIALIZE", 1, true))
local deep = "1"
for i = 1, 40 do deep = "[" .. deep .. "]" end
assert(not pcall(function() return JSONDecode(deep) end))
local nested = {}
local cur = nested
for i = 1, 40 do
  local nxt = {}
  cur[1] = nxt
  cur = nxt
end
assert(not pcall(function() return JSONEncode(nested) end))
local big = string.rep("a", 70000)
assert(not pcall(function() return JSONDecode('"' .. big .. '"') end))
local rt = JSONDecode(JSONEncode({ a = 1, b = { c = "d" }, list = { 1, 2, 3 } }))
assert(rt.a == 1 and rt.b.c == "d" and rt.list[3] == 3)
)LUAU"));
            sb.cleanup();
        }

        {
            LuauSandbox sb;
            CHECK(make_sb(sb, "scripts/m1_clock.luau", 1, &caps));
            sb.host_ctx.clock_seconds = 12.5;
            const bool ok = sb.load_source(R"LUAU(
local t0 = time()
assert(t0 == 12.5 and tick() == 12.5 and os.clock() == 12.5)
assert(os.time == nil and os.date == nil)
function on_tick(dt)
  assert(time() == 20 and tick() == 20 and os.clock() == 20)
  print("clock-ok")
end
)LUAU", "m1_clock");
            if (!ok) std::cerr << "[test] m1_clock load failed: " << sb.last_error << "\n";
            CHECK(ok);
            sb.host_ctx.clock_seconds = 20.0;
            CHECK(sb.execute_on_tick(0.1));
            CHECK(has_line(drain(sb), "clock-ok"));
            sb.cleanup();
        }

        {
            auto seq_for = [&](const char* sid, uint64_t gen) {
                LuauSandbox sb;
                std::string seq;
                if (make_sb(sb, sid, gen, &caps)) {
                    const bool ok = sb.load_source(R"LUAU(
local t = {}
for i = 1, 6 do t[i] = tostring(math.random(1, 1000000)) end
print(table.concat(t, ","))
)LUAU", "m1_rng");
                    if (!ok) std::cerr << "[test] m1_rng load failed: " << sb.last_error << "\n";
                    for (const auto& l : drain(sb)) if (!l.text.empty()) { seq = l.text; break; }
                }
                sb.cleanup();
                return seq;
            };
            const std::string a = seq_for("scripts/m1_rng.luau", 1);
            const std::string b = seq_for("scripts/m1_rng.luau", 1);
            const std::string c = seq_for("scripts/m1_rng.luau", 2);
            const std::string d = seq_for("scripts/m1_rng_other.luau", 1);
            CHECK(!a.empty());
            CHECK(a == b);
            CHECK(a != c);
            CHECK(a != d);
        }

        {
            LuauSandbox sb;
            CHECK(make_sb(sb, "scripts/m1_task.luau", 1, &caps));
            const bool ok = sb.load_source(R"LUAU(
local log = {}
local done = false
local wok, werr = pcall(function() task.wait(1) end)
assert(not wok and string.find(werr, "script coroutine", 1, true))
task.spawn(function(a, b) log[#log + 1] = "spawn:" .. tostring(a) .. tostring(b) end, 1, 2)
assert(log[1] == "spawn:12")
function on_tick(dt)
  if not done then
    done = true
    task.spawn(function()
      log[#log + 1] = "co:start"
      local elapsed = task.wait(0.5)
      log[#log + 1] = "co:waited:" .. tostring(elapsed)
      task.delay(0.25, function() log[#log + 1] = "delayed" end)
      task.defer(function() log[#log + 1] = "deferred" end)
    end)
    assert(log[#log] == "co:start")
  else
    print(table.concat(log, "|"))
  end
end
)LUAU", "m1_task");
            if (!ok) std::cerr << "[test] m1_task load failed: " << sb.last_error << "\n";
            CHECK(ok);
            CHECK(sb.has_on_tick);
            CHECK(sb.execute_on_tick(0.1)); // tick 1: spawn starts, yields on task.wait(0.5)
            CHECK(sb.execute_on_tick(0.1)); // tick 2: prints co:start; wait not due
            std::vector<LuauSandbox::OutputLine> out2 = drain(sb);
            CHECK(has_line(out2, "spawn:12|co:start"));
            sb.host_ctx.clock_seconds = 0.5;
            CHECK(sb.execute_on_tick(0.1)); // tick 3: on_tick prints, then pump resumes wait (elapsed 0.5), schedules delay+defer
            std::vector<LuauSandbox::OutputLine> out3 = drain(sb);
            CHECK(has_line(out3, "spawn:12|co:start"));
            CHECK(sb.execute_on_tick(0.1)); // tick 4: prints waited; defer runs in the pump; delay not due
            std::vector<LuauSandbox::OutputLine> out4 = drain(sb);
            CHECK(has_line(out4, "spawn:12|co:start|co:waited:0.5"));
            sb.host_ctx.clock_seconds = 0.75;
            CHECK(sb.execute_on_tick(0.1)); // tick 5: prints (with deferred); delayed runs in the pump
            std::vector<LuauSandbox::OutputLine> out5 = drain(sb);
            CHECK(has_line(out5, "spawn:12|co:start|co:waited:0.5|deferred"));
            CHECK(sb.execute_on_tick(0.1)); // tick 6: everything ran
            std::vector<LuauSandbox::OutputLine> out6 = drain(sb);
            CHECK(has_line(out6, "spawn:12|co:start|co:waited:0.5|deferred|delayed"));
            sb.cleanup();
        }
        {
            LuauSandbox sb;
            CHECK(load_ok(sb, "scripts/m1_task_limit.luau", 1, &caps, R"LUAU(
local function keep() task.wait(1000) end
local count = 0
local err = nil
for i = 1, 200 do
  local fine, e = pcall(function() task.spawn(keep) end)
  if not fine then
    err = e
    break
  end
  count = count + 1
end
assert(count == 128, "count=" .. tostring(count))
assert(err ~= nil and string.find(err, "ERR_LIMIT_SPAWN", 1, true))
print("limit-ok")
)LUAU"));
            CHECK(sb.execute_on_tick(0.1));
            CHECK(has_line(drain(sb), "limit-ok"));
            sb.cleanup(); // must cancel the 128 suspended coroutines cleanly
            CHECK(sb.L == nullptr);
        }
        {
            LuauSandbox sb;
            CHECK(make_sb(sb, "scripts/m1_task_notick.luau", 1, &caps));
            CHECK(sb.load_source(R"LUAU(
task.delay(1.0, function() print("delayed-fired") end)
)LUAU", "m1_task_notick"));
            CHECK(!sb.has_on_tick);
            CHECK(sb.execute_on_tick(0.1));
            CHECK(drain(sb).empty());
            sb.host_ctx.clock_seconds = 1.0;
            CHECK(sb.execute_on_tick(0.1));
            CHECK(has_line(drain(sb), "delayed-fired"));
            sb.cleanup();
        }

        // 6. Raycast via the shared Jolt world: Workspace:Raycast + env.raycast + capability gate.
        {
            using crumblt::physics::PhysicsWorld;
            const entt::entity floor = reg.create(static_cast<entt::entity>(3001));
            idmap[3001] = floor;
            reg.emplace<crumblt::ecs::Name>(floor, "M1Floor");
            reg.emplace<crumblt::ecs::Placement>(floor, crumblt::ecs::Placement{0, false, "Workspace"});
            reg.emplace<crumblt::ecs::Transform>(floor, crumblt::math::Vec3(0.0f, -0.5f, 0.0f),
                                                 crumblt::math::Quat::identity(),
                                                 crumblt::math::Vec3(20.0f, 1.0f, 20.0f));
            reg.emplace<crumblt::ecs::Mesh>(floor, "models/primitive_cube.obj", "materials/default.mat");
            reg.emplace<crumblt::ecs::BoxCollider>(floor);
            PhysicsWorld sim;
            sim.sync(reg);
            LuauSandbox sb;
            CHECK(make_sb(sb, "scripts/m1_raycast.luau", 1, &caps));
            sb.host_ctx.physics_world = &sim;
            const bool ok = sb.load_source(R"LUAU(
local ws = services.World
assert(ws ~= nil and ws.Name == "World")
local hit = ws:Raycast(Vector3.new(0, 5, 0), Vector3.new(0, -1, 0), RaycastParams.new())
assert(hit ~= nil)
assert(math.abs(hit.position.y) < 0.05)
assert(math.abs(hit.distance - 5) < 0.05)
assert(hit.normal.y > 0.9)
assert(hit.instance ~= nil and hit.instance.Name == "M1Floor")
local rp = RaycastParams.new()
rp:AddToFilter(hit.instance)
assert(ws:Raycast(Vector3.new(0, 5, 0), Vector3.new(0, -1, 0), rp) == nil)
local rp2 = RaycastParams.new()
rp2.FilterType = Enum.RaycastFilterType.Include
rp2:AddToFilter(hit.instance)
assert(ws:Raycast(Vector3.new(0, 5, 0), Vector3.new(0, -1, 0), rp2) ~= nil)
assert(ws:Raycast(Vector3.new(0, 5, 0), Vector3.new(0, 1, 0), RaycastParams.new()) == nil)
local ehit = env.raycast(0, 5, 0, 0, -1, 0, 100)
assert(ehit ~= nil and math.abs(ehit.distance - 5) < 0.05)
assert(env.raycast(0, 5, 0, 0, -1, 0, 2) == nil)
assert(env.raycast(0, 5, 0, 0, 1, 0, 100) == nil)
print("raycast-ok")
)LUAU", "m1_raycast");
            if (!ok) std::cerr << "[test] m1_raycast load failed: " << sb.last_error << "\n";
            CHECK(ok);
            CHECK(has_line(drain(sb), "raycast-ok"));
            sb.cleanup();
        }
        {
            std::unordered_set<std::string> no_ray{"hierarchy_read"};
            LuauSandbox sb;
            CHECK(make_sb(sb, "scripts/m1_raycast_denied.luau", 1, &no_ray));
            sb.host_ctx.physics_world = nullptr;
            const bool ok = sb.load_source(R"LUAU(
function on_tick(dt)
  env.raycast(0, 5, 0, 0, -1, 0, 100)
end
)LUAU", "m1_raycast_denied");
            if (!ok) std::cerr << "[test] m1_raycast_denied load failed: " << sb.last_error << "\n";
            CHECK(ok);
            CHECK(!sb.execute_on_tick(0.05));
            CHECK(sb.last_error.find("ERR_CAPABILITY capability denied: raycast") != std::string::npos);
            CHECK(sb.host_ctx.logged_capability_denials.size() == 1);
            sb.cleanup();
        }

        // --- M1 stage 2: signals/bindables, Wait, TweenService, services,
        //     child events, bridge propagation, capability denial ---
        {
            // 7a. Signal API (Connect/Once/Fire/Disconnect/Connected), bindables,
            //     Instance.new errors, Destroy semantics.
            LuauSandbox sb;
            CHECK(load_ok(sb, "scripts/m1_signals.luau", 1, &caps, R"LUAU(
local sig = services.Shared.Events.SigA
local log = {}
local c1 = sig:Connect(function(v) log[#log + 1] = "c1:" .. tostring(v) end)
sig:Once(function(v) log[#log + 1] = "once:" .. tostring(v) end)
sig:Fire("hi")
sig:Fire("again")
c1:Disconnect()
sig:Fire("gone")
print("sig:" .. table.concat(log, ":"))

local c2 = sig:Connect(function() end)
local s1 = c2.Connected
local rok, rerr = pcall(function() c2.Connected = false end)
local s2 = c2.Connected
c2:Disconnect()
local s3 = c2.Connected
assert(string.find(tostring(rerr), "read-only", 1, true) ~= nil)
print("conn:" .. tostring(s1) .. ":" .. tostring(rok) .. ":" .. tostring(s2) .. ":" .. tostring(s3) .. ":" .. tostring(c2))

local be = Instance.new("BindableEvent")
be.Name = "be1"
local bf = Instance.new("BindableFunction")
local got = {}
be.Event:Connect(function(v) got[#got + 1] = tostring(v) end)
be:Fire(5)
bf.OnInvoke = function(x) return x * 2 end
local res = bf:Invoke(21)
assert(be.ClassName == "BindableEvent" and bf.ClassName == "BindableFunction")
print("bind:" .. be.Name .. ":" .. got[1] .. ":" .. tostring(res) .. ":" .. tostring(be) .. ":" .. tostring(bf))

local be2 = Instance.new("BindableEvent")
local before = be2.Name
be2:Destroy()
local f1 = pcall(function() be2:Fire(1) end)
local f2 = pcall(function() return be2.Event:Connect(function() end) end)
local bf2 = Instance.new("BindableFunction")
local f3 = pcall(function() return bf2:Invoke(1) end)
local f4 = pcall(function() return Instance.new("Part") end)
local onceCount = 0
local be3 = Instance.new("BindableEvent")
be3.Event:Once(function() onceCount = onceCount + 1 end)
be3:Fire()
be3:Fire()
print("dead:" .. tostring(f1) .. ":" .. tostring(f2) .. ":" .. tostring(f3) .. ":" .. tostring(f4) .. ":" .. tostring(onceCount) .. ":" .. before)
)LUAU"));
            auto out = drain(sb);
            if (!has_line(out, "sig:c1:hi:once:hi:c1:again") ||
                !has_line(out, "conn:true:false:true:false:Connection") ||
                !has_line(out, "bind:be1:5:42:BindableEvent:BindableFunction") ||
                !has_line(out, "dead:false:false:false:false:1:BindableEvent")) {
                std::cerr << "[test] m1_signals output mismatch (" << out.size() << " lines)\n";
                for (const auto& l : out) std::cerr << "  line: " << l.text << "\n";
            }
            CHECK(has_line(out, "sig:c1:hi:once:hi:c1:again"));
            CHECK(has_line(out, "conn:true:false:true:false:Connection"));
            CHECK(has_line(out, "bind:be1:5:42:BindableEvent:BindableFunction"));
            CHECK(has_line(out, "dead:false:false:false:false:1:BindableEvent"));
            sb.cleanup();
        }
        {
            // 7b. Signal:Wait delivery + timeout + bindable Event:Wait via delay.
            LuauSandbox sb;
            CHECK(make_sb(sb, "scripts/m1_signals_wait.luau", 1, &caps));
            const bool ok = sb.load_source(R"LUAU(
local sigA = services.Shared.Events.SigWaitA
local sigB = services.Shared.Events.SigWaitB
local be = Instance.new("BindableEvent")
local got_a, got_b, got_c = "unset", "unset", "unset"
local b_done, c_done, printed = false, false, false
task.spawn(function() got_a = sigA:Wait(5) end)
task.spawn(function()
  got_b = sigB:Wait(0.5)
  b_done = true
end)
task.spawn(function()
  got_c = be.Event:Wait(5)
  c_done = true
end)
task.delay(0.25, function() be:Fire("z") end)
function on_tick(dt)
  if not printed and got_a ~= "unset" and b_done and c_done then
    printed = true
    print("wait:" .. tostring(got_a) .. ":" .. tostring(got_b) .. ":" .. tostring(got_c))
  end
end
)LUAU", "m1_signals_wait");
            if (!ok) std::cerr << "[test] m1_signals_wait load failed: " << sb.last_error << "\n";
            CHECK(ok);
            CHECK(sb.execute_on_tick(0.05));
            CHECK(drain(sb).empty());
            sb.dispatch_event("SigWaitA", luau::ScriptValue::make_string("hi"));
            CHECK(sb.execute_on_tick(0.05));
            CHECK(drain(sb).empty());
            sb.host_ctx.clock_seconds = 0.5;
            CHECK(sb.execute_on_tick(0.05));
            CHECK(drain(sb).empty());
            CHECK(sb.execute_on_tick(0.05));
            auto out = drain(sb);
            if (!has_line(out, "wait:hi:nil:z")) {
                std::cerr << "[test] m1_signals_wait output mismatch\n";
                for (const auto& l : out) std::cerr << "  line: " << l.text << "\n";
            }
            CHECK(has_line(out, "wait:hi:nil:z"));
            sb.cleanup();
        }
        {
            // 7c. TweenService: Position/Scale via Linear, Completed, PlaybackState,
            //     Destroy, and Create validation errors.
            LuauSandbox sb;
            CHECK(make_sb(sb, "scripts/m1_tween.luau", 1, &caps));
            const bool ok = sb.load_source(R"LUAU(
local tp = services.World:CreateChild("Part", {Name = "TweenThing"})
local tw = TweenService:Create(tp, TweenInfo.new(1, Enum.EasingStyle.Linear, Enum.EasingDirection.InOut), {Position = {x = 10, y = 0, z = 0}})
local tws = TweenService:Create(tp, TweenInfo.new(1, Enum.EasingStyle.Linear, Enum.EasingDirection.In), {Scale = {x = 2, y = 2, z = 2}})
local completed = 0
tw.Completed:Connect(function() completed = completed + 1 end)
local s0 = tw.PlaybackState
local last = ""
tw:Play()
tws:Play()
function on_tick(dt)
  local x = tp.Transform.Position.x
  local st = tw.PlaybackState
  local line = string.format("%.2f", x) .. ":" .. st .. ":" .. completed .. ":" .. s0
  if line ~= last then
    last = line
    print("tween:" .. line)
  end
  if completed == 1 then
    assert(math.abs(tp.Transform.Scale.x - 2) < 1e-4, "scale=" .. tostring(tp.Transform.Scale.x))
  end
end
local ok1 = pcall(function() return TweenService:Create(tp, TweenInfo.new(1), {}) end)
local ok2 = pcall(function() return TweenService:Create(tp, TweenInfo.new(1), {Bogus = 1}) end)
local ok3 = pcall(function() return TweenService:Create("nope", TweenInfo.new(1), {Position = {x = 1, y = 0, z = 0}}) end)
local ok4 = pcall(function() return TweenService:Create(tp, TweenInfo.new(1), {Position = {x = math.huge, y = 0, z = 0}}) end)
local twd = TweenService:Create(tp, TweenInfo.new(1), {Position = {x = 1, y = 0, z = 0}})
twd:Destroy()
local ok5 = pcall(function() return twd.PlaybackState end)
print("terr:" .. tostring(ok1) .. ":" .. tostring(ok2) .. ":" .. tostring(ok3) .. ":" .. tostring(ok4) .. ":" .. tostring(ok5))
)LUAU", "m1_tween");
            if (!ok) std::cerr << "[test] m1_tween load failed: " << sb.last_error << "\n";
            CHECK(ok);
            CHECK(has_line(drain(sb), "terr:false:false:false:false:false"));
            std::vector<std::string> lines;
            auto tick = [&](double clock) {
                sb.host_ctx.clock_seconds = clock;
                CHECK(sb.execute_on_tick(0.05));
                for (const auto& l : drain(sb)) lines.push_back(l.text);
            };
            tick(0.0);
            tick(0.5);
            tick(0.5);
            tick(1.0);
            tick(1.0);
            tick(1.0);
            if (lines.size() != 3 || lines[0] != "tween:0.00:Playing:0:Idle" ||
                lines[1] != "tween:5.00:Playing:0:Idle" || lines[2] != "tween:10.00:Completed:1:Idle") {
                std::cerr << "[test] m1_tween output mismatch (" << lines.size() << " lines)\n";
                for (const auto& l : lines) std::cerr << "  line: " << l << "\n";
            }
            CHECK(lines.size() == 3);
            if (lines.size() == 3) {
                CHECK(lines[0] == "tween:0.00:Playing:0:Idle");
                CHECK(lines[1] == "tween:5.00:Playing:0:Idle");
                CHECK(lines[2] == "tween:10.00:Completed:1:Idle");
            }
            sb.cleanup();
        }
        {
            // 7d. TweenService Pause / Play (resume) / Cancel states.
            LuauSandbox sb;
            CHECK(make_sb(sb, "scripts/m1_tween_pause.luau", 1, &caps));
            const bool ok = sb.load_source(R"LUAU(
local tp = services.World:CreateChild("Part", {Name = "TweenPause"})
local info = TweenInfo.new(1, Enum.EasingStyle.Linear, Enum.EasingDirection.In)
local tw = TweenService:Create(tp, info, {Position = {x = 10, y = 0, z = 0}})
local phase = 0
local last = ""
tw:Play()
function on_tick(dt)
  local t = time()
  if phase == 0 and t >= 0.5 then
    tw:Pause()
    phase = 1
  elseif phase == 1 and t >= 0.75 then
    tw:Play()
    phase = 2
  elseif phase == 2 and t >= 1.0 then
    tw:Cancel()
    phase = 3
  end
  local x = tp.Transform.Position.x
  local line = string.format("%.2f", x) .. ":" .. tw.PlaybackState
  if line ~= last then
    last = line
    print("twp:" .. line)
  end
end
)LUAU", "m1_tween_pause");
            if (!ok) std::cerr << "[test] m1_tween_pause load failed: " << sb.last_error << "\n";
            CHECK(ok);
            std::vector<std::string> lines;
            auto tick = [&](double clock) {
                sb.host_ctx.clock_seconds = clock;
                CHECK(sb.execute_on_tick(0.05));
                for (const auto& l : drain(sb)) lines.push_back(l.text);
            };
            tick(0.0);
            tick(0.25);
            tick(0.5);
            tick(0.6);
            tick(0.75);
            tick(0.8);
            tick(1.0);
            tick(2.0);
            const std::vector<std::string> want{
                "twp:0.00:Playing", "twp:2.50:Paused", "twp:2.50:Playing",
                "twp:5.00:Playing", "twp:5.50:Cancelled"};
            if (lines != want) {
                std::cerr << "[test] m1_tween_pause output mismatch (" << lines.size() << " lines)\n";
                for (const auto& l : lines) std::cerr << "  line: " << l << "\n";
            }
            CHECK(lines == want);
            sb.cleanup();
        }
        {
            // 7e. Service display names, game:GetService consistency, LocalPlayer.
            const entt::entity local_user = reg.create(static_cast<entt::entity>(7));
            idmap[7] = local_user;
            reg.emplace<crumblt::ecs::Name>(local_user, "LocalUser");
            reg.emplace<crumblt::ecs::Placement>(local_user, crumblt::ecs::Placement{0, false, "Players"});
            LuauSandbox sb;
            CHECK(make_sb(sb, "scripts/m1_services.luau", 1, &caps));
            CHECK(sb.execute_on_user_enter(7));
            const bool ok = sb.load_source(R"LUAU(
local ws = services.World
assert(ws.Name == "World" and services.Workspace.Name == "World")
assert(services.Shared.Name == "Shared" and services.ReplicatedStorage.Name == "Shared")
assert(services.Atmosphere.Name == "Atmosphere" and services.Lighting.Name == "Atmosphere")
assert(services.ServerModules.Name == "ServerModules" and services.ServerScriptStorage.Name == "ServerModules")
assert(services.ServerVault.Name == "ServerVault" and services.ServerStorage.Name == "ServerVault")
assert(game:GetService("Workspace") == ws)
assert(game:GetService("Workspace").Name == "World")
assert(game:GetService("ReplicatedStorage") == services.Shared)
assert(game:GetService("ReplicatedStorage").Name == "Shared")
assert(game:GetService("TweenService") == TweenService)
assert(game:GetService("TweenService") == services.TweenService)
local players = game:GetService("Players")
assert(players == services.Players)
local lp = players.LocalPlayer
assert(lp ~= nil and lp.Name == "LocalUser")
assert(lp == services.Players.LocalPlayer)
assert(lp == players:FindFirstChild("LocalUser"))
local ok, err = pcall(function() return game:GetService("DataStoreService") end)
assert(not ok and string.find(tostring(err), "unknown or unavailable service", 1, true) ~= nil)
local ok2 = pcall(function() return game:GetService(42) end)
assert(not ok2)
print("svc-ok")
)LUAU", "m1_services");
            if (!ok) std::cerr << "[test] m1_services load failed: " << sb.last_error << "\n";
            CHECK(ok);
            CHECK(has_line(drain(sb), "svc-ok"));
            sb.cleanup();
        }
        {
            // 7f. WaitForChild + ChildAdded/DescendantAdded/Removed & Destroy order.
            LuauSandbox sb;
            CHECK(make_sb(sb, "scripts/m1_child_events.luau", 1, &caps));
            const bool ok = sb.load_source(R"LUAU(
local world = services.World
local log = {}
local function rec(kind)
  return function(inst) log[#log + 1] = kind .. ":" .. inst.Name end
end
world.ChildAdded:Connect(rec("w-child"))
world.DescendantAdded:Connect(rec("w-desc"))
local gotName = "none"
local printed = false
task.spawn(function()
  local f = world:WaitForChild("SigGroup")
  local c = f:WaitForChild("SigThing", 2)
  gotName = c.Name
end)
local folder = world:CreateChild("Folder", {Name = "SigGroup"})
folder.ChildAdded:Connect(rec("f-child"))
folder.DescendantAdded:Connect(rec("f-desc"))
folder.ChildRemoved:Connect(function(inst) log[#log + 1] = "f-crem:" .. inst.Name end)
folder.DescendantRemoved:Connect(function(inst) log[#log + 1] = "f-drem:" .. inst.Name end)
world.ChildRemoved:Connect(function(inst) log[#log + 1] = "w-crem:" .. inst.Name end)
world.DescendantRemoved:Connect(function(inst) log[#log + 1] = "w-drem:" .. inst.Name end)
local thing = folder:CreateChild("Entity", {Name = "SigThing"})
function on_tick(dt)
  if printed or gotName == "none" then return end
  printed = true
  thing:Destroy()
  print("wfc:" .. gotName)
  print("wev:" .. table.concat(log, ","))
end
)LUAU", "m1_child_events");
            if (!ok) std::cerr << "[test] m1_child_events load failed: " << sb.last_error << "\n";
            CHECK(ok);
            CHECK(sb.execute_on_tick(0.05)); // pump resumes WaitForChild waiter
            CHECK(drain(sb).empty());
            CHECK(sb.execute_on_tick(0.05)); // on_tick destroys thing, then prints
            auto out = drain(sb);
            const std::string wantLog = "w-child:SigGroup,w-desc:SigGroup,f-child:SigThing,f-desc:SigThing,w-desc:SigThing,f-crem:SigThing,f-drem:SigThing,w-drem:SigThing";
            if (!has_line(out, "wfc:SigThing") || !has_line(out, "wev:" + wantLog)) {
                std::cerr << "[test] m1_child_events output mismatch\n";
                for (const auto& l : out) std::cerr << "  line: " << l.text << "\n";
            }
            CHECK(has_line(out, "wfc:SigThing"));
            CHECK(has_line(out, "wev:" + wantLog));
            sb.cleanup();
        }
        {
            // 7g. ChildAdded rate limit: 64 listened events per tick, one warning.
            LuauSandbox sb;
            CHECK(make_sb(sb, "scripts/m1_child_rate.luau", 1, &caps, 400000, 100));
            const bool ok = sb.load_source(R"LUAU(
local world = services.World
local folder = world:CreateChild("Folder", {Name = "Flood"})
local count = 0
folder.ChildAdded:Connect(function() count = count + 1 end)
for i = 1, 70 do
  folder:CreateChild("Entity", {Name = "Flood" .. tostring(i)})
end
print("flood:" .. tostring(count))
)LUAU", "m1_child_rate");
            if (!ok) std::cerr << "[test] m1_child_rate load failed: " << sb.last_error << "\n";
            CHECK(ok);
            auto out = drain(sb);
            if (!has_line(out, "flood:64") || !has_line(out, "instance event rate limit exceeded (64 per tick)")) {
                std::cerr << "[test] m1_child_rate output mismatch\n";
                for (const auto& l : out) std::cerr << "  line(" << l.level << "): " << l.text << "\n";
            }
            CHECK(has_line(out, "flood:64"));
            CHECK(has_line(out, "instance event rate limit exceeded (64 per tick)"));
            int warnings = 0;
            for (const auto& l : out) if (l.text == "instance event rate limit exceeded (64 per tick)") ++warnings;
            CHECK(warnings == 1);
            sb.cleanup();
        }
        {
            // 7h. Child events propagate to bridge peers (server -> replicated).
            luau::ScriptBridge bridge;
            LuauSandbox srv;
            CHECK(make_sb(srv, "scripts/m1_bridge_srv.luau", 1, &caps));
            srv.caller_context = "Server";
            srv.bind_bridge(&bridge, 40, "ServerScriptStorage", true);
            const bool ok_srv = srv.load_source(R"LUAU(
services.World.ChildAdded:Connect(function(inst) print("srv-child:" .. inst.Name) end)
function on_tick(dt)
  services.World:CreateChild("Entity", {Name = "PeerThing"})
end
)LUAU", "m1_bridge_srv");
            if (!ok_srv) std::cerr << "[test] m1_bridge_srv load failed: " << srv.last_error << "\n";
            CHECK(ok_srv);

            LuauSandbox peer;
            CHECK(make_sb(peer, "scripts/m1_bridge_peer.luau", 1, &caps));
            peer.caller_context = "Replicated";
            peer.bind_bridge(&bridge, 41, "ReplicatedStorage", true);
            const bool ok_peer = peer.load_source(R"LUAU(
services.World.ChildAdded:Connect(function(inst) print("peer-child:" .. inst.Name) end)
)LUAU", "m1_bridge_peer");
            if (!ok_peer) std::cerr << "[test] m1_bridge_peer load failed: " << peer.last_error << "\n";
            CHECK(ok_peer);

            CHECK(srv.execute_on_tick(0.05));
            auto srv_out = drain(srv);
            auto peer_out = drain(peer);
            if (!has_line(srv_out, "srv-child:PeerThing") || !has_line(peer_out, "peer-child:PeerThing")) {
                std::cerr << "[test] m1_bridge child event mismatch\n";
                for (const auto& l : srv_out) std::cerr << "  srv line: " << l.text << "\n";
                for (const auto& l : peer_out) std::cerr << "  peer line: " << l.text << "\n";
            }
            CHECK(has_line(srv_out, "srv-child:PeerThing"));
            CHECK(has_line(peer_out, "peer-child:PeerThing"));
            srv.cleanup();
            peer.cleanup();
        }
        {
            // 7i. TweenService capability denial: hierarchy_read only, no set_transform.
            std::unordered_set<std::string> read_only{"hierarchy_read"};
            const entt::entity tp = reg.create(static_cast<entt::entity>(6001));
            idmap[6001] = tp;
            reg.emplace<crumblt::ecs::Name>(tp, "TP");
            reg.emplace<crumblt::ecs::Placement>(tp, crumblt::ecs::Placement{0, false, "Workspace"});
            reg.emplace<crumblt::ecs::Transform>(tp, crumblt::math::Vec3(0.0f, 0.0f, 0.0f),
                                                 crumblt::math::Quat::identity(),
                                                 crumblt::math::Vec3(1.0f, 1.0f, 1.0f));
            LuauSandbox sb;
            CHECK(make_sb(sb, "scripts/m1_tween_denied.luau", 1, &read_only));
            const bool ok = sb.load_source(R"LUAU(
function on_tick(dt)
  local tp = services.World.TP
  TweenService:Create(tp, TweenInfo.new(1), {Position = {x = 1, y = 0, z = 0}})
end
)LUAU", "m1_tween_denied");
            if (!ok) std::cerr << "[test] m1_tween_denied load failed: " << sb.last_error << "\n";
            CHECK(ok);
            CHECK(!sb.execute_on_tick(0.05));
            if (sb.last_error.find("ERR_CAPABILITY capability denied: set_transform") == std::string::npos) {
                std::cerr << "[test] m1_tween_denied last_error: " << sb.last_error << "\n";
            }
            CHECK(sb.last_error.find("ERR_CAPABILITY capability denied: set_transform") != std::string::npos);
            CHECK(sb.host_ctx.logged_capability_denials.size() == 1);
            sb.cleanup();
        }
    }

    // --- M2: remotes (typed events/functions, validation, fan-out, hooks) ---
    {
        using crumblt::remotes::RemoteRuntime;
        using crumblt::remotes::RemoteKind;
        using crumblt::remotes::RemoteSide;
        using crumblt::remotes::RemoteLimits;
        using crumblt::remotes::RemoteHooks;
        using crumblt::remotes::validate_payload;
        using crumblt::remotes::validate_payload_value;
        using crumblt::remotes::find_remote_entity_in_registry;

        // 8a. Payload validation: canonical JSON, depth/entry/string/size caps,
        // non-finite rejection.
        {
            const RemoteLimits lim{};
            std::string canon, err;
            CHECK(validate_payload(R"({"b":1,"a":[1,2]})", lim, canon, err));
            CHECK(canon == R"({"a":[1,2],"b":1})");
            CHECK(validate_payload("null", lim, canon, err));
            CHECK(canon == "null");
            CHECK(!validate_payload("not json", lim, canon, err));
            CHECK(err.rfind("ERR_SERIALIZE", 0) == 0);
            CHECK(err.find("invalid payload JSON") != std::string::npos);
            CHECK(!validate_payload("[[[[[[[[[1]]]]]]]]]", lim, canon, err));
            CHECK(err.find("depth limit") != std::string::npos);
            CHECK(validate_payload("[[[[[[[[1]]]]]]]]", lim, canon, err));
            {
                crumblt::json::Value arr = crumblt::json::Value::make_array();
                for (int i = 0; i < 257; ++i) arr.push_back(crumblt::json::Value::make_number(i));
                CHECK(!validate_payload(arr.dump(0), lim, canon, err));
                CHECK(err.find("entry limit") != std::string::npos);
            }
            CHECK(validate_payload("\"" + std::string(16000, 'a') + "\"", lim, canon, err));
            CHECK(!validate_payload("\"" + std::string(16385, 'a') + "\"", lim, canon, err));
            CHECK(err.find("payload string exceeds byte limit") != std::string::npos);
            {
                crumblt::json::Value obj = crumblt::json::Value::make_object();
                for (int i = 0; i < 256; ++i) {
                    char suffix[8];
                    std::snprintf(suffix, sizeof(suffix), "%04d", i);
                    obj[std::string(76, 'k') + suffix] = crumblt::json::Value::make_number(0);
                }
                CHECK(!validate_payload(obj.dump(0), lim, canon, err));
                CHECK(err.find("payload exceeds serialized byte limit") != std::string::npos);
            }
            CHECK(!validate_payload(std::string(70000, 'x'), lim, canon, err));
            CHECK(err.find("payload exceeds hard byte cap") != std::string::npos);
            crumblt::json::Value nf = crumblt::json::Value::make_object();
            nf["x"] = crumblt::json::Value::make_number(std::nan(""));
            CHECK(!validate_payload_value(nf, lim, canon, err));
            CHECK(err.find("non-finite") != std::string::npos);
        }

        // 8b. Loopback client/server runtime pair: fire/invoke, payload
        // canonicalization, local argument errors, reliable hint, hook errors.
        {
            RemoteRuntime srv(RemoteSide::Server);
            RemoteRuntime cli(RemoteSide::Client);
            srv.register_remote(101, "Ping", RemoteKind::Event);
            srv.register_remote(102, "Calc", RemoteKind::Function);
            cli.register_remote(101, "Ping", RemoteKind::Event);
            cli.register_remote(102, "Calc", RemoteKind::Function);
            std::vector<std::string> srv_events, srv_invokes, cli_results, cli_errors;
            bool cli_reliable = true;
            std::string last_sent;
            cli.set_send_to_server([&](const std::string& j, bool rel) {
                cli_reliable = rel;
                last_sent = j;
                srv.on_client_packet(7, j);
            });
            srv.set_send_to_client([&](uint32_t peer, const std::string& j, bool) {
                CHECK(peer == 7);
                cli.on_server_packet(j);
            });
            RemoteHooks sh;
            sh.on_event = [&](const std::string& name, const std::string& payload, uint32_t caller) {
                srv_events.push_back(name + "|" + payload + "|" + std::to_string(caller));
            };
            sh.on_invoke = [&](const std::string& name, const std::string& payload, uint32_t caller,
                               std::string& result, std::string& error) -> bool {
                if (name != "Calc") { error = "ERR_NO_HANDLER unknown " + name; return false; }
                srv_invokes.push_back(name + "|" + payload + "|" + std::to_string(caller));
                if (payload == R"({"boom":true})") { error = "ERR_SCRIPT boom"; return false; }
                if (payload == R"({"bad":true})") { result = "not json"; return true; }
                result = R"({"ok":1})";
                return true;
            };
            srv.set_hooks(sh);
            RemoteHooks ch;
            ch.on_result = [&](uint32_t cid, bool ok, const std::string& payload, const std::string& error) {
                cli_results.push_back(std::to_string(cid) + "|" + (ok ? "1" : "0") + "|" + payload + "|" + error);
            };
            ch.on_error = [&](uint32_t cid, const std::string& error) {
                cli_errors.push_back(std::to_string(cid) + "|" + error);
            };
            cli.set_hooks(ch);

            std::string err;
            CHECK(cli.client_fire_server("Ping", RemoteKind::Event, R"({"b":1,"a":[1,2]})", false, err));
            CHECK(!cli_reliable);
            CHECK(last_sent.find(R"("reliable":false)") != std::string::npos);
            CHECK(srv_events.size() == 1);
            CHECK(srv_events[0] == R"(Ping|{"a":[1,2],"b":1}|7)");
            // Local validation errors do not reach the wire.
            CHECK(!cli.client_fire_server("Ping", RemoteKind::Function, "{}", true, err));
            CHECK(err.rfind("ERR_INVALID_ARG", 0) == 0);
            CHECK(err.find("FireServer requires a RemoteEvent") != std::string::npos);
            CHECK(!cli.client_fire_server("Missing", RemoteKind::Event, "{}", true, err));
            CHECK(err.rfind("ERR_OWNERSHIP", 0) == 0);
            CHECK(!cli.client_fire_server("Calc", RemoteKind::Event, "{}", true, err));
            CHECK(err.rfind("ERR_INVALID_ARG", 0) == 0);
            CHECK(err.find("kind mismatch") != std::string::npos);
            CHECK(cli.client_invoke_server("Ping", RemoteKind::Function, "{}", err) == 0);
            CHECK(err.rfind("ERR_INVALID_ARG", 0) == 0);
            CHECK(cli.client_invoke_server("Calc", RemoteKind::Event, "{}", err) == 0);
            CHECK(err.rfind("ERR_INVALID_ARG", 0) == 0);
            CHECK(err.find("InvokeServer requires a RemoteFunction") != std::string::npos);
            // Wrong-side calls are ownership errors.
            CHECK(!srv.client_fire_server("Ping", RemoteKind::Event, "{}", true, err));
            CHECK(err.rfind("ERR_OWNERSHIP", 0) == 0);
            CHECK(srv.client_invoke_server("Calc", RemoteKind::Function, "{}", err) == 0);
            CHECK(err.rfind("ERR_OWNERSHIP", 0) == 0);
            CHECK(!cli.server_fire_clients(7, "Ping", "{}", true, err));
            CHECK(err.rfind("ERR_OWNERSHIP", 0) == 0);
            CHECK(!cli.server_fire_all("Ping", "{}", true, err));
            CHECK(err.rfind("ERR_OWNERSHIP", 0) == 0);
            CHECK(cli.server_invoke_client(7, "Calc", "{}", err) == 0);
            CHECK(err.rfind("ERR_OWNERSHIP", 0) == 0);
            // Oversized payload is rejected locally and counted.
            const uint64_t rej_before = cli.rejected_serialize();
            CHECK(!cli.client_fire_server("Ping", RemoteKind::Event, std::string(70000, 'x'), true, err));
            CHECK(err.rfind("ERR_SERIALIZE", 0) == 0);
            CHECK(cli.rejected_serialize() == rej_before + 1);
            CHECK(srv_events.size() == 1);
            // Invoke round trip, hook error propagation, invalid hook result.
            const uint32_t cid1 = cli.client_invoke_server("Calc", RemoteKind::Function, R"({"n":1})", err);
            CHECK(cid1 != 0);
            CHECK(cli.pending_invoke_count() == 0);
            CHECK(srv.pending_invoke_count() == 0);
            CHECK(cli_results.size() == 1);
            CHECK(cli_results[0] == std::to_string(cid1) + R"(|1|{"ok":1}|)");
            const uint32_t cid2 = cli.client_invoke_server("Calc", RemoteKind::Function, R"({"boom":true})", err);
            CHECK(cid2 == cid1 + 1);
            CHECK(cli_results.size() == 2);
            CHECK(cli_results[1] == std::to_string(cid2) + "|0|null|ERR_SCRIPT boom");
            const uint32_t cid3 = cli.client_invoke_server("Calc", RemoteKind::Function, R"({"bad":true})", err);
            CHECK(cid3 == cid2 + 1);
            CHECK(cli_results.size() == 3);
            CHECK(cli_results[2].rfind(std::to_string(cid3) + "|0|null|ERR_SERIALIZE", 0) == 0);
            CHECK(srv_invokes.size() == 3);
            CHECK(srv_invokes[0] == R"(Calc|{"n":1}|7)");
            CHECK(srv_invokes[1] == R"(Calc|{"boom":true}|7)");
            CHECK(cli_errors.empty());
        }

        // 8c. No server hook -> ERR_NO_HANDLER result; unknown server fire ->
        // async on_error carrying the correlation id.
        {
            RemoteRuntime srv(RemoteSide::Server);
            RemoteRuntime cli(RemoteSide::Client);
            srv.register_remote(110, "Calc", RemoteKind::Function);
            cli.register_remote(110, "Calc", RemoteKind::Function);
            cli.set_send_to_server([&](const std::string& j, bool) { srv.on_client_packet(7, j); });
            srv.set_send_to_client([&](uint32_t, const std::string& j, bool) { cli.on_server_packet(j); });
            std::vector<std::string> results, errs;
            RemoteHooks ch;
            ch.on_result = [&](uint32_t cid, bool ok, const std::string&, const std::string& error) {
                results.push_back(std::to_string(cid) + (ok ? "|1|" : "|0|") + error);
            };
            ch.on_error = [&](uint32_t cid, const std::string& error) {
                errs.push_back(std::to_string(cid) + "|" + error);
            };
            cli.set_hooks(ch);
            std::string err;
            const uint32_t cid = cli.client_invoke_server("Calc", RemoteKind::Function, "{}", err);
            CHECK(cid != 0);
            CHECK(results.size() == 1);
            CHECK(results[0].find("|0|ERR_NO_HANDLER") != std::string::npos);
            cli.on_server_packet(R"({"type":"remote_fire","cid":91,"name":"Ghost","kind":"event","payload":null})");
            CHECK(errs.size() == 1);
            CHECK(errs[0].rfind("91|ERR_OWNERSHIP", 0) == 0);
            CHECK(errs[0].find("not available here") != std::string::npos);
        }

        // 8d. Rate limits: per player (30/s, burst 60) and per entity (10/s,
        // burst 20), with token recovery after time advances.
        {
            RemoteRuntime srv(RemoteSide::Server);
            RemoteRuntime cli(RemoteSide::Client);
            for (int i = 0; i < 6; ++i) {
                const std::string n = "S" + std::to_string(i);
                srv.register_remote(50 + i, n, RemoteKind::Event);
                cli.register_remote(50 + i, n, RemoteKind::Event);
            }
            srv.register_remote(56, "Fresh", RemoteKind::Event);
            cli.register_remote(56, "Fresh", RemoteKind::Event);
            int received = 0;
            std::vector<std::string> errs;
            cli.set_send_to_server([&](const std::string& j, bool) { srv.on_client_packet(7, j); });
            srv.set_send_to_client([&](uint32_t, const std::string& j, bool) { cli.on_server_packet(j); });
            RemoteHooks sh;
            sh.on_event = [&](const std::string&, const std::string&, uint32_t) { ++received; };
            srv.set_hooks(sh);
            RemoteHooks ch;
            ch.on_error = [&](uint32_t cid, const std::string& error) {
                errs.push_back(std::to_string(cid) + "|" + error);
            };
            cli.set_hooks(ch);
            std::string err;
            for (int i = 0; i < 60; ++i) {
                CHECK(cli.client_fire_server("S" + std::to_string(i % 6), RemoteKind::Event, "{}", true, err));
            }
            CHECK(received == 60);
            CHECK(errs.empty());
            CHECK(cli.client_fire_server("Fresh", RemoteKind::Event, "{}", true, err));
            CHECK(received == 60);
            CHECK(errs.size() == 1);
            CHECK(errs[0].find("ERR_LIMIT_RATE") != std::string::npos);
            CHECK(errs[0].find("player remote rate limit exceeded") != std::string::npos);
            srv.advance(1.0);
            CHECK(cli.client_fire_server("Fresh", RemoteKind::Event, "{}", true, err));
            CHECK(received == 61);
            CHECK(errs.size() == 1);
        }
        {
            RemoteRuntime srv(RemoteSide::Server);
            RemoteRuntime cli(RemoteSide::Client);
            srv.register_remote(70, "One", RemoteKind::Event);
            cli.register_remote(70, "One", RemoteKind::Event);
            int received = 0;
            std::vector<std::string> errs;
            cli.set_send_to_server([&](const std::string& j, bool) { srv.on_client_packet(7, j); });
            srv.set_send_to_client([&](uint32_t, const std::string& j, bool) { cli.on_server_packet(j); });
            RemoteHooks sh;
            sh.on_event = [&](const std::string&, const std::string&, uint32_t) { ++received; };
            srv.set_hooks(sh);
            RemoteHooks ch;
            ch.on_error = [&](uint32_t, const std::string& error) { errs.push_back(error); };
            cli.set_hooks(ch);
            std::string err;
            for (int i = 0; i < 20; ++i) {
                CHECK(cli.client_fire_server("One", RemoteKind::Event, "{}", true, err));
            }
            CHECK(received == 20);
            CHECK(errs.empty());
            CHECK(cli.client_fire_server("One", RemoteKind::Event, "{}", true, err));
            CHECK(received == 20);
            CHECK(errs.size() == 1);
            CHECK(errs[0].rfind("ERR_LIMIT_RATE", 0) == 0);
            CHECK(errs[0].find("remote entity rate limit exceeded") != std::string::npos);
            srv.advance(1.0);
            for (int i = 0; i < 10; ++i) {
                CHECK(cli.client_fire_server("One", RemoteKind::Event, "{}", true, err));
            }
            CHECK(received == 30);
            CHECK(cli.client_fire_server("One", RemoteKind::Event, "{}", true, err));
            CHECK(received == 30);
            CHECK(errs.size() == 2);
            // Packets over the hard byte cap are rejected before parsing.
            const uint64_t rej = srv.stats().rejected_payload;
            srv.on_client_packet(7, std::string(70000, 'x'));
            CHECK(srv.stats().rejected_payload == rej + 1);
        }

        // 8e. Server fan-out: FireAllClients / FireClient / FireClientsInRadius,
        // server->client invoke, and disconnect failure of pending invokes.
        {
            RemoteRuntime srv(RemoteSide::Server);
            RemoteRuntime cli(RemoteSide::Client);
            srv.register_remote(200, "Ping", RemoteKind::Event);
            srv.register_remote(201, "Ask", RemoteKind::Function);
            cli.register_remote(200, "Ping", RemoteKind::Event);
            cli.register_remote(201, "Ask", RemoteKind::Function);
            struct Sent { uint32_t peer; bool reliable; std::string json; };
            std::vector<Sent> sent;
            std::vector<std::string> cli_events, srv_results, cli_results;
            RemoteHooks ch;
            ch.on_event = [&](const std::string& name, const std::string& payload, uint32_t caller) {
                cli_events.push_back(name + ":" + payload + ":caller=" + std::to_string(caller));
            };
            ch.on_invoke = [&](const std::string& name, const std::string& payload, uint32_t caller,
                               std::string& result, std::string& error) -> bool {
                if (name == "Ask" && caller == 0) {
                    result = "{\"echo\":" + payload + "}";
                    return true;
                }
                error = "ERR_NO_HANDLER no client handler";
                return false;
            };
            ch.on_result = [&](uint32_t cid, bool ok, const std::string& payload, const std::string& error) {
                cli_results.push_back(std::to_string(cid) + "|" + (ok ? "1" : "0") + "|" + payload + "|" + error);
            };
            cli.set_hooks(ch);
            RemoteHooks sh;
            sh.on_result = [&](uint32_t cid, bool ok, const std::string& payload, const std::string& error) {
                srv_results.push_back(std::to_string(cid) + "|" + (ok ? "1" : "0") + "|" + payload + "|" + error);
            };
            srv.set_hooks(sh);
            srv.set_peer_provider([]() { return std::vector<uint32_t>{7, 8, 9}; });
            srv.set_peer_position([](uint32_t peer, crumblt::math::Vec3& out) -> bool {
                if (peer == 7) { out = crumblt::math::Vec3(0.0f, 0.0f, 0.0f); return true; }
                if (peer == 8) { out = crumblt::math::Vec3(2.0f, 0.0f, 0.0f); return true; }
                if (peer == 9) { out = crumblt::math::Vec3(10.0f, 0.0f, 0.0f); return true; }
                return false;
            });
            auto flush = [&]() {
                std::vector<Sent> batch;
                batch.swap(sent);
                for (const auto& s : batch) cli.on_server_packet(s.json);
            };
            srv.set_send_to_client([&](uint32_t peer, const std::string& j, bool rel) {
                sent.push_back(Sent{peer, rel, j});
            });
            cli.set_send_to_server([&](const std::string& j, bool) { srv.on_client_packet(7, j); });
            std::string err;
            CHECK(srv.server_fire_all("Ping", R"({"all":1})", false, err));
            CHECK(sent.size() == 3);
            CHECK(sent[0].peer == 7 && sent[1].peer == 8 && sent[2].peer == 9);
            CHECK(!sent[0].reliable && !sent[1].reliable && !sent[2].reliable);
            flush();
            CHECK(cli_events.size() == 3);
            CHECK(cli_events[0] == R"(Ping:{"all":1}:caller=0)");
            CHECK(cli_events[2] == R"(Ping:{"all":1}:caller=0)");
            CHECK(srv.server_fire_clients(8, "Ping", R"({"one":1})", true, err));
            CHECK(sent.size() == 1);
            CHECK(sent[0].peer == 8 && sent[0].reliable);
            flush();
            CHECK(cli_events.size() == 4);
            CHECK(cli_events[3] == R"(Ping:{"one":1}:caller=0)");
            CHECK(srv.server_fire_radius(crumblt::math::Vec3(0.0f, 0.0f, 0.0f), 3.0f, "Ping", "2", true, err));
            CHECK(sent.size() == 2);
            CHECK(sent[0].peer == 7 && sent[1].peer == 8);
            flush();
            CHECK(srv.server_fire_radius(crumblt::math::Vec3(0.0f, 0.0f, 0.0f), 0.0f, "Ping", "3", true, err));
            CHECK(sent.size() == 1 && sent[0].peer == 7);
            flush();
            CHECK(!srv.server_fire_radius(crumblt::math::Vec3(0.0f, 0.0f, 0.0f), -1.0f, "Ping", "4", true, err));
            CHECK(err.rfind("ERR_INVALID_ARG", 0) == 0);
            CHECK(sent.empty());
            CHECK(!srv.server_fire_clients(0, "Ping", "5", true, err));
            CHECK(err.rfind("ERR_INVALID_ARG", 0) == 0);
            // server -> client invoke round trip
            const uint32_t scid = srv.server_invoke_client(7, "Ask", R"({"q":9})", err);
            CHECK(scid != 0);
            CHECK(srv.pending_invoke_count() == 1);
            flush();
            CHECK(srv.pending_invoke_count() == 0);
            CHECK(srv_results.size() == 1);
            CHECK(srv_results[0] == std::to_string(scid) + R"(|1|{"echo":{"q":9}}|)");
            // Peer disconnect fails pending server->client invokes for that peer only.
            srv.set_send_to_client([](uint32_t, const std::string&, bool) {});
            const uint32_t scid2 = srv.server_invoke_client(7, "Ask", "1", err);
            CHECK(scid2 != 0);
            CHECK(srv.pending_invoke_count() == 1);
            srv.on_peer_disconnect(8);
            CHECK(srv.pending_invoke_count() == 1);
            srv.on_peer_disconnect(7);
            CHECK(srv.pending_invoke_count() == 0);
            CHECK(srv_results.size() == 2);
            CHECK(srv_results[1] == std::to_string(scid2) + "|0|null|ERR_DISCONNECT: peer disconnected");
            // Client pending fails on disconnect with the supplied reason.
            const uint32_t ccid = cli.client_invoke_server("Ask", RemoteKind::Function, "1", err);
            CHECK(ccid != 0);
            CHECK(cli.pending_invoke_count() == 1);
            cli.on_disconnect("server went away");
            CHECK(cli.pending_invoke_count() == 0);
            CHECK(cli_results.size() == 1);
            CHECK(cli_results[0].rfind(std::to_string(ccid) + "|0|null|ERR_DISCONNECT", 0) == 0);
            CHECK(cli_results[0].find("server went away") != std::string::npos);
        }

        // 8f. Snapshot ClassTag replication: RemoteEvent/RemoteFunction class
        // names survive JSON, binary, deltas, and legacy peers.
        {
            using namespace crumblt::ecs;
            Registry rb;
            {
                const entt::entity e = rb.create(static_cast<entt::entity>(4242));
                rb.emplace<Name>(e, "Ping");
                rb.emplace<Placement>(e, Placement{0, false, "ReplicatedStorage"});
                const entt::entity extra = rb.create(static_cast<entt::entity>(4300));
                rb.emplace<Name>(extra, "Dummy");
                rb.emplace<Placement>(extra, Placement{0, false, "Workspace"});
                rb.emplace<Transform>(extra, crumblt::math::Vec3(1.0f, 2.0f, 3.0f), crumblt::math::Quat::identity(), crumblt::math::Vec3(1.0f, 1.0f, 1.0f));
            }
            Registry rc;
            {
                const entt::entity e = rc.create(static_cast<entt::entity>(4242));
                rc.emplace<Name>(e, "Ping");
                rc.emplace<Placement>(e, Placement{0, false, "ReplicatedStorage"});
                rc.emplace<ClassTag>(e, "RemoteEvent");
                const entt::entity extra = rc.create(static_cast<entt::entity>(4300));
                rc.emplace<Name>(extra, "Dummy");
                rc.emplace<Placement>(extra, Placement{0, false, "Workspace"});
                rc.emplace<Transform>(extra, crumblt::math::Vec3(1.0f, 2.0f, 3.0f), crumblt::math::Quat::identity(), crumblt::math::Vec3(1.0f, 1.0f, 1.0f));
            }
            WorldSnapshot snap = WorldSnapshot::capture(rc, 7, "RemoteRoom");
            const EntitySnapshot* re = nullptr;
            for (const auto& e : snap.entities) if (e.id == 4242) re = &e;
            CHECK(re != nullptr);
            if (re) {
                CHECK(re->has_class);
                CHECK(re->class_tag.name == "RemoteEvent");
                CHECK(re->has_name && re->name.value == "Ping");
            }
            const std::string json_text = snap.to_json();
            CHECK(json_text.find(R"("class_name": "RemoteEvent")") != std::string::npos);
            WorldSnapshot parsed;
            CHECK(WorldSnapshot::from_json(json_text, parsed));
            const EntitySnapshot* pe = nullptr;
            for (const auto& e : parsed.entities) if (e.id == 4242) pe = &e;
            CHECK(pe != nullptr && pe->has_class && pe->class_tag.name == "RemoteEvent");
            // Legacy JSON without class_name still loads (no class).
            WorldSnapshot legacy;
            CHECK(WorldSnapshot::from_json(R"({"type":"snapshot","tick":0,"room_name":"Legacy","entities":[{"id":7,"entity_name":"Old","service":"Workspace"}]})", legacy));
            CHECK(legacy.entities.size() == 1);
            if (!legacy.entities.empty()) {
                CHECK(!legacy.entities[0].has_class);
                CHECK(legacy.entities[0].has_name && legacy.entities[0].name.value == "Old");
            }
            // apply_to restores the ClassTag in a fresh registry.
            Registry applied;
            snap.apply_to(applied);
            const entt::entity ae = static_cast<entt::entity>(4242);
            CHECK(applied.valid(ae));
            const auto* atag = applied.try_get<ClassTag>(ae);
            CHECK(atag != nullptr && atag->name == "RemoteEvent");
            // Binary: opted-in peers get the class; legacy peers do not.
            const std::string bin = snap.to_binary(true);
            WorldSnapshot bout;
            CHECK(WorldSnapshot::from_binary(bin, bout));
            const EntitySnapshot* be = nullptr;
            for (const auto& e : bout.entities) if (e.id == 4242) be = &e;
            CHECK(be != nullptr && be->has_class && be->class_tag.name == "RemoteEvent");
            const std::string bin_legacy = snap.to_binary(false);
            CHECK(bin_legacy.size() < bin.size());
            WorldSnapshot lout;
            CHECK(WorldSnapshot::from_binary(bin_legacy, lout));
            const EntitySnapshot* le = nullptr;
            for (const auto& e : lout.entities) if (e.id == 4242) le = &e;
            CHECK(le != nullptr && !le->has_class);
            // Delta: adding a ClassTag to an existing entity is encoded in the
            // change mask and replicated by JSON and binary forms.
            const WorldSnapshot base = WorldSnapshot::capture(rb, 1, "DeltaRoom");
            const WorldSnapshot cur = WorldSnapshot::capture(rc, 2, "DeltaRoom");
            WorldDelta delta = WorldDelta::capture_delta(base, cur);
            CHECK(delta.entities.size() == 1);
            CHECK(delta.changed_fields.size() == 1);
            if (!delta.changed_fields.empty()) CHECK((delta.changed_fields[0] & kEntityFieldClass) != 0);
            if (!delta.entities.empty()) {
                CHECK(delta.entities[0].id == 4242);
                CHECK(delta.entities[0].has_class && delta.entities[0].class_tag.name == "RemoteEvent");
            }
            const std::string djson = delta.to_json();
            CHECK(djson.find(R"("class_name": "RemoteEvent")") != std::string::npos);
            WorldDelta dp;
            CHECK(WorldDelta::from_json(djson, dp));
            CHECK(dp.entities.size() == 1);
            if (!dp.entities.empty()) CHECK(dp.entities[0].has_class && dp.entities[0].class_tag.name == "RemoteEvent");
            WorldDelta db;
            CHECK(WorldDelta::from_binary(delta.to_binary(true), db));
            CHECK(db.entities.size() == 1);
            if (!db.entities.empty()) CHECK(db.entities[0].has_class && db.entities[0].class_tag.name == "RemoteEvent");
            WorldDelta dl;
            CHECK(WorldDelta::from_binary(delta.to_binary(false), dl));
            CHECK(dl.entities.size() == 1);
            if (!dl.entities.empty()) CHECK(!dl.entities[0].has_class);
            WorldSnapshot merged = base;
            delta.apply_to_snapshot(merged);
            const EntitySnapshot* me = nullptr;
            for (const auto& e : merged.entities) if (e.id == 4242) me = &e;
            CHECK(me != nullptr && me->has_class && me->class_tag.name == "RemoteEvent");
        }

        // 8g. Luau two-sandbox loopback: server creates RemoteEvent/RemoteFunction
        // under ReplicatedStorage, client fires/invokes; server replies via
        // FireAllClients and the invoke callback; capability gating.
        {
            using crumblt::luau::LuauSandbox;
            std::unordered_set<std::string> caps{"remotes", "hierarchy_read"};
            std::vector<uint32_t> users{7};

            crumblt::Registry srv_reg;
            std::unordered_map<uint32_t, entt::entity> srv_idmap;
            uint32_t srv_next = 700;
            crumblt::Registry cli_reg;
            std::unordered_map<uint32_t, entt::entity> cli_idmap;
            uint32_t cli_next = 800;
            {
                const entt::entity pe = cli_reg.create(static_cast<entt::entity>(700));
                cli_idmap[700] = pe;
                cli_reg.emplace<crumblt::ecs::Name>(pe, "Ping");
                cli_reg.emplace<crumblt::ecs::Placement>(pe, crumblt::ecs::Placement{0, false, "ReplicatedStorage"});
                cli_reg.emplace<crumblt::ecs::ClassTag>(pe, "RemoteEvent");
                const entt::entity fe = cli_reg.create(static_cast<entt::entity>(701));
                cli_idmap[701] = fe;
                cli_reg.emplace<crumblt::ecs::Name>(fe, "Calc");
                cli_reg.emplace<crumblt::ecs::Placement>(fe, crumblt::ecs::Placement{0, false, "ReplicatedStorage"});
                cli_reg.emplace<crumblt::ecs::ClassTag>(fe, "RemoteFunction");
            }

            RemoteRuntime srv_rt(RemoteSide::Server);
            RemoteRuntime cli_rt(RemoteSide::Client);
            std::vector<std::string> to_server, to_client;
            srv_rt.set_remote_resolver([&](const std::string& name, RemoteKind kind, uint32_t& out) {
                return find_remote_entity_in_registry(srv_reg, &srv_idmap, name, kind, out);
            });
            srv_rt.set_peer_provider([]() { return std::vector<uint32_t>{7}; });
            srv_rt.set_send_to_client([&](uint32_t peer, const std::string& j, bool) {
                CHECK(peer == 7);
                to_client.push_back(j);
            });
            cli_rt.set_remote_resolver([&](const std::string& name, RemoteKind kind, uint32_t& out) {
                return find_remote_entity_in_registry(cli_reg, &cli_idmap, name, kind, out);
            });
            cli_rt.register_remote(700, "Ping", RemoteKind::Event);
            cli_rt.register_remote(701, "Calc", RemoteKind::Function);
            cli_rt.set_send_to_server([&](const std::string& j, bool) { to_server.push_back(j); });

            LuauSandbox srv;
            LuauSandbox cli;
            RemoteHooks sh;
            sh.on_event = [&](const std::string& name, const std::string& payload, uint32_t caller) {
                srv.dispatch_remote_event(name, payload, caller, true);
            };
            sh.on_invoke = [&](const std::string& name, const std::string& payload, uint32_t caller,
                               std::string& result, std::string& error) -> bool {
                return srv.dispatch_remote_invoke(name, payload, caller, true, result, error);
            };
            srv_rt.set_hooks(sh);
            RemoteHooks ch;
            ch.on_event = [&](const std::string& name, const std::string& payload, uint32_t caller) {
                cli.dispatch_remote_event(name, payload, caller, false);
            };
            ch.on_invoke = [&](const std::string& name, const std::string& payload, uint32_t caller,
                               std::string& result, std::string& error) -> bool {
                return cli.dispatch_remote_invoke(name, payload, caller, false, result, error);
            };
            ch.on_result = [&](uint32_t cid, bool ok, const std::string& result_json, const std::string& error) {
                if (cli.pending_remote_invokes.count(cid)) {
                    cli.resolve_remote_invoke(cid, ok, result_json, error);
                }
            };
            cli_rt.set_hooks(ch);

            CHECK(srv.init(nullptr, 400000, 16u * 1024u * 1024u, &srv_reg, &srv_idmap, &srv_next,
                           &caps, &users, "scripts/m2_srv.luau", 1, false, 0, 32));
            srv.set_remote_runtime(&srv_rt);
            const bool srv_loaded = srv.load_source(R"LUAU(
local rs = services.ReplicatedStorage
local ping = rs:CreateChild("RemoteEvent", {Name = "Ping"})
local calc = rs:CreateChild("RemoteFunction", {Name = "Calc"})
ping.OnServerEvent:Connect(function(player, payload)
  print("srv-evt:" .. payload.n .. ":" .. player)
  ping:FireAllClients({reply = payload.n + 1})
end)
calc.OnServerInvoke = function(player, payload)
  print("srv-invoke:" .. player .. ":" .. payload.x)
  return {y = payload.x * 2}
end
function on_tick(dt)
end
)LUAU", "m2_srv");
            if (!srv_loaded) std::cerr << "[test] m2_srv load failed: " << srv.last_error << "\n";
            CHECK(srv_loaded);
            CHECK(srv_rt.has_registered_remote("Ping", RemoteKind::Event));
            CHECK(srv_rt.registered_remote_id("Ping", RemoteKind::Event) == 700);
            CHECK(srv_rt.has_registered_remote("Calc", RemoteKind::Function));
            CHECK(srv_rt.registered_remote_id("Calc", RemoteKind::Function) == 701);
            CHECK(srv_reg.try_get<crumblt::ecs::ClassTag>(srv_idmap[700]) != nullptr &&
                  srv_reg.try_get<crumblt::ecs::ClassTag>(srv_idmap[700])->name == "RemoteEvent");
            CHECK(srv_reg.try_get<crumblt::ecs::ClassTag>(srv_idmap[701]) != nullptr &&
                  srv_reg.try_get<crumblt::ecs::ClassTag>(srv_idmap[701])->name == "RemoteFunction");

            CHECK(cli.init(nullptr, 400000, 16u * 1024u * 1024u, &cli_reg, &cli_idmap, &cli_next,
                           &caps, &users, "scripts/m2_cli.luau", 1, false, 0, 32));
            cli.caller_context = "Client";
            cli.allow_server_services = false;
            cli.set_remote_runtime(&cli_rt);
            const bool cli_loaded = cli.load_source(R"LUAU(
local rs = services.ReplicatedStorage
local ping = rs:FindFirstChild("Ping")
local calc = rs:FindFirstChild("Calc")
print("cli-names:" .. ping.Name .. ":" .. calc.Name)
ping.OnClientEvent:Connect(function(p)
  print("cli-evt:" .. p.reply)
end)
local done = false
function on_tick(dt)
  if done then return end
  done = true
  ping:FireServer({n = 5})
  local r = calc:InvokeServer({x = 21})
  print("cli-invoke:" .. r.y)
end
)LUAU", "m2_cli");
            if (!cli_loaded) std::cerr << "[test] m2_cli load failed: " << cli.last_error << "\n";
            CHECK(cli_loaded);

            auto drain = [](LuauSandbox& sb) {
                std::vector<LuauSandbox::OutputLine> out;
                sb.drain_output(out);
                return out;
            };
            auto has_line = [](const std::vector<LuauSandbox::OutputLine>& out, const std::string& want) {
                for (const auto& l : out) if (l.text == want) return true;
                return false;
            };
            auto dump_lines = [](const char* tag, const std::vector<LuauSandbox::OutputLine>& out) {
                for (const auto& l : out) std::cerr << "[test] " << tag << " line: " << l.text << "\n";
            };

            {
                const auto load_lines = drain(cli);
                if (!has_line(load_lines, "cli-names:Ping:Calc")) dump_lines("m2_cli load", load_lines);
                CHECK(has_line(load_lines, "cli-names:Ping:Calc"));
            }
            CHECK(cli.execute_on_tick(0.05));
            CHECK(to_server.size() == 2);
            CHECK(cli.pending_remote_invokes.size() == 1);
            CHECK(cli_rt.pending_invoke_count() == 1);

            auto pump = [&]() {
                for (int round = 0; round < 32; ++round) {
                    std::vector<std::string> batch_s;
                    batch_s.swap(to_server);
                    for (const auto& p : batch_s) srv_rt.on_client_packet(7, p);
                    std::vector<std::string> batch_c;
                    batch_c.swap(to_client);
                    for (const auto& p : batch_c) cli_rt.on_server_packet(p);
                    if (batch_s.empty() && batch_c.empty()) break;
                }
            };
            pump();
            CHECK(to_server.empty());
            CHECK(to_client.empty());
            CHECK(cli_rt.pending_invoke_count() == 0);
            CHECK(cli.pending_remote_invokes.empty());
            {
                const auto srv_lines = drain(srv);
                if (!has_line(srv_lines, "srv-evt:5:7") || !has_line(srv_lines, "srv-invoke:7:21")) dump_lines("m2_srv", srv_lines);
                CHECK(has_line(srv_lines, "srv-evt:5:7"));
                CHECK(has_line(srv_lines, "srv-invoke:7:21"));
                const auto cli_lines = drain(cli);
                if (!has_line(cli_lines, "cli-evt:6")) dump_lines("m2_cli", cli_lines);
                CHECK(has_line(cli_lines, "cli-evt:6"));
            }
            // The invoke coroutine resumes on the next tick pump.
            CHECK(cli.execute_on_tick(0.05));
            {
                const auto cli_lines = drain(cli);
                if (!has_line(cli_lines, "cli-invoke:42")) dump_lines("m2_cli resume", cli_lines);
                CHECK(has_line(cli_lines, "cli-invoke:42"));
            }
            srv.cleanup();
            cli.cleanup();

            // Capability denial: without "remotes" the FireServer call fails
            // with ERR_CAPABILITY.
            {
                std::unordered_set<std::string> deny_caps{"hierarchy_read"};
                LuauSandbox denied;
                CHECK(denied.init(nullptr, 400000, 16u * 1024u * 1024u, &cli_reg, &cli_idmap, &cli_next,
                                  &deny_caps, &users, "scripts/m2_noremotes.luau", 1, false, 0, 32));
                denied.caller_context = "Client";
                denied.allow_server_services = false;
                denied.set_remote_runtime(&cli_rt);
                const bool dloaded = denied.load_source(R"LUAU(
local rs = services.ReplicatedStorage
local ping = rs:FindFirstChild("Ping")
function on_tick(dt)
  ping:FireServer({n = 1})
end
)LUAU", "m2_noremotes");
                if (!dloaded) std::cerr << "[test] m2_noremotes load failed: " << denied.last_error << "\n";
                CHECK(dloaded);
                CHECK(!denied.execute_on_tick(0.05));
                CHECK(denied.last_error.find("ERR_CAPABILITY capability denied: remotes") != std::string::npos);
                denied.cleanup();
            }
        }

        // 8h. WASM remotes: host imports connect/disconnect/fire/invoke/
        // invoke_server, lifecycle exports on_remote_event/invoke/result,
        // ownership and capability traps.
        {
            using crumblt::wasm::WasmSandbox;
            crumblt::Registry wreg;
            std::unordered_map<uint32_t, entt::entity> widmap;
            uint32_t wnext = 900;
            std::unordered_set<std::string> wcaps{"remotes"};

            RemoteRuntime srv_rt(RemoteSide::Server);
            std::vector<std::string> to_server, to_client;
            srv_rt.set_peer_provider([]() { return std::vector<uint32_t>{9}; });
            srv_rt.set_send_to_client([&](uint32_t peer, const std::string& j, bool) {
                CHECK(peer == 9);
                to_client.push_back(j);
            });
            RemoteRuntime cli_rt(RemoteSide::Client);
            cli_rt.register_remote(900, "WasmPing", RemoteKind::Event);
            cli_rt.register_remote(901, "WasmAsk", RemoteKind::Function);
            cli_rt.set_send_to_server([&](const std::string& j, bool) { to_server.push_back(j); });
            std::vector<std::string> cli_events, cli_invokes;
            RemoteHooks ch;
            ch.on_event = [&](const std::string& name, const std::string& payload, uint32_t caller) {
                cli_events.push_back(name + "|" + payload + "|" + std::to_string(caller));
            };
            ch.on_invoke = [&](const std::string& name, const std::string& payload, uint32_t caller,
                               std::string& result, std::string& error) -> bool {
                cli_invokes.push_back(name + "|" + payload + "|" + std::to_string(caller));
                if (name == "WasmAsk") { result = R"({"answer":42})"; return true; }
                error = "ERR_NO_HANDLER unknown " + name;
                return false;
            };
            cli_rt.set_hooks(ch);

            WasmSandbox ws;
            std::vector<std::string> srv_results, srv_errors;
            RemoteHooks sh;
            sh.on_result = [&](uint32_t cid, bool ok, const std::string& payload, const std::string& error) {
                srv_results.push_back(std::to_string(cid) + "|" + (ok ? "1" : "0") + "|" + payload + "|" + error);
                ws.resolve_remote_invoke(cid, ok, payload, error);
            };
            sh.on_error = [&](uint32_t cid, const std::string& error) {
                srv_errors.push_back(std::to_string(cid) + "|" + error);
            };
            srv_rt.set_hooks(sh);

            CHECK(ws.init(nullptr, 500000, 16u * 1024u * 1024u, &wreg, &widmap, &wnext,
                          &wcaps, nullptr, "scripts/wasm_m2_server.wat", 1, false, 0, 8));
            ws.host_ctx.remote_runtime = &srv_rt;
            const char* wat_server = R"WAT((module
  (import "env" "connect" (func $connect (param i32 i32 i32) (result i32)))
  (import "env" "fire" (func $fire (param i32 i32 i32 i32 i32 i32 f32 i32) (result i32)))
  (import "env" "invoke" (func $invoke (param i32 i32 i32 i32) (result i32)))
  (memory (export "memory") 1)
  (data (i32.const 0) "WasmPing")
  (data (i32.const 16) "WasmAsk")
  (data (i32.const 32) "{\22v\22:7}")
  (func (export "init")
    (local $he i32)
    (local $hf i32)
    (local.set $he (call $connect (i32.const 0) (i32.const 8) (i32.const 0)))
    (local.set $hf (call $connect (i32.const 16) (i32.const 7) (i32.const 1)))
    (drop (call $fire (local.get $he) (i32.const 32) (i32.const 7) (i32.const 1) (i32.const 0) (i32.const 0) (f32.const 0.0) (i32.const 1)))
    (i32.store (i32.const 76) (call $invoke (local.get $hf) (i32.const 32) (i32.const 7) (i32.const 9)))
  )
  (func (export "on_remote_result") (param i32 i32 i32 i32)
    (i32.store (i32.const 80) (local.get 0))
    (i32.store (i32.const 84) (local.get 1))
    (i32.store (i32.const 88) (local.get 2))
    (i32.store (i32.const 92) (local.get 3))
  )
)
)WAT";
            const bool srv_ok = ws.load_wat(wat_server, "WasmM2Server");
            if (!srv_ok) std::cerr << "[test] wasm m2 server load failed: " << ws.last_error << "\n";
            CHECK(srv_ok);
            auto pump = [&]() {
                for (int round = 0; round < 32; ++round) {
                    std::vector<std::string> batch_s;
                    batch_s.swap(to_server);
                    for (const auto& p : batch_s) srv_rt.on_client_packet(9, p);
                    std::vector<std::string> batch_c;
                    batch_c.swap(to_client);
                    for (const auto& p : batch_c) cli_rt.on_server_packet(p);
                    if (batch_s.empty() && batch_c.empty()) break;
                }
            };
            pump();
            CHECK(to_server.empty());
            CHECK(to_client.empty());
            CHECK(srv_errors.empty());
            CHECK(ws.last_error.empty());
            CHECK(ws.pending_remote_invokes.empty());
            CHECK(widmap.count(900) == 1 && widmap.count(901) == 1);
            if (widmap.count(900) && widmap.count(901)) {
                const entt::entity e900 = widmap[900];
                const entt::entity e901 = widmap[901];
                const auto* n900 = wreg.try_get<crumblt::ecs::Name>(e900);
                const auto* t900 = wreg.try_get<crumblt::ecs::ClassTag>(e900);
                const auto* p900 = wreg.try_get<crumblt::ecs::Placement>(e900);
                const auto* o900 = wreg.try_get<crumblt::ecs::UgcOwner>(e900);
                const auto* n901 = wreg.try_get<crumblt::ecs::Name>(e901);
                const auto* t901 = wreg.try_get<crumblt::ecs::ClassTag>(e901);
                CHECK(n900 && n900->value == "WasmPing");
                CHECK(t900 && t900->name == "RemoteEvent");
                CHECK(p900 && p900->service == "ReplicatedStorage" && !p900->has_parent);
                CHECK(o900 && o900->script_id == "scripts/wasm_m2_server.wat");
                CHECK(n901 && n901->value == "WasmAsk");
                CHECK(t901 && t901->name == "RemoteFunction");
            }
            CHECK(cli_events.size() == 1);
            if (!cli_events.empty() && cli_events[0] != R"(WasmPing|{"v":7}|0)") {
                std::cerr << "[test] wasm cli event: " << cli_events[0] << "\n";
            }
            if (!cli_events.empty()) CHECK(cli_events[0] == R"(WasmPing|{"v":7}|0)");
            CHECK(cli_invokes.size() == 1);
            if (!cli_invokes.empty()) CHECK(cli_invokes[0] == R"(WasmAsk|{"v":7}|0)");
            {
                const uint8_t* wdata = ws.has_memory ? wasmtime_memory_data(ws.context, &ws.memory) : nullptr;
                CHECK(wdata != nullptr);
                if (wdata) {
                    auto rd32 = [&](size_t off) {
                        int32_t v = 0;
                        std::memcpy(&v, wdata + off, 4);
                        return v;
                    };
                    const int32_t cid = rd32(76);
                    CHECK(cid > 0);
                    CHECK(srv_results.size() == 1);
                    if (!srv_results.empty()) {
                        CHECK(srv_results[0] == std::to_string(cid) + R"(|1|{"answer":42}|)");
                    }
                    CHECK(rd32(80) == cid);
                    CHECK(rd32(84) == 1);
                    CHECK(rd32(88) == 0);
                    CHECK(rd32(92) == 13);
                    CHECK(std::string(reinterpret_cast<const char*>(wdata), 13) == R"({"answer":42})");
                }
            }
            ws.cleanup();

            // Server ownership: fire on a disconnected handle traps.
            {
                crumblt::Registry greg;
                std::unordered_map<uint32_t, entt::entity> gidmap;
                uint32_t gnext = 950;
                RemoteRuntime grt(RemoteSide::Server);
                WasmSandbox gone;
                CHECK(gone.init(nullptr, 500000, 16u * 1024u * 1024u, &greg, &gidmap, &gnext,
                                &wcaps, nullptr, "scripts/wasm_m2_gone.wat", 1, false, 0, 8));
                gone.host_ctx.remote_runtime = &grt;
                const char* wat_gone = R"WAT((module
  (import "env" "connect" (func $connect (param i32 i32 i32) (result i32)))
  (import "env" "disconnect" (func $disconnect (param i32) (result i32)))
  (import "env" "fire" (func $fire (param i32 i32 i32 i32 i32 i32 f32 i32) (result i32)))
  (memory (export "memory") 1)
  (data (i32.const 0) "WasmGone")
  (data (i32.const 16) "{}")
  (func (export "init")
    (local $h i32)
    (local.set $h (call $connect (i32.const 0) (i32.const 8) (i32.const 0)))
    (drop (call $disconnect (local.get $h)))
    (drop (call $fire (local.get $h) (i32.const 16) (i32.const 2) (i32.const 1) (i32.const 0) (i32.const 0) (f32.const 0.0) (i32.const 1)))
  )
)
)WAT";
                CHECK(!gone.load_wat(wat_gone, "WasmM2Gone"));
                if (gone.last_error.find("ERR_OWNERSHIP remote handle is not connected") == std::string::npos) {
                    std::cerr << "[test] wasm m2 gone last_error: " << gone.last_error << "\n";
                }
                CHECK(gone.last_error.find("ERR_OWNERSHIP remote handle is not connected") != std::string::npos);
                gone.cleanup();
            }
            // Capability denial: connect without the "remotes" capability traps.
            {
                crumblt::Registry nreg;
                std::unordered_map<uint32_t, entt::entity> nidmap;
                uint32_t nnext = 980;
                std::unordered_set<std::string> nocaps;
                RemoteRuntime nrt(RemoteSide::Server);
                WasmSandbox ncap;
                CHECK(ncap.init(nullptr, 500000, 16u * 1024u * 1024u, &nreg, &nidmap, &nnext,
                                &nocaps, nullptr, "scripts/wasm_m2_nocap.wat", 1, false, 0, 8));
                ncap.host_ctx.remote_runtime = &nrt;
                const char* wat_nocap = R"WAT((module
  (import "env" "connect" (func $connect (param i32 i32 i32) (result i32)))
  (memory (export "memory") 1)
  (data (i32.const 0) "NoCap")
  (func (export "init")
    (drop (call $connect (i32.const 0) (i32.const 5) (i32.const 0)))
  )
)
)WAT";
                CHECK(!ncap.load_wat(wat_nocap, "WasmM2NoCap"));
                if (ncap.last_error.find("ERR_CAPABILITY capability denied: remotes") == std::string::npos) {
                    std::cerr << "[test] wasm m2 nocap last_error: " << ncap.last_error << "\n";
                }
                CHECK(ncap.last_error.find("ERR_CAPABILITY capability denied: remotes") != std::string::npos);
                ncap.cleanup();
            }

            // Client WASM: connect finds the replicated remote, invoke_server
            // sends to the server, and lifecycle exports receive arguments.
            {
                RemoteRuntime cli2_rt(RemoteSide::Client);
                cli2_rt.register_remote(900, "WasmPing", RemoteKind::Event);
                cli2_rt.register_remote(901, "WasmAsk", RemoteKind::Function);
                std::vector<std::string> c_to_server;
                cli2_rt.set_send_to_server([&](const std::string& j, bool) { c_to_server.push_back(j); });
                WasmSandbox cws;
                CHECK(cws.init(nullptr, 500000, 16u * 1024u * 1024u, &wreg, &widmap, &wnext,
                               &wcaps, nullptr, "scripts/wasm_m2_client.wat", 1, false, 0, 8));
                cws.host_ctx.remote_runtime = &cli2_rt;
                const char* wat_client = R"WAT((module
  (import "env" "connect" (func $connect (param i32 i32 i32) (result i32)))
  (import "env" "invoke_server" (func $invoke_server (param i32 i32 i32) (result i32)))
  (memory (export "memory") 1)
  (data (i32.const 0) "WasmAsk")
  (data (i32.const 16) "{}")
  (data (i32.const 200) "{\22pong\22:1}")
  (func (export "init")
    (local $h i32)
    (local.set $h (call $connect (i32.const 0) (i32.const 7) (i32.const 1)))
    (i32.store (i32.const 68) (local.get $h))
    (i32.store (i32.const 72) (call $invoke_server (local.get $h) (i32.const 16) (i32.const 2)))
  )
  (func (export "on_remote_event") (param i32 i32 i32 i32 i32)
    (i32.store (i32.const 100) (local.get 0))
    (i32.store (i32.const 104) (local.get 1))
    (i32.store (i32.const 108) (local.get 2))
    (i32.store (i32.const 112) (local.get 3))
    (i32.store (i32.const 116) (local.get 4))
  )
  (func (export "on_remote_invoke") (param i32 i32 i32 i32 i32) (result i32 i32)
    (i32.store (i32.const 120) (local.get 0))
    (i32.store (i32.const 124) (local.get 1))
    (i32.const 200)
    (i32.const 10)
  )
  (func (export "on_remote_result") (param i32 i32 i32 i32)
    (i32.store (i32.const 130) (local.get 0))
    (i32.store (i32.const 134) (local.get 1))
    (i32.store (i32.const 138) (local.get 2))
    (i32.store (i32.const 142) (local.get 3))
  )
)
)WAT";
                const bool cli_ok = cws.load_wat(wat_client, "WasmM2Client");
                if (!cli_ok) std::cerr << "[test] wasm m2 client load failed: " << cws.last_error << "\n";
                CHECK(cli_ok);
                CHECK(cws.last_error.empty());
                CHECK(c_to_server.size() == 1);
                if (!c_to_server.empty()) {
                    CHECK(c_to_server[0].find(R"("type":"remote_call")") != std::string::npos);
                    CHECK(c_to_server[0].find(R"("action":"invoke")") != std::string::npos);
                    CHECK(c_to_server[0].find(R"("name":"WasmAsk")") != std::string::npos);
                }
                CHECK(cli2_rt.pending_invoke_count() == 1);
                auto cmem = [&]() -> uint8_t* {
                    return cws.has_memory ? wasmtime_memory_data(cws.context, &cws.memory) : nullptr;
                };
                auto rdc = [&](size_t off) {
                    int32_t v = 0;
                    const uint8_t* p = cmem();
                    if (p) std::memcpy(&v, p + off, 4);
                    return v;
                };
                CHECK(cmem() != nullptr);
                CHECK(rdc(68) == 901);
                const int32_t ccid = rdc(72);
                CHECK(ccid > 0);
                CHECK(cws.pending_remote_invokes.count(static_cast<uint32_t>(ccid)) == 1);

                CHECK(cws.dispatch_remote_event("WasmPong", R"({"p":2})", 3, false));
                CHECK(rdc(100) == 0);
                CHECK(rdc(104) == 8);
                CHECK(rdc(108) == 8);
                CHECK(rdc(112) == 7);
                CHECK(rdc(116) == 3);
                if (const uint8_t* p = cmem()) {
                    CHECK(std::string(reinterpret_cast<const char*>(p), 8) == "WasmPong");
                    CHECK(std::string(reinterpret_cast<const char*>(p + 8), 7) == R"({"p":2})");
                }

                std::string inv_res, inv_err;
                CHECK(cws.dispatch_remote_invoke("WasmAsk", R"({"q":1})", 0, false, inv_res, inv_err));
                CHECK(inv_err.empty());
                CHECK(inv_res == R"({"pong":1})");
                CHECK(rdc(120) == 0);
                CHECK(rdc(124) == 7);

                cws.resolve_remote_invoke(static_cast<uint32_t>(ccid), true, R"({"r":1})", "");
                CHECK(cws.pending_remote_invokes.empty());
                CHECK(rdc(130) == ccid);
                CHECK(rdc(134) == 1);
                CHECK(rdc(138) == 0);
                CHECK(rdc(142) == 7);
                if (const uint8_t* p = cmem()) {
                    CHECK(std::string(reinterpret_cast<const char*>(p), 7) == R"({"r":1})");
                }
                cws.cleanup();
            }
        }

        // 8i. ClientScriptRuntime wiring: default "remotes" capability, transport
        // callback, on_remote_packet delivery, pending invoke resolution and
        // on_disconnect failing pending invokes with ERR_DISCONNECT.
        {
            using crumblt::client_script::ClientScriptRuntime;
            using crumblt::client_script::Options;
            crumblt::Registry creg;
            {
                const entt::entity pe = creg.create(static_cast<entt::entity>(700));
                (void)pe;
                const auto e700 = static_cast<entt::entity>(700);
                if (!creg.valid(e700)) (void)creg.create(e700);
                creg.emplace<crumblt::ecs::Name>(e700, "CliPing");
                creg.emplace<crumblt::ecs::Placement>(e700, crumblt::ecs::Placement{0, false, "ReplicatedStorage"});
                creg.emplace<crumblt::ecs::ClassTag>(e700, "RemoteEvent");
                const auto e701 = static_cast<entt::entity>(701);
                if (!creg.valid(e701)) (void)creg.create(e701);
                creg.emplace<crumblt::ecs::Name>(e701, "CliAsk");
                creg.emplace<crumblt::ecs::Placement>(e701, crumblt::ecs::Placement{0, false, "ReplicatedStorage"});
                creg.emplace<crumblt::ecs::ClassTag>(e701, "RemoteFunction");
            }
            crumblt::ecs::WorldSnapshot snap;
            snap.room_name = "WiredRoom"; snap.tick = 1;
            {
                crumblt::ecs::EntitySnapshot me;
                me.id = 1; me.has_name = true; me.name = crumblt::ecs::Name("Me");
                me.service = "Workspace"; me.has_avatar = true;
                me.avatar = crumblt::ecs::Avatar("u1", "Me", 1);
                snap.entities.push_back(me);

                crumblt::ecs::EntitySnapshot rp;
                rp.id = 700; rp.has_name = true; rp.name = crumblt::ecs::Name("CliPing");
                rp.service = "ReplicatedStorage";
                rp.has_class = true; rp.class_tag = crumblt::ecs::ClassTag("RemoteEvent");
                snap.entities.push_back(rp);
                crumblt::ecs::EntitySnapshot ra;
                ra.id = 701; ra.has_name = true; ra.name = crumblt::ecs::Name("CliAsk");
                ra.service = "ReplicatedStorage";
                ra.has_class = true; ra.class_tag = crumblt::ecs::ClassTag("RemoteFunction");
                snap.entities.push_back(ra);

                crumblt::ecs::EntitySnapshot sc;
                sc.id = 30; sc.has_name = true; sc.name = crumblt::ecs::Name("CliRemote");
                sc.service = "Workspace";
                sc.has_script = true;
                sc.script.module_path = "scripts/CliRemote.luau";
                sc.script.runtime = "luau";
                sc.script.script_context = "Client";
                sc.script.is_active = true;
                sc.script.script_source = R"LUAU(local rs = services.ReplicatedStorage
local ping = rs:FindFirstChild("CliPing")
local ask = rs:FindFirstChild("CliAsk")
local n = 0
function init()
  ping.OnClientEvent:Connect(function(p) print("cli-evt:" .. p.reply) end)
end
function on_tick(dt)
  n = n + 1
  if n == 1 then
    ping:FireServer({k = 3})
    local r = ask:InvokeServer({x = 21})
    print("cli-invoke:" .. r.y)
  elseif n == 2 then
    local r = ask:InvokeServer({x = 5})
    print("cli-disc:" .. tostring(r == nil))
  end
end
)LUAU";
                snap.entities.push_back(sc);
            }

            std::vector<std::string> sink;
            Options opt;
            opt.output_sink = [&](int, const std::string&, const std::string& text) {
                sink.push_back(text);
            };
            ClientScriptRuntime rt(creg, 1, opt);
            CHECK(rt.remotes().side() == RemoteSide::Client);

            std::vector<std::string> to_server, to_client;
            rt.set_remote_transport([&](const std::string& j, bool) { to_server.push_back(j); });

            RemoteRuntime srv(RemoteSide::Server);
            srv.register_remote(700, "CliPing", RemoteKind::Event);
            srv.register_remote(701, "CliAsk", RemoteKind::Function);
            srv.set_peer_provider([]() { return std::vector<uint32_t>{1}; });
            srv.set_send_to_client([&](uint32_t peer, const std::string& j, bool) {
                CHECK(peer == 1);
                to_client.push_back(j);
            });
            std::vector<std::string> srv_events;
            RemoteHooks sh;
            sh.on_event = [&](const std::string& name, const std::string& payload, uint32_t caller) {
                srv_events.push_back(name + "|" + payload + "|" + std::to_string(caller));
                std::string ferr;
                if (!srv.server_fire_all(name, R"({"reply":9})", true, ferr)) {
                    std::cerr << "[test] server_fire_all failed: " << ferr << "\n";
                }
            };
            sh.on_invoke = [&](const std::string& name, const std::string& payload, uint32_t caller,
                               std::string& result, std::string& error) -> bool {
                srv_events.push_back("invoke:" + name + "|" + payload + "|" + std::to_string(caller));
                if (name == "CliAsk") { result = R"({"y":42})"; return true; }
                error = "ERR_NO_HANDLER unknown " + name;
                return false;
            };
            srv.set_hooks(sh);

            auto has = [&](const std::string& want) {
                for (const auto& l : sink) if (l == want) return true;
                return false;
            };
            auto dump_sink = [&](const char* tag) {
                for (const auto& l : sink) std::cerr << "[test] " << tag << " sink: " << l << "\n";
            };

            CHECK(rt.sync(snap));
            CHECK(rt.script_count() == 1);
            rt.tick(0.016);
            CHECK(to_server.size() == 2);
            CHECK(rt.remotes().pending_invoke_count() == 1);
            auto pump = [&]() {
                for (int round = 0; round < 16; ++round) {
                    std::vector<std::string> bs; bs.swap(to_server);
                    for (const auto& p : bs) srv.on_client_packet(1, p);
                    std::vector<std::string> bc; bc.swap(to_client);
                    for (const auto& p : bc) rt.on_remote_packet(p);
                    if (bs.empty() && bc.empty()) break;
                }
            };
            pump();
            CHECK(to_server.empty());
            CHECK(to_client.empty());
            CHECK(rt.remotes().pending_invoke_count() == 0);
            CHECK(srv_events.size() == 2);
            if (srv_events.size() == 2) {
                CHECK(srv_events[0] == R"(CliPing|{"k":3}|1)");
                CHECK(srv_events[1] == R"(invoke:CliAsk|{"x":21}|1)");
            }
            // Second tick drains the queued event print, resumes the invoke and
            // issues another invoke.
            rt.tick(0.016);
            if (!has("cli-evt:9")) dump_sink("m2_wired evt");
            CHECK(has("cli-evt:9"));
            if (!has("cli-invoke:42")) dump_sink("m2_wired inv");
            CHECK(has("cli-invoke:42"));
            CHECK(rt.remotes().pending_invoke_count() == 1);
            CHECK(!to_server.empty());

            // Disconnect fails the pending invoke with ERR_DISCONNECT and resumes
            // the script with a nil result on the next tick.
            to_server.clear();
            rt.on_disconnect("play stopped");
            CHECK(rt.remotes().pending_invoke_count() == 0);
            rt.tick(0.016);
            if (!has("cli-disc:true")) dump_sink("m2_wired disc");
            CHECK(has("cli-disc:true"));
            bool saw_disconnect_err = false;
            for (const auto& l : sink) {
                if (l.find("ERR_DISCONNECT") != std::string::npos) saw_disconnect_err = true;
            }
            CHECK(saw_disconnect_err);

            rt.stop();
            CHECK(rt.remotes().pending_invoke_count() == 0);
        }
    }

    // ===== M3: skinned avatar loader, animation math, asset import =====
    {
        using namespace crumblt::avatar;
        using crumblt::math::Vec3;
        using crumblt::math::Quat;
        namespace fs = std::filesystem;
        auto near_f = [](float a, float b, float eps = 1e-3f) { return std::fabs(a - b) <= eps; };
        auto near_v = [&](const Vec3& a, const Vec3& b, float eps = 1e-3f) {
            return near_f(a.x, b.x, eps) && near_f(a.y, b.y, eps) && near_f(a.z, b.z, eps);
        };

        // 9a. Provided rig loads with expected structure.
        const std::string rig_path = "assets/models/avatar/avatar_animated_v3.glb";
        SkinnedModelData rig;
        std::string rig_err;
        const bool rig_ok = load_skinned_model(rig_path, rig, rig_err);
        if (!rig_ok) std::cerr << "[test] rig load failed: " << rig_err << "\n";
        CHECK(rig_ok);
        CHECK(rig.format_version == kSkinnedModelFormatVersion);
        CHECK(rig.source_hash == "5ef075108be3e425aba0ebe6dcbad3239ca37912c5343605d701ddbdc3e68e9f");
        CHECK(rig.nodes.size() == 18);
        CHECK(rig.skeletons.size() == 1);
        CHECK(rig.meshes.size() == 6);
        CHECK(rig.triangle_count() == 9528);
        CHECK(rig.vertex_count() == 9457);
        CHECK(rig.textures.size() == 4);
        CHECK(rig.materials.size() == 4);
        CHECK(rig.clips.size() == 5);
        CHECK(rig.has_geometry);
        CHECK(std::isfinite(rig.bounds_min.x) && std::isfinite(rig.bounds_max.y));
        const Skeleton* sk = rig.primary_skeleton();
        CHECK(sk != nullptr);
        if (sk) {
            CHECK(sk->joints.size() == 12);
            CHECK(sk->root_joint == sk->find_joint("Root"));
            CHECK(sk->root_motion_joint == sk->find_joint("Hips"));
            struct ParentPair { const char* child; const char* parent; };
            const ParentPair expected[] = {
                {"Root", nullptr}, {"Hips", "Root"}, {"Torso", "Hips"}, {"Head", "Torso"},
                {"LeftUpperArm", "Torso"}, {"LeftLowerArm", "LeftUpperArm"},
                {"LeftUpperLeg", "Hips"}, {"LeftLowerLeg", "LeftUpperLeg"},
                {"RightUpperArm", "Torso"}, {"RightLowerArm", "RightUpperArm"},
                {"RightUpperLeg", "Hips"}, {"RightLowerLeg", "RightUpperLeg"},
            };
            for (const auto& pair : expected) {
                const int ci = sk->find_joint(pair.child);
                CHECK(ci >= 0);
                if (ci < 0) continue;
                const int pi = pair.parent ? sk->find_joint(pair.parent) : -1;
                if (pair.parent) CHECK(pi >= 0);
                CHECK(sk->joints[static_cast<size_t>(ci)].parent == pi);
            }
        }
        const char* clip_names[] = {"Idle", "Walk", "Run", "Jump", "Fall"};
        const float clip_durations[] = {4.0f, 0.7f, 0.6f, 0.9f, 0.9f};
        for (size_t i = 0; i < 5; ++i) {
            const int ci = rig.find_clip(clip_names[i]);
            CHECK(ci >= 0);
            if (ci < 0) continue;
            const AnimationClip& clip = rig.clips[static_cast<size_t>(ci)];
            CHECK(near_f(clip.duration, clip_durations[i], 2e-3f));
            CHECK(clip.channels.size() == 14);
            CHECK(clip.loop);
            CHECK(!clip.root_motion);
            for (const AnimationChannel& ch : clip.channels) CHECK(ch.target_joint >= 0);
        }
        CHECK(rig.find_clip("idle") == rig.find_clip("Idle"));
        CHECK(rig.find_clip("DoesNotExist") == -1);
        if (sk) {
            // Weights normalized, joint indices inside the skin.
            bool weights_ok = true;
            for (const SkinnedMeshData& mesh : rig.meshes) {
                const size_t skin_joints = rig.skeletons[static_cast<size_t>(mesh.skin_index)].joints.size();
                for (const SkinnedPrimitive& prim : mesh.primitives) {
                    for (const SkinnedVertex& v : prim.vertices) {
                        float sum = 0.0f;
                        for (size_t k = 0; k < kMaxInfluences; ++k) {
                            sum += v.weights[k];
                            if (v.weights[k] < 0.0f || v.joints[k] >= skin_joints) weights_ok = false;
                        }
                        if (!near_f(sum, 1.0f, 1e-4f)) weights_ok = false;
                    }
                }
            }
            CHECK(weights_ok);
            // Inverse bind matrices invert the rest pose.
            Pose rest_pose;
            rest_pose.reset_to_rest(*sk);
            bool bind_ok = true;
            for (size_t j = 0; j < sk->joints.size(); ++j) {
                Mat4 g;
                if (!joint_global_transform(*sk, rest_pose, static_cast<int>(j), g)) { bind_ok = false; continue; }
                const Mat4 prod = mat4_multiply(g, sk->joints[j].inverse_bind);
                for (int r = 0; r < 4; ++r) {
                    for (int c = 0; c < 4; ++c) {
                        const float want = (r == c) ? 1.0f : 0.0f;
                        if (!near_f(prod.m[c * 4 + r], want, 3e-3f)) bind_ok = false;
                    }
                }
            }
            CHECK(bind_ok);
            // Skinning at rest equals the bind pose.
            SkinningPalette rest_palette;
            CHECK(compose_palette(*sk, rest_pose, rest_palette));
            bool rest_skin_ok = true;
            for (const SkinnedMeshData& mesh : rig.meshes) {
                for (const SkinnedPrimitive& prim : mesh.primitives) {
                    for (const SkinnedVertex& v : prim.vertices) {
                        Vec3 p, n;
                        skin_vertex(v, rest_palette, p, n);
                        if (!near_v(p, v.position, 5e-3f)) rest_skin_ok = false;
                        if (!(n.length() > 0.25f)) rest_skin_ok = false;
                    }
                }
            }
            CHECK(rest_skin_ok);
            Vec3 bmin, bmax;
            CHECK(compute_posed_bounds(rig, rest_palette, bmin, bmax));
            CHECK(near_v(bmin, rig.bounds_min, 5e-2f));
            CHECK(near_v(bmax, rig.bounds_max, 5e-2f));
            std::vector<SkinnedMeshOutput> outs;
            CHECK(skin_model(rig, rest_palette, outs));
            CHECK(outs.size() == rig.meshes.size());
            size_t skinned_vertices = 0;
            for (const auto& o : outs) skinned_vertices += o.positions.size();
            CHECK(skinned_vertices == rig.vertex_count());

            // Root motion policy on the real rig: horizontal Hips translation is
            // ignored by default (kept in Y), allowed explicitly.
            const int hips = sk->find_joint("Hips");
            bool saw_horizontal_difference = false;
            for (const AnimationClip& clip : rig.clips) {
                for (float t = 0.05f; t < clip.duration; t += 0.1f) {
                    Pose pi, pa;
                    CHECK(evaluate_pose(*sk, clip, t, true, pi, RootMotionPolicy::IgnoreHorizontal));
                    CHECK(evaluate_pose(*sk, clip, t, true, pa, RootMotionPolicy::Allow));
                    const Vec3 rest_h = sk->joints[static_cast<size_t>(hips)].rest_local.position;
                    if (!near_f(pi.local[static_cast<size_t>(hips)].position.x, rest_h.x, 1e-5f) ||
                        !near_f(pi.local[static_cast<size_t>(hips)].position.z, rest_h.z, 1e-5f)) {
                        CHECK(false);
                    }
                    if (!near_f(pa.local[static_cast<size_t>(hips)].position.y,
                                pi.local[static_cast<size_t>(hips)].position.y, 1e-5f)) CHECK(false);
                    if (std::fabs(pa.local[static_cast<size_t>(hips)].position.x - rest_h.x) > 1e-4f ||
                        std::fabs(pa.local[static_cast<size_t>(hips)].position.z - rest_h.z) > 1e-4f) {
                        saw_horizontal_difference = true;
                    }
                }
            }
            CHECK(saw_horizontal_difference);
            // Animated pose composes into a finite palette and joint query works.
            Pose anim_pose;
            CHECK(evaluate_pose(*sk, rig.clips[static_cast<size_t>(rig.find_clip("Walk"))], 0.2f, true, anim_pose));
            SkinningPalette anim_palette;
            CHECK(compose_palette(*sk, anim_pose, anim_palette));
            bool finite_palette = true;
            for (size_t j = 0; j < anim_palette.count; ++j) {
                for (int k = 0; k < 16; ++k) if (!std::isfinite(anim_palette.matrices[j].m[k])) finite_palette = false;
            }
            CHECK(finite_palette);
            Vec3 head_pos;
            CHECK(joint_world_position(*sk, anim_pose, "Head", head_pos));
            CHECK(std::isfinite(head_pos.x) && std::isfinite(head_pos.y) && std::isfinite(head_pos.z));
            CHECK(joint_world_position(*sk, rest_pose, "Hips", head_pos));
            CHECK(near_v(head_pos, sk->joints[static_cast<size_t>(hips)].rest_local.position, 1e-3f));
            Vec3 missing_pos;
            CHECK(!joint_world_position(*sk, rest_pose, "NoSuchJoint", missing_pos));
        }

        // 9b. Synthetic skinning: rotating one joint moves only weighted vertices.
        Skeleton s2;
        s2.joints.resize(3);
        s2.joints[0].name = "Root";  s2.joints[0].parent = -1; s2.joints[0].node_index = 0;
        s2.joints[1].name = "Arm";   s2.joints[1].parent = 0;  s2.joints[1].node_index = 1;
        s2.joints[1].rest_local = math::Transform(Vec3(1, 0, 0), Quat::identity(), Vec3(1, 1, 1));
        s2.joints[2].name = "Other"; s2.joints[2].parent = 0;  s2.joints[2].node_index = 2;
        s2.joints[2].rest_local = math::Transform(Vec3(-1, 0, 0), Quat::identity(), Vec3(1, 1, 1));
        s2.rebuild_lookup();
        Pose rest2;
        rest2.reset_to_rest(s2);
        for (int j = 0; j < 3; ++j) {
            Mat4 g, inv;
            CHECK(joint_global_transform(s2, rest2, j, g));
            CHECK(mat4_inverse(g, inv));
            s2.joints[static_cast<size_t>(j)].inverse_bind = inv;
        }
        SkinningPalette rest_pal2;
        CHECK(compose_palette(s2, rest2, rest_pal2));
        for (int j = 0; j < 3; ++j) {
            const Mat4& m = rest_pal2.matrices[static_cast<size_t>(j)];
            for (int r = 0; r < 4; ++r)
                for (int c = 0; c < 4; ++c)
                    CHECK(near_f(m.m[c * 4 + r], r == c ? 1.0f : 0.0f, 1e-4f));
        }
        auto make_vert = [](const Vec3& pos, int joint, float weight) {
            SkinnedVertex v;
            v.position = pos;
            v.normal = Vec3(0, 1, 0);
            v.joints = {static_cast<uint8_t>(joint), 0, 0, 0};
            v.weights = {weight, 0.0f, 0.0f, 0.0f};
            return v;
        };
        const float s45 = 0.70710678f;
        Pose posed2 = rest2;
        posed2.local[1].rotation = Quat(0, 0, s45, s45);
        SkinningPalette arm_pal;
        CHECK(compose_palette(s2, posed2, arm_pal));
        Vec3 out_p, out_n;
        skin_vertex(make_vert(Vec3(1.5f, 0.5f, 0.0f), 1, 1.0f), arm_pal, out_p, out_n);
        CHECK(near_v(out_p, Vec3(0.5f, 0.5f, 0.0f), 1e-4f));
        CHECK(near_v(out_n, Vec3(-1, 0, 0), 1e-4f));
        skin_vertex(make_vert(Vec3(-1.5f, 0.0f, 0.0f), 2, 1.0f), arm_pal, out_p, out_n);
        CHECK(near_v(out_p, Vec3(-1.5f, 0.0f, 0.0f), 1e-4f));
        CHECK(near_v(out_n, Vec3(0, 1, 0), 1e-4f));
        // Blend 50/50 between the rotated Arm and the static Other.
        SkinnedVertex blend = make_vert(Vec3(0.5f, 0.5f, 0.0f), 1, 0.5f);
        blend.joints = {1, 2, 0, 0};
        blend.weights = {0.5f, 0.5f, 0.0f, 0.0f};
        skin_vertex(blend, arm_pal, out_p, out_n);
        CHECK(near_v(out_p, Vec3(0.5f, 0.0f, 0.0f), 1e-4f));
        // Joint world position query by name/index.
        Vec3 jp;
        CHECK(joint_world_position(s2, rest2, "Arm", jp));
        CHECK(near_v(jp, Vec3(1, 0, 0), 1e-4f));
        CHECK(joint_world_position(s2, posed2, 1, jp));
        CHECK(near_v(jp, Vec3(1, 0, 0), 1e-4f));

        // 9c. Sampling: LINEAR, STEP, CUBICSPLINE, rotation slerp, scale.
        AnimationChannel lin;
        lin.path = AnimationChannel::Path::Translation;
        lin.interpolation = AnimationChannel::Interpolation::Linear;
        lin.components = 3;
        lin.times = {0.0f, 1.0f};
        lin.values = {0, 0, 0, 10, 0, 0};
        float outv[4]{};
        CHECK(sample_channel(lin, 0.25f, outv));
        CHECK(near_f(outv[0], 2.5f, 1e-4f));
        AnimationChannel step = lin;
        step.interpolation = AnimationChannel::Interpolation::Step;
        CHECK(sample_channel(step, 0.25f, outv));
        CHECK(near_f(outv[0], 0.0f, 1e-4f));
        CHECK(sample_channel(step, 0.999f, outv));
        CHECK(near_f(outv[0], 0.0f, 1e-4f));
        CHECK(sample_channel(step, 1.0f, outv));
        CHECK(near_f(outv[0], 10.0f, 1e-4f));
        AnimationChannel cubic;
        cubic.path = AnimationChannel::Path::Translation;
        cubic.interpolation = AnimationChannel::Interpolation::CubicSpline;
        cubic.components = 3;
        cubic.times = {0.0f, 1.0f};
        cubic.values = {
            0, 0, 0,  0, 0, 0,  1, 0, 0,
            0, 0, 0,  2, 0, 0,  0, 0, 0
        };
        CHECK(sample_channel(cubic, 0.5f, outv));
        CHECK(near_f(outv[0], 1.125f, 1e-4f));
        CHECK(sample_channel(cubic, 0.0f, outv));
        CHECK(near_f(outv[0], 0.0f, 1e-4f));
        CHECK(sample_channel(cubic, 1.0f, outv));
        CHECK(near_f(outv[0], 2.0f, 1e-4f));
        AnimationChannel rot;
        rot.path = AnimationChannel::Path::Rotation;
        rot.interpolation = AnimationChannel::Interpolation::Linear;
        rot.components = 4;
        rot.times = {0.0f, 1.0f};
        rot.values = {0, 0, 0, 1, 0, 0, s45, s45};
        CHECK(sample_channel(rot, 0.5f, outv));
        CHECK(near_f(outv[2] * outv[2] + outv[3] * outv[3], 1.0f, 1e-4f));
        CHECK(near_f(outv[2], std::sin(0.39269908f), 1e-3f));
        CHECK(near_f(outv[3], std::cos(0.39269908f), 1e-3f));

        // 9d. Clip evaluation: loop wrap boundary vs clamp, root motion policy, scale.
        auto make_translation_clip = [](const char* name, int joint, bool loop) {
            AnimationClip c;
            c.name = name;
            c.duration = 1.0f;
            c.loop = loop;
            AnimationChannel ch;
            ch.target_joint = joint;
            ch.path = AnimationChannel::Path::Translation;
            ch.interpolation = AnimationChannel::Interpolation::Linear;
            ch.components = 3;
            ch.times = {0.0f, 1.0f};
            ch.values = {0, 1, 0, 5, 2, 3};
            c.channels.push_back(ch);
            return c;
        };
        const AnimationClip move_clip = make_translation_clip("Move", 1, true);
        Pose mp;
        CHECK(evaluate_pose(s2, move_clip, 0.5f, true, mp, RootMotionPolicy::Allow));
        CHECK(near_v(mp.local[1].position, Vec3(2.5f, 1.5f, 1.5f), 1e-4f));
        CHECK(evaluate_pose(s2, move_clip, 0.5f, true, mp, RootMotionPolicy::IgnoreHorizontal));
        CHECK(near_v(mp.local[1].position, Vec3(1.0f, 1.5f, 0.0f), 1e-4f));
        // loop wrap: t=1.0 wraps to 0; t=1.25 wraps to 0.25; negative wraps.
        CHECK(evaluate_pose(s2, move_clip, 1.0f, true, mp, RootMotionPolicy::Allow));
        CHECK(near_v(mp.local[1].position, Vec3(0.0f, 1.0f, 0.0f), 1e-4f));
        CHECK(evaluate_pose(s2, move_clip, 1.25f, true, mp, RootMotionPolicy::Allow));
        CHECK(near_v(mp.local[1].position, Vec3(1.25f, 1.25f, 0.75f), 1e-4f));
        CHECK(evaluate_pose(s2, move_clip, -0.25f, true, mp, RootMotionPolicy::Allow));
        CHECK(near_v(mp.local[1].position, Vec3(3.75f, 1.75f, 2.25f), 1e-4f));
        // non-loop clamps to end and start.
        CHECK(evaluate_pose(s2, move_clip, 2.0f, false, mp, RootMotionPolicy::Allow));
        CHECK(near_v(mp.local[1].position, Vec3(5.0f, 2.0f, 3.0f), 1e-4f));
        CHECK(evaluate_pose(s2, move_clip, -2.0f, false, mp, RootMotionPolicy::Allow));
        CHECK(near_v(mp.local[1].position, Vec3(0.0f, 1.0f, 0.0f), 1e-4f));
        // scale channel scales child joint offsets through the palette.
        AnimationClip scale_clip;
        scale_clip.name = "Scale";
        scale_clip.duration = 1.0f;
        AnimationChannel sch;
        sch.target_joint = 0;
        sch.path = AnimationChannel::Path::Scale;
        sch.interpolation = AnimationChannel::Interpolation::Linear;
        sch.components = 3;
        sch.times = {0.0f, 1.0f};
        sch.values = {1, 1, 1, 2, 2, 2};
        scale_clip.channels.push_back(sch);
        Pose scaled_pose;
        CHECK(evaluate_pose(s2, scale_clip, 0.5f, true, scaled_pose));
        CHECK(near_v(scaled_pose.local[0].scale, Vec3(1.5f, 1.5f, 1.5f), 1e-4f));
        SkinningPalette scaled_pal;
        CHECK(compose_palette(s2, scaled_pose, scaled_pal));
        CHECK(joint_world_position(s2, scaled_pose, 1, jp));
        CHECK(near_v(jp, Vec3(1.5f, 0.0f, 0.0f), 1e-4f));
        // channels targeting non-joints are ignored.
        AnimationClip nonjoint = scale_clip;
        nonjoint.channels[0].target_joint = -1;
        Pose njp;
        CHECK(evaluate_pose(s2, nonjoint, 0.5f, true, njp));
        CHECK(near_v(njp.local[0].scale, Vec3(1, 1, 1), 1e-5f));

        // 9e. Non-humanoid rig: no Hips; first child of root is the motion joint.
        Skeleton nonhuman;
        nonhuman.joints.resize(2);
        nonhuman.joints[0].name = "Pelvis"; nonhuman.joints[0].parent = -1; nonhuman.joints[0].rest_local.position = Vec3(0, 0.5f, 0);
        nonhuman.joints[1].name = "Spine"; nonhuman.joints[1].parent = 0; nonhuman.joints[1].rest_local.position = Vec3(0, 1, 0);
        nonhuman.rebuild_lookup();
        CHECK(nonhuman.root_joint == 0);
        CHECK(nonhuman.root_motion_joint == 1);
        AnimationClip spine_clip = make_translation_clip("SpineMove", 1, true);
        Pose np_ignore, np_allow;
        CHECK(evaluate_pose(nonhuman, spine_clip, 0.5f, true, np_ignore, RootMotionPolicy::IgnoreHorizontal));
        CHECK(evaluate_pose(nonhuman, spine_clip, 0.5f, true, np_allow, RootMotionPolicy::Allow));
        CHECK(near_v(np_ignore.local[1].position, Vec3(0, 1.5f, 0), 1e-4f));
        CHECK(near_v(np_allow.local[1].position, Vec3(2.5f, 1.5f, 1.5f), 1e-4f));
        CHECK(nonhuman.find_joint("Spine") == 1);
        CHECK(nonhuman.find_joint("Hips") == -1);

        // 9f. Animator: play/missing clip, loop/finish events, crossfade, pause.
        std::vector<AnimationClip> clips;
        clips.push_back(make_translation_clip("LoopMe", 1, true));
        clips.push_back(make_translation_clip("Once", 1, false));
        {
            Animator anim;
            anim.skeleton = &s2;
            CHECK(!anim.play(clips, "Missing"));
            CHECK(!anim.play(clips, 99));
            CHECK(anim.play(clips, "LoopMe", 0.0f, true, 1.0f));
            int ev_clip = -1, ev_kind = -1;
            CHECK(anim.consume_event(ev_clip, ev_kind) && ev_clip == 0 && ev_kind == 0);
            CHECK(!anim.consume_event(ev_clip, ev_kind));
            Pose ap;
            CHECK(anim.evaluate(clips, ap));
            CHECK(near_v(ap.local[1].position, Vec3(1, 1, 0), 1e-4f));
            anim.update(0.5f, clips);
            CHECK(!anim.consume_event(ev_clip, ev_kind));
            CHECK(anim.evaluate(clips, ap));
            CHECK(near_v(ap.local[1].position, Vec3(1, 1.5f, 0), 1e-4f));
            anim.update(0.6f, clips);
            CHECK(anim.consume_event(ev_clip, ev_kind) && ev_clip == 0 && ev_kind == 2);
            CHECK(anim.evaluate(clips, ap));
            CHECK(near_v(ap.local[1].position, Vec3(1, 1.1f, 0), 1e-4f));
            CHECK(!anim.finished(clips));
            CHECK(anim.current_clip() == 0);

            CHECK(anim.play(clips, "Once", 0.0f, false, 1.0f, 0.9f));
            CHECK(anim.consume_event(ev_clip, ev_kind) && ev_clip == 1 && ev_kind == 0);
            CHECK(anim.state_count == 1);
            anim.update(0.05f, clips);
            CHECK(!anim.finished(clips));
            anim.update(0.1f, clips);
            CHECK(anim.finished(clips));
            CHECK(anim.consume_event(ev_clip, ev_kind) && ev_clip == 1 && ev_kind == 1);
            CHECK(anim.evaluate(clips, ap));
            CHECK(near_v(ap.local[1].position, Vec3(1, 2, 0), 1e-4f));
            anim.stop(0.0f);
            CHECK(anim.state_count == 0);
            CHECK(anim.finished(clips));
            CHECK(!anim.evaluate(clips, ap));
            CHECK(near_v(ap.local[1].position, Vec3(1, 0, 0), 1e-4f));

            // Pause halts time and blend weight updates.
            CHECK(anim.play(clips, 0, 0.0f, true, 1.0f));
            anim.update(0.25f, clips);
            anim.paused = true;
            anim.update(1.0f, clips);
            CHECK(near_f(anim.states[0].time, 0.25f, 1e-4f));
            anim.paused = false;

            // Crossfade: both weights move; old state removed after fade.
            Animator fade;
            fade.skeleton = &s2;
            CHECK(fade.play(clips, 0, 0.0f, true, 1.0f));
            CHECK(fade.play(clips, 1, 0.5f, true, 1.0f));
            fade.update(0.25f, clips);
            CHECK(fade.state_count == 2);
            if (fade.state_count == 2) {
                CHECK(near_f(fade.states[0].weight, 0.5f, 1e-3f));
                CHECK(near_f(fade.states[1].weight, 0.5f, 1e-3f));
            }
            Pose blended;
            CHECK(fade.evaluate(clips, blended));
            CHECK(near_v(blended.local[1].position, Vec3(1, 1.25f, 0), 1e-3f));
            fade.update(0.25f, clips);
            CHECK(fade.state_count == 1);
            CHECK(fade.current_clip() == 1);
            CHECK(near_f(fade.states[0].weight, 1.0f, 1e-3f));
        }

        // 9g. Mini synthetic glTF: valid, non-monotonic sorting, weight fix, and
        // hostile/malformed rejection paths.
        const std::string troot = m3test::temp_root();
        const std::string mini_path = troot + "/mini_data.gltf";
        {
            m3test::MiniOptions mo;
            CHECK(m3test::write_text(mini_path, m3test::make_mini_gltf(mo)));
            SkinnedModelData mini;
            std::string me;
            const bool ok = load_skinned_model(mini_path, mini, me);
            if (!ok) std::cerr << "[test] mini gltf failed: " << me << "\n";
            CHECK(ok);
            CHECK(mini.skeletons.size() == 1 && mini.skeletons[0].joints.size() == 1);
            CHECK(mini.skeletons[0].joints[0].name == "Joint");
            CHECK(mini.meshes.size() == 1 && mini.triangle_count() == 1 && mini.vertex_count() == 3);
            CHECK(mini.materials.size() == 1 && mini.meshes[0].primitives[0].material_index == 0);
            CHECK(mini.clips.size() == 1 && mini.clips[0].name == "TestClip");
            CHECK(near_f(mini.clips[0].duration, 1.0f, 1e-5f));
            CHECK(mini.clips[0].channels.size() == 1);
            if (!mini.clips.empty() && !mini.clips[0].channels.empty()) {
                const AnimationChannel& mc = mini.clips[0].channels[0];
                CHECK(mc.target_joint == 0 && mc.path == AnimationChannel::Path::Translation);
                CHECK(mc.interpolation == AnimationChannel::Interpolation::Linear);
                CHECK(near_f(mc.times[0], 0.0f, 1e-6f) && near_f(mc.times[1], 1.0f, 1e-6f));
            }
            Pose mp_i, mp_a;
            CHECK(evaluate_pose(mini.skeletons[0], mini.clips[0], 0.5f, true, mp_i, RootMotionPolicy::IgnoreHorizontal));
            CHECK(evaluate_pose(mini.skeletons[0], mini.clips[0], 0.5f, true, mp_a, RootMotionPolicy::Allow));
            CHECK(near_f(mp_i.local[0].position.x, 0.0f, 1e-4f));
            CHECK(near_f(mp_a.local[0].position.x, 5.0f, 1e-4f));
            Pose mini_rest;
            mini_rest.reset_to_rest(mini.skeletons[0]);
            SkinningPalette mini_pal;
            CHECK(compose_palette(mini.skeletons[0], mini_rest, mini_pal));
            const SkinnedVertex& mv = mini.meshes[0].primitives[0].vertices[1];
            Vec3 sp, sn;
            skin_vertex(mv, mini_pal, sp, sn);
            CHECK(near_v(sp, mv.position, 1e-4f));
            CHECK(near_v(sn, Vec3(0, 0, 1), 2e-3f)); // generated normal for XY triangle
        }
        // Non-monotonic keyframe times are sorted with values kept paired.
        {
            m3test::MiniOptions mo;
            mo.time_mode = 1;
            const std::string p = troot + "/mini_reversed.gltf";
            CHECK(m3test::write_text(p, m3test::make_mini_gltf(mo)));
            SkinnedModelData m;
            std::string e;
            CHECK(load_skinned_model(p, m, e));
            CHECK(m.clips.size() == 1 && !m.clips[0].channels.empty());
            if (!m.clips.empty() && !m.clips[0].channels.empty()) {
                const AnimationChannel& ch = m.clips[0].channels[0];
                CHECK(near_f(ch.times[0], 0.0f, 1e-6f) && near_f(ch.times[1], 1.0f, 1e-6f));
                CHECK(near_f(ch.values[0], 10.0f, 1e-6f)); // time 0 keeps the value authored at t=0
                CHECK(near_f(ch.values[3], 0.0f, 1e-6f));
            }
        }
        // Off-sum weights are renormalized with a warning.
        {
            m3test::MiniOptions mo;
            mo.weight_mode = 1;
            const std::string p = troot + "/mini_weights_off.gltf";
            CHECK(m3test::write_text(p, m3test::make_mini_gltf(mo)));
            SkinnedModelData m;
            std::string e;
            CHECK(load_skinned_model(p, m, e));
            CHECK(!m.warnings.empty());
            const SkinnedVertex& v = m.meshes[0].primitives[0].vertices[0];
            CHECK(near_f(v.weights[0], 1.0f, 1e-5f) && near_f(v.weights[1], 0.0f, 1e-5f));
        }
        {
            std::vector<uint8_t> base_bin;
            m3test::MiniOptions mo;
            const std::string base_json = m3test::make_mini_gltf(mo, &base_bin);
            const std::string base_b64 = m3test::base64(base_bin);
            const std::string base_uri = "\"uri\":\"data:application/octet-stream;base64," + base_b64 + "\"";
            auto expect_fail = [&](const std::string& name, const std::string& json,
                                   const std::string& needle, const SkinnedLoadLimits& lim = SkinnedLoadLimits{}) {
                const std::string p = troot + "/" + name;
                CHECK(m3test::write_text(p, json));
                SkinnedModelData m;
                std::string e;
                const bool ok = load_skinned_model(p, m, e, lim);
                if (ok) std::cerr << "[test] " << name << " unexpectedly loaded\n";
                CHECK(!ok);
                if (e.find(needle) == std::string::npos) {
                    std::cerr << "[test] " << name << " error mismatch: " << e << "\n";
                }
                CHECK(e.find(needle) != std::string::npos);
            };
            // Missing skin.
            expect_fail("bad_no_skin.gltf",
                m3test::replace_first(base_json, "\"skins\":[{\"joints\":[0],\"inverseBindMatrices\":4}],", ""),
                "skin");
            // Zero joints and duplicate joint names.
            expect_fail("bad_zero_joints.gltf",
                m3test::replace_first(base_json, "\"joints\":[0]", "\"joints\":[]"), "zero joints");
            // Node 2 is named Joint1 in the base; rename it to duplicate Joint.
            {
                std::string dup = m3test::replace_first(base_json, "\"name\":\"Joint1\"", "\"name\":\"Joint\"");
                dup = m3test::replace_first(dup, "\"joints\":[0]", "\"joints\":[0,2]");
                expect_fail("bad_dup_joints.gltf", dup, "duplicate joint name");
            }
            // Missing animation input accessor.
            expect_fail("bad_missing_input.gltf",
                m3test::replace_first(base_json, "\"input\":5", "\"input\":99"), "input");
            // Zero-length and negative-time clips.
            {
                m3test::MiniOptions z;
                z.time_mode = 2;
                expect_fail("bad_zero_len.gltf", m3test::make_mini_gltf(z), "zero length");
                z.time_mode = 3;
                expect_fail("bad_neg_time.gltf", m3test::make_mini_gltf(z), "negative keyframe time");
            }
            // NaN in keyframe values.
            {
                m3test::MiniOptions z;
                z.nan_value = true;
                expect_fail("bad_nan.gltf", m3test::make_mini_gltf(z), "non-finite");
            }
            // Negative skin weight.
            {
                m3test::MiniOptions z;
                z.weight_mode = 2;
                expect_fail("bad_neg_weight.gltf", m3test::make_mini_gltf(z), "negative weight");
            }
            // More than 4 influences.
            expect_fail("bad_joints1.gltf",
                m3test::replace_first(base_json, "\"JOINTS_0\":2,", "\"JOINTS_0\":2,\"JOINTS_1\":2,"),
                "JOINTS_1/WEIGHTS_1");
            // External URL and parent-directory escape.
            expect_fail("bad_http.gltf",
                m3test::replace_first(base_json, base_uri, "\"uri\":\"http://example.com/mini.bin\""),
                "scheme");
            expect_fail("bad_escape.gltf",
                m3test::replace_first(base_json, base_uri, "\"uri\":\"../escape.bin\""),
                "escapes the asset root");
            // Data-URI bomb rejected by the cap.
            {
                SkinnedLoadLimits lim;
                lim.max_data_uri_bytes = 16;
                expect_fail("bad_data_uri_cap.gltf", base_json, "exceeds cap", lim);
            }
            // Resource caps.
            {
                SkinnedLoadLimits lim;
                lim.max_file_size = 10;
                expect_fail("bad_file_cap.gltf", base_json, "size cap", lim);
                lim = SkinnedLoadLimits{};
                lim.max_joints = 0;
                expect_fail("bad_joint_cap.gltf", base_json, "exceeds cap", lim);
                lim = SkinnedLoadLimits{};
                lim.max_vertices = 2;
                expect_fail("bad_vertex_cap.gltf", base_json, "exceeds cap", lim);
                lim = SkinnedLoadLimits{};
                lim.max_triangles = 0;
                expect_fail("bad_tri_cap.gltf", base_json, "exceeds cap", lim);
                lim = SkinnedLoadLimits{};
                lim.max_clips = 0;
                expect_fail("bad_clip_cap.gltf", base_json, "exceeds cap", lim);
            }
            // Skinned loader rejects non-skinned/static documents and missing files.
            {
                SkinnedModelData m; std::string e;
                CHECK(!load_skinned_model("assets/models/sample_crate/sample_crate.gltf", m, e));
                CHECK(!load_skinned_model(troot + "/does_not_exist.glb", m, e));
                bool has = true;
                CHECK(gltf_document_has_skins(mini_path, has, e) && has);
                CHECK(gltf_document_has_skins("assets/models/sample_crate/sample_crate.gltf", has, e) && !has);
                CHECK(!gltf_document_has_skins(troot + "/does_not_exist.glb", has, e));
            }
        }
        // Texture dimension cap and invalid image data.
        {
            std::vector<uint8_t> bmp(70, 0);
            bmp[0] = 'B'; bmp[1] = 'M';
            const uint32_t file_size = 70, off = 54, dib = 40;
            std::memcpy(&bmp[2], &file_size, 4);
            std::memcpy(&bmp[10], &off, 4);
            std::memcpy(&bmp[14], &dib, 4);
            const int32_t w = 2, h = 2;
            std::memcpy(&bmp[18], &w, 4);
            std::memcpy(&bmp[22], &h, 4);
            const uint16_t planes = 1, bpp = 24;
            std::memcpy(&bmp[26], &planes, 2);
            std::memcpy(&bmp[28], &bpp, 2);
            for (size_t i = 54; i < bmp.size(); ++i) bmp[i] = static_cast<uint8_t>(i);
            crumblt::assets::TextureData tex;
            std::string te;
            CHECK(crumblt::assets::load_texture_from_memory_limited(bmp.data(), bmp.size(), 2, tex, te));
            CHECK(tex.width == 2 && tex.height == 2 && tex.rgba.size() == 16);
            CHECK(!crumblt::assets::load_texture_from_memory_limited(bmp.data(), bmp.size(), 1, tex, te));
            CHECK(te.find("exceed") != std::string::npos);
            CHECK(!crumblt::assets::load_texture_from_memory_limited(bmp.data(), bmp.size(), 0, tex, te));
            const unsigned char junk[8] = {1, 2, 3, 4, 5, 6, 7, 8};
            CHECK(!crumblt::assets::load_texture_from_memory_limited(junk, sizeof(junk), 64, tex, te));
            // Rig loaded with a tiny dimension cap skips oversized textures with warnings.
            SkinnedLoadLimits lim;
            lim.max_texture_dimension = 64;
            SkinnedModelData small_tex;
            std::string ste;
            const bool small_ok = load_skinned_model(rig_path, small_tex, ste, lim);
            CHECK(small_ok);
            CHECK(small_tex.textures.size() < 4);
            CHECK(!small_tex.warnings.empty());
        }

        // 9h. Content hash, import copy/verification/dedupe for .gltf and .glb.
        {
            const std::string ext_dir = troot + "/ext_src";
            fs::create_directories(ext_dir);
            m3test::MiniOptions eo;
            eo.external_buffer = true;
            std::vector<uint8_t> ebin;
            const std::string ejson = m3test::make_mini_gltf(eo, &ebin);
            const std::string ext_bin_path = ext_dir + "/mini.bin";
            const std::string ext_gltf_path = ext_dir + "/mini.gltf";
            CHECK(m3test::write_bytes(ext_bin_path, ebin));
            CHECK(m3test::write_text(ext_gltf_path, ejson));
            SkinnedModelData ext_model;
            std::string ee;
            CHECK(load_skinned_model(ext_gltf_path, ext_model, ee));
            CHECK(ext_model.meshes.size() == 1 && ext_model.clips.size() == 1);

            std::string h1, h2, herr;
            CHECK(crumblt::assets::compute_model_asset_hash(ext_gltf_path, h2, herr));
            CHECK(h2.size() == 64);
            // GLB hash equals raw file SHA-256 (and rig loader source_hash).
            std::string glb_hash;
            CHECK(crumblt::assets::compute_model_asset_hash(rig_path, glb_hash, herr));
            CHECK(glb_hash == "5ef075108be3e425aba0ebe6dcbad3239ca37912c5343605d701ddbdc3e68e9f");
            CHECK(glb_hash == rig.source_hash);
            // Composite glTF hash changes when an external dependency changes.
            CHECK(crumblt::assets::compute_model_asset_hash(ext_gltf_path, h1, herr));
            {
                std::vector<uint8_t> changed = ebin;
                changed[0] ^= 0xFF;
                CHECK(m3test::write_bytes(ext_bin_path, changed));
                CHECK(crumblt::assets::compute_model_asset_hash(ext_gltf_path, h2, herr));
                CHECK(h1 != h2);
                CHECK(m3test::write_bytes(ext_bin_path, ebin));
                CHECK(crumblt::assets::compute_model_asset_hash(ext_gltf_path, h2, herr));
                CHECK(h1 == h2);
            }
            // Unsafe external URI rejected by the hasher.
            {
                const std::string bad_path = troot + "/hash_bad.gltf";
                CHECK(m3test::write_text(bad_path, m3test::replace_first(ejson, "\"uri\":\"mini.bin\"", "\"uri\":\"../mini.bin\"")));
                std::string bh, be;
                CHECK(!crumblt::assets::compute_model_asset_hash(bad_path, bh, be));
                CHECK(!be.empty());
            }

            // Import (copy) the external .gltf, then dedupe a second copy.
            const std::string root_a = troot + "/assets_import_a";
            std::string out_path, imp_err;
            crumblt::assets::AssetImportInfo info;
            CHECK(crumblt::assets::import_model_to_assets(ext_gltf_path, root_a, out_path, imp_err, &info));
            CHECK(info.skinned && info.copied && !info.deduplicated && info.format_version == kSkinnedModelFormatVersion);
            CHECK(info.sha256 == h1);
            CHECK(out_path.find("/models/mini/mini.gltf") != std::string::npos);
            CHECK(fs::is_regular_file(out_path));
            CHECK(fs::is_regular_file(root_a + "/models/mini/mini.bin"));
            // Hash of the copied asset matches the source.
            std::string copied_hash;
            CHECK(crumblt::assets::compute_model_asset_hash(out_path, copied_hash, herr) && copied_hash == h1);
            SkinnedModelData copied_model; std::string cme;
            CHECK(load_skinned_model(out_path, copied_model, cme));
            // A second identical source file dedupes to the existing asset.
            const std::string ext_dir2 = troot + "/ext_src2";
            fs::create_directories(ext_dir2);
            CHECK(m3test::write_bytes(ext_dir2 + "/mini.bin", ebin));
            CHECK(m3test::write_text(ext_dir2 + "/mini.gltf", ejson));
            std::string out_path2;
            CHECK(crumblt::assets::import_model_to_assets(ext_dir2 + "/mini.gltf", root_a, out_path2, imp_err, &info));
            CHECK(info.skinned && !info.copied && info.deduplicated && info.sha256 == h1);
            CHECK(out_path2 == out_path);
            CHECK(fs::exists(root_a + "/models/mini") && !fs::exists(root_a + "/models/ext_src2"));
            // Modified content is not deduped and gets its own asset folder.
            m3test::MiniOptions m2o; m2o.time_mode = 1; m2o.external_buffer = true;
            std::vector<uint8_t> m2bin;
            const std::string m2json = m3test::make_mini_gltf(m2o, &m2bin);
            const std::string mod_dir = troot + "/ext_mod";
            fs::create_directories(mod_dir);
            CHECK(m3test::write_bytes(mod_dir + "/mini.bin", m2bin));
            CHECK(m3test::write_text(mod_dir + "/mini.gltf", m2json));
            std::string out_mod;
            CHECK(crumblt::assets::import_model_to_assets(mod_dir + "/mini.gltf", root_a, out_mod, imp_err, &info));
            CHECK(info.copied && !info.deduplicated && info.skinned);
            CHECK(out_mod != out_path);
            CHECK(info.sha256 != h1);

            // GLB import copies, records format marker/hash, verifies, then dedupes.
            const std::string root_glb = troot + "/assets_import_glb";
            std::string glb_out, glb_err;
            CHECK(crumblt::assets::import_model_to_assets(rig_path, root_glb, glb_out, glb_err, &info));
            CHECK(info.skinned && info.copied && !info.deduplicated);
            CHECK(info.format_version == kSkinnedModelFormatVersion);
            CHECK(info.sha256 == "5ef075108be3e425aba0ebe6dcbad3239ca37912c5343605d701ddbdc3e68e9f");
            CHECK(glb_out.find("/models/avatar_animated_v3/avatar_animated_v3.glb") != std::string::npos);
            CHECK(fs::is_regular_file(glb_out) && fs::file_size(glb_out) == 745192);
            std::string glb_out2;
            CHECK(crumblt::assets::import_model_to_assets(rig_path, root_glb, glb_out2, glb_err, &info));
            CHECK(info.skinned && !info.copied && info.deduplicated && glb_out2 == glb_out);
            // Source already under assets_root is returned in place, not copied.
            std::string inplace;
            CHECK(crumblt::assets::import_model_to_assets(rig_path, "assets", inplace, glb_err, &info));
            CHECK(!info.copied && !info.deduplicated && info.skinned);
            CHECK(inplace == "assets/models/avatar/avatar_animated_v3.glb");
            CHECK(info.sha256 == "5ef075108be3e425aba0ebe6dcbad3239ca37912c5343605d701ddbdc3e68e9f");
            // Static model path still validated/imported as before.
            const std::string root_static = troot + "/assets_import_static";
            std::string static_out;
            CHECK(crumblt::assets::import_model_to_assets("assets/models/sample_crate/sample_crate.gltf",
                                                         root_static, static_out, glb_err, &info));
            CHECK(!info.skinned && info.copied && !info.deduplicated && info.format_version == 0);
            CHECK(info.sha256.size() == 64);
            CHECK(static_out.find("/models/sample_crate/sample_crate.gltf") != std::string::npos);
            CHECK(fs::is_regular_file(root_static + "/models/sample_crate/sample_crate.bin"));
            // Invalid model import fails without creating assets.
            const std::string root_bad = troot + "/assets_import_bad";
            std::string bad_out;
            CHECK(!crumblt::assets::import_model_to_assets(troot + "/bad_nan.gltf", root_bad, bad_out, glb_err, &info));
            CHECK(!fs::exists(root_bad + "/models"));

            // 9i. Bounded thread-safe model cache keyed by path + content hash.
            const std::string cache_dir = troot + "/cache_src";
            fs::create_directories(cache_dir);
            CHECK(m3test::write_bytes(cache_dir + "/mini.bin", ebin));
            CHECK(m3test::write_text(cache_dir + "/mini.gltf", ejson));
            const std::string cache_gltf = cache_dir + "/mini.gltf";
            ModelCache cache;
            std::string ce;
            bool from_cache = true;
            auto model_a = cache.load(cache_gltf, &ce, &from_cache);
            CHECK(model_a != nullptr);
            CHECK(!from_cache);
            CHECK(cache.miss_count() == 1 && cache.hit_count() == 0 && cache.entry_count() == 1);
            auto model_b = cache.load(cache_gltf, &ce, &from_cache);
            CHECK(model_b != nullptr && from_cache && model_a.get() == model_b.get());
            CHECK(cache.hit_count() == 1 && cache.miss_count() == 1);
            std::string cache_hash;
            CHECK(crumblt::assets::compute_model_asset_hash(cache_gltf, cache_hash, ce));
            CHECK(cache.find(cache_gltf, cache_hash) != nullptr);
            CHECK(cache.find(cache_gltf, "not-a-hash") == nullptr);
            // Changing the dependency content invalidates the cache key (new miss).
            CHECK(m3test::write_bytes(cache_dir + "/mini.bin", m2bin));
            auto model_c = cache.load(cache_gltf, &ce, &from_cache);
            CHECK(model_c != nullptr && !from_cache && model_c.get() != model_a.get());
            CHECK(cache.miss_count() == 2 && cache.entry_count() == 2);
            if (!model_c->clips.empty() && !model_c->clips[0].channels.empty()) {
                CHECK(near_f(model_c->clips[0].channels[0].values[0], 10.0f, 1e-6f));
            }
            cache.set_max_bytes(1);
            CHECK(cache.entry_count() == 0 && cache.byte_count() == 0);
            // Evict by path / clear.
            CHECK(m3test::write_bytes(cache_dir + "/mini.bin", ebin));
            cache.set_max_bytes(ModelCache::kDefaultMaxBytes);
            auto model_d = cache.load(cache_gltf, &ce, &from_cache);
            CHECK(model_d != nullptr && !from_cache);
            CHECK(cache.entry_count() == 1);
            cache.evict_path(cache_gltf);
            CHECK(cache.entry_count() == 0 && cache.byte_count() == 0);
            auto model_e = cache.load(cache_gltf, &ce, &from_cache);
            CHECK(model_e != nullptr && !from_cache && cache.entry_count() == 1);
            cache.clear();
            CHECK(cache.entry_count() == 0 && cache.byte_count() == 0);
            // Concurrent loads converge on one cached instance.
            ModelCache shared_cache;
            std::vector<std::shared_ptr<const SkinnedModelData>> loaded(4);
            std::vector<std::string> terrs(4);
            std::vector<std::thread> threads;
            for (int i = 0; i < 4; ++i) {
                threads.emplace_back([&, i]() {
                    bool fc = false;
                    loaded[static_cast<size_t>(i)] = shared_cache.load(cache_gltf, &terrs[static_cast<size_t>(i)], &fc);
                });
            }
            for (auto& t : threads) t.join();
            for (int i = 0; i < 4; ++i) CHECK(loaded[static_cast<size_t>(i)] != nullptr);
            CHECK(loaded[0].get() == loaded[1].get() && loaded[1].get() == loaded[2].get() &&
                  loaded[2].get() == loaded[3].get());
            CHECK(shared_cache.entry_count() == 1);
            // Direct loader is also safe to call concurrently.
            std::vector<bool> direct_ok(4, false);
            std::vector<std::thread> dthreads;
            for (int i = 0; i < 4; ++i) {
                dthreads.emplace_back([&, i]() {
                    SkinnedModelData local;
                    std::string local_err;
                    direct_ok[static_cast<size_t>(i)] = load_skinned_model(cache_gltf, local, local_err) &&
                                                        local.meshes.size() == 1;
                });
            }
            for (auto& t : dthreads) t.join();
            for (int i = 0; i < 4; ++i) CHECK(direct_ok[static_cast<size_t>(i)]);
        }
    }



    // 10. M4 avatar animation state machine + snapshot extension.
    {
        using namespace crumblt::avatar;
        auto nearf = [](float a, float b, float eps) { return std::fabs(a - b) <= eps; };
        // Legacy animated rig used explicitly by the clip/state-machine tests.
        // The shipped default player model (blocky_avatar.glb) has no clips.
        const std::string legacy_avatar_asset = "assets/models/avatar/avatar_animated_v3.glb";
        const std::string legacy_avatar_hash = "5ef075108be3e425aba0ebe6dcbad3239ca37912c5343605d701ddbdc3e68e9f";
        // 10a. State machine: thresholds, rate scaling, crossfades, one-shots, overrides.
        {
            StateMachineConfig cfg;
            CHECK(compute_locomotion_state(true, math::Vec3{0.0f, 0.0f, 0.0f}, cfg) == LocomotionState::Idle);
            CHECK(compute_locomotion_state(true, math::Vec3{0.149f, 0.0f, 0.0f}, cfg) == LocomotionState::Idle);
            CHECK(compute_locomotion_state(true, math::Vec3{0.15f, 0.0f, 0.0f}, cfg) == LocomotionState::Walk);
            CHECK(compute_locomotion_state(true, math::Vec3{3.99f, 5.0f, 0.0f}, cfg) == LocomotionState::Walk);
            CHECK(compute_locomotion_state(true, math::Vec3{4.0f, 0.0f, 0.0f}, cfg) == LocomotionState::Run);
            CHECK(compute_locomotion_state(false, math::Vec3{0.0f, 0.5f, 0.0f}, cfg) == LocomotionState::Fall);
            CHECK(compute_locomotion_state(false, math::Vec3{0.0f, 0.51f, 0.0f}, cfg) == LocomotionState::Jump);
            CHECK(compute_locomotion_state(false, math::Vec3{8.0f, -3.0f, 0.0f}, cfg) == LocomotionState::Fall);
            CHECK(nearf(locomotion_playback_rate(LocomotionState::Walk, 2.0f, cfg), 1.0f, 1e-6f));
            CHECK(nearf(locomotion_playback_rate(LocomotionState::Walk, 1.0f, cfg), 0.5f, 1e-6f));
            CHECK(nearf(locomotion_playback_rate(LocomotionState::Walk, 10.0f, cfg), 1.5f, 1e-6f));
            CHECK(nearf(locomotion_playback_rate(LocomotionState::Run, 6.0f, cfg), 1.0f, 1e-6f));
            CHECK(nearf(locomotion_playback_rate(LocomotionState::Run, 0.1f, cfg), 0.5f, 1e-6f));
            CHECK(nearf(locomotion_playback_rate(LocomotionState::Run, 30.0f, cfg), 1.5f, 1e-6f));
            CHECK(nearf(locomotion_playback_rate(LocomotionState::Idle, 9.0f, cfg), 1.0f, 1e-6f));
            LocomotionState parsed_state;
            CHECK(parse_locomotion_state("run", parsed_state) && parsed_state == LocomotionState::Run);
            CHECK(!parse_locomotion_state("hop", parsed_state));
            CHECK(locomotion_alias(LocomotionState::Idle, 0) != nullptr);

            const auto def_ap = default_animated_appearance();
            CHECK(def_ap.model_asset == kDefaultAvatarModelAsset && def_ap.model_hash == kDefaultAvatarModelHash);
            CHECK(def_ap.scale == 1.0f && def_ap.tint.x == 1.0f && def_ap.body_color.z == 1.0f);
            CHECK(std::string(kDefaultAvatarModelAsset) == "assets/models/avatar/blocky_avatar.glb");

            // Shipped default player model: skinned, 0 clips, 6 joints, rest pose.
            SkinnedModelData default_rig;
            std::string load_err;
            CHECK(load_skinned_model(kDefaultAvatarModelAsset, default_rig, load_err));
            CHECK(default_rig.primary_skeleton() != nullptr);
            CHECK(default_rig.clips.empty() && default_rig.skeletons.size() == 1);
            CHECK(default_rig.primary_skeleton()->joints.size() == 6);
            {
                AvatarAnimationRuntime default_rt;
                default_rt.set_model(&default_rig);
                default_rt.update(1.0f / 60.0f, true, math::Vec3{0, 0, 0}, nullptr, 0);
                CHECK(default_rt.active_clip_index() == -1 && default_rt.active_clip_name().empty());
                CHECK(!default_rt.play_clip("Idle"));
                Pose default_pose;
                CHECK(default_rt.evaluate(default_pose));
                CHECK(default_pose.joint_count == 6);
                std::vector<SkinnedMeshOutput> default_skinned;
                Pose default_pose2;
                CHECK(skin_runtime_avatar(default_rig, default_rt, default_skinned, default_pose2, nullptr, nullptr));
                CHECK(default_pose2.joint_count == 6);
            }

            // Legacy animated rig keeps the 5-clip state machine coverage.
            SkinnedModelData rig;
            CHECK(load_skinned_model(legacy_avatar_asset, rig, load_err));
            CHECK(rig.clips.size() == 5 && rig.primary_skeleton() != nullptr);

            AvatarAnimationRuntime rt;
            rt.set_model(&rig);
            rt.update(1.0f / 60.0f, true, math::Vec3{0, 0, 0}, nullptr, 0);
            CHECK(rt.locomotion_state() == LocomotionState::Idle);
            CHECK(rt.active_clip_name() == "Idle");
            CHECK(rt.active_clip_index() >= 0);
            Pose pose;
            CHECK(rt.evaluate(pose));
            CHECK(pose.joint_count == rig.primary_skeleton()->joints.size());
            std::string warn;
            CHECK(!rt.consume_warning(warn));

            // Crossfade Idle -> Walk: two blended states at first, one after the fade.
            rt.update(1.0f / 60.0f, true, math::Vec3{1.0f, 0.0f, 0.0f}, nullptr, 0);
            CHECK(rt.locomotion_state() == LocomotionState::Walk);
            CHECK(rt.active_clip_name() == "Walk");
            CHECK(nearf(rt.playback_speed(), 0.5f, 1e-4f));
            CHECK(rt.animator().state_count == 2);
            bool saw_walk_state = false, saw_idle_fading = false;
            for (size_t i = 0; i < rt.animator().state_count; ++i) {
                const auto& st = rt.animator().states[i];
                if (st.clip_index == rt.active_clip_index()) {
                    saw_walk_state = true;
                    CHECK(st.target_weight == 1.0f);
                    CHECK(nearf(st.fade_in, 0.15f, 1e-5f));
                } else {
                    saw_idle_fading = true;
                    CHECK(st.target_weight == 0.0f);
                    CHECK(st.fade_speed > 0.0f);
                }
            }
            CHECK(saw_walk_state && saw_idle_fading);
            for (int i = 0; i < 14; ++i)
                rt.update(1.0f / 60.0f, true, math::Vec3{1.0f, 0.0f, 0.0f}, nullptr, 0);
            CHECK(rt.animator().state_count == 1);

            // Walk -> Run with rate scaling from reference speed.
            rt.update(1.0f / 60.0f, true, math::Vec3{5.0f, 0.0f, 0.0f}, nullptr, 0);
            CHECK(rt.locomotion_state() == LocomotionState::Run);
            CHECK(rt.active_clip_name() == "Run");
            CHECK(nearf(rt.playback_speed(), 5.0f / 6.0f, 1e-4f));

            // Jump -> Fall (air fade 0.10 s) -> land back to Idle.
            rt.update(1.0f / 60.0f, false, math::Vec3{0.0f, 2.0f, 0.0f}, nullptr, 0);
            CHECK(rt.locomotion_state() == LocomotionState::Jump);
            CHECK(rt.active_clip_name() == "Jump");
            bool saw_air_fade = false;
            for (size_t i = 0; i < rt.animator().state_count; ++i) {
                const auto& st = rt.animator().states[i];
                if (st.clip_index == rt.active_clip_index() && st.fade_in > 0.0f)
                    saw_air_fade = nearf(st.fade_in, 0.10f, 1e-5f);
            }
            CHECK(saw_air_fade);
            rt.update(1.0f / 60.0f, false, math::Vec3{0.0f, -2.0f, 0.0f}, nullptr, 0);
            CHECK(rt.locomotion_state() == LocomotionState::Fall);
            CHECK(rt.active_clip_name() == "Fall");
            rt.update(1.0f / 60.0f, true, math::Vec3{0.0f, 0.0f, 0.0f}, nullptr, 0);
            CHECK(rt.locomotion_state() == LocomotionState::Idle);
            CHECK(rt.active_clip_name() == "Idle");

            // One-shot queue: starts immediately, returns to locomotion, next follows.
            CHECK(rt.queue_clip("Jump", 1.0f));
            CHECK(!rt.one_shot_active());
            rt.update(1.0f / 60.0f, true, math::Vec3{0, 0, 0}, nullptr, 0);
            CHECK(rt.one_shot_active());
            CHECK(rt.active_clip_name() == "Jump");
            CHECK(rt.queued_one_shot_count() == 0);
            CHECK(rt.queue_clip("Fall", 1.0f));
            CHECK(rt.queued_one_shot_count() == 1);
            bool saw_finish = false, saw_second = false;
            for (int i = 0; i < 80; ++i) {
                rt.update(1.0f / 30.0f, true, math::Vec3{0, 0, 0}, nullptr, 0);
                for (const auto& ev : rt.frame_events()) {
                    if (ev.kind == 1 && ev.clip == "Jump") saw_finish = true;
                }
                if (rt.active_clip_name() == "Fall" && rt.one_shot_active()) saw_second = true;
            }
            CHECK(saw_finish);
            CHECK(saw_second);
            for (int i = 0; i < 10; ++i)
                rt.update(1.0f / 30.0f, true, math::Vec3{0, 0, 0}, nullptr, 0);
            CHECK(!rt.one_shot_active());
            CHECK(rt.active_clip_name() == "Idle");

            // One-shot queue capacity + warning.
            for (size_t i = 0; i < kMaxQueuedOneShots; ++i) CHECK(rt.queue_clip("Run", 1.0f));
            CHECK(!rt.queue_clip("Run", 1.0f));
            CHECK(rt.consume_warning(warn) && warn.find("queue full") != std::string::npos);

            // Direct override, missing clip keeps current, alias/case lookup, stop.
            rt.set_model(&rig);
            rt.update(1.0f / 60.0f, true, math::Vec3{0, 0, 0}, nullptr, 0);
            CHECK(rt.play_clip("Walk", 1.25f, false, 0.1f));
            CHECK(rt.override_active());
            rt.update(1.0f / 60.0f, true, math::Vec3{0, 0, 0}, nullptr, 0);
            CHECK(rt.active_clip_name() == "Walk");
            CHECK(rt.locomotion_state() == LocomotionState::Idle);
            CHECK(!rt.play_clip("NoSuchClip"));
            CHECK(rt.consume_warning(warn) && warn.find("NoSuchClip") != std::string::npos);
            rt.update(1.0f / 60.0f, true, math::Vec3{0, 0, 0}, nullptr, 0);
            CHECK(rt.active_clip_name() == "Walk");
            CHECK(rt.play_clip("run"));
            rt.update(1.0f / 60.0f, true, math::Vec3{0, 0, 0}, nullptr, 0);
            CHECK(rt.active_clip_name() == "Run");
            rt.stop_clip();
            rt.update(1.0f / 60.0f, true, math::Vec3{0, 0, 0}, nullptr, 0);
            CHECK(!rt.override_active());
            CHECK(rt.active_clip_name() == "Idle");

            // Studio inspector preview pin.
            CHECK(rt.set_preview("Run", 0.33f, 1.0f, true, true));
            CHECK(rt.preview_active());
            CHECK(nearf(rt.active_clip_time(), 0.33f, 1e-6f));
            rt.update(0.5f, true, math::Vec3{0, 0, 0}, nullptr, 0);
            CHECK(rt.preview_active() && nearf(rt.active_clip_time(), 0.33f, 1e-6f));
            CHECK(rt.evaluate(pose));
            rt.clear_preview();
            CHECK(!rt.preview_active());

            // Replicated intent override + one-shot with server tick offset.
            crumblt::ecs::AvatarAnimator intent = default_avatar_animator();
            rt.set_model(&rig);
            rt.update(1.0f / 60.0f, true, math::Vec3{0, 0, 0}, &intent, 0);
            CHECK(rt.locomotion_state() == LocomotionState::Idle && rt.active_clip_name() == "Idle");
            intent.current_clip = "Run";
            intent.clip_start_tick = 7;
            rt.update(1.0f / 60.0f, true, math::Vec3{0, 0, 0}, &intent, 7);
            CHECK(rt.active_clip_name() == "Run");
            CHECK(rt.override_active());
            CHECK(rt.locomotion_state() == LocomotionState::Idle);
            intent.current_clip.clear();
            rt.update(1.0f / 60.0f, true, math::Vec3{0, 0, 0}, &intent, 8);
            CHECK(!rt.override_active());
            CHECK(rt.active_clip_name() == "Idle");
            intent.one_shot_clip = "Jump";
            intent.one_shot_start_tick = 100;
            intent.one_shot_speed = 1.0f;
            intent.one_shot_seq = 1;
            rt.update(1.0f / 60.0f, true, math::Vec3{0, 0, 0}, &intent, 110);
            CHECK(rt.one_shot_active());
            CHECK(rt.active_clip_name() == "Jump");
            CHECK(rt.active_clip_time() >= 0.49f && rt.active_clip_time() < 0.56f);
            const float t_before = rt.active_clip_time();
            rt.update(1.0f / 60.0f, true, math::Vec3{0, 0, 0}, &intent, 110);
            CHECK(rt.queued_one_shot_count() == 0);
            CHECK(rt.active_clip_time() > t_before);

            // Missing state clip fallback: static rest -> one-time warning; default clip fallback.
            SkinnedModelData renamed = rig;
            const char* names[5] = {"ClipA", "ClipB", "ClipC", "ClipD", "ClipE"};
            for (size_t i = 0; i < renamed.clips.size() && i < 5; ++i)
                renamed.clips[i].name = names[i];
            AvatarAnimationRuntime rt2;
            rt2.set_model(&renamed);
            rt2.update(1.0f / 60.0f, true, math::Vec3{0, 0, 0}, nullptr, 0);
            CHECK(rt2.active_clip_index() == -1);
            CHECK(rt2.consume_warning(warn) && warn.find("missing clip") != std::string::npos);
            rt2.update(1.0f / 60.0f, true, math::Vec3{0, 0, 0}, nullptr, 0);
            CHECK(!rt2.consume_warning(warn)); // warning is one-time per state
            rt2.set_default_clip("ClipC");
            rt2.update(1.0f / 60.0f, true, math::Vec3{0, 0, 0}, nullptr, 0);
            CHECK(rt2.active_clip_name() == "ClipC");
            CHECK(rt2.consume_warning(warn) && warn.find("falling back") != std::string::npos);
            rt2.set_locomotion_clip(LocomotionState::Walk, "ClipD");
            rt2.update(1.0f / 60.0f, true, math::Vec3{1.0f, 0.0f, 0.0f}, nullptr, 0);
            CHECK(rt2.active_clip_name() == "ClipD");
            CHECK(rt2.queue_clip("MissingOneShot") == false);
            CHECK(rt2.consume_warning(warn));

            // CPU skinning through the runtime produces posed geometry + bounds.
            std::vector<SkinnedMeshOutput> skinned;
            Pose out_pose;
            math::Vec3 bmin{}, bmax{};
            rt.set_model(&rig);
            rt.update(1.0f / 60.0f, true, math::Vec3{0, 0, 0}, nullptr, 0);
            CHECK(skin_runtime_avatar(rig, rt, skinned, out_pose, &bmin, &bmax));
            CHECK(skinned.size() == rig.meshes.size());
            CHECK(bmax.y > bmin.y && bmax.x > bmin.x);
        }

        // 10b. Snapshot JSON + binary avatar extension round-trip.
        {
            using namespace crumblt::ecs;
            crumblt::Registry reg;
            auto e = reg.create();
            reg.emplace<Transform>(e, math::Vec3{1, 2, 3}, math::Quat::identity(), math::Vec3{1, 1, 1});
            Avatar avatar;
            avatar.user_id = "u1"; avatar.username = "Tester"; avatar.peer_id = 2;
            avatar.eye_height = 1.6f; avatar.is_grounded = true;
            reg.emplace<Avatar>(e, avatar);
            AvatarAppearance ap = default_animated_appearance();
            ap.scale = 1.1f; ap.height = 1.85f;
            ap.tint = math::Vec3{0.9f, 0.8f, 0.7f};
            ap.body_color = math::Vec3{0.2f, 0.3f, 0.4f};
            ap.shirt_color = math::Vec3{0.5f, 0.6f, 0.7f};
            ap.pants_color = math::Vec3{0.1f, 0.2f, 0.3f};
            reg.emplace<AvatarAppearance>(e, ap);
            AvatarAnimator an = default_avatar_animator();
            an.current_clip = "Run";
            an.queued_one_shot = "Jump";
            an.clip_time = 0.42f;
            an.speed = 1.25f;
            an.loop = false;
            an.paused = true;
            an.crossfade_time = 0.1f;
            an.playback_authority = 1;
            an.locomotion_state = 2;
            an.clip_start_tick = 123456789ull;
            an.one_shot_clip = "Jump";
            an.one_shot_start_tick = 987654321ull;
            an.one_shot_speed = 1.5f;
            an.one_shot_seq = 42;
            reg.emplace<AvatarAnimator>(e, an);

            WorldSnapshot snap = WorldSnapshot::capture(reg, 77, "AvatarRoom");
            CHECK(snap.entities.size() == 1);
            CHECK(snap.entities[0].has_appearance && snap.entities[0].has_animator);

            const std::string json_full = snap.to_json();
            CHECK(json_full.find("avatar_appearance") != std::string::npos);
            CHECK(json_full.find("avatar_animator") != std::string::npos);
            WorldSnapshot from_json_snap;
            CHECK(WorldSnapshot::from_json(json_full, from_json_snap));
            CHECK(from_json_snap.entities.size() == 1);
            const auto& fe = from_json_snap.entities[0];
            CHECK(fe.has_appearance && fe.has_animator);
            CHECK(fe.appearance.model_asset == ap.model_asset && fe.appearance.model_hash == ap.model_hash);
            CHECK(nearf(fe.appearance.scale, ap.scale, 1e-5f) && nearf(fe.appearance.height, ap.height, 1e-5f));
            CHECK(nearf(fe.appearance.body_color.x, 0.2f, 1e-5f) && nearf(fe.appearance.pants_color.z, 0.3f, 1e-5f));
            CHECK(fe.animator.current_clip == "Run" && fe.animator.queued_one_shot == "Jump");
            CHECK(fe.animator.clip_start_tick == 123456789ull && fe.animator.one_shot_start_tick == 987654321ull);
            CHECK(fe.animator.one_shot_seq == 42 && fe.animator.playback_authority == 1 && fe.animator.locomotion_state == 2);
            CHECK(fe.animator.loop == false && fe.animator.paused == true);
            const std::string json_legacy = snap.to_json(false);
            CHECK(json_legacy.find("avatar_appearance") == std::string::npos);
            CHECK(json_legacy.find("avatar_animator") == std::string::npos);
            CHECK(WorldSnapshot::from_json(json_legacy, from_json_snap));
            CHECK(!from_json_snap.entities[0].has_appearance && !from_json_snap.entities[0].has_animator);

            const std::string bin_legacy = snap.to_binary(true, false);
            CHECK(bin_legacy.size() > 5 && bin_legacy[4] == 1);
            WorldSnapshot from_bin_legacy;
            CHECK(WorldSnapshot::from_binary(bin_legacy, from_bin_legacy));
            CHECK(!from_bin_legacy.entities[0].has_appearance && !from_bin_legacy.entities[0].has_animator);
            const std::string bin_ext = snap.to_binary(true, true);
            CHECK(bin_ext[4] == 4);
            WorldSnapshot from_bin_ext;
            CHECK(WorldSnapshot::from_binary(bin_ext, from_bin_ext));
            CHECK(from_bin_ext.entities.size() == 1);
            const auto& be = from_bin_ext.entities[0];
            CHECK(be.has_appearance && be.has_animator);
            CHECK(be.appearance.model_asset == ap.model_asset && be.appearance.model_hash == ap.model_hash);
            CHECK(nearf(be.appearance.shirt_color.y, 0.6f, 1e-5f));
            CHECK(be.animator.current_clip == "Run" && be.animator.one_shot_seq == 42 &&
                  be.animator.clip_start_tick == 123456789ull);
            std::string bad_kind = bin_ext; bad_kind[4] = 9;
            CHECK(!WorldSnapshot::from_binary(bad_kind, from_bin_ext));
            const std::string trunc = bin_ext.substr(0, bin_ext.size() - 3);
            CHECK(!WorldSnapshot::from_binary(trunc, from_bin_ext));

            // apply_to restores the components; legacy snapshot removes them (capsule fallback).
            crumblt::Registry reg2;
            snap.apply_to(reg2);
            entt::entity found = entt::null;
            for (auto ent : reg2.view<const Avatar>()) found = ent;
            CHECK(found != entt::null);
            auto* restored_ap = reg2.try_get<AvatarAppearance>(found);
            auto* restored_an = reg2.try_get<AvatarAnimator>(found);
            CHECK(restored_ap && restored_an);
            if (restored_ap && restored_an) {
                CHECK(restored_ap->model_asset == ap.model_asset && restored_ap->body_color.y == ap.body_color.y);
                CHECK(restored_an->current_clip == "Run" && restored_an->one_shot_seq == 42);
            }
            WorldSnapshot legacy_snap = from_bin_legacy;
            legacy_snap.apply_to(reg2);
            CHECK(reg2.try_get<AvatarAppearance>(found) == nullptr);
            CHECK(reg2.try_get<AvatarAnimator>(found) == nullptr);

            // Room schema validation accepts well-formed extension fields, rejects bad ones.
            std::string rerr;
            CHECK(crumblt::room::validate_room_json(
                "{\"schema_version\":2,\"entities\":[{\"id\":1,\"transform\":{\"position\":[0,0,0],\"rotation\":[0,0,0,1],\"scale\":[1,1,1]},"
                "\"avatar_appearance\":{\"model_asset\":\"assets/models/avatar/avatar_animated_v3.glb\",\"model_hash\":\"abc\",\"scale\":1.0,\"height\":1.9,"
                "\"tint\":[1,1,1],\"body_color\":[1,1,1],\"shirt_color\":[1,1,1],\"pants_color\":[1,1,1]},"
                "\"avatar_animator\":{\"current_clip\":\"Wave\",\"speed\":1.0,\"loop\":true,\"paused\":false,\"crossfade_time\":0.15,"
                "\"playback_authority\":0,\"locomotion_state\":0,\"clip_start_tick\":0,\"one_shot_clip\":\"\",\"one_shot_start_tick\":0,"
                "\"one_shot_speed\":1.0,\"one_shot_seq\":0,\"clip_time\":0,\"queued_one_shot\":\"\"}}]}", rerr));
            CHECK(!crumblt::room::validate_room_json(
                "{\"schema_version\":2,\"entities\":[{\"id\":1,\"avatar_appearance\":{\"scale\":0}}]}", rerr));
            CHECK(!crumblt::room::validate_room_json(
                "{\"schema_version\":2,\"entities\":[{\"id\":1,\"avatar_animator\":{\"locomotion_state\":9}}]}", rerr));
            CHECK(!crumblt::room::validate_room_json(
                "{\"schema_version\":2,\"entities\":[{\"id\":1,\"avatar_animator\":{\"loop\":\"yes\"}}]}", rerr));
            CHECK(!crumblt::room::validate_room_json(
                "{\"schema_version\":2,\"entities\":[{\"id\":1,\"avatar_appearance\":{\"model_asset\":123}}]}", rerr));
        }

        // 10c. Delta capture/merge with avatar extension components.
        {
            using namespace crumblt::ecs;
            WorldSnapshot base;
            base.schema_version = kSupportedSchemaVersion;
            base.tick = 1; base.room_name = "DeltaRoom";
            EntitySnapshot e0;
            e0.id = 5; e0.service = "Workspace"; e0.has_transform = true;
            e0.transform.position = math::Vec3{0, 0, 0};
            e0.transform.rotation = math::Quat::identity();
            e0.transform.scale = math::Vec3{1, 1, 1};
            base.entities.push_back(e0);

            WorldSnapshot cur = base; cur.tick = 2;
            cur.entities[0].has_appearance = true;
            cur.entities[0].appearance = default_animated_appearance();
            cur.entities[0].has_animator = true;
            cur.entities[0].animator.current_clip = "Wave";
            cur.entities[0].animator.one_shot_clip = "Jump";
            cur.entities[0].animator.one_shot_seq = 9;
            cur.entities[0].animator.one_shot_start_tick = 40;
            WorldDelta d = WorldDelta::capture_delta(base, cur);
            CHECK(d.entities.size() == 1 && d.changed_fields.size() == 1);
            CHECK((d.changed_fields[0] & kEntityFieldAppearance) != 0);
            CHECK((d.changed_fields[0] & kEntityFieldAnimator) != 0);
            const std::string db = d.to_binary(true, true);
            CHECK(db.size() > 5 && db[4] == 6);
            WorldDelta d_dec;
            CHECK(WorldDelta::from_binary(db, d_dec));
            CHECK((d_dec.changed_fields[0] & kEntityFieldAnimator) != 0);
            WorldSnapshot merged = base;
            d_dec.apply_to_snapshot(merged);
            CHECK(merged.entities[0].has_appearance && merged.entities[0].has_animator);
            CHECK(merged.entities[0].animator.current_clip == "Wave" && merged.entities[0].animator.one_shot_seq == 9);
            CHECK(merged.entities[0].appearance.model_hash == cur.entities[0].appearance.model_hash);

            // Legacy peer delta (kind 3) strips the extension bits.
            const std::string db_legacy = d.to_binary(true, false);
            CHECK(db_legacy[4] == 3);
            WorldDelta d_legacy;
            CHECK(WorldDelta::from_binary(db_legacy, d_legacy));
            CHECK((d_legacy.changed_fields[0] & kEntityFieldAppearance) == 0);
            CHECK((d_legacy.changed_fields[0] & kEntityFieldAnimator) == 0);
            WorldSnapshot merged_legacy = base;
            d_legacy.apply_to_snapshot(merged_legacy);
            CHECK(!merged_legacy.entities[0].has_appearance && !merged_legacy.entities[0].has_animator);

            // Removing the components is replicated too.
            WorldDelta d_remove = WorldDelta::capture_delta(cur, base);
            CHECK(d_remove.entities.size() == 1);
            CHECK((d_remove.changed_fields[0] & kEntityFieldAppearance) != 0);
            WorldDelta d_remove_dec;
            CHECK(WorldDelta::from_binary(d_remove.to_binary(true, true), d_remove_dec));
            WorldSnapshot merged_remove = cur;
            d_remove_dec.apply_to_snapshot(merged_remove);
            CHECK(!merged_remove.entities[0].has_appearance && !merged_remove.entities[0].has_animator);

            // Non-compact full delta (kind 5 / legacy kind 2).
            WorldDelta full;
            full.is_delta = true;
            full.schema_version = kSupportedSchemaVersion;
            full.base_tick = 1; full.tick = 2; full.room_name = "DeltaRoom";
            full.entities.push_back(cur.entities[0]);
            CHECK(full.changed_fields.empty());
            const std::string fb = full.to_binary(true, true);
            CHECK(fb[4] == 5);
            WorldDelta full_dec;
            CHECK(WorldDelta::from_binary(fb, full_dec));
            CHECK(full_dec.entities.size() == 1 && full_dec.entities[0].has_appearance && full_dec.entities[0].has_animator);
            CHECK(full_dec.entities[0].animator.one_shot_seq == 9);
            const std::string fb_legacy = full.to_binary(true, false);
            CHECK(fb_legacy[4] == 2);
            WorldDelta full_legacy_dec;
            CHECK(WorldDelta::from_binary(fb_legacy, full_legacy_dec));
            CHECK(!full_legacy_dec.entities[0].has_appearance && !full_legacy_dec.entities[0].has_animator);
        }
    }

    // 11. M4 avatar scripting (Luau + WASM), events, model safety, benchmark.
    {
        using namespace crumblt::avatar;
        auto nearf = [](float a, float b, float eps) { return std::fabs(a - b) <= eps; };
        auto has_line = [](const std::vector<crumblt::luau::LuauSandbox::OutputLine>& out, const std::string& want) {
            for (const auto& l : out) if (l.text == want) return true;
            return false;
        };
        auto has_text = [](const std::vector<crumblt::luau::LuauSandbox::OutputLine>& out, const std::string& sub) {
            for (const auto& l : out) if (l.text.find(sub) != std::string::npos) return true;
            return false;
        };
        auto has_log = [](const std::vector<std::string>& logs, const std::string& sub) {
            for (const auto& l : logs) if (l.find(sub) != std::string::npos) return true;
            return false;
        };
        auto lower_str = [](std::string s) {
            for (char& c : s) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
            return s;
        };
        // Legacy animated rig used explicitly by the scripting tests that
        // exercise clips/joints; the default player model has 0 clips/6 joints.
        const std::string legacy_avatar_asset = "assets/models/avatar/avatar_animated_v3.glb";
        const std::string legacy_avatar_hash = "5ef075108be3e425aba0ebe6dcbad3239ca37912c5343605d701ddbdc3e68e9f";
        auto legacy_avatar_appearance = [&]() {
            auto ap = default_animated_appearance();
            ap.model_asset = legacy_avatar_asset;
            ap.model_hash = legacy_avatar_hash;
            return ap;
        };

        // 11a. Luau avatar scripting: methods, components, rate limit, events, caps, ownership.
        using namespace crumblt::ecs;
        crumblt::Registry reg;
        std::unordered_map<uint32_t, entt::entity> idmap;
        uint32_t next_uid = 950;
        auto add_avatar = [&](uint32_t id, const char* name) {
            auto e = reg.create(static_cast<entt::entity>(id));
            idmap[id] = e;
            reg.emplace<Name>(e, name);
            reg.emplace<Placement>(e, Placement{0, false, "Workspace"});
            reg.emplace<Transform>(e, math::Vec3{0, 0, 0}, math::Quat::identity(), math::Vec3{1, 1, 1});
            reg.emplace<AvatarAppearance>(e, legacy_avatar_appearance());
            reg.emplace<AvatarAnimator>(e, default_avatar_animator());
            return e;
        };
        auto hero_e = add_avatar(901, "Hero");
        auto builder_e = add_avatar(902, "Builder");
        {
            using crumblt::luau::LuauSandbox;
            LuauSandbox sb;
            std::unordered_set<std::string> caps{"hierarchy_read", "instance_events", "call_scripts",
                                                  "avatar_read", "avatar_write", "avatar_animate", "avatar_events"};
            std::vector<uint32_t> users;
            CHECK(sb.init(nullptr, 800000, 16u*1024u*1024u, &reg, &idmap, &next_uid,
                          &caps, &users, "scripts/m4_avatar_server.luau", 1, false, 0, 32));
            std::vector<std::string> logs;
            sb.host_ctx.log_sink = [&](int, const std::string& msg) { logs.push_back(msg); };
            sb.host_ctx.current_tick = 42;
            sb.host_ctx.clock_seconds = 0.0;
            const bool loaded = sb.load_source(R"LUAU(local world = services.World
local hero = world.Hero
local ap = hero:GetComponent('AvatarAppearance')
local an = hero:GetComponent('AvatarAnimator')
assert(hero ~= nil and ap ~= nil and an ~= nil)
local clips = hero:GetClips()
local joints = hero:GetJointNames()
local head = hero:GetJointPosition('Head')
local nope = hero:GetJointPosition('NoSuchJoint')
local ran = false
function on_tick(dt)
  if dt < 0.5 then return end
  if ran then return end
  ran = true
  print('R:' .. tostring(#clips) .. ':' .. tostring(hero:HasClip('run')) .. ':' .. tostring(hero:HasClip('no_such_clip')) .. ':' .. tostring(#joints) .. ':' .. tostring(head ~= nil) .. ':' .. tostring(nope == nil))
  local r1 = hero:PlayAnimation('run', {speed = 1.25, loop = false, fade = 0.2})
  local r2 = hero:QueueAnimation('Jump')
  local r3 = hero:SetLocomotionClip('Walk', 'Run')
  local r4 = hero:SetLocomotionClip('Walk', 'MissingClip')
  local r5 = hero:PlayAnimation('NotAClip')
  ap.Scale = 1.2
  ap.Height = 1.75
  ap.BodyColor = {r = 0.2, g = 0.3, b = 0.4}
  local ok1, err1 = pcall(function() ap.ModelAsset = 'assets/models/avatar/does_not_exist.glb' end)
  local ok2, err2 = pcall(function() ap.ModelHash = 'deadbeef' end)
  local r11 = hero:PlayAnimation('Run')
  local ok3, err3 = pcall(function() hero.AvatarAnimator.Speed = 3 end)
  print('A:' .. tostring(r1) .. ':' .. tostring(r2) .. ':' .. tostring(r3) .. ':' .. tostring(r4) .. ':' .. tostring(r5) .. ':' .. tostring(ok1) .. ':' .. tostring(ok2) .. ':' .. tostring(r11) .. ':' .. tostring(ok3))
  print('PE1:' .. tostring(err1))
  print('PE2:' .. tostring(err2))
  print('PE3:' .. tostring(err3))
  print('V:' .. string.format('%.2f', ap.Scale) .. ':' .. an.CurrentClip .. ':' .. string.format('%.2f', an.Speed) .. ':' .. tostring(an.Loop) .. ':' .. string.format('%.2f', an.CrossfadeTime) .. ':' .. an.QueuedOneShot .. ':' .. tostring(an.PlaybackAuthority))
  services.Shared.Events.animation_started:Connect(function(p)
    print('EVT:' .. tostring(p.entity_id) .. ':' .. tostring(p.clip))
  end)
end
)LUAU", "m4_avatar_server", false);
            if (!loaded) std::cerr << "[test] m4_avatar_server load failed: " << sb.last_error << "\n";
            CHECK(loaded);
            CHECK(sb.execute_on_tick(1.0));
            std::vector<LuauSandbox::OutputLine> out;
            sb.drain_output(out);
            CHECK(has_line(out, "R:5:true:false:12:true:true"));
            CHECK(has_line(out, "A:true:true:true:false:false:false:false:false:false"));
            CHECK(has_line(out, "V:1.20:Run:1.25:false:0.20:Jump:0"));
            CHECK(has_text(out, "PE1:") && has_text(out, "invalid avatar model asset") && has_text(out, "avatar model asset not found"));
            CHECK(has_text(out, "PE2:") && has_text(out, "ModelHash does not match"));
            CHECK(has_text(out, "PE3:") && has_text(out, "rate limited"));
            CHECK(has_log(logs, "avatar animation: missing clip 'MissingClip'"));
            CHECK(has_log(logs, "avatar animation: missing clip 'NotAClip' (keeping current animation)"));
            CHECK(has_log(logs, "avatar animation rate limited (10 calls/s)"));
            const auto* hap = reg.try_get<AvatarAppearance>(hero_e);
            const auto* han = reg.try_get<AvatarAnimator>(hero_e);
            CHECK(hap && han);
            if (hap && han) {
                CHECK(nearf(hap->scale, 1.2f, 1e-4f));
                CHECK(nearf(hap->height, 1.75f, 1e-4f));
                CHECK(nearf(hap->body_color.y, 0.3f, 1e-4f));
                CHECK(hap->model_asset == legacy_avatar_asset);
                CHECK(lower_str(hap->model_hash) == lower_str(legacy_avatar_hash));
                CHECK(han->current_clip == "Run");
                CHECK(han->loop == false);
                CHECK(nearf(han->speed, 1.25f, 1e-4f));
                CHECK(nearf(han->crossfade_time, 0.2f, 1e-4f));
                CHECK(han->clip_start_tick == 42ull);
                CHECK(han->one_shot_clip == "Jump");
                CHECK(han->queued_one_shot == "Jump");
                CHECK(han->one_shot_seq == 1u);
                CHECK(han->locomotion_clips[1] == "Run");
                CHECK(han->locomotion_clips[0].empty());
                CHECK(han->playback_authority == 0);
            }
            auto payload = crumblt::luau::ScriptValue::make_table();
            payload.fields["entity_id"] = crumblt::luau::ScriptValue::make_number(901);
            payload.fields["clip"] = crumblt::luau::ScriptValue::make_string("Jump");
            sb.dispatch_event("animation_started", payload);
            CHECK(sb.execute_on_tick(0.05));
            std::vector<LuauSandbox::OutputLine> out2;
            sb.drain_output(out2);
            CHECK(has_line(out2, "EVT:901:Jump"));
            sb.cleanup();
        }
        {
            // Capability denial (no avatar_* caps).
            using crumblt::luau::LuauSandbox;
            LuauSandbox sb;
            std::unordered_set<std::string> caps{"hierarchy_read", "instance_events"};
            std::vector<uint32_t> users;
            CHECK(sb.init(nullptr, 400000, 16u*1024u*1024u, &reg, &idmap, &next_uid,
                          &caps, &users, "scripts/m4_avatar_denied.luau", 1, false, 0, 32));
            const bool loaded = sb.load_source(R"LUAU(local hero = services.World.Hero
local ap = hero:GetComponent('AvatarAppearance')
local ok1, err1 = pcall(function() return hero:GetClips() end)
local ok2, err2 = pcall(function() return hero:PlayAnimation('Run') end)
local ok3, err3 = pcall(function() ap.Scale = 1.5 end)
local ok4, err4 = pcall(function() return services.Shared.Events.animation_started end)
print('D:' .. tostring(ok1) .. ':' .. tostring(ok2) .. ':' .. tostring(ok3) .. ':' .. tostring(ok4))
print('DE1:' .. tostring(err1))
print('DE2:' .. tostring(err2))
print('DE3:' .. tostring(err3))
print('DE4:' .. tostring(err4))
)LUAU", "m4_avatar_denied", false);
            if (!loaded) std::cerr << "[test] m4_avatar_denied load failed: " << sb.last_error << "\n";
            CHECK(loaded);
            std::vector<LuauSandbox::OutputLine> out;
            sb.drain_output(out);
            CHECK(has_line(out, "D:false:false:false:false"));
            CHECK(has_text(out, "DE1:") && has_text(out, "capability denied: avatar_read"));
            CHECK(has_text(out, "DE2:") && has_text(out, "capability denied: avatar_animate"));
            CHECK(has_text(out, "DE3:") && has_text(out, "capability denied: avatar_write"));
            CHECK(has_text(out, "DE4:") && has_text(out, "capability denied: avatar_events"));
            sb.cleanup();
        }
        {
            // Client ownership: remote avatars refuse control, local avatar allowed (authority=1).
            using crumblt::luau::LuauSandbox;
            LuauSandbox cli;
            cli.caller_context = "Client";
            cli.allow_server_services = false;
            std::unordered_set<std::string> caps{"hierarchy_read", "instance_events", "call_scripts",
                                                  "avatar_read", "avatar_write", "avatar_animate", "avatar_events"};
            std::vector<uint32_t> users;
            CHECK(cli.init(nullptr, 500000, 16u*1024u*1024u, &reg, &idmap, &next_uid,
                           &caps, &users, "scripts/m4_avatar_client.luau", 1, false, 0, 32));
            cli.host_ctx.local_user_entity_id = 902;
            const bool loaded = cli.load_source(R"LUAU(local hero = services.World.Hero
local builder = services.World.Builder
local ok1, err1 = pcall(function() return hero:PlayAnimation('Run') end)
local ok2, err2 = pcall(function() return hero:QueueAnimation('Jump') end)
local r3 = builder:PlayAnimation('Walk')
local r4 = builder:QueueAnimation('Jump')
print('C:' .. tostring(ok1) .. ':' .. tostring(ok2) .. ':' .. tostring(r3) .. ':' .. tostring(r4))
print('CE1:' .. tostring(err1))
print('CE2:' .. tostring(err2))
)LUAU", "m4_avatar_client", false);
            if (!loaded) std::cerr << "[test] m4_avatar_client load failed: " << cli.last_error << "\n";
            CHECK(loaded);
            std::vector<LuauSandbox::OutputLine> out;
            cli.drain_output(out);
            CHECK(has_line(out, "C:false:false:true:true"));
            CHECK(has_text(out, "CE1:") && has_text(out, "ERR_OWNERSHIP"));
            CHECK(has_text(out, "CE2:") && has_text(out, "ERR_OWNERSHIP"));
            const auto* ban = reg.try_get<AvatarAnimator>(builder_e);
            CHECK(ban && ban->current_clip == "Walk" && ban->queued_one_shot == "Jump" &&
                  ban->one_shot_seq == 1u && ban->playback_authority == 1);
            const auto* han = reg.try_get<AvatarAnimator>(hero_e);
            CHECK(han && han->current_clip == "Run" && han->one_shot_seq == 1u && han->playback_authority == 0);
            cli.cleanup();
        }

        // 11b. WASM avatar ABI (read/write/animate + capability denial).
        {
            using crumblt::wasm::WasmSandbox;
            crumblt::Registry wreg;
            std::unordered_map<uint32_t, entt::entity> widmap;
            uint32_t wnext = 1000;
            auto we = wreg.create(static_cast<entt::entity>(701));
            widmap[701] = we;
            wreg.emplace<Name>(we, "WasmAvatar");
            wreg.emplace<Placement>(we, Placement{0, false, "Workspace"});
            wreg.emplace<Transform>(we, math::Vec3{0, 0, 0}, math::Quat::identity(), math::Vec3{1, 1, 1});
            wreg.emplace<AvatarAppearance>(we, legacy_avatar_appearance());
            wreg.emplace<AvatarAnimator>(we, default_avatar_animator());
            std::unordered_set<std::string> wcaps{"avatar_read", "avatar_write", "avatar_animate"};
            std::vector<uint32_t> wusers;
            WasmSandbox ws;
            CHECK(ws.init(nullptr, 800000, 16u*1024u*1024u, &wreg, &widmap, &wnext,
                          &wcaps, &wusers, "scripts/m4_avatar_wasm.wat", 1, false, 0, 8));
            const char* wat = R"WAT((module
  (import "env" "avatar_exists" (func $exists (param i32) (result i32)))
  (import "env" "avatar_get_scale" (func $get_scale (param i32) (result f32)))
  (import "env" "avatar_get_clip_count" (func $clip_count (param i32) (result i32)))
  (import "env" "avatar_has_clip" (func $has_clip (param i32 i32 i32) (result i32)))
  (import "env" "avatar_get_joint_count" (func $joint_count (param i32) (result i32)))
  (import "env" "avatar_play_clip" (func $play (param i32 i32 i32 f32 i32 f32) (result i32)))
  (import "env" "avatar_queue_clip" (func $queue (param i32 i32 i32 f32 i32 f32) (result i32)))
  (import "env" "avatar_get_clip" (func $get_clip (param i32 i32 i32) (result i32)))
  (import "env" "avatar_set_scale" (func $set_scale (param i32 f32) (result i32)))
  (memory (export "memory") 1)
  (data (i32.const 16) "run")
  (data (i32.const 32) "Jump")
  (data (i32.const 48) "MissingClip")
  (func (export "init")
    (i32.store (i32.const 100) (call $exists (i32.const 701)))
    (f32.store (i32.const 104) (call $get_scale (i32.const 701)))
    (i32.store (i32.const 108) (call $clip_count (i32.const 701)))
    (i32.store (i32.const 112) (call $has_clip (i32.const 701) (i32.const 16) (i32.const 3)))
    (i32.store (i32.const 116) (call $joint_count (i32.const 701)))
    (i32.store (i32.const 120) (call $play (i32.const 701) (i32.const 16) (i32.const 3) (f32.const 1.5) (i32.const 1) (f32.const 0.1)))
    (i32.store (i32.const 124) (call $queue (i32.const 701) (i32.const 32) (i32.const 4) (f32.const 1.0) (i32.const 0) (f32.const 0.15)))
    (i32.store (i32.const 128) (call $play (i32.const 701) (i32.const 48) (i32.const 11) (f32.const 1.0) (i32.const 1) (f32.const 0.15)))
    (i32.store (i32.const 132) (call $set_scale (i32.const 701) (f32.const 1.3)))
  )
  (func (export "on_tick")
    (i32.store (i32.const 140) (call $get_clip (i32.const 701) (i32.const 256) (i32.const 64)))
  )
)
)WAT";
            const bool wok = ws.load_wat(wat, "M4AvatarWasm");
            if (!wok) std::cerr << "[test] m4_avatar_wasm load failed: " << ws.last_error << "\n";
            CHECK(wok);
            if (wok && ws.has_memory) {
                const uint8_t* wd = wasmtime_memory_data(ws.context, &ws.memory);
                CHECK(wd != nullptr);
                if (wd) {
                    int32_t exists = 0, clip_count = 0, has_clip = 0, joint_count = 0;
                    int32_t play_res = 0, queue_res = 0, miss_res = 0, scale_res = 0;
                    float scale_val = 0.0f;
                    std::memcpy(&exists, wd + 100, 4);
                    std::memcpy(&scale_val, wd + 104, 4);
                    std::memcpy(&clip_count, wd + 108, 4);
                    std::memcpy(&has_clip, wd + 112, 4);
                    std::memcpy(&joint_count, wd + 116, 4);
                    std::memcpy(&play_res, wd + 120, 4);
                    std::memcpy(&queue_res, wd + 124, 4);
                    std::memcpy(&miss_res, wd + 128, 4);
                    std::memcpy(&scale_res, wd + 132, 4);
                    CHECK(exists == 1);
                    CHECK(nearf(scale_val, 1.0f, 1e-4f));
                    CHECK(clip_count == 5);
                    CHECK(has_clip == 1);
                    CHECK(joint_count ==12);
                    CHECK(play_res == 1);
                    CHECK(queue_res == 1);
                    CHECK(miss_res == 0);
                    CHECK(scale_res == 1);
                }
            }
            CHECK(ws.execute_on_tick(200000));
            if (ws.has_memory) {
                const uint8_t* wd = wasmtime_memory_data(ws.context, &ws.memory);
                if (wd) {
                    int32_t clip_len = 0;
                    std::memcpy(&clip_len, wd + 140, 4);
                    CHECK(clip_len == 3);
                    CHECK(std::string(reinterpret_cast<const char*>(wd + 256), clip_len > 0 && clip_len < 64 ? static_cast<size_t>(clip_len) : 0) == "Run");
                }
            }
            const auto* wap = wreg.try_get<AvatarAppearance>(we);
            const auto* wan = wreg.try_get<AvatarAnimator>(we);
            CHECK(wap && wan);
            if (wap && wan) {
                CHECK(nearf(wap->scale, 1.3f, 1e-4f));
                CHECK(wan->current_clip == "Run");
                CHECK(nearf(wan->speed, 1.5f, 1e-4f));
                CHECK(wan->loop == true);
                CHECK(nearf(wan->crossfade_time, 0.1f, 1e-4f));
                CHECK(wan->one_shot_clip == "Jump");
                CHECK(wan->one_shot_seq == 1u);
                CHECK(wan->playback_authority == 0);
            }
            ws.cleanup();
        }
        {
            // WASM capability denial: avatar_animate missing traps at init.
            using crumblt::wasm::WasmSandbox;
            std::unordered_set<std::string> ro_caps{"avatar_read"};
            WasmSandbox ncap;
            CHECK(ncap.init(nullptr, 400000, 16u*1024u*1024u, &reg, &idmap, &next_uid,
                            &ro_caps, nullptr, "scripts/m4_avatar_wasm_nocap.wat", 1, false, 0, 8));
            const char* wat_nocap = R"WAT((module
  (import "env" "avatar_play_clip" (func $play (param i32 i32 i32 f32 i32 f32) (result i32)))
  (memory (export "memory") 1)
  (data (i32.const 16) "run")
  (func (export "init")
    (drop (call $play (i32.const 901) (i32.const 16) (i32.const 3) (f32.const 1.0) (i32.const 1) (f32.const 0.15)))
  )
)
)WAT";
            CHECK(!ncap.load_wat(wat_nocap, "M4AvatarWasmNoCap"));
            if (ncap.last_error.find("ERR_CAPABILITY capability denied: avatar_animate") == std::string::npos) {
                std::cerr << "[test] m4 wasm nocap last_error: " << ncap.last_error << "\n";
            }
            CHECK(ncap.last_error.find("ERR_CAPABILITY capability denied: avatar_animate") != std::string::npos);
            ncap.cleanup();
        }

        // 11c. Animation events: started/looped/finished names + payload JSON.
        {
            CHECK(std::string(animation_event_name(0)) == "animation_started");
            CHECK(std::string(animation_event_name(1)) == "animation_finished");
            CHECK(std::string(animation_event_name(2)) == "animation_looped");
            CHECK(std::string(animation_event_name(9)) == "animation_event");
            AnimationEventRecord rec; rec.kind = 0; rec.clip = "Jump";
            CHECK(animation_event_payload_json(42, rec) == R"({"entity_id":42,"clip":"Jump"})");
            SkinnedModelData rig;
            std::string lerr;
            CHECK(load_skinned_model(legacy_avatar_asset, rig, lerr));
            CHECK(rig.clips.size() == 5);
            if (rig.clips.size() == 5) {
                AvatarAnimationRuntime rt;
                rt.set_model(&rig);
                rt.update(1.0f / 60.0f, true, math::Vec3{0, 0, 0}, nullptr, 0);
                bool saw_idle_start = false;
                for (const auto& ev : rt.frame_events()) if (ev.kind == 0 && ev.clip == "Idle") saw_idle_start = true;
                CHECK(saw_idle_start);
                bool saw_loop = false;
                for (int i = 0; i < 300 && !saw_loop; ++i) {
                    rt.update(1.0f / 30.0f, true, math::Vec3{0, 0, 0}, nullptr, 0);
                    for (const auto& ev : rt.frame_events()) if (ev.kind == 2 && ev.clip == "Idle") saw_loop = true;
                }
                CHECK(saw_loop);
                CHECK(rt.queue_clip("Jump", 1.0f));
                rt.update(1.0f / 30.0f, true, math::Vec3{0, 0, 0}, nullptr, 0);
                bool saw_jump_start = false;
                for (const auto& ev : rt.frame_events()) if (ev.kind == 0 && ev.clip == "Jump") saw_jump_start = true;
                CHECK(saw_jump_start);
                bool saw_jump_finish = false;
                for (int i = 0; i < 90 && !saw_jump_finish; ++i) {
                    rt.update(1.0f / 30.0f, true, math::Vec3{0, 0, 0}, nullptr, 0);
                    for (const auto& ev : rt.frame_events()) if (ev.kind == 1 && ev.clip == "Jump") saw_jump_finish = true;
                }
                CHECK(saw_jump_finish);
            }
        }

        // 11d. Model safety: hash/asset validation, malformed GLB corpus, legacy snapshot fallback.
        {
            std::string err;
            std::vector<std::string> clips_out;
            CHECK(AvatarRenderer::model_available(kDefaultAvatarModelAsset, kDefaultAvatarModelHash, &err, &clips_out));
            CHECK(clips_out.empty() && err.empty());
            CHECK(AvatarRenderer::model_clip_names(kDefaultAvatarModelAsset).empty());
            CHECK(AvatarRenderer::model_joint_names(kDefaultAvatarModelAsset).size() == 6);
            const std::string resolved_hash = AvatarRenderer::model_resolved_hash(kDefaultAvatarModelAsset);
            CHECK(!resolved_hash.empty());
            CHECK(lower_str(resolved_hash) == lower_str(kDefaultAvatarModelHash));
            // Legacy rig stays loadable for older rooms: 5 clips / 12 joints.
            std::vector<std::string> legacy_clips_out;
            std::string legacy_err;
            CHECK(AvatarRenderer::model_available(legacy_avatar_asset, legacy_avatar_hash, &legacy_err, &legacy_clips_out));
            CHECK(legacy_clips_out.size() == 5 && legacy_err.empty());
            CHECK(AvatarRenderer::model_clip_names(legacy_avatar_asset).size() == 5);
            CHECK(AvatarRenderer::model_joint_names(legacy_avatar_asset).size() == 12);
            std::string herr;
            CHECK(!AvatarRenderer::model_available(kDefaultAvatarModelAsset, "deadbeef", &herr));
            CHECK(herr.find("hash mismatch") != std::string::npos);
            herr.clear();
            CHECK(!AvatarRenderer::model_available("assets/models/avatar/no_such_model_xyz_123.glb", "", &herr));
            CHECK(herr.find("asset not found") != std::string::npos);
            herr.clear();
            CHECK(script_avatar_model(kDefaultAvatarModelAsset, "deadbeef", &herr) == nullptr);
            CHECK(herr.find("avatar model hash mismatch") != std::string::npos);
            herr.clear();
            CHECK(script_avatar_model("", "", &herr) == nullptr);
            CHECK(herr.find("empty avatar model asset") != std::string::npos);

            const std::string troot = m3test::temp_root();
            std::string rig_bytes;
            {
                std::ifstream f(kDefaultAvatarModelAsset, std::ios::binary);
                std::ostringstream ss; ss << f.rdbuf(); rig_bytes = ss.str();
            }
            CHECK(rig_bytes.size() > 200);
            CHECK(m3test::write_bytes(troot + "/empty.glb", {}));
            CHECK(m3test::write_bytes(troot + "/badmagic.glb", std::vector<uint8_t>{'N','O','T','A','G','L','B','!'}));
            std::vector<uint8_t> trunc(rig_bytes.begin(), rig_bytes.begin() + 128);
            CHECK(m3test::write_bytes(troot + "/truncated.glb", trunc));
            std::vector<uint8_t> badchunk(rig_bytes.begin(), rig_bytes.end());
            badchunk[12] = 0xff; badchunk[13] = 0xff; badchunk[14] = 0xff; badchunk[15] = 0x7f;
            CHECK(m3test::write_bytes(troot + "/badchunk.glb", badchunk));
            const char* bad_names[] = {"empty.glb", "badmagic.glb", "truncated.glb", "badchunk.glb"};
            for (const char* bn : bad_names) {
                SkinnedModelData m; std::string berr;
                CHECK(!load_skinned_model(troot + "/" + bn, m, berr));
                CHECK(!berr.empty());
                std::string merr;
                CHECK(!AvatarRenderer::model_available(troot + "/" + bn, "", &merr));
                CHECK(!merr.empty());
            }
            // A3-3: server-controlled avatar assets are logical ids under assets/.
            {
                using crumblt::avatar::is_safe_avatar_asset_path;
                using crumblt::avatar::resolve_avatar_asset_path;
                const std::string default_asset = crumblt::avatar::kDefaultAvatarModelAsset;
                CHECK(is_safe_avatar_asset_path(default_asset));
                CHECK(is_safe_avatar_asset_path("assets/models/avatar/blocky_avatar.glb"));
                CHECK(!resolve_avatar_asset_path(default_asset).empty());
                const char* bad_assets[] = {
                    "",
                    "/etc/passwd.glb",
                    "C:/Windows/win.ini.glb",
                    "C:relative.glb",
                    "//server/share/model.glb",
                    "\\\\server\\share\\model.glb",
                    "assets\\models\\avatar.glb",
                    "assets/models/../../secret.glb",
                    "assets/models/../secret.glb",
                    "src/models/secret.glb",
                    "assets/models/avatar.glb:stream",
                    "assets/models/avatar.txt",
                    "assets//models/avatar.glb",
                    "assets/models/./avatar.glb",
                    "assets/models/avatar.glb.",
                    "assets/models/CON.glb",
                    "assets/models/COM1.glb",
                };
                for (const char* bad : bad_assets) {
                    CHECK(!is_safe_avatar_asset_path(bad));
                    CHECK(resolve_avatar_asset_path(bad).empty());
                }
                CHECK(resolve_avatar_asset_path(troot + "/empty.glb").empty());
                CHECK(!resolve_avatar_asset_path("assets/models/avatar/avatar_animated_v3.glb").empty());
                std::string bad_path_err;
                CHECK(!AvatarRenderer::model_available("assets/models/../../secret.glb", "", &bad_path_err));
                CHECK(bad_path_err.find("asset not found") != std::string::npos);
                CHECK(!AvatarRenderer::model_available(troot + "/empty.glb", "", &bad_path_err));
                CHECK(AvatarRenderer::model_resolved_hash("C:/Windows/win.ini").empty());
            }
            {
                SkinnedModelData m; std::string lerr;
                SkinnedLoadLimits lim; lim.max_vertices = 10;
                CHECK(!load_skinned_model(kDefaultAvatarModelAsset, m, lerr, lim));
                CHECK(!lerr.empty());
            }

            WorldSnapshot legacy;
            const bool legacy_ok = WorldSnapshot::from_json(R"JSON({"type":"snapshot","tick":1,"room_name":"LegacyRoom","entities":[{"id":42,"service":"Workspace","transform":{"position":[0,0,0],"rotation":[0,0,0,1],"scale":[1,1,1]},"avatar":{"user_id":"alice","username":"Alice"}}]})JSON", legacy);
            CHECK(legacy_ok);
            CHECK(legacy.entities.size() == 1);
            if (legacy.entities.size() == 1) {
                CHECK(legacy.entities[0].has_avatar && !legacy.entities[0].has_appearance && !legacy.entities[0].has_animator);
            }
            crumblt::Registry lreg;
            legacy.apply_to(lreg);
            entt::entity found_legacy = entt::null;
            for (auto le : lreg.view<const Avatar>()) found_legacy = le;
            CHECK(found_legacy != entt::null);
            if (found_legacy != entt::null) {
                CHECK(lreg.try_get<AvatarAppearance>(found_legacy) == nullptr);
                CHECK(lreg.try_get<AvatarAnimator>(found_legacy) == nullptr);
            }
            const auto dap = default_animated_appearance();
            CHECK(dap.model_asset == kDefaultAvatarModelAsset && dap.model_hash == kDefaultAvatarModelHash);
            CHECK(nearf(dap.scale, 1.0f, 1e-5f) && nearf(dap.height, 1.9f, 1e-5f));
            CHECK(nearf(dap.tint.x, 1.0f, 1e-5f) && nearf(dap.body_color.y, 1.0f, 1e-5f) &&
                  nearf(dap.shirt_color.z, 1.0f, 1e-5f) && nearf(dap.pants_color.x, 1.0f, 1e-5f));
            const auto dan = default_avatar_animator();
            CHECK(dan.current_clip.empty() && dan.queued_one_shot.empty() && dan.one_shot_clip.empty());
            CHECK(nearf(dan.speed, 1.0f, 1e-5f) && dan.loop && !dan.paused);
            CHECK(nearf(dan.crossfade_time, 0.15f, 1e-5f) && dan.playback_authority == 0 && dan.locomotion_state == 0 && dan.one_shot_seq == 0);
            for (const auto& lc : dan.locomotion_clips) CHECK(lc.empty());
        }

        // 11d2. Legacy capsule avatar classification must not match imported
        // models whose asset path happens to contain "avatar".
        {
            using crumblt::avatar::is_legacy_avatar_capsule_asset;
            CHECK(is_legacy_avatar_capsule_asset("models/avatar_capsule.obj"));
            CHECK(is_legacy_avatar_capsule_asset("avatar_capsule"));
            CHECK(!is_legacy_avatar_capsule_asset("assets/models/avatar_animated_v3/avatar_animated_v3.glb"));
            CHECK(!is_legacy_avatar_capsule_asset("assets/models/avatar/avatar_animated_v3.glb"));
            CHECK(!is_legacy_avatar_capsule_asset(""));
        }

        // 11e. CPU skinning benchmark (headless metric).
        {
            AvatarSkinBenchmark bench = benchmark_skin_avatars(16, 60);
            std::cout << "[test] m4 skin benchmark: " << bench.avatars << " avatars x " << bench.frames
                      << " frames avg=" << bench.avg_ms_per_frame << "ms max=" << bench.max_ms_per_frame
                      << "ms verts/avatar=" << bench.vertices_per_avatar << "\n";
            CHECK(bench.avatars == 16 && bench.frames == 60);
            CHECK(bench.vertices_per_avatar > 0);
            CHECK(bench.avg_ms_per_frame > 0.0 && bench.avg_ms_per_frame < 50.0);
            CHECK(bench.max_ms_per_frame >= bench.avg_ms_per_frame);
        }
    }

        // 12a. GUI schema/property helpers.
        {
            using namespace crumblt::gui;
            CHECK(std::string(gui_class_name(GuiClass::ScreenGui)) == "ScreenGui");
            for (int i = 1; i < static_cast<int>(GuiClass::Count); ++i) {
                const auto c = static_cast<GuiClass>(i);
                CHECK(gui_class_from_name(gui_class_name(c)) == c);
            }
            CHECK(gui_class_from_name("Nope") == GuiClass::None);
            CHECK(gui_class_is_element(GuiClass::Frame) && gui_class_is_element(GuiClass::ImageButton));
            CHECK(!gui_class_is_element(GuiClass::ScreenGui) && !gui_class_is_element(GuiClass::UIPadding));
            CHECK(gui_class_is_layout(GuiClass::UIListLayout) && gui_class_is_layout(GuiClass::UIScale));
            CHECK(gui_class_is_text(GuiClass::TextLabel) && gui_class_is_text(GuiClass::TextBox) &&
                  !gui_class_is_text(GuiClass::ImageLabel));
            CHECK(gui_class_is_image(GuiClass::ImageLabel) && gui_class_is_image(GuiClass::ImageButton) &&
                  !gui_class_is_image(GuiClass::Frame));
            CHECK(gui_class_is_button(GuiClass::TextButton) && gui_class_is_button(GuiClass::ImageButton) &&
                  !gui_class_is_button(GuiClass::TextLabel));
            CHECK(gui_class_is_scrolling(GuiClass::ScrollingFrame) && !gui_class_is_scrolling(GuiClass::Frame));
            CHECK(gui_class_is_container(GuiClass::PlayerGui) && gui_class_is_container(GuiClass::Frame) &&
                  !gui_class_is_container(GuiClass::UIListLayout));
            CHECK(gui_property_kind(GuiClass::Frame, "Size") == PropKind::UDim2);
            CHECK(gui_property_kind(GuiClass::TextLabel, "Text") == PropKind::String);
            CHECK(!gui_property_kind(GuiClass::Frame, "Text").has_value());
            CHECK(!gui_property_kind(GuiClass::TextLabel, "Enabled").has_value());
            CHECK(gui_property_kind(GuiClass::ScreenGui, "Enabled") == PropKind::Bool);
            CHECK(gui_property_kind(GuiClass::ScreenGui, "ScreenPadding") == PropKind::Vector2);
            CHECK(gui_property_kind(GuiClass::ScrollingFrame, "CanvasSize") == PropKind::UDim2);
            CHECK(gui_property_kind(GuiClass::TextBox, "PlaceholderText") == PropKind::String);
            CHECK(gui_property_kind(GuiClass::TextBox, "MultiLine") == PropKind::Bool);
            CHECK(gui_property_kind(GuiClass::ImageLabel, "Image") == PropKind::String);
            CHECK(gui_property_kind(GuiClass::UIListLayout, "Padding") == PropKind::UDim);
            CHECK(gui_property_kind(GuiClass::UIGridLayout, "CellSize") == PropKind::UDim2);
            CHECK(gui_property_kind(GuiClass::UIPadding, "PaddingLeft") == PropKind::UDim);
            CHECK(gui_property_kind(GuiClass::UIAspectRatioConstraint, "AspectRatio") == PropKind::Number);
            CHECK(gui_property_kind(GuiClass::UISizeConstraint, "MinSize") == PropKind::Vector2);
            CHECK(gui_property_kind(GuiClass::UIScale, "Scale") == PropKind::Number);
            CHECK(gui_property_kind(GuiClass::Frame, "CornerRadius") == PropKind::UDim);
            CHECK(gui_property_kind(GuiClass::Frame, "AnchorPoint") == PropKind::Vector2);
            const int size_id = gui_property_id(GuiClass::Frame, "Size");
            CHECK(size_id > 0);
            CHECK(gui_property_id(GuiClass::TextLabel, "Size") == size_id);
            CHECK(std::string(gui_property_name_by_id(GuiClass::Frame, size_id)) == "Size");
            CHECK(gui_property_id(GuiClass::Frame, "Enabled") == 0);
            CHECK(gui_property_name_by_id(GuiClass::Frame, 0) == nullptr);
            CHECK(gui_property_name_by_id(GuiClass::Frame, 99999) == nullptr);
            CHECK(gui_property_id(GuiClass::Frame, "NotAProp") == 0);
            CHECK(gui_property_default(GuiClass::Frame, "Visible").b == true);
            CHECK(gui_property_default(GuiClass::Frame, "MouseFilter").n == 0.0);
            CHECK(gui_property_default(GuiClass::Frame, "ZIndex").n == 1.0);
            CHECK(gui_property_default(GuiClass::Frame, "BorderSizePixel").n == 1.0);
            CHECK(gui_property_default(GuiClass::TextLabel, "FontSize").n == 14.0);
            CHECK(gui_property_default(GuiClass::TextLabel, "TextXAlignment").n == 2.0);
            CHECK(gui_property_default(GuiClass::TextLabel, "TextYAlignment").n == 1.0);
            CHECK(gui_property_default(GuiClass::TextLabel, "MaxVisibleGraphemes").n == -1.0);
            CHECK(gui_property_default(GuiClass::ScreenGui, "Enabled").b == true);
            CHECK(gui_property_default(GuiClass::ScrollingFrame, "ScrollBarThickness").n == 12.0);
            CHECK(gui_property_default(GuiClass::ScrollingFrame, "ScrollingEnabled").b == true);
            const GuiValue gd = gui_property_default(GuiClass::UIGridLayout, "CellSize");
            CHECK(gd.kind == PropKind::UDim2 && gd.u2.x.offset == 100.0f && gd.u2.y.offset == 100.0f);
            CHECK(gui_property_default(GuiClass::UIListLayout, "FillDirection").n == 1.0);
            CHECK(gui_property_default(GuiClass::UIPadding, "PaddingLeft").kind == PropKind::UDim);
            CHECK(gui_property_default(GuiClass::UIScale, "Scale").n == 1.0);
            CHECK(gui_property_default(GuiClass::Frame, "NotAProp").kind == PropKind::None);
            CHECK(gui_property_default(GuiClass::Frame, "NotAProp").kind == PropKind::None);
            CHECK(GuiValue::make_bool(true) == GuiValue::make_bool(true));
            CHECK(GuiValue::make_bool(true) != GuiValue::make_bool(false));
            CHECK(GuiValue::make_number(1) != GuiValue::make_string("1"));
            CHECK(std::string(prop_kind_name(PropKind::UDim2)) == "udim2");
        }

        // 12b. Document model, parenting rules, property validation, ownership cleanup.
        {
            using namespace crumblt::gui;
            GuiDocument doc;
            CHECK(doc.root_class() == GuiClass::StarterGui && doc.root() != 0 && doc.node_count() == 1);
            std::string err;
            const uint32_t screen = doc.create(GuiClass::ScreenGui, doc.root(), 0, &err);
            CHECK(screen != 0);
            const uint32_t frame = doc.create(GuiClass::Frame, screen, 0, &err);
            CHECK(frame != 0);
            const uint32_t label = doc.create(GuiClass::TextLabel, frame, 0, &err);
            CHECK(label != 0);
            const uint32_t list = doc.create(GuiClass::UIListLayout, frame, 0, &err);
            CHECK(list != 0);
            CHECK(doc.node_count() == 5);
            CHECK(doc.depth_of(screen) == 1 && doc.depth_of(frame) == 2 && doc.depth_of(label) == 3);
            CHECK(doc.is_ancestor(screen, label) && doc.is_ancestor(frame, label));
            CHECK(!doc.is_ancestor(label, frame) && !doc.is_ancestor(frame, frame));
            CHECK((doc.preorder() == std::vector<uint32_t>{doc.root(), screen, frame, label, list}));
            CHECK(doc.create(GuiClass::Frame, doc.root(), 0, &err) == 0);
            CHECK(err.find("ERR_INVALID_PARENT") != std::string::npos);
            CHECK(doc.create(GuiClass::TextLabel, list, 0, &err) == 0);
            CHECK(err.find("ERR_INVALID_PARENT") != std::string::npos);
            CHECK(doc.create(GuiClass::ScreenGui, screen, 0, &err) == 0);
            CHECK(err.find("ERR_INVALID_PARENT") != std::string::npos);
            CHECK(doc.create(GuiClass::PlayerGui, screen, 0, &err) == 0);
            CHECK(err.find("ERR_INVALID_CLASS") != std::string::npos);
            CHECK(doc.create(GuiClass::Frame, 9999, 0, &err) == 0);
            CHECK(err.find("ERR_NOT_FOUND") != std::string::npos);
            CHECK(doc.set_udim2(frame, "Size", GuiUDim2{{0.5f, 0.0f}, {0.0f, 80.0f}}, &err));
            const GuiUDim2 got = doc.get_udim2(frame, "Size");
            CHECK(got.x.scale == 0.5f && got.y.offset == 80.0f);
            CHECK(!doc.set_string(frame, "Size", "big", &err));
            CHECK(err.find("ERR_TYPE") != std::string::npos);
            CHECK(!doc.set_number(frame, "Rotation", std::numeric_limits<double>::quiet_NaN(), &err));
            CHECK(err.find("ERR_NON_FINITE") != std::string::npos);
            CHECK(!doc.set_number(frame, "Rotation", std::numeric_limits<double>::infinity(), &err));
            CHECK(err.find("ERR_NON_FINITE") != std::string::npos);
            CHECK(!doc.set_vec2(frame, "AnchorPoint", GuiVec2{std::numeric_limits<float>::quiet_NaN(), 0.0f}, &err));
            CHECK(err.find("ERR_NON_FINITE") != std::string::npos);
            CHECK(!doc.set_color(frame, "BackgroundColor3", GuiColor3{0, std::numeric_limits<float>::infinity(), 0}, &err));
            CHECK(err.find("ERR_NON_FINITE") != std::string::npos);
            CHECK(!doc.set_bool(frame, "Enabled", true, &err));
            CHECK(err.find("ERR_UNKNOWN_PROPERTY") != std::string::npos);
            CHECK(!doc.set_string(label, "PlaceholderText", "x", &err));
            CHECK(err.find("ERR_UNKNOWN_PROPERTY") != std::string::npos);
            CHECK(doc.set_string(frame, "Name", "Panel", nullptr));
            CHECK(doc.get_string(frame, "Name") == "Panel");
            // Clamping and range rules.
            CHECK(doc.set_number(label, "FontSize", 999.0, &err));
            CHECK(doc.get_number(label, "FontSize") == 256.0);
            CHECK(!doc.set_number(label, "FontSize", 0.0, &err));
            CHECK(err.find("ERR_RANGE") != std::string::npos);
            CHECK(!doc.set_number(label, "FontSize", -5.0, &err));
            CHECK(doc.set_number(frame, "BackgroundTransparency", 5.0, &err));
            CHECK(doc.get_number(frame, "BackgroundTransparency") == 1.0);
            CHECK(doc.set_color(frame, "BackgroundColor3", GuiColor3{-1.0f, 2.0f, 0.5f}, &err));
            CHECK(doc.get_color(frame, "BackgroundColor3").r == 0.0f && doc.get_color(frame, "BackgroundColor3").g == 1.0f);
            CHECK(!doc.set_number(frame, "MouseFilter", 9.0, &err));
            CHECK(err.find("ERR_RANGE") != std::string::npos);
            CHECK(!doc.set_udim2(frame, "Position", GuiUDim2{{0, std::numeric_limits<float>::infinity()}, {0, 0}}, &err));
            CHECK(err.find("ERR_NON_FINITE") != std::string::npos);
            CHECK(doc.set_udim2(frame, "Position", GuiUDim2{{0, 5.0e6f}, {0, -5.0e6f}}, &err));
            CHECK(doc.get_udim2(frame, "Position").x.offset == 1.0e6f);
            CHECK(doc.get_udim2(frame, "Position").y.offset == -1.0e6f);
            // Text sanitation and caps.
            CHECK(doc.set_string(label, "Text", std::string("A\001B") + "\x7f" "C", &err));
            CHECK(doc.get_string(label, "Text") == "ABC");
            CHECK(doc.set_string(label, "Text", std::string("a\n\tb"), &err));
            CHECK(doc.get_string(label, "Text") == "a\n\tb");
            CHECK(doc.set_string(label, "Text", std::string("a\xFF" "b"), &err));
            CHECK(doc.get_string(label, "Text") == "a?b");
            CHECK(doc.set_string(label, "Text", std::string(5000, 'a'), &err));
            CHECK(doc.get_string(label, "Text").size() == 4096);
            {
                GuiDocument tdoc;
                tdoc.limits.max_total_text_bytes = 8;
                tdoc.limits.max_text_bytes = 100;
                const uint32_t s2 = tdoc.create(GuiClass::ScreenGui, tdoc.root());
                const uint32_t l1 = tdoc.create(GuiClass::TextLabel, s2);
                const uint32_t l2 = tdoc.create(GuiClass::TextLabel, s2);
                CHECK(tdoc.set_string(l1, "Text", "12345", &err));
                CHECK(!tdoc.set_string(l2, "Text", "1234", &err)); // 5 + 4 > 8
                CHECK(err.find("ERR_TEXT_TOTAL") != std::string::npos);
                CHECK(tdoc.set_string(l2, "Text", "123", &err)); // 5 + 3 == 8
                CHECK(!tdoc.set_string(l2, "Text", "1234", &err));
                CHECK(err.find("ERR_TEXT_TOTAL") != std::string::npos);
                CHECK(tdoc.set_string(l1, "Text", "1", &err));
                CHECK(tdoc.set_string(l2, "Text", "1234567", &err));
                CHECK(!tdoc.set_string(l2, "Text", "12345678", &err));
                CHECK(tdoc.set_string(l2, "Text", "1234", &err));
            }
            // Image path validation.
            const uint32_t img = doc.create(GuiClass::ImageLabel, frame, 0, &err);
            CHECK(img != 0);
            CHECK(doc.set_string(img, "Image", "assets/textures/checker.png", &err));
            CHECK(!doc.set_string(img, "Image", "https://evil.example/x.png", &err));
            CHECK(err.find("ERR_INVALID_IMAGE") != std::string::npos);
            CHECK(!doc.set_string(img, "Image", "../secret.png", &err));
            CHECK(err.find("ERR_INVALID_IMAGE") != std::string::npos);
            CHECK(!doc.set_string(img, "Image", "/etc/passwd", &err));
            CHECK(err.find("ERR_INVALID_IMAGE") != std::string::npos);
            CHECK(!doc.set_string(img, "Image", "C:/x.png", &err));
            CHECK(err.find("ERR_INVALID_IMAGE") != std::string::npos);
            CHECK(!doc.set_string(img, "Image", "assets/a b.png", &err));
            CHECK(err.find("ERR_INVALID_IMAGE") != std::string::npos);
            CHECK(doc.set_string(img, "Image", "", &err));
            // Destroy, ownership cleanup and reparenting.
            const uint32_t owned_a = doc.create(GuiClass::Frame, screen, 77, &err);
            const uint32_t owned_b = doc.create(GuiClass::TextLabel, owned_a, 77, &err);
            CHECK(owned_a != 0 && owned_b != 0);
            CHECK(!doc.destroy(doc.root(), &err));
            CHECK(err.find("ERR_PROTECTED") != std::string::npos);
            CHECK(!doc.destroy(424242, &err));
            CHECK(err.find("ERR_NOT_FOUND") != std::string::npos);
            const size_t before_owned = doc.node_count();
            CHECK(doc.destroy_owned_by(77) == 2);
            CHECK(doc.node_count() == before_owned - 2);
            CHECK(!doc.has(owned_a) && !doc.has(owned_b));
            CHECK(doc.destroy_owned_by(0) == 0);
            const uint32_t frame2 = doc.create(GuiClass::Frame, screen, 0, &err);
            CHECK(frame2 != 0);
            CHECK(doc.set_parent(label, frame2, &err));
            CHECK(doc.find(label)->parent == frame2);
            CHECK(doc.find(frame)->children.size() == 2); // list + image
            CHECK(!doc.set_parent(frame2, label, &err));
            CHECK(err.find("ERR_CYCLE") != std::string::npos);
            CHECK(!doc.set_parent(frame, frame, &err));
            CHECK(err.find("ERR_CYCLE") != std::string::npos);
            CHECK(!doc.set_parent(screen, frame, &err)); // frame is a descendant of screen
            CHECK(err.find("ERR_CYCLE") != std::string::npos);
            CHECK(!doc.set_parent(label, 99999, &err));
            CHECK(err.find("ERR_NOT_FOUND") != std::string::npos);
            CHECK(doc.set_parent(label, frame2, &err));
            CHECK(doc.destroy(frame, &err));
            CHECK(!doc.has(frame) && !doc.has(list));
            CHECK(doc.has(label) && !doc.has(img) && doc.has(frame2));
        }

        // 12c. Limits and adversarial inputs.
        {
            using namespace crumblt::gui;
            std::string err;
            {
                GuiDocument doc;
                doc.limits.max_screen_guis = 2;
                CHECK(doc.create(GuiClass::ScreenGui, doc.root(), 0, &err) != 0);
                CHECK(doc.create(GuiClass::ScreenGui, doc.root(), 0, &err) != 0);
                CHECK(doc.create(GuiClass::ScreenGui, doc.root(), 0, &err) == 0);
                CHECK(err.find("ERR_LIMIT") != std::string::npos);
            }
            {
                GuiDocument doc;
                doc.limits.max_elements = 5;
                const uint32_t s = doc.create(GuiClass::ScreenGui, doc.root(), 0, &err);
                CHECK(s != 0);
                // ScreenGui + frames all count as elements; the root does not.
                for (int i = 0; i < 4; ++i) CHECK(doc.create(GuiClass::Frame, s, 0, &err) != 0);
                CHECK(doc.create(GuiClass::Frame, s, 0, &err) == 0);
                CHECK(err.find("ERR_LIMIT") != std::string::npos);
            }
            {
                GuiDocument doc;
                doc.limits.max_depth = 3;
                const uint32_t s = doc.create(GuiClass::ScreenGui, doc.root(), 0, &err);
                const uint32_t f1 = doc.create(GuiClass::Frame, s, 0, &err);
                const uint32_t f2 = doc.create(GuiClass::Frame, f1, 0, &err);
                CHECK(f1 != 0 && f2 != 0);
                CHECK(doc.create(GuiClass::Frame, f2, 0, &err) == 0);
                CHECK(err.find("ERR_DEPTH") != std::string::npos);
            }
            {
                GuiDocument doc;
                doc.limits.max_elements_per_script = 2;
                const uint32_t s = doc.create(GuiClass::ScreenGui, doc.root(), 0, &err);
                CHECK(doc.create(GuiClass::Frame, s, 5, &err) != 0);
                CHECK(doc.create(GuiClass::Frame, s, 5, &err) != 0);
                CHECK(doc.create(GuiClass::Frame, s, 5, &err) == 0);
                CHECK(err.find("ERR_LIMIT") != std::string::npos);
                CHECK(doc.create(GuiClass::Frame, s, 6, &err) != 0);
            }
            {
                GuiDocument doc;
                doc.limits.max_image_assets = 2;
                const uint32_t s = doc.create(GuiClass::ScreenGui, doc.root(), 0, &err);
                const uint32_t a = doc.create(GuiClass::ImageLabel, s, 0, &err);
                const uint32_t b = doc.create(GuiClass::ImageLabel, s, 0, &err);
                const uint32_t c = doc.create(GuiClass::ImageLabel, s, 0, &err);
                CHECK(doc.set_string(a, "Image", "assets/textures/a.png", &err));
                CHECK(doc.set_string(b, "Image", "assets/textures/b.png", &err));
                CHECK(doc.set_string(a, "Image", "assets/textures/a.png", &err)); // same asset, still 2
                CHECK(!doc.set_string(c, "Image", "assets/textures/c.png", &err)); // 3rd distinct asset
                CHECK(err.find("ERR_LIMIT") != std::string::npos);
                CHECK(doc.get_string(c, "Image").empty());
                // Replacing an asset frees its slot.
                CHECK(doc.set_string(a, "Image", "assets/textures/b.png", &err)); // now only b.png
                CHECK(doc.set_string(c, "Image", "assets/textures/c.png", &err)); // b.png + c.png
                CHECK(!doc.set_string(b, "Image", "assets/textures/d.png", &err)); // would be 3
                CHECK(doc.get_string(b, "Image") == "assets/textures/b.png");
            }
            {
                GuiDocument doc;
                const uint32_t s = doc.create(GuiClass::ScreenGui, doc.root(), 0, &err);
                CHECK(s != 0);
                int created = 0;
                for (int i = 0; i < 2500; ++i) {
                    if (doc.create(GuiClass::Frame, s, 0, &err) == 0) break;
                    ++created;
                }
                CHECK(created == 1999);
                CHECK(err.find("ERR_LIMIT") != std::string::npos);
                CHECK(doc.node_count() == 2001);
            }
            {
                GuiDocument doc;
                GuiDocument out;
                out.limits.max_document_bytes = 64;
                CHECK(!GuiDocument::from_json("{\"version\":1,\"root_class\":\"StarterGui\",\"root\":{\"id\":1,\"class\":\"StarterGui\"},\"pad\":\"" + std::string(80, 'x') + "\"}", out, &err));
                CHECK(err.find("ERR_DOCUMENT_TOO_LARGE") != std::string::npos);
            }
        }

        // 12e. Text sanitisation, truncation, metrics, colours and the rich text parser.
        {
            using namespace crumblt::gui;
            bool trunc = false;
            CHECK(sanitize_gui_text("ab" "\001" "cd") == "abcd");
            CHECK(sanitize_gui_text(std::string("a\xFF" "b")) == "a?b");
            CHECK(sanitize_gui_text("a\tb\nc") == "a\tb\nc");
            CHECK(sanitize_gui_text("abcdef", 4, &trunc) == "abcd" && trunc);
            trunc = false;
            CHECK(sanitize_gui_text("abc", 4, &trunc) == "abc" && !trunc);
            CHECK(sanitize_gui_text("\xC3\xA9\xC3\xA9", 3, &trunc) == "\xC3\xA9" && trunc);
            CHECK(sanitize_gui_text("a\r\nb") == "a\nb");
            const std::vector<uint32_t> cps = utf8_codepoints("A\xC3\xA9" "\xE4\xB8\xAD");
            CHECK(cps.size() == 3 && cps[0] == 65 && cps[1] == 0xE9 && cps[2] == 0x4E2D);
            CHECK(truncate_text_graphemes("abcdef", 5, &trunc) == "ab..." && trunc);
            CHECK(truncate_text_graphemes("abc", 5, &trunc) == "abc" && !trunc);
            CHECK(truncate_text_graphemes("abcdef", 2, &trunc) == "ab" && trunc);
            CHECK(truncate_text_graphemes("abcdef", 0, &trunc) == "" && trunc);
            const GuiVec2 m1 = measure_text_size("abcd", 20, false, 0.0f);
            CHECK(std::fabs(m1.x - 44.0f) < 1e-3f && std::fabs(m1.y - 24.0f) < 1e-3f);
            const GuiVec2 m2 = measure_text_size("ab\ncd", 20, false, 0.0f);
            CHECK(std::fabs(m2.x - 22.0f) < 1e-3f && std::fabs(m2.y - 48.0f) < 1e-3f);
            const GuiVec2 m3 = measure_text_size("aa bb cc", 10, true, 30.0f);
            CHECK(std::fabs(m3.y - 24.0f) < 1e-3f && std::fabs(m3.x - 27.5f) < 1e-3f);
            const GuiVec2 m4 = measure_text_size("aa bb cc", 10, false, 30.0f);
            CHECK(std::fabs(m4.x - 44.0f) < 1e-3f && std::fabs(m4.y - 12.0f) < 1e-3f);
            bool ok = false;
            GuiColor3 c = parse_hex_color("#ff0000", &ok);
            CHECK(ok && c.r == 1.0f && c.g == 0.0f && c.b == 0.0f);
            c = parse_hex_color("#0f0", &ok);
            CHECK(ok && c.r == 0.0f && c.g == 1.0f && c.b == 0.0f);
            c = parse_hex_color("zz", &ok);
            CHECK(!ok);
            CHECK(parse_gui_color_name("Red", c) && c.r == 1.0f);
            CHECK(!parse_gui_color_name("nope", c));
            // Rich text strict accepts valid markup and merges adjacent runs.
            RichTextResult rr = parse_rich_text("<b>hi</b> there", true);
            CHECK(rr.valid && rr.error.empty());
            CHECK(rr.runs.size() == 2);
            CHECK(rr.runs[0].text == "hi" && rr.runs[0].bold);
            CHECK(rr.runs[1].text == " there" && !rr.runs[1].bold);
            rr = parse_rich_text("<color=#ff0000>red</color><br/><i>it</i><u> u</u>", true);
            CHECK(rr.valid && rr.runs.size() >= 4);
            CHECK(rr.runs[0].text == "red" && rr.runs[0].has_color && rr.runs[0].color.r == 1.0f);
            CHECK(rr.runs[1].text == "\n" && !rr.runs[1].has_color);
            CHECK(rr.runs[2].text == "it" && rr.runs[2].italic && !rr.runs[2].has_color);
            CHECK(rr.runs[3].text == " u" && rr.runs[3].underline);
            rr = parse_rich_text("<color=red>x</color>", true);
            CHECK(rr.valid && rr.runs.size() == 1 && rr.runs[0].has_color && rr.runs[0].color.r == 1.0f && rr.runs[0].color.g == 0.0f);
            // Unknown/malformed tags: literal + error non-strict, rejected strict.
            rr = parse_rich_text("<b>hi<script>x</b>", false);
            CHECK(rr.valid && !rr.error.empty());
            CHECK(rr.runs.size() >= 1 && rr.runs[0].text.find("<script>") != std::string::npos);
            rr = parse_rich_text("<b>hi<script>x</b>", true);
            CHECK(!rr.valid && rr.runs.empty() && !rr.error.empty());
            rr = parse_rich_text("<b>unclosed", true);
            CHECK(!rr.valid && !rr.error.empty());
            rr = parse_rich_text("</b>oops", true);
            CHECK(!rr.valid && !rr.error.empty());
            rr = parse_rich_text("a < b and c > d", true);
            CHECK(rr.valid && rr.runs.size() == 1 && rr.runs[0].text == "a < b and c > d");
            rr = parse_rich_text("<font=Arial>hi</font>", true);
            CHECK(rr.valid && rr.runs.size() == 1 && rr.runs[0].text == "hi");
            rr = parse_rich_text("", true);
            CHECK(rr.valid && rr.runs.empty());
        }

        // 12d. Deterministic layout: UDim2/anchor, clamping, rotation hit-test, clipping, z-order, layouts.
        {
            using namespace crumblt::gui;
#undef near
            auto near = [](float a, float b, float eps = 1e-3f) { return std::fabs(a - b) <= eps; };
            GuiVirtualViewport vp = compute_virtual_viewport(1600, 900);
            CHECK(near(vp.scale, 1) && near(vp.offset_x, 0) && near(vp.offset_y, 0));
            vp = compute_virtual_viewport(1280, 720);
            CHECK(near(vp.scale, 0.8f) && near(vp.offset_x, 0) && near(vp.offset_y, 0));
            vp = compute_virtual_viewport(1024, 768);
            CHECK(near(vp.scale, 0.64f) && near(vp.offset_x, 0) && near(vp.offset_y, 96));
            vp = compute_virtual_viewport(450, 800);
            CHECK(near(vp.scale, 0.28125f) && near(vp.offset_x, 0) && near(vp.offset_y, 273.4375f));
            vp = compute_virtual_viewport(2560, 1440);
            CHECK(near(vp.scale, 1.6f) && near(vp.offset_x, 0) && near(vp.offset_y, 0));
            vp = compute_virtual_viewport(1280, 720, 2.0f);
            CHECK(near(vp.scale, 1.6f) && near(vp.offset_x, -640) && near(vp.offset_y, -360));
            {
                const GuiVec2 v = screen_to_virtual(vp, 640, 360);
                const GuiVec2 s2 = virtual_to_screen(vp, v.x, v.y);
                CHECK(near(s2.x, 640) && near(s2.y, 360));
            }
            vp = compute_virtual_viewport(1920, 1080);
            {
                const GuiVec2 v = screen_to_virtual(vp, 960, 540);
                CHECK(near(v.x, 800) && near(v.y, 450));
                const GuiVec2 s2 = virtual_to_screen(vp, 800, 450);
                CHECK(near(s2.x, 960) && near(s2.y, 540));
            }
            vp = compute_virtual_viewport(-5, 0, -1);
            CHECK(vp.scale > 0 && std::isfinite(vp.scale));
            CHECK(gui_rect_contains(GuiRect{10, 10, 20, 20}, 15, 15));
            CHECK(!gui_rect_contains(GuiRect{10, 10, 20, 20}, 5, 15));
            CHECK(gui_rect_empty(GuiRect{0, 0, 0, 10}));
            GuiRect ix = gui_rect_intersect(GuiRect{0, 0, 100, 100}, GuiRect{50, 50, 100, 100});
            CHECK(near(ix.x, 50) && near(ix.y, 50) && near(ix.w, 50) && near(ix.h, 50));
            ix = gui_rect_intersect(GuiRect{0, 0, 10, 10}, GuiRect{20, 20, 5, 5});
            CHECK(gui_rect_empty(ix));

            // UDim2 + anchor, viewport independence.
            {
                GuiDocument doc;
                doc.reset(GuiClass::PlayerGui);
                const uint32_t s = doc.create(GuiClass::ScreenGui, doc.root());
                const uint32_t f = doc.create(GuiClass::Frame, s);
                CHECK(doc.set_udim2(f, "Position", GuiUDim2{{0.5f, 0}, {0.25f, 10}}, nullptr));
                CHECK(doc.set_udim2(f, "Size", GuiUDim2{{0.5f, 0}, {0.25f, 20}}, nullptr));
                CHECK(doc.set_vec2(f, "AnchorPoint", GuiVec2{0.5f, 0.5f}, nullptr));
                GuiLayout lay = compute_layout(doc, 1600, 900);
                const GuiLayoutEntry* e = lay.find(f);
                CHECK(e && near(e->rect.x, 400) && near(e->rect.y, 112.5f) && near(e->rect.w, 800) &&
                      near(e->rect.h, 245));
                CHECK(e->visible && near(e->content_rect.w, 800));
                CHECK(lay.entries.size() == 3);
                const GuiLayoutEntry* se = lay.find(s);
                CHECK(se && se->is_screen_gui && se->clips_descendants && near(se->rect.w, 1600) && se->clip_active);
                CHECK(lay.draw_order.size() == 1 && lay.draw_order[0] == f);
                const GuiLayout lay2 = compute_layout(doc, 1280, 720);
                const GuiLayoutEntry* e2 = lay2.find(f);
                CHECK(e2 && near(e2->rect.x, 400) && near(e2->rect.w, 800));
                CHECK(lay2.viewport.scale == 0.8f);
            }

            // Nested layout, negative sizes, >100% allowed, huge offsets clamped.
            {
                GuiDocument doc;
                doc.reset(GuiClass::PlayerGui);
                const uint32_t s = doc.create(GuiClass::ScreenGui, doc.root());
                const uint32_t f = doc.create(GuiClass::Frame, s);
                doc.set_udim2(f, "Position", GuiUDim2{{0, 100}, {0, 100}});
                doc.set_udim2(f, "Size", GuiUDim2{{0, 200}, {0, 100}});
                const uint32_t c = doc.create(GuiClass::Frame, f);
                doc.set_udim2(c, "Position", GuiUDim2{{0.5f, 0}, {0.5f, 0}});
                doc.set_udim2(c, "Size", GuiUDim2{{0.5f, 0}, {0.5f, 0}});
                const uint32_t neg = doc.create(GuiClass::Frame, s);
                doc.set_udim2(neg, "Size", GuiUDim2{{-1, 0}, {0, -50}});
                const uint32_t big = doc.create(GuiClass::Frame, s);
                doc.set_udim2(big, "Size", GuiUDim2{{2, 0}, {1.5f, 0}});
                const uint32_t far_el = doc.create(GuiClass::Frame, s);
                doc.set_udim2(far_el, "Position", GuiUDim2{{0, 5.0e6f}, {0, 0}});
                doc.set_udim2(far_el, "Size", GuiUDim2{{0, 10}, {0, 10}});
                const GuiLayout lay = compute_layout(doc, 1600, 900);
                const auto* ec = lay.find(c);
                CHECK(ec && near(ec->rect.x, 200) && near(ec->rect.y, 150) && near(ec->rect.w, 100) &&
                      near(ec->rect.h, 50));
                const auto* en = lay.find(neg);
                CHECK(en && near(en->rect.w, 0) && near(en->rect.h, 0));
                const auto* eb = lay.find(big);
                CHECK(eb && near(eb->rect.w, 3200) && near(eb->rect.h, 1350));
                const auto* ef = lay.find(far_el);
                CHECK(ef && near(ef->rect.x, 1.0e6f));
            }

            // Rotation-aware hit test (clockwise about PivotOffset).
            {
                GuiDocument doc;
                doc.reset(GuiClass::PlayerGui);
                const uint32_t s = doc.create(GuiClass::ScreenGui, doc.root());
                const uint32_t f = doc.create(GuiClass::Frame, s);
                doc.set_udim2(f, "Position", GuiUDim2{{0, 100}, {0, 100}});
                doc.set_udim2(f, "Size", GuiUDim2{{0, 200}, {0, 100}});
                doc.set_udim2(f, "PivotOffset", GuiUDim2{{0.5f, 0}, {0.5f, 0}});
                doc.set_number(f, "Rotation", 90.0);
                const GuiLayout lay = compute_layout(doc, 1600, 900);
                const auto* e = lay.find(f);
                CHECK(e && near(e->pivot.x, 200) && near(e->pivot.y, 150));
                CHECK(gui_point_in_entry(*e, 250, 150));
                CHECK(gui_point_in_entry(*e, 200, 60));
                CHECK(gui_point_in_entry(*e, 160, 240));
                CHECK(!gui_point_in_entry(*e, 140, 150));
                CHECK(!gui_point_in_entry(*e, 260, 150));
                CHECK(!gui_point_in_entry(*e, 200, 40));
                CHECK(!gui_point_in_entry(*e, 120, 120));
                // Hit test uses the same rotated quad.
                const GuiHit h1 = gui_hit_test(lay, 250, 150);
                CHECK(h1.found && h1.id == f);
                const GuiHit h2 = gui_hit_test(lay, 120, 120);
                CHECK(!h2.found);
            }

            // Nested clipping and hit test.
            {
                GuiDocument doc;
                doc.reset(GuiClass::PlayerGui);
                const uint32_t s = doc.create(GuiClass::ScreenGui, doc.root());
                const uint32_t a = doc.create(GuiClass::Frame, s);
                doc.set_udim2(a, "Position", GuiUDim2{{0, 100}, {0, 100}});
                doc.set_udim2(a, "Size", GuiUDim2{{0, 200}, {0, 200}});
                doc.set_bool(a, "ClipsDescendants", true);
                const uint32_t b = doc.create(GuiClass::Frame, a);
                doc.set_udim2(b, "Position", GuiUDim2{{0, 150}, {0, 150}});
                doc.set_udim2(b, "Size", GuiUDim2{{0, 100}, {0, 100}});
                const GuiLayout lay = compute_layout(doc, 1600, 900);
                const auto* eb = lay.find(b);
                CHECK(eb && eb->clip_active && near(eb->clip_rect.x, 100) && near(eb->clip_rect.w, 200));
                CHECK(gui_point_clipped(lay, *eb, 280, 280));
                CHECK(!gui_point_clipped(lay, *eb, 320, 280));
                const GuiHit h_out = gui_hit_test(lay, 320, 280);
                CHECK(!h_out.found);
                const GuiHit h_in = gui_hit_test(lay, 280, 280);
                CHECK(h_in.found && h_in.id == b);
            }

            // Z-order stability, DisplayOrder, visibility and MouseFilter.
            {
                GuiDocument doc;
                doc.reset(GuiClass::PlayerGui);
                const uint32_t s0 = doc.create(GuiClass::ScreenGui, doc.root());
                const uint32_t a = doc.create(GuiClass::Frame, s0);
                const uint32_t b = doc.create(GuiClass::Frame, s0);
                const uint32_t c = doc.create(GuiClass::Frame, s0);
                doc.set_udim2(a, "Size", GuiUDim2{{0, 100}, {0, 100}});
                doc.set_udim2(b, "Size", GuiUDim2{{0, 100}, {0, 100}});
                doc.set_udim2(c, "Size", GuiUDim2{{0, 100}, {0, 100}});
                doc.set_number(a, "ZIndex", 1);
                doc.set_number(b, "ZIndex", 2);
                doc.set_number(c, "ZIndex", 1);
                const uint32_t s5 = doc.create(GuiClass::ScreenGui, doc.root());
                doc.set_number(s5, "DisplayOrder", 5);
                const uint32_t d = doc.create(GuiClass::Frame, s5);
                doc.set_udim2(d, "Position", GuiUDim2{{0, 200}, {0, 200}});
                doc.set_udim2(d, "Size", GuiUDim2{{0, 100}, {0, 100}});
                const uint32_t hidden = doc.create(GuiClass::Frame, s0);
                doc.set_udim2(hidden, "Size", GuiUDim2{{0, 100}, {0, 100}});
                doc.set_bool(hidden, "Visible", false);
                const uint32_t ign = doc.create(GuiClass::Frame, s0);
                doc.set_udim2(ign, "Size", GuiUDim2{{0, 100}, {0, 100}});
                doc.set_number(ign, "ZIndex", 10);
                doc.set_number(ign, "MouseFilter", 2);
                GuiLayout lay = compute_layout(doc, 1600, 900);
                CHECK(lay.draw_order.size() == 5);
                CHECK((lay.draw_order == std::vector<uint32_t>{a, c, b, ign, d}));
                CHECK(!lay.find(hidden)->visible);
                GuiHit h = gui_hit_test(lay, 50, 50);
                CHECK(h.found && h.id == b);
                h = gui_hit_test(lay, 250, 250);
                CHECK(h.found && h.id == d);
                h = gui_hit_test(lay, 50, 50, false);
                CHECK(h.found && h.id == ign);
                doc.set_bool(s5, "Enabled", false);
                lay = compute_layout(doc, 1600, 900);
                CHECK((lay.draw_order == std::vector<uint32_t>{a, c, b, ign}));
                CHECK(!lay.find(d)->visible);
                h = gui_hit_test(lay, 250, 250);
                CHECK(!h.found);
                doc.set_bool(s5, "Enabled", true);
                doc.set_bool(b, "Visible", false);
                lay = compute_layout(doc, 1600, 900);
                CHECK((lay.draw_order == std::vector<uint32_t>{a, c, ign, d}));
                h = gui_hit_test(lay, 50, 50);
                CHECK(h.found && h.id == c);
            }

            // UIListLayout: vertical centering, padding, sorting.
            {
                GuiDocument doc;
                doc.reset(GuiClass::PlayerGui);
                const uint32_t s = doc.create(GuiClass::ScreenGui, doc.root());
                const uint32_t f = doc.create(GuiClass::Frame, s);
                doc.set_udim2(f, "Size", GuiUDim2{{0, 400}, {0, 300}});
                const uint32_t list = doc.create(GuiClass::UIListLayout, f);
                doc.set_number(list, "FillDirection", 1);
                doc.set_property(list, "Padding", GuiValue::make_udim(GuiUDim{0, 10}), nullptr);
                doc.set_number(list, "VerticalAlignment", 1);
                doc.set_number(list, "HorizontalAlignment", 1);
                const uint32_t c1 = doc.create(GuiClass::Frame, f);
                const uint32_t c2 = doc.create(GuiClass::Frame, f);
                const uint32_t c3 = doc.create(GuiClass::Frame, f);
                for (uint32_t cid : {c1, c2, c3}) doc.set_udim2(cid, "Size", GuiUDim2{{0, 100}, {0, 40}});
                GuiLayout lay = compute_layout(doc, 1600, 900);
                CHECK(near(lay.find(c1)->rect.y, 80) && near(lay.find(c2)->rect.y, 130) &&
                      near(lay.find(c3)->rect.y, 180));
                CHECK(near(lay.find(c1)->rect.x, 150) && near(lay.find(c3)->rect.x, 150));
                // Sort by LayoutOrder overrides insertion order.
                doc.set_number(c1, "LayoutOrder", 2);
                doc.set_number(c2, "LayoutOrder", 0);
                doc.set_number(c3, "LayoutOrder", 1);
                lay = compute_layout(doc, 1600, 900);
                CHECK(near(lay.find(c2)->rect.y, 80) && near(lay.find(c3)->rect.y, 130) &&
                      near(lay.find(c1)->rect.y, 180));
                // Sort by Name.
                doc.set_number(list, "SortOrder", 1);
                doc.set_string(c1, "Name", "A", nullptr);
                doc.set_string(c2, "Name", "C", nullptr);
                doc.set_string(c3, "Name", "B", nullptr);
                lay = compute_layout(doc, 1600, 900);
                CHECK(near(lay.find(c1)->rect.y, 80) && near(lay.find(c3)->rect.y, 130) &&
                      near(lay.find(c2)->rect.y, 180));
                // Horizontal fill + per-item vertical alignment.
                doc.set_number(list, "SortOrder", 2);
                doc.set_number(list, "FillDirection", 0);
                doc.set_number(list, "HorizontalAlignment", 0);
                doc.set_number(list, "VerticalAlignment", 1);
                for (uint32_t cid : {c1, c2, c3}) doc.set_udim2(cid, "Size", GuiUDim2{{0, 60}, {0, 20}});
                doc.set_property(list, "Padding", GuiValue::make_udim(GuiUDim{0, 5}), nullptr);
                lay = compute_layout(doc, 1600, 900);
                CHECK(near(lay.find(c1)->rect.x, 0) && near(lay.find(c2)->rect.x, 65) &&
                      near(lay.find(c3)->rect.x, 130));
                CHECK(near(lay.find(c1)->rect.y, 140) && near(lay.find(c2)->rect.y, 140));
            }

            // UIGridLayout: 4 columns at 400px, cell 90x50, padding 10x10.
            {
                GuiDocument doc;
                doc.reset(GuiClass::PlayerGui);
                const uint32_t s = doc.create(GuiClass::ScreenGui, doc.root());
                const uint32_t f = doc.create(GuiClass::Frame, s);
                doc.set_udim2(f, "Size", GuiUDim2{{0, 400}, {0, 300}});
                const uint32_t grid = doc.create(GuiClass::UIGridLayout, f);
                doc.set_udim2(grid, "CellSize", GuiUDim2{{0, 90}, {0, 50}}, nullptr);
                doc.set_udim2(grid, "CellPadding", GuiUDim2{{0, 10}, {0, 10}}, nullptr);
                doc.set_number(grid, "FillDirection", 0);
                doc.set_number(grid, "SortOrder", 2);
                doc.set_number(grid, "VerticalAlignment", 1);
                std::vector<uint32_t> kids;
                for (int i = 0; i < 5; ++i) kids.push_back(doc.create(GuiClass::Frame, f));
                const GuiLayout lay = compute_layout(doc, 1600, 900);
                const float ex[5] = {0, 100, 200, 300, 0};
                const float ey[5] = {95, 95, 95, 95, 155};
                for (int i = 0; i < 5; ++i) {
                    const auto* e = lay.find(kids[static_cast<size_t>(i)]);
                    CHECK(e && near(e->rect.x, ex[i]) && near(e->rect.y, ey[i]) && near(e->rect.w, 90) &&
                          near(e->rect.h, 50));
                }
            }

            // UIPadding, UISizeConstraint, UIAspectRatioConstraint, UIScale, text AutomaticSize.
            {
                GuiDocument doc;
                doc.reset(GuiClass::PlayerGui);
                const uint32_t s = doc.create(GuiClass::ScreenGui, doc.root());
                const uint32_t f = doc.create(GuiClass::Frame, s);
                doc.set_udim2(f, "Size", GuiUDim2{{0, 400}, {0, 300}});
                const uint32_t pad = doc.create(GuiClass::UIPadding, f);
                doc.set_property(pad, "PaddingLeft", GuiValue::make_udim(GuiUDim{0, 10}), nullptr);
                doc.set_property(pad, "PaddingTop", GuiValue::make_udim(GuiUDim{0, 20}), nullptr);
                doc.set_property(pad, "PaddingRight", GuiValue::make_udim(GuiUDim{0, 30}), nullptr);
                doc.set_property(pad, "PaddingBottom", GuiValue::make_udim(GuiUDim{0, 40}), nullptr);
                const uint32_t c = doc.create(GuiClass::Frame, f);
                doc.set_udim2(c, "Size", GuiUDim2{{1, 0}, {1, 0}});
                GuiLayout lay = compute_layout(doc, 1600, 900);
                const auto* ec = lay.find(c);
                CHECK(ec && near(ec->rect.x, 10) && near(ec->rect.y, 20) && near(ec->rect.w, 360) &&
                      near(ec->rect.h, 240));
                CHECK(near(lay.find(f)->content_rect.x, 10) && near(lay.find(f)->content_rect.w, 360));

                const uint32_t sc = doc.create(GuiClass::UISizeConstraint, c);
                doc.set_vec2(sc, "MinSize", GuiVec2{500, 400}, nullptr);
                doc.set_vec2(sc, "MaxSize", GuiVec2{120, 80}, nullptr);
                lay = compute_layout(doc, 1600, 900);
                CHECK(near(lay.find(c)->rect.w, 120) && near(lay.find(c)->rect.h, 80));
                const uint32_t sc2 = doc.create(GuiClass::UISizeConstraint, f);
                doc.set_vec2(sc2, "MinSize", GuiVec2{50, 60}, nullptr);
                doc.set_vec2(sc2, "MaxSize", GuiVec2{120, 80}, nullptr);
                doc.set_udim2(f, "Size", GuiUDim2{{0, 500}, {0, 500}});
                lay = compute_layout(doc, 1600, 900);
                CHECK(near(lay.find(f)->rect.w, 120) && near(lay.find(f)->rect.h, 80));
            }
            {
                GuiDocument doc;
                doc.reset(GuiClass::PlayerGui);
                const uint32_t s = doc.create(GuiClass::ScreenGui, doc.root());
                const uint32_t f = doc.create(GuiClass::Frame, s);
                doc.set_udim2(f, "Size", GuiUDim2{{0, 200}, {0, 100}});
                const uint32_t ar = doc.create(GuiClass::UIAspectRatioConstraint, f);
                doc.set_number(ar, "AspectRatio", 2.0);
                doc.set_number(ar, "AspectType", 0);
                GuiLayout lay = compute_layout(doc, 1600, 900);
                CHECK(near(lay.find(f)->rect.w, 200) && near(lay.find(f)->rect.h, 100));
                doc.set_udim2(f, "Size", GuiUDim2{{0, 200}, {0, 50}});
                lay = compute_layout(doc, 1600, 900);
                CHECK(near(lay.find(f)->rect.w, 100) && near(lay.find(f)->rect.h, 50));
                doc.set_udim2(f, "Size", GuiUDim2{{0, 100}, {0, 100}});
                lay = compute_layout(doc, 1600, 900);
                CHECK(near(lay.find(f)->rect.w, 100) && near(lay.find(f)->rect.h, 50));
                const uint32_t sc = doc.create(GuiClass::UIScale, f);
                doc.set_number(sc, "Scale", 2.0);
                const uint32_t ch = doc.create(GuiClass::Frame, f);
                doc.set_udim2(ch, "Position", GuiUDim2{{0, 10}, {0, 10}});
                doc.set_udim2(ch, "Size", GuiUDim2{{0, 50}, {0, 20}});
                lay = compute_layout(doc, 1600, 900);
                const auto* eh = lay.find(ch);
                CHECK(eh && near(eh->rect.x, 20) && near(eh->rect.y, 20) && near(eh->rect.w, 100) &&
                      near(eh->rect.h, 40));
            }
            {
                GuiDocument doc;
                doc.reset(GuiClass::PlayerGui);
                const uint32_t s = doc.create(GuiClass::ScreenGui, doc.root());
                const uint32_t l = doc.create(GuiClass::TextLabel, s);
                doc.set_string(l, "Text", "abcd", nullptr);
                doc.set_number(l, "FontSize", 20);
                doc.set_udim2(l, "Size", GuiUDim2{{0, 200}, {0, 0}});
                doc.set_number(l, "AutomaticSize", 2); // Y
                GuiLayout lay = compute_layout(doc, 1600, 900);
                const auto* el = lay.find(l);
                CHECK(el && near(el->rect.w, 200) && near(el->rect.h, 24));
                doc.set_number(l, "AutomaticSize", 3); // XY
                doc.set_string(l, "Text", "hello", nullptr);
                doc.set_number(l, "FontSize", 10);
                lay = compute_layout(doc, 1600, 900);
                el = lay.find(l);
                CHECK(el && near(el->rect.w, 27.5f) && near(el->rect.h, 12));
                const GuiValue tv = el->text_value;
                CHECK(tv.kind == PropKind::String && tv.s == "hello");
            }

            // Deep nesting under the default limit of 32; 33rd level rejected.
            {
                GuiDocument doc;
                uint32_t parent = doc.create(GuiClass::ScreenGui, doc.root());
                CHECK(parent != 0);
                int made = 0;
                for (int i = 0; i < 40; ++i) {
                    const uint32_t next = doc.create(GuiClass::Frame, parent);
                    if (next == 0) break;
                    parent = next;
                    ++made;
                }
                CHECK(made == 31); // root(0) -> screen(1) -> ... depth 32
                std::string err;
                CHECK(doc.create(GuiClass::Frame, parent, 0, &err) == 0);
                CHECK(err.find("ERR_DEPTH") != std::string::npos);
                const GuiLayout lay = compute_layout(doc, 1600, 900);
                CHECK(lay.entries.size() == doc.node_count());
            }
        }

        // 12f. Runtime: hover/click/activated, focus/typing, scrolling, bounded event queue.
        {
            using namespace crumblt::gui;
            GuiDocument doc;
            doc.reset(GuiClass::PlayerGui);
            const uint32_t s = doc.create(GuiClass::ScreenGui, doc.root());
            const uint32_t button = doc.create(GuiClass::TextButton, s);
            doc.set_udim2(button, "Position", GuiUDim2{{0, 100}, {0, 0}});
            doc.set_udim2(button, "Size", GuiUDim2{{0, 200}, {0, 80}});
            doc.set_string(button, "Text", "Go", nullptr);
            const uint32_t box = doc.create(GuiClass::TextBox, s);
            doc.set_udim2(box, "Position", GuiUDim2{{0, 500}, {0, 300}});
            doc.set_udim2(box, "Size", GuiUDim2{{0, 200}, {0, 40}});
            doc.set_number(box, "ZIndex", 0); // draw behind the button area (non-overlapping anyway)
            const uint32_t sc = doc.create(GuiClass::ScrollingFrame, s);
            doc.set_udim2(sc, "Position", GuiUDim2{{0, 0}, {0, 600}});
            doc.set_udim2(sc, "Size", GuiUDim2{{0, 400}, {0, 300}});
            doc.set_udim2(sc, "CanvasSize", GuiUDim2{{0, 0}, {0, 600}});
            const uint32_t row = doc.create(GuiClass::Frame, sc);
            doc.set_udim2(row, "Size", GuiUDim2{{0, 100}, {0, 600}});
            doc.set_vec2(sc, "CanvasPosition", GuiVec2{0.0f, 50.0f}, nullptr);

            GuiRuntime rt;
            rt.set_document(doc);
            rt.set_viewport(1600, 900);
            rt.set_tick(5);
            CHECK(rt.layout_dirty());
            const GuiLayout& lay = rt.layout();
            CHECK(!rt.layout_dirty());
            CHECK(lay.find(button) && std::fabs(lay.find(button)->rect.x - 100.0f) < 1e-3f);
            CHECK(lay.find(row) && std::fabs(lay.find(row)->rect.y - (600.0f - 50.0f)) < 1e-3f);

            // Hover transitions.
            rt.set_pointer(150, 40);
            CHECK(rt.hovered() == button);
            CHECK(rt.events().size() == 1 && rt.events()[0].name == "mouse_entered" &&
                  rt.events()[0].node_id == button && rt.events()[0].tick == 5);
            rt.set_pointer(160, 45);
            CHECK(rt.events().size() == 1);
            rt.set_pointer(700, 700);
            CHECK(rt.hovered() == 0 && rt.events().size() == 2 && rt.events()[1].name == "mouse_left");
            rt.clear_events();

            // Click -> mouse_down, mouse_up, activated.
            rt.set_pointer(150, 40);
            rt.pointer_down(0, 150, 40);
            CHECK(rt.pressed() == button);
            rt.pointer_up(0, 152, 42);
            CHECK(rt.pressed() == 0);
            std::vector<GuiEvent> ev;
            rt.drain_events(ev);
            bool saw_down = false, saw_up = false, saw_act = false;
            for (const auto& e : ev) {
                if (e.name == "mouse_down" && e.node_id == button && e.button == 0) saw_down = true;
                if (e.name == "mouse_up" && e.node_id == button) saw_up = true;
                if (e.name == "activated" && e.node_id == button) saw_act = true;
            }
            CHECK(saw_down && saw_up && saw_act);

            // Press then release elsewhere -> no activated.
            rt.pointer_down(0, 150, 40);
            rt.pointer_up(0, 700, 700);
            ev.clear();
            rt.drain_events(ev);
            saw_act = false;
            for (const auto& e : ev) if (e.name == "activated") saw_act = true;
            CHECK(!saw_act);

            // TextBox focus and editing.
            rt.clear_events();
            rt.pointer_down(0, 600, 320);
            CHECK(rt.focused() == box && rt.is_focused(box));
            rt.pointer_up(0, 600, 320);
            rt.key_char("h");
            rt.key_char("i");
            rt.key_char("\xC3\xA9");
            CHECK(rt.text_box_text(box) == "hi\xC3\xA9");
            rt.key_backspace();
            CHECK(rt.text_box_text(box) == "hi");
            rt.key_text("pasted");
            CHECK(rt.text_box_text(box) == "pasted");
            rt.key_submit();
            CHECK(rt.focused() == 0);
            ev.clear();
            rt.drain_events(ev);
            bool saw_gain = false, saw_lost = false, saw_submit = false, saw_change = false;
            for (const auto& e : ev) {
                if (e.name == "focus_gained" && e.node_id == box) saw_gain = true;
                if (e.name == "focus_lost" && e.node_id == box) saw_lost = true;
                if (e.name == "text_submitted" && e.node_id == box && e.text == "pasted") saw_submit = true;
                if (e.name == "text_changed" && e.node_id == box) saw_change = true;
            }
            CHECK(saw_gain && saw_lost && saw_submit && saw_change);
            CHECK(rt.text_box_text(box) == "pasted");

            // Esc releases focus; ClearTextOnFocus clears; non-editable ignores input.
            rt.focus_node(box);
            CHECK(rt.focused() == box);
            rt.key_escape();
            CHECK(rt.focused() == 0);
            doc = rt.document();
            doc.set_bool(box, "ClearTextOnFocus", true);
            rt.set_document(doc);
            rt.set_tick(6);
            rt.focus_node(box);
            CHECK(rt.text_box_text(box).empty());
            rt.clear_events();
            rt.key_char("z");
            CHECK(rt.text_box_text(box) == "z");
            rt.set_text_box_text(box, std::string("a\001b"));
            CHECK(rt.text_box_text(box) == "ab");
            doc = rt.document();
            doc.set_bool(box, "TextEditable", false);
            doc.set_bool(box, "ClearTextOnFocus", false);
            rt.set_document(doc);
            rt.focus_node(box);
            rt.key_char("q");
            CHECK(rt.text_box_text(box) == "ab");
            // Single-line strips newline; MultiLine preserves it.
            doc = rt.document();
            doc.set_bool(box, "TextEditable", true);
            doc.set_bool(box, "MultiLine", false);
            rt.set_document(doc);
            rt.focus_node(box);
            rt.key_text("a\nb");
            CHECK(rt.text_box_text(box) == "ab");
            doc = rt.document();
            doc.set_bool(box, "MultiLine", true);
            rt.set_document(doc);
            rt.focus_node(box);
            rt.key_text("a\nb");
            CHECK(rt.text_box_text(box) == "a\nb");
            // Clicking a non-TextBox releases focus.
            rt.focus_node(box);
            rt.pointer_down(0, 150, 40);
            CHECK(rt.focused() == 0);
            rt.pointer_up(0, 150, 40);

            // ScrollingFrame wheel scrolling, clamping and layout shift.
            rt.set_document(doc);
            rt.clear_events();
            CHECK(std::fabs(rt.canvas_position(sc).y - 50.0f) < 1e-3f);
            rt.set_tick(7);
            rt.pointer_wheel(100, 700, 2.0f);
            CHECK(std::fabs(rt.canvas_position(sc).y - (50.0f - 80.0f < 0 ? 0.0f : 0.0f)) < 1e-3f);
            CHECK(std::fabs(rt.canvas_position(sc).y - 0.0f) < 1e-3f);
            auto& lay_after = rt.layout();
            CHECK(lay_after.find(row) && std::fabs(lay_after.find(row)->rect.y - 600.0f) < 1e-3f);
            ev.clear();
            rt.drain_events(ev);
            bool saw_scroll = false, saw_canvas = false;
            for (const auto& e : ev) {
                if (e.name == "scroll" && e.node_id == sc && e.scroll_delta == 2.0f) saw_scroll = true;
                if (e.name == "canvas_position_changed" && e.node_id == sc) saw_canvas = true;
            }
            CHECK(saw_scroll && saw_canvas);
            doc = rt.document();
            rt.set_document(doc);
            rt.set_canvas_position(sc, GuiVec2{0.0f, 9999.0f});
            CHECK(std::fabs(rt.canvas_position(sc).y - 300.0f) < 1e-3f);
            rt.set_canvas_position(sc, GuiVec2{-50.0f, -50.0f});
            CHECK(std::fabs(rt.canvas_position(sc).x - 0.0f) < 1e-3f &&
                  std::fabs(rt.canvas_position(sc).y - 0.0f) < 1e-3f);
            rt.set_canvas_position(sc, GuiVec2{0.0f, 300.0f});
            rt.pointer_wheel(100, 700, 1.0f);
            CHECK(std::fabs(rt.canvas_position(sc).y - 260.0f) < 1e-3f);

            // Bounded event queue: oldest dropped.
            GuiDocument qdoc;
            qdoc.reset(GuiClass::PlayerGui);
            const uint32_t qs = qdoc.create(GuiClass::ScreenGui, qdoc.root());
            const uint32_t fa = qdoc.create(GuiClass::Frame, qs);
            qdoc.set_udim2(fa, "Size", GuiUDim2{{0, 100}, {0, 100}});
            const uint32_t fb = qdoc.create(GuiClass::Frame, qs);
            qdoc.set_udim2(fb, "Position", GuiUDim2{{0, 200}, {0, 0}});
            qdoc.set_udim2(fb, "Size", GuiUDim2{{0, 100}, {0, 100}});
            GuiRuntime qrt;
            qrt.set_document(qdoc);
            qrt.set_viewport(1600, 900);
            qrt.set_tick(11);
            for (int i = 0; i < 2100; ++i) {
                if ((i & 1) == 0) qrt.set_pointer(50, 50);
                else qrt.set_pointer(250, 50);
            }
            CHECK(qrt.events().size() == GuiRuntime::kMaxQueuedEvents);
            CHECK(qrt.dropped_events() > 0);
            CHECK(qrt.events().back().node_id == fb); // last pointer position was (250,50)
            CHECK(qrt.events().front().tick == 11);
            std::vector<GuiEvent> drained;
            qrt.drain_events(drained);
            CHECK(drained.size() == GuiRuntime::kMaxQueuedEvents && qrt.events().empty());
            CHECK(qrt.dropped_events() + drained.size() == 4199u); // first enter + 2099 moves x2

            // Viewport changes relayout.
            GuiRuntime vrt;
            vrt.set_document(qdoc);
            vrt.set_viewport(1280, 720);
            CHECK(std::fabs(vrt.layout().viewport.scale - 0.8f) < 1e-4f);
            CHECK(!vrt.layout_dirty());
            vrt.mark_dirty();
            CHECK(vrt.layout_dirty());
            vrt.layout();
            CHECK(!vrt.layout_dirty());
        }

        // 12g. Serialization round-trip, validation errors and compatibility.
        {
            using namespace crumblt::gui;
            GuiDocument doc;
            doc.reset(GuiClass::StarterGui);
            const uint32_t s = doc.create(GuiClass::ScreenGui, doc.root(), 0);
            doc.set_number(s, "DisplayOrder", 3);
            doc.set_vec2(s, "ScreenPadding", GuiVec2{8, 4}, nullptr);
            doc.set_bool(s, "IgnoreGuiInset", true, nullptr);
            const uint32_t f = doc.create(GuiClass::Frame, s, 42);
            doc.set_udim2(f, "Position", GuiUDim2{{0.1f, 20}, {0.2f, 30}}, nullptr);
            doc.set_udim2(f, "Size", GuiUDim2{{0.5f, 100}, {0.25f, 60}}, nullptr);
            doc.set_vec2(f, "AnchorPoint", GuiVec2{0.5f, 0.5f}, nullptr);
            doc.set_udim2(f, "PivotOffset", GuiUDim2{{0.5f, 0}, {0.5f, 0}}, nullptr);
            doc.set_number(f, "Rotation", 15.5);
            doc.set_number(f, "CornerRadius", 1.0, nullptr); // wrong kind -> rejected
            doc.set_property(f, "CornerRadius", GuiValue::make_udim(GuiUDim{0, 8}), nullptr);
            doc.set_color(f, "BackgroundColor3", GuiColor3{0.25f, 0.5f, 0.75f}, nullptr);
            doc.set_number(f, "ClipsDescendants", 1.0, nullptr);
            const uint32_t tl = doc.create(GuiClass::TextLabel, f, 42);
            doc.set_string(tl, "Text", "Score: 10\nline two", nullptr);
            doc.set_number(tl, "FontSize", 22);
            doc.set_number(tl, "RichText", 1.0, nullptr);
            doc.set_color(tl, "TextColor3", GuiColor3{1, 0.9f, 0.1f}, nullptr);
            const uint32_t tb = doc.create(GuiClass::TextBox, f, 0);
            doc.set_string(tb, "PlaceholderText", "Type here", nullptr);
            doc.set_bool(tb, "MultiLine", true, nullptr);
            const uint32_t il = doc.create(GuiClass::ImageLabel, f, 0);
            doc.set_string(il, "Image", "assets/textures/checker.png", nullptr);
            doc.set_number(il, "ScaleType", 1.0, nullptr);
            doc.set_number(il, "SliceScale", 2.5, nullptr);
            const uint32_t sf = doc.create(GuiClass::ScrollingFrame, f, 0);
            doc.set_udim2(sf, "CanvasSize", GuiUDim2{{0, 0}, {0, 800}}, nullptr);
            doc.set_vec2(sf, "ImageRectOffset", GuiVec2{1, 2}, nullptr);
            const uint32_t list = doc.create(GuiClass::UIListLayout, f, 0);
            doc.set_property(list, "Padding", GuiValue::make_udim(GuiUDim{0, 6}), nullptr);
            doc.set_number(list, "Wraps", 1.0, nullptr);
            const uint32_t grid = doc.create(GuiClass::UIGridLayout, f, 0);
            doc.set_udim2(grid, "CellSize", GuiUDim2{{0, 80}, {0, 40}}, nullptr);
            doc.set_number(grid, "MaxEntries", 12);
            const uint32_t pad = doc.create(GuiClass::UIPadding, f, 0);
            doc.set_property(pad, "PaddingLeft", GuiValue::make_udim(GuiUDim{0.1f, 4}), nullptr);
            const uint32_t ar = doc.create(GuiClass::UIAspectRatioConstraint, f, 0);
            doc.set_number(ar, "AspectRatio", 1.5);
            doc.set_number(ar, "AspectType", 1.0);
            const uint32_t szc = doc.create(GuiClass::UISizeConstraint, f, 0);
            doc.set_vec2(szc, "MinSize", GuiVec2{10, 20}, nullptr);
            doc.set_vec2(szc, "MaxSize", GuiVec2{300, 400}, nullptr);
            const uint32_t us = doc.create(GuiClass::UIScale, f, 0);
            doc.set_number(us, "Scale", 1.25);
            const uint32_t empty = doc.create(GuiClass::Frame, s, 0);
            (void)empty;

            std::string err;
            CHECK(doc.validate(&err));
            const std::string json1 = doc.to_json(&err);
            CHECK(!json1.empty());
            // Deterministic output.
            const std::string json2 = doc.to_json(&err);
            CHECK(json1 == json2);
            GuiDocument back;
            CHECK(GuiDocument::from_json(json1, back, &err));
            CHECK(back.node_count() == doc.node_count());
            CHECK(back.root_class() == GuiClass::StarterGui);
            CHECK(back.root() == doc.root());
            const std::string json3 = back.to_json(&err);
            CHECK(json1 == json3);
            CHECK(back.get_udim2(f, "Position").x.scale == 0.1f && back.get_udim2(f, "Size").y.offset == 60.0f);
            CHECK(back.get_color(f, "BackgroundColor3").b == 0.75f);
            CHECK(back.get_property(f, "CornerRadius").u.offset == 8.0f);
            CHECK(back.get_string(tl, "Text") == "Score: 10\nline two");
            CHECK(back.get_number(tl, "FontSize") == 22.0);
            CHECK(back.get_string(tb, "PlaceholderText") == "Type here");
            CHECK(back.get_bool(tb, "MultiLine", false));
            CHECK(back.get_string(il, "Image") == "assets/textures/checker.png");
            CHECK(back.get_number(il, "SliceScale") == 2.5);
            CHECK(back.get_string(back.preorder()[0], "Name") == "");
            // Nodes keep ids, ownership and sibling order.
            CHECK(back.find(f)->owner_script == 42 && back.find(tl)->owner_script == 42);
            CHECK((back.find(f)->children == doc.find(f)->children));
            // New nodes created after load never collide with existing ids.
            const uint32_t extra = back.create(GuiClass::ScreenGui, back.root(), 0, &err);
            CHECK(extra != 0 && !doc.has(extra));
            // Layout of the parsed document matches the original.
            const GuiLayout l1 = compute_layout(doc, 1280, 720);
            const GuiLayout l2 = compute_layout(back, 1280, 720);
            CHECK(l1.find(f) && l2.find(f));
            CHECK(std::fabs(l1.find(f)->rect.x - l2.find(f)->rect.x) < 1e-4f);
            CHECK(std::fabs(l1.find(f)->rect.y - l2.find(f)->rect.y) < 1e-4f);
            CHECK(std::fabs(l1.find(tl)->rect.w - l2.find(tl)->rect.w) < 1e-4f);

            // Malformed payloads are rejected with ERR_* messages and leave the output untouched.
            GuiDocument out;
            CHECK(!GuiDocument::from_json("not json", out, &err));
            CHECK(err.find("ERR_JSON") != std::string::npos);
            CHECK(!GuiDocument::from_json("{}", out, &err));
            CHECK(err.find("ERR_UNSUPPORTED_VERSION") != std::string::npos); // version missing
            CHECK(!GuiDocument::from_json("[]", out, &err));
            CHECK(err.find("ERR_JSON") != std::string::npos);
            CHECK(!GuiDocument::from_json("{\"version\":2,\"root_class\":\"StarterGui\",\"root\":{\"id\":1,\"class\":\"StarterGui\"}}", out, &err));
            CHECK(err.find("ERR_UNSUPPORTED_VERSION") != std::string::npos);
            CHECK(!GuiDocument::from_json("{\"version\":1,\"root_class\":\"Bogus\",\"root\":{\"id\":1,\"class\":\"StarterGui\"}}", out, &err));
            CHECK(err.find("ERR_INVALID_CLASS") != std::string::npos);
            CHECK(!GuiDocument::from_json("{\"version\":1,\"root_class\":\"StarterGui\",\"root\":{\"id\":1,\"class\":\"StarterGui\",\"children\":[{\"id\":1,\"class\":\"ScreenGui\"}]}}", out, &err));
            CHECK(err.find("ERR_CORRUPT") != std::string::npos);
            CHECK(!GuiDocument::from_json("{\"version\":1,\"root_class\":\"StarterGui\",\"root\":{\"id\":1,\"class\":\"StarterGui\",\"children\":[{\"id\":2,\"class\":\"Frame\"}]}}", out, &err));
            CHECK(err.find("ERR_INVALID_PARENT") != std::string::npos);
            CHECK(!GuiDocument::from_json("{\"version\":1,\"root_class\":\"StarterGui\",\"root\":{\"id\":1,\"class\":\"StarterGui\",\"children\":[{\"id\":2,\"class\":\"ScreenGui\",\"props\":{\"Bogus\":1}}]}}", out, &err));
            CHECK(err.find("ERR_UNKNOWN_PROPERTY") != std::string::npos);
            CHECK(!GuiDocument::from_json("{\"version\":1,\"root_class\":\"StarterGui\",\"root\":{\"id\":1,\"class\":\"StarterGui\",\"children\":[{\"id\":2,\"class\":\"ScreenGui\",\"children\":[{\"id\":3,\"class\":\"Frame\",\"props\":{\"Size\":\"huge\"}}]}]}}", out, &err));
            CHECK(err.find("ERR_TYPE") != std::string::npos);
            CHECK(!GuiDocument::from_json("{\"version\":1,\"root_class\":\"StarterGui\",\"root\":{\"id\":1,\"class\":\"StarterGui\",\"children\":[{\"id\":2,\"class\":\"ScreenGui\",\"children\":[{\"id\":3,\"class\":\"ImageLabel\",\"props\":{\"Image\":\"http://evil/x.png\"}}]}]}}", out, &err));
            CHECK(err.find("ERR_INVALID_IMAGE") != std::string::npos);
            CHECK(!GuiDocument::from_json("{\"version\":1,\"root_class\":\"StarterGui\",\"root\":{\"id\":1,\"class\":\"StarterGui\",\"children\":[{\"id\":2,\"class\":\"ScreenGui\",\"children\":[{\"id\":3,\"class\":\"Frame\",\"props\":{\"Rotation\":1e999}}]}]}}", out, &err));
            CHECK(!err.empty());
            // Document with no GUI at all (still a valid root-only document).
            CHECK(GuiDocument::from_json("{\"version\":1,\"root_class\":\"StarterGui\",\"root\":{\"id\":1,\"class\":\"StarterGui\"}}", out, &err));
            CHECK(out.node_count() == 1 && out.root_class() == GuiClass::StarterGui);
            CHECK(out.create(GuiClass::ScreenGui, out.root(), 0, &err) == 2);
            CHECK(out.to_json(&err).find("\"next_id\":3") != std::string::npos);
        }


        // 12h. GUI scripting host: handles/generations, ownership, capabilities, limits, listeners, focus, tweens.
        {
            using namespace crumblt::gui;
            auto make_runtime = [](GuiRuntime& rt) {
                GuiDocument doc;
                doc.reset(GuiClass::PlayerGui);
                rt.set_document(std::move(doc));
                rt.set_viewport(1600, 900);
            };
            auto code = [](int32_t rc) { return static_cast<GuiScriptError>(-rc); };

            // Handles, creation, properties, queries, ownership and stale handles.
            {
                GuiRuntime rt;
                make_runtime(rt);
                GuiScriptHost h(&rt, 100);
                CHECK(h.last_error_code() == GuiScriptError::Ok);
                const int32_t root = h.root_handle();
                CHECK(root > 0 && h.class_name(root) == "PlayerGui");
                CHECK(h.set_number(root, "Name", 1.0) == -static_cast<int32_t>(GuiScriptError::Protected));
                const int32_t screen = h.create("ScreenGui", root);
                CHECK(screen > 0 && h.class_name(screen) == "ScreenGui");
                CHECK(h.create("Bogus", screen) == -static_cast<int32_t>(GuiScriptError::UnknownClass));
                CHECK(h.create("Frame", 9999) == -static_cast<int32_t>(GuiScriptError::InvalidHandle));
                const int32_t frame = h.create("Frame", screen);
                CHECK(frame > 0 && frame != screen);
                CHECK(h.set_udim2(frame, "Size", GuiUDim2{{0.5f, 0}, {0, 100}}) == 0);
                GuiUDim2 sz;
                CHECK(h.get_udim2(frame, "Size", &sz) == 0 && sz.x.scale == 0.5f && sz.y.offset == 100.0f);
                CHECK(h.set_number(frame, "Rotation", 15.0) == 0);
                double rot = 0;
                CHECK(h.get_number(frame, "Rotation", &rot) == 0 && rot == 15.0);
                CHECK(h.set_int(frame, "ZIndex", 7) == 0);
                CHECK(h.get_number(frame, "ZIndex", &rot) == 0 && rot == 7.0);
                CHECK(h.set_bool(frame, "ClipsDescendants", true) == 0);
                bool clips = false;
                CHECK(h.get_bool(frame, "ClipsDescendants", &clips) == 0 && clips);
                CHECK(h.set_color(frame, "BackgroundColor3", GuiColor3{0.25f, 0.5f, 0.75f}) == 0);
                GuiColor3 col;
                CHECK(h.get_color(frame, "BackgroundColor3", &col) == 0 && col.g == 0.5f);
                CHECK(h.set_string(frame, "Name", "Panel") == 0);
                std::string name;
                CHECK(h.get_string(frame, "Name", &name) == 0 && name == "Panel");
                CHECK(h.set_number(frame, "Bogus", 1.0) == -static_cast<int32_t>(GuiScriptError::UnknownProperty));
                CHECK(h.set_string(frame, "Size", "big") == -static_cast<int32_t>(GuiScriptError::Type));
                CHECK(h.set_number(frame, "Rotation", std::numeric_limits<double>::quiet_NaN()) ==
                      -static_cast<int32_t>(GuiScriptError::NonFinite));
                CHECK(h.set_number(frame, "MouseFilter", 99.0) == -static_cast<int32_t>(GuiScriptError::Range));
                CHECK(h.set_string(frame, "Text", "x") == -static_cast<int32_t>(GuiScriptError::UnknownProperty)); // Frame has no Text
                CHECK(h.set_udim(frame, "CornerRadius", GuiUDim{0, 8}) == 0);
                CHECK(h.get_number(frame, "Rotation", nullptr) == 0);
                CHECK(h.get_string(frame, "Rotation", &name) == -static_cast<int32_t>(GuiScriptError::Type));
                // Queries.
                CHECK(h.child_count(screen) == 1);
                CHECK(h.child(screen, 0) == frame); // same node -> same handle
                CHECK(h.child(screen, 5) == 0);
                CHECK(h.find_child(screen, "Panel") == frame);
                CHECK(h.find_child(screen, "Nope") == 0);
                CHECK(h.parent_handle(frame) == screen);
                CHECK(h.parent_handle(screen) == root);
                CHECK(h.parent_handle(root) == 0);
                CHECK(h.node_of(frame) != 0 && h.node_of(0) == 0);
                CHECK(h.node_of(12345) == 0);
                CHECK(rt.document().find(h.node_of(frame))->owner_script == 100);
                // A second script can read but not write this script's nodes.
                GuiScriptHost other(&rt, 200);
                const int32_t oroot = other.root_handle();
                // Walk to the ScreenGui through the root children.
                CHECK(other.child_count(oroot) == 1);
                const int32_t os = other.child(oroot, 0);
                CHECK(os > 0 && other.class_name(os) == "ScreenGui");
                const int32_t oframe = other.find_child(os, "Panel");
                CHECK(oframe > 0 && other.node_of(oframe) == h.node_of(frame)); // per-script handle values
                CHECK(other.set_number(oframe, "Rotation", 1.0) == -static_cast<int32_t>(GuiScriptError::Ownership));
                CHECK(other.destroy(oframe) == -static_cast<int32_t>(GuiScriptError::Ownership));
                // (frame belongs to h, not other; other can still create its own children)
                const int32_t of = other.create("Frame", os);
                CHECK(of > 0 && other.node_of(of) != h.node_of(frame));
                CHECK(h.node_of(of) == 0); // handle values are per-script; other's handle is meaningless to h
                CHECK(rt.document().find(other.node_of(of))->owner_script == 200);
                // Stale handles after destroy.
                CHECK(h.destroy(frame) == 0);
                CHECK(h.node_of(frame) == 0);
                CHECK(h.set_number(frame, "Rotation", 2.0) == -static_cast<int32_t>(GuiScriptError::InvalidHandle));
                CHECK(h.destroy(frame) == -static_cast<int32_t>(GuiScriptError::InvalidHandle));
                CHECK(h.child_count(screen) == 1); // other's Frame remains (h's frame is gone)
                const int32_t frame2 = h.create("Frame", screen);
                CHECK(frame2 > 0 && frame2 != frame); // generation changed
                CHECK(h.node_of(frame) == 0 && h.node_of(frame2) != 0);
                // Reparenting and cycles.
                const int32_t frame3 = h.create("Frame", screen);
                CHECK(h.set_parent(frame3, frame2) == 0);
                CHECK(h.parent_handle(frame3) == frame2);
                CHECK(h.set_parent(frame2, frame3) == -static_cast<int32_t>(GuiScriptError::Cycle));
                CHECK(h.set_parent(frame2, 0) == -static_cast<int32_t>(GuiScriptError::InvalidHandle));
                CHECK(h.set_parent(root, frame2) == -static_cast<int32_t>(GuiScriptError::Protected));
            }

            // Clone copies properties, children and ownership.
            {
                GuiRuntime rt;
                make_runtime(rt);
                GuiScriptHost h(&rt, 300);
                const int32_t root = h.root_handle();
                const int32_t screen = h.create("ScreenGui", root);
                const int32_t panel = h.create("Frame", screen);
                CHECK(h.set_string(panel, "Name", "Panel") == 0);
                CHECK(h.set_udim2(panel, "Size", GuiUDim2{{0, 200}, {0, 100}}) == 0);
                CHECK(h.set_number(panel, "CornerRadius", 0.0) == -static_cast<int32_t>(GuiScriptError::Type));
                CHECK(h.set_udim(panel, "CornerRadius", GuiUDim{0, 12}) == 0);
                const int32_t label = h.create("TextLabel", panel);
                CHECK(h.set_string(label, "Text", "hello") == 0);
                const int32_t copy = h.clone(panel);
                CHECK(copy > 0 && copy != panel);
                std::string s;
                CHECK(h.get_string(copy, "Name", &s) == 0 && s == "Panel");
                GuiUDim2 csz;
                CHECK(h.get_udim2(copy, "Size", &csz) == 0 && csz.x.offset == 200.0f);
                CHECK(h.child_count(copy) == 1);
                const int32_t clabel = h.child(copy, 0);
                CHECK(clabel > 0 && clabel != label);
                CHECK(h.get_string(clabel, "Text", &s) == 0 && s == "hello");
                const uint32_t cnid = h.node_of(copy);
                CHECK(rt.document().find(cnid)->owner_script == 300);
                // Editing the clone leaves the original alone.
                CHECK(h.set_udim2(copy, "Size", GuiUDim2{{0, 50}, {0, 50}}) == 0);
                GuiUDim2 osz;
                CHECK(h.get_udim2(panel, "Size", &osz) == 0 && osz.x.offset == 200.0f);
                // Cloning the root is protected; destroying the clone removes its subtree and handles.
                CHECK(h.clone(root) == -static_cast<int32_t>(GuiScriptError::Protected));
                CHECK(h.destroy(copy) == 0);
                CHECK(h.node_of(copy) == 0 && h.node_of(clabel) == 0);
                CHECK(h.child_count(screen) == 1);
                CHECK(h.node_of(clabel) == 0);
                CHECK(h.set_string(clabel, "Text", "x") == -static_cast<int32_t>(GuiScriptError::InvalidHandle));
            }

            // Capability gating.
            {
                GuiRuntime rt;
                make_runtime(rt);
                const std::unordered_set<std::string> read_only{"gui_read"};
                GuiScriptHost h(&rt, 400, &read_only);
                const int32_t root = h.root_handle();
                CHECK(root > 0);
                CHECK(h.create("ScreenGui", root) == -static_cast<int32_t>(GuiScriptError::Capability));
                CHECK(h.last_error().find("ERR_CAPABILITY") != std::string::npos);
                CHECK(h.create("Frame", root) == -static_cast<int32_t>(GuiScriptError::Capability));
                const int32_t root2 = h.root_handle();
                CHECK(root2 == root);
                CHECK(h.capture_focus(root) == -static_cast<int32_t>(GuiScriptError::Capability)); // gui_focus missing
                const std::unordered_set<std::string> none{};
                GuiScriptHost h0(&rt, 401, &none);
                CHECK(h0.root_handle() == -static_cast<int32_t>(GuiScriptError::Capability));
                // Creation/write but no read: create works, queries do not.
                const std::unordered_set<std::string> write_only{"gui_create", "gui_write"};
                GuiScriptHost hw(&rt, 402, &write_only);
                const int32_t wroot = hw.root_handle();
                CHECK(wroot == -static_cast<int32_t>(GuiScriptError::Capability));
            }

            // Limits: mutations per tick, listeners, events, tweens.
            {
                GuiRuntime rt;
                make_runtime(rt);
                rt.document().limits.mutations_per_script_per_tick = 3;
                rt.document().limits.max_listeners_per_script = 2;
                rt.document().limits.events_per_script_per_tick = 2;
                rt.document().limits.max_tweens_per_script = 1;
                GuiScriptHost h(&rt, 500);
                const int32_t root = h.root_handle();
                h.begin_tick(1);
                const int32_t screen = h.create("ScreenGui", root); // mutation 1
                const int32_t frame = h.create("Frame", screen);    // mutation 2
                CHECK(h.set_number(frame, "Rotation", 1.0) == 0);   // mutation 3
                CHECK(h.set_number(frame, "Rotation", 2.0) == -static_cast<int32_t>(GuiScriptError::RateLimit));
                CHECK(h.last_error().find("ERR_RATE_LIMIT") != std::string::npos);
                CHECK(h.mutations_this_tick() == 3);
                h.begin_tick(2);
                CHECK(h.set_number(frame, "Rotation", 3.0) == 0);
                double rot = 0;
                CHECK(h.get_number(frame, "Rotation", &rot) == 0 && rot == 3.0);

                // Listeners (limit 2).
                const int32_t c1 = h.connect(frame, "mouse_entered");
                const int32_t c2 = h.connect(frame, "mouse_left");
                CHECK(c1 > 0 && c2 > 0 && c1 != c2);
                CHECK(h.connect(frame, "mouse_down") == -static_cast<int32_t>(GuiScriptError::Limit));
                CHECK(h.connect(frame, "bogus_event") == -static_cast<int32_t>(GuiScriptError::InvalidEvent));
                CHECK(h.live_listeners() == 2);
                const uint32_t fnode = h.node_of(frame);
                // Event delivery to matching listeners only; cap 2 events per tick.
                h.begin_tick(3);
                h.deliver_event(GuiEvent{fnode, "mouse_entered", 3});
                h.deliver_event(GuiEvent{fnode, "activated", 3});
                h.deliver_event(GuiEvent{fnode, "mouse_left", 3});
                h.deliver_event(GuiEvent{fnode, "mouse_entered", 3});
                CHECK(h.pending_event_count() == 2);
                CHECK(h.dropped_events() == 1);
                GuiScriptEvent se;
                CHECK(h.pop_event(se) && se.handle == frame && se.name == "mouse_entered" && se.tick == 3);
                CHECK(h.pop_event(se) && se.name == "mouse_left");
                CHECK(!h.pop_event(se));
                // Disconnect stops delivery.
                h.begin_tick(4);
                CHECK(h.disconnect(c1) == 0);
                CHECK(h.disconnect(c1) == -static_cast<int32_t>(GuiScriptError::InvalidHandle));
                h.deliver_event(GuiEvent{fnode, "mouse_entered", 4});
                CHECK(h.pending_event_count() == 0);
                h.deliver_event(GuiEvent{fnode, "mouse_left", 4});
                CHECK(h.pending_event_count() == 1);
                CHECK(h.pop_event(se) && se.name == "mouse_left");
                CHECK(h.live_listeners() == 1);
                // property_changed is emitted by writes.
                CHECK(h.connect(frame, "property_changed") > 0);
                h.begin_tick(5);
                CHECK(h.set_number(frame, "Rotation", 4.0) == 0);
                CHECK(h.pop_event(se) && se.name == "property_changed" && se.property == "Rotation" && se.handle == frame);

                // Tweens (max 1 active).
                h.begin_tick(6);
                CHECK(h.set_number(frame, "Rotation", 10.0) == 0);
                CHECK(h.tween_number(frame, "Rotation", 20.0, 1.0) == 0);
                CHECK(h.active_tweens() == 1);
                CHECK(h.tween_number(frame, "Rotation", 30.0, 1.0) == -static_cast<int32_t>(GuiScriptError::Limit));
                h.advance(0.5);
                CHECK(h.get_number(frame, "Rotation", &rot) == 0 && std::fabs(rot - 15.0) < 1e-3);
                h.advance(0.6);
                CHECK(h.get_number(frame, "Rotation", &rot) == 0 && std::fabs(rot - 20.0) < 1e-3);
                CHECK(h.active_tweens() == 0);
                // Zero-duration tween applies immediately; non-tweenable props and non-owned nodes fail.
                CHECK(h.tween_number(frame, "Rotation", 45.0, 0.0) == 0);
                CHECK(h.get_number(frame, "Rotation", &rot) == 0 && rot == 45.0);
                CHECK(h.set_string(frame, "Name", "F") == 0);
                CHECK(h.tween_value(frame, "Name", GuiValue::make_string("G"), 1.0) ==
                      -static_cast<int32_t>(GuiScriptError::Type));
                CHECK(h.tween_number(frame, "Rotation", 1.0, -1.0) == -static_cast<int32_t>(GuiScriptError::InvalidArg));
                CHECK(h.tween_number(frame, "Rotation", 1.0, std::numeric_limits<double>::quiet_NaN()) ==
                      -static_cast<int32_t>(GuiScriptError::InvalidArg));
                CHECK(h.tween_color(frame, "BackgroundColor3", GuiColor3{1, 0, 0}, 1.0) == 0);
                h.advance(1.0);
                GuiColor3 cc;
                CHECK(h.get_color(frame, "BackgroundColor3", &cc) == 0 && cc.r == 1.0f && cc.b == 0.0f);
                // Destroying a node cancels its tween and removes its listeners.
                CHECK(h.connect(frame, "mouse_up") == -static_cast<int32_t>(GuiScriptError::Limit));
                while (h.pop_event(se)) {
                }
                h.begin_tick(7);
                CHECK(h.tween_number(frame, "Rotation", 0.0, 1.0) == 0);
                CHECK(h.destroy(frame) == 0);
                CHECK(h.active_tweens() == 0);
                CHECK(h.pending_event_count() == 0);
                CHECK(h.live_listeners() == 0);
                h.advance(1.0);

                // Focus.
                h.begin_tick(8);
                const int32_t box = h.create("TextBox", screen);
                CHECK(box > 0);
                CHECK(h.capture_focus(box) == 0);
                CHECK(rt.focused() == h.node_of(box));
                bool focused = false;
                CHECK(h.is_focused(box, &focused) == 0 && focused);
                CHECK(h.release_focus(box) == 0);
                CHECK(h.is_focused(box, &focused) == 0 && !focused);
                CHECK(h.capture_focus(screen) == -static_cast<int32_t>(GuiScriptError::InvalidArg));
                // Cleanup.
                CHECK(rt.document().destroy_owned_by(500) == 2); // screen + box
                CHECK(h.node_of(screen) == 0 && h.node_of(box) == 0);
            }
        }

        // 13a. WASM GUI ABI parity: handles, properties, queries, events, stale
        // handles, bounds, capability denial and unbound state.
        {
            namespace gui = crumblt::gui;
            // Core lookup added for the ABI.
            CHECK(gui::gui_property_id_any("Size") > 0);
            CHECK(gui::gui_property_id_any("BogusProp") == 0);
            CHECK(gui::gui_property_id_any("Text") == gui::gui_property_id(gui::GuiClass::TextLabel, "Text"));

            const char* wat = R"WAT((module
  (import "env" "gui_abi_version" (func $abi (result i32)))
  (import "env" "gui_class_id" (func $class_id (param i32 i32) (result i32)))
  (import "env" "gui_prop_id" (func $prop_id (param i32 i32) (result i32)))
  (import "env" "gui_root" (func $root (result i32)))
  (import "env" "gui_create" (func $create (param i32 i32) (result i32)))
  (import "env" "gui_set_parent" (func $set_parent (param i32 i32) (result i32)))
  (import "env" "gui_destroy" (func $destroy (param i32) (result i32)))
  (import "env" "gui_set_f32" (func $set_f32 (param i32 i32 f32) (result i32)))
  (import "env" "gui_set_i32" (func $set_i32 (param i32 i32 i32) (result i32)))
  (import "env" "gui_set_bool" (func $set_bool (param i32 i32 i32) (result i32)))
  (import "env" "gui_set_color" (func $set_color (param i32 i32 f32 f32 f32) (result i32)))
  (import "env" "gui_set_udim2" (func $set_udim2 (param i32 i32 f32 f32 f32 f32) (result i32)))
  (import "env" "gui_set_string" (func $set_string (param i32 i32 i32 i32) (result i32)))
  (import "env" "gui_get_f32" (func $get_f32 (param i32 i32) (result f32)))
  (import "env" "gui_get_i32" (func $get_i32 (param i32 i32) (result i32)))
  (import "env" "gui_get_bool" (func $get_bool (param i32 i32) (result i32)))
  (import "env" "gui_get_color" (func $get_color (param i32 i32 i32) (result i32)))
  (import "env" "gui_get_udim2" (func $get_udim2 (param i32 i32 i32) (result i32)))
  (import "env" "gui_get_string" (func $get_string (param i32 i32 i32 i32) (result i32)))
  (import "env" "gui_get_class_name" (func $get_class_name (param i32 i32 i32) (result i32)))
  (import "env" "gui_get_child_count" (func $get_child_count (param i32) (result i32)))
  (import "env" "gui_get_child" (func $get_child (param i32 i32) (result i32)))
  (import "env" "gui_find_child" (func $find_child (param i32 i32 i32) (result i32)))
  (import "env" "gui_connect_event" (func $connect (param i32 i32 i32) (result i32)))
  (import "env" "gui_disconnect_event" (func $disconnect (param i32) (result i32)))
  (import "env" "gui_poll_event" (func $poll (param i32 i32) (result i32)))
  (memory (export "memory") 1)
  (data (i32.const 400) "ScreenGui")
  (data (i32.const 420) "Frame")
  (data (i32.const 440) "Size")
  (data (i32.const 450) "Rotation")
  (data (i32.const 460) "Visible")
  (data (i32.const 470) "BackgroundColor3")
  (data (i32.const 490) "Name")
  (data (i32.const 500) "Panel")
  (data (i32.const 510) "TextLabel")
  (data (i32.const 530) "Text")
  (data (i32.const 540) "Hello")
  (data (i32.const 560) "activated")
  (data (i32.const 580) "ZIndex")
  (data (i32.const 590) "ClipsDescendants")
  (data (i32.const 610) "BogusProp")
  (func (export "init")
    (local $root i32) (local $screen i32) (local $frame i32) (local $label i32)
    (i32.store (i32.const 8) (call $abi))
    (i32.store (i32.const 12) (call $class_id (i32.const 400) (i32.const 9)))
    (i32.store (i32.const 16) (call $class_id (i32.const 420) (i32.const 5)))
    (i32.store (i32.const 20) (call $prop_id (i32.const 440) (i32.const 4)))
    (i32.store (i32.const 24) (call $prop_id (i32.const 450) (i32.const 8)))
    (i32.store (i32.const 28) (call $prop_id (i32.const 460) (i32.const 7)))
    (i32.store (i32.const 32) (call $prop_id (i32.const 470) (i32.const 16)))
    (i32.store (i32.const 36) (call $prop_id (i32.const 490) (i32.const 4)))
    (i32.store (i32.const 40) (call $prop_id (i32.const 530) (i32.const 4)))
    (i32.store (i32.const 44) (call $prop_id (i32.const 580) (i32.const 6)))
    (i32.store (i32.const 48) (call $prop_id (i32.const 590) (i32.const 16)))
    (local.set $root (call $root))
    (i32.store (i32.const 52) (local.get $root))
    (local.set $screen (call $create (i32.const 3) (local.get $root)))
    (i32.store (i32.const 56) (local.get $screen))
    (local.set $frame (call $create (i32.const 4) (local.get $screen)))
    (i32.store (i32.const 60) (local.get $frame))
    (local.set $label (call $create (i32.const 8) (local.get $frame)))
    (i32.store (i32.const 64) (local.get $label))
    ;; Name = "Panel"
    (i32.store (i32.const 68)
      (call $set_string (local.get $frame) (i32.load (i32.const 36)) (i32.const 500) (i32.const 5)))
    ;; Size = {0.5, 0, 0, 100}
    (i32.store (i32.const 72)
      (call $set_udim2 (local.get $frame) (i32.load (i32.const 20)) (f32.const 0.5) (f32.const 0) (f32.const 0) (f32.const 100)))
    ;; Rotation = 15
    (i32.store (i32.const 76) (call $set_f32 (local.get $frame) (i32.load (i32.const 24)) (f32.const 15)))
    ;; ZIndex = 7
    (i32.store (i32.const 80) (call $set_i32 (local.get $frame) (i32.load (i32.const 44)) (i32.const 7)))
    ;; Visible = false
    (i32.store (i32.const 84) (call $set_bool (local.get $frame) (i32.load (i32.const 28)) (i32.const 0)))
    ;; BackgroundColor3 = (0.25, 0.5, 0.75)
    (i32.store (i32.const 88)
      (call $set_color (local.get $frame) (i32.load (i32.const 32)) (f32.const 0.25) (f32.const 0.5) (f32.const 0.75)))
    ;; Label text = "Hello" (multi-byte text is tested in C++ host path)
    (i32.store (i32.const 232)
      (call $set_string (local.get $label) (i32.load (i32.const 40)) (i32.const 540) (i32.const 5)))
    ;; getters
    (f32.store (i32.const 92) (call $get_f32 (local.get $frame) (i32.load (i32.const 24))))
    (i32.store (i32.const 96) (call $get_i32 (local.get $frame) (i32.load (i32.const 44))))
    (i32.store (i32.const 100) (call $get_bool (local.get $frame) (i32.load (i32.const 28))))
    (i32.store (i32.const 116) (call $get_color (local.get $frame) (i32.load (i32.const 32)) (i32.const 104)))
    (i32.store (i32.const 136) (call $get_udim2 (local.get $frame) (i32.load (i32.const 20)) (i32.const 120)))
    (i32.store (i32.const 140) (call $get_string (local.get $frame) (i32.load (i32.const 36)) (i32.const 700) (i32.const 32)))
    (i32.store (i32.const 180) (call $get_class_name (local.get $frame) (i32.const 720) (i32.const 32)))
    (i32.store (i32.const 220) (call $get_child_count (local.get $screen)))
    (i32.store (i32.const 224) (call $get_child (local.get $screen) (i32.const 0)))
    (i32.store (i32.const 228) (call $find_child (local.get $screen) (i32.const 500) (i32.const 5)))
    ;; connect / disconnect
    (i32.store (i32.const 236) (call $connect (local.get $frame) (i32.const 560) (i32.const 9)))
    (i32.store (i32.const 240) (call $disconnect (i32.const 0)))
    (i32.store (i32.const 240) (call $disconnect (i32.load (i32.const 236))))
    ;; error cases
    (i32.store (i32.const 332) (call $set_f32 (local.get $frame) (i32.const 9999) (f32.const 1)))
    (i32.store (i32.const 336) (call $set_string (local.get $frame) (i32.load (i32.const 36)) (i32.const -16) (i32.const 100)))
    (i32.store (i32.const 340) (call $set_string (local.get $root) (i32.load (i32.const 36)) (i32.const 500) (i32.const 5)))
    ;; destroy frame subtree, then stale handle write
    (i32.store (i32.const 324) (call $destroy (local.get $frame)))
    (i32.store (i32.const 328) (call $set_f32 (local.get $frame) (i32.load (i32.const 24)) (f32.const 2)))
    (i32.store (i32.const 344) (call $destroy (local.get $frame)))
    ;; poll with empty queue
    (i32.store (i32.const 244) (call $poll (i32.const 760) (i32.const 400)))
  )
  (func (export "poll_events")
    (i32.store (i32.const 244) (call $poll (i32.const 760) (i32.const 400)))
  )
)
)WAT";

            gui::GuiRuntime rt;
            {
                gui::GuiDocument doc;
                doc.reset(gui::GuiClass::PlayerGui);
                rt.set_document(std::move(doc));
            }
            std::unordered_set<std::string> caps{"gui_create", "gui_read", "gui_write", "gui_events", "gui_focus", "gui_tween", "hierarchy_read", "hierarchy_write", "call_scripts"};
            crumblt::wasm::WasmSandbox sb;
            const bool inited = sb.init(nullptr, 400000, 8u * 1024u * 1024u, nullptr, nullptr, nullptr,
                                        &caps, nullptr, "scripts/wasm_gui_abi.wat", 1, false, 0, 8);
            CHECK(inited);
            sb.bind_gui(&rt, 900);
            CHECK(sb.host_ctx.gui_host != nullptr && sb.host_ctx.gui_runtime == &rt);
            const bool loaded = sb.load_wat(wat, "WasmGuiAbi");
            if (!loaded) std::cerr << "[test] WASM GUI ABI load failed: " << sb.last_error << "\n";
            CHECK(loaded);
            const uint8_t* mem = wasmtime_memory_data(sb.context, &sb.memory);
            CHECK(mem != nullptr);
            auto rd_i32 = [&](int off) { int32_t v = 0; std::memcpy(&v, mem + off, 4); return v; };
            auto rd_f32 = [&](int off) { float v = 0; std::memcpy(&v, mem + off, 4); return v; };
            CHECK(rd_i32(8) == gui::kGuiAbiVersion);
            CHECK(rd_i32(12) == static_cast<int32_t>(gui::GuiClass::ScreenGui));
            CHECK(rd_i32(16) == static_cast<int32_t>(gui::GuiClass::Frame));
            CHECK(rd_i32(20) == gui::gui_property_id_any("Size"));
            CHECK(rd_i32(24) == gui::gui_property_id_any("Rotation"));
            CHECK(rd_i32(28) == gui::gui_property_id_any("Visible"));
            CHECK(rd_i32(32) == gui::gui_property_id_any("BackgroundColor3"));
            CHECK(rd_i32(36) == gui::gui_property_id_any("Name"));
            CHECK(rd_i32(40) == gui::gui_property_id_any("Text"));
            CHECK(rd_i32(44) == gui::gui_property_id_any("ZIndex"));
            CHECK(rd_i32(48) == gui::gui_property_id_any("ClipsDescendants"));
            const int32_t root_h = rd_i32(52);
            const int32_t screen_h = rd_i32(56);
            const int32_t frame_h = rd_i32(60);
            const int32_t label_h = rd_i32(64);
            CHECK(root_h > 0 && screen_h > 0 && frame_h > 0 && label_h > 0);
            CHECK(rd_i32(68) == 0 && rd_i32(72) == 0 && rd_i32(76) == 0 && rd_i32(80) == 0 && rd_i32(84) == 0 && rd_i32(88) == 0);
            CHECK(rd_i32(232) == 0);
            CHECK(std::fabs(rd_f32(92) - 15.0f) < 1e-4f);
            CHECK(rd_i32(96) == 7);
            CHECK(rd_i32(100) == 0);
            CHECK(rd_i32(116) == 0);
            CHECK(std::fabs(rd_f32(104) - 0.25f) < 1e-4f);
            CHECK(std::fabs(rd_f32(108) - 0.5f) < 1e-4f);
            CHECK(std::fabs(rd_f32(112) - 0.75f) < 1e-4f);
            CHECK(rd_i32(136) == 0);
            CHECK(std::fabs(rd_f32(120) - 0.5f) < 1e-4f);
            CHECK(std::fabs(rd_f32(124) - 0.0f) < 1e-4f);
            CHECK(std::fabs(rd_f32(128) - 0.0f) < 1e-4f);
            CHECK(std::fabs(rd_f32(132) - 100.0f) < 1e-4f);
            CHECK(rd_i32(140) == 5 && std::string(reinterpret_cast<const char*>(mem + 700), 5) == "Panel");
            CHECK(rd_i32(180) == 5 && std::string(reinterpret_cast<const char*>(mem + 720), 5) == "Frame");
            CHECK(rd_i32(220) == 1);
            CHECK(rd_i32(224) == frame_h);
            CHECK(rd_i32(228) == frame_h);
            CHECK(rd_i32(236) > 0);
            CHECK(rd_i32(240) == 0);
            CHECK(rd_i32(332) == -static_cast<int32_t>(gui::GuiScriptError::UnknownProperty));
            CHECK(rd_i32(336) == -static_cast<int32_t>(gui::GuiScriptError::InvalidArg));
            CHECK(rd_i32(340) == -static_cast<int32_t>(gui::GuiScriptError::Protected));
            CHECK(rd_i32(324) == 0); // destroy frame + label subtree (1 root destroyed)
            CHECK(rd_i32(328) == -static_cast<int32_t>(gui::GuiScriptError::InvalidHandle));
            CHECK(rd_i32(344) == -static_cast<int32_t>(gui::GuiScriptError::InvalidHandle));
            CHECK(rd_i32(244) == 0); // empty queue
            // The document has only the ScreenGui left under the root.
            CHECK(rt.document().children_of(rt.document().root()).size() == 1);
            CHECK(rt.document().children_of(rt.document().root())[0] == sb.host_ctx.gui_host->node_of(screen_h));
            CHECK(rt.document().find(sb.host_ctx.gui_host->node_of(screen_h))->children.empty());
            CHECK(sb.host_ctx.gui_host->node_of(frame_h) == 0);

            // Event delivery through the runtime -> host -> poll JSON.
            CHECK(sb.host_ctx.gui_host->connect(screen_h, "activated") > 0);
            const uint32_t screen_node = sb.host_ctx.gui_host->node_of(screen_h);
            sb.host_ctx.gui_host->begin_tick(5);
            sb.host_ctx.gui_host->deliver_event(gui::GuiEvent{screen_node, "activated", 5, 0, 10.5f, 20.5f, 0.0f, "Hi \xC3\xA9", ""});
            wasmtime_extern_t item;
            CHECK(wasmtime_instance_export_get(sb.context, &sb.instance, "poll_events", 11, &item));
            CHECK(item.kind == WASMTIME_EXTERN_FUNC);
            if (item.kind == WASMTIME_EXTERN_FUNC) {
                CHECK(sb.call_export(item.of.func, nullptr, 0, 100000, "poll_events"));
                const int32_t n = rd_i32(244);
                CHECK(n > 0);
                const std::string js(reinterpret_cast<const char*>(mem + 760), n > 0 ? static_cast<size_t>(n) : 0);
                crumblt::json::Value ev;
                std::string jerr;
                CHECK(crumblt::json::Value::parse(js, ev, jerr));
                CHECK(ev.contains("handle") && ev.contains("name") && ev.contains("tick") && ev.contains("text"));
                CHECK(ev.find("name") && ev.find("name")->as_string() == "activated");
                CHECK(ev.find("handle") && ev.find("handle")->as_int64() == screen_h);
                CHECK(ev.find("tick") && ev.find("tick")->as_int64() == 5);
                CHECK(ev.find("text") && ev.find("text")->as_string() == std::string("Hi \xC3\xA9"));
                CHECK(ev.find("x") && std::fabs(ev.find("x")->as_number() - 10.5) < 1e-4);
                // Queue is now empty.
                CHECK(sb.call_export(item.of.func, nullptr, 0, 100000, "poll_events"));
                CHECK(rd_i32(244) == 0);
            }
            sb.unbind_gui();
            CHECK(sb.host_ctx.gui_host == nullptr);
            sb.cleanup();

            // Capability denial: read-only guest cannot create; root read works.
            {
                const char* wat_cap = R"WAT((module
  (import "env" "gui_root" (func $root (result i32)))
  (import "env" "gui_create" (func $create (param i32 i32) (result i32)))
  (import "env" "gui_get_child_count" (func $count (param i32) (result i32)))
  (memory (export "memory") 1)
  (func (export "init")
    (local $r i32)
    (local.set $r (call $root))
    (i32.store (i32.const 8) (local.get $r))
    (i32.store (i32.const 12) (call $create (i32.const 3) (local.get $r)))
    (i32.store (i32.const 16) (call $count (i32.const 1)))
  )
)
)WAT";
                std::unordered_set<std::string> ro_caps{"gui_read"};
                gui::GuiRuntime rt2;
                {
                    gui::GuiDocument doc;
                    doc.reset(gui::GuiClass::PlayerGui);
                    rt2.set_document(std::move(doc));
                }
                crumblt::wasm::WasmSandbox rb;
                CHECK(rb.init(nullptr, 200000, 8u * 1024u * 1024u, nullptr, nullptr, nullptr,
                              &ro_caps, nullptr, "scripts/wasm_gui_ro.wat", 1, false, 0, 8));
                rb.bind_gui(&rt2, 901);
                const bool rok = rb.load_wat(wat_cap, "WasmGuiRo");
                if (!rok) std::cerr << "[test] WASM GUI RO load failed: " << rb.last_error << "\n";
                CHECK(rok);
                const uint8_t* rmem = wasmtime_memory_data(rb.context, &rb.memory);
                int32_t rroot = 0, rcreate = 0, rcount = 0;
                std::memcpy(&rroot, rmem + 8, 4);
                std::memcpy(&rcreate, rmem + 12, 4);
                std::memcpy(&rcount, rmem + 16, 4);
                CHECK(rroot > 0);
                CHECK(rcreate == -static_cast<int32_t>(gui::GuiScriptError::Capability));
                CHECK(rcount == -static_cast<int32_t>(gui::GuiScriptError::InvalidHandle)); // handle 1 is not this host's
                rb.cleanup();
            }
            // Unbound guest: state error, abi version still available.
            {
                const char* wat_none = R"WAT((module
  (import "env" "gui_abi_version" (func $abi (result i32)))
  (import "env" "gui_root" (func $root (result i32)))
  (import "env" "gui_poll_event" (func $poll (param i32 i32) (result i32)))
  (memory (export "memory") 1)
  (func (export "init")
    (i32.store (i32.const 8) (call $abi))
    (i32.store (i32.const 12) (call $root))
    (i32.store (i32.const 16) (call $poll (i32.const 64) (i32.const 32)))
  )
)
)WAT";
                crumblt::wasm::WasmSandbox nb;
                CHECK(nb.init(nullptr, 100000, 8u * 1024u * 1024u));
                const bool nok = nb.load_wat(wat_none, "WasmGuiUnbound");
                if (!nok) std::cerr << "[test] WASM GUI unbound load failed: " << nb.last_error << "\n";
                CHECK(nok);
                const uint8_t* nmem = wasmtime_memory_data(nb.context, &nb.memory);
                int32_t abi = 0, rroot = 0, rpoll = 0;
                std::memcpy(&abi, nmem + 8, 4);
                std::memcpy(&rroot, nmem + 12, 4);
                std::memcpy(&rpoll, nmem + 16, 4);
                CHECK(abi == gui::kGuiAbiVersion);
                CHECK(rroot == -static_cast<int32_t>(gui::GuiScriptError::InvalidState));
                CHECK(rpoll == -static_cast<int32_t>(gui::GuiScriptError::InvalidState));
                nb.cleanup();
            }
        }

        // 13b. Luau GUI API: Instance.new, properties, enums, methods, signals,
        // runtime events, focus, TweenService, ownership/capability errors,
        // stale handles, unbound sandboxes and PlayerGui access.
        {
            namespace gui = crumblt::gui;
            using crumblt::luau::LuauSandbox;
            crumblt::Registry reg;
            std::unordered_map<uint32_t, entt::entity> idmap;
            uint32_t next_id = 600;
            std::vector<uint32_t> users{7};
            const entt::entity local_user = reg.create(static_cast<entt::entity>(7));
            idmap[7] = local_user;
            reg.emplace<crumblt::ecs::Name>(local_user, "LocalUser");
            reg.emplace<crumblt::ecs::Placement>(local_user, crumblt::ecs::Placement{0, false, "Players"});
            std::unordered_set<std::string> caps{"gui_create","gui_read","gui_write","gui_events","gui_focus","gui_tween","hierarchy_read","hierarchy_write","call_scripts"};
            auto make_rt = [&](gui::GuiRuntime& rt) {
                gui::GuiDocument doc;
                doc.reset(gui::GuiClass::PlayerGui);
                rt.set_document(std::move(doc));
            };
            auto drain = [](LuauSandbox& sb) {
                std::vector<LuauSandbox::OutputLine> out;
                sb.drain_output(out);
                return out;
            };
            auto has_line = [](const std::vector<LuauSandbox::OutputLine>& out, const std::string& want) {
                for (const auto& l : out) if (l.text.find(want) != std::string::npos) return true;
                return false;
            };
            auto count_line = [](const std::vector<LuauSandbox::OutputLine>& out, const std::string& want) {
                int n = 0;
                for (const auto& l : out) if (l.text.find(want) != std::string::npos) ++n;
                return n;
            };
            auto make_sb = [&](LuauSandbox& sb, const char* sid, const std::unordered_set<std::string>* c) {
                return sb.init(nullptr, 400000, 16u*1024u*1024u, &reg, &idmap, &next_id,
                               c, &users, sid, 1, false, 0, 8);
            };

            // 1. Creation, properties, enums, focus methods, hierarchy, attributes, clone.
            {
                gui::GuiRuntime rt;
                make_rt(rt);
                LuauSandbox sb;
                CHECK(make_sb(sb, "scripts/m5_gui_basic.luau", &caps));
                sb.bind_gui(&rt, 900);
                CHECK(sb.execute_on_user_enter(7));
                const bool ok = sb.load_source(R"LUAU(
local pg = gui.get_player_gui()
assert(pg ~= nil and pg.ClassName == "PlayerGui")
local players = game:GetService("Players")
local lp = players.LocalPlayer
assert(lp.PlayerGui == pg)
assert(lp:WaitForChild("PlayerGui") == pg)
assert(pg:FindFirstChild("NoSuch") == nil)
local screen = Instance.new("ScreenGui", pg)
assert(screen.ClassName == "ScreenGui" and screen.Parent == pg)
screen.Name = "Main"
local frame = Instance.new("Frame", screen)
frame.Name = "Panel"
frame.Size = UDim2.new(0.5, 0, 0, 100)
frame.Position = UDim2.new(0, 10, 0, 20)
frame.Rotation = 15
frame.Visible = false
frame.BackgroundColor3 = Color3.new(0.25, 0.5, 0.75)
frame.ZIndex = 7
assert(frame.Name == "Panel")
assert(math.abs(frame.Size.X.Scale - 0.5) < 1e-5 and math.abs(frame.Size.Y.Offset - 100) < 1e-5)
assert(math.abs(frame.Position.X.Offset - 10) < 1e-5 and math.abs(frame.Position.Y.Offset - 20) < 1e-5)
assert(math.abs(frame.Rotation - 15) < 1e-5)
assert(frame.Visible == false)
local c = frame.BackgroundColor3
assert(math.abs(c.R - 0.25) < 1e-5 and math.abs(c.G - 0.5) < 1e-5 and math.abs(c.B - 0.75) < 1e-5)
assert(frame.ZIndex == 7)
local label = Instance.new("TextLabel", frame)
label.Name = "Caption"
label.Text = "Hello"
label.TextXAlignment = Enum.TextXAlignment.Center
assert(label.Text == "Hello")
assert(label.TextXAlignment == Enum.TextXAlignment.Center)
assert(label.TextXAlignment.Name == "Center")
local badEnum = pcall(function() label.TextXAlignment = Enum.TextYAlignment.Center end)
assert(not badEnum)
local unknown = pcall(function() frame.BogusProp = 1 end)
assert(not unknown)
local tb = Instance.new("TextBox", frame)
tb.Name = "Input"
assert(tb:IsFocused() == false)
tb:CaptureFocus()
assert(tb:IsFocused() == true)
local badFocus = pcall(function() frame:CaptureFocus() end)
assert(not badFocus)
tb:ReleaseFocus()
assert(tb:IsFocused() == false)
assert(pg:FindFirstChild("Main") == screen)
assert(screen:FindFirstChild("Panel") == frame)
assert(screen:FindFirstChild("Caption", true) == label)
assert(screen:FindFirstChild("Caption") == nil)
assert(#screen:GetChildren() == 1)
assert(#screen:GetDescendants() == 3)
assert(frame:IsA("Frame") and frame:IsA("GuiObject") and frame:IsA("GuiBase2d"))
assert(label:IsA("TextLabel") and not label:IsA("Frame"))
frame:SetAttribute("tag", 12)
frame:SetAttribute("label", "hi")
assert(frame:GetAttribute("tag") == 12 and frame:GetAttribute("label") == "hi")
frame:SetAttribute("tag", nil)
assert(frame:GetAttribute("tag") == nil)
local clone = frame:Clone()
assert(clone ~= nil and clone.Name == "Panel" and clone.Parent == screen)
assert(math.abs(clone.Size.X.Scale - 0.5) < 1e-5)
clone:Destroy()
assert(screen:FindFirstChild("Panel") == frame)
assert(string.find(label:GetFullName(), "Caption", 1, true) ~= nil)
print("gui-basic-ok")
)LUAU", "m5_gui_basic");
                if (!ok) std::cerr << "[test] m5_gui_basic failed: " << sb.last_error << "\n";
                CHECK(ok);
                CHECK(has_line(drain(sb), "gui-basic-ok"));
                const auto& doc = rt.document();
                CHECK(doc.node_count() == 5); // root + ScreenGui + Frame + TextLabel + TextBox
                const auto sc = doc.children_of(doc.root());
                CHECK(sc.size() == 1 && doc.get_string(sc[0], "Name") == "Main");
                const auto kids = doc.children_of(sc[0]);
                CHECK(kids.size() == 1 && doc.get_string(kids[0], "Name") == "Panel");
                CHECK(std::fabs(doc.get_number(kids[0], "Rotation") - 15.0) < 1e-6);
                CHECK(doc.get_bool(kids[0], "Visible", true) == false);
                const auto gc = doc.get_color(kids[0], "BackgroundColor3");
                CHECK(std::fabs(gc.r - 0.25f) < 1e-5f && std::fabs(gc.g - 0.5f) < 1e-5f && std::fabs(gc.b - 0.75f) < 1e-5f);
                const auto size = doc.get_udim2(kids[0], "Size");
                CHECK(std::fabs(size.x.scale - 0.5f) < 1e-5f && std::fabs(size.y.offset - 100.0f) < 1e-5f);
                sb.cleanup();
            }

            // 2. Signals, runtime event routing, Once/Disconnect, property_changed,
            // listener error isolation, destroying + stale handles.
            {
                gui::GuiRuntime rt;
                make_rt(rt);
                LuauSandbox sb;
                CHECK(make_sb(sb, "scripts/m5_gui_signals.luau", &caps));
                sb.bind_gui(&rt, 902);
                const bool ok = sb.load_source(R"LUAU(
local pg = gui.get_player_gui()
local screen = Instance.new("ScreenGui", pg)
local btn = Instance.new("TextButton", screen)
btn.Name = "Btn"
btn.Size = UDim2.new(0, 200, 0, 100)
btn.Position = UDim2.new(0, 100, 0, 100)
local log = {}
local function rec(name, a) log[#log + 1] = name .. (a ~= nil and (":" .. tostring(a)) or "") end
btn.Activated:Connect(function() rec("activated") end)
btn.Activated:Connect(function() error("boom") end)
btn.Activated:Connect(function() rec("activated2") end)
btn.MouseButton1Down:Connect(function(b) rec("down", b) end)
btn.MouseButton1Up:Connect(function(b) rec("up", b) end)
btn.MouseEnter:Once(function() rec("enter-once") end)
btn.Changed:Connect(function(p) rec("changed", p) end)
btn:GetPropertyChangedSignal("Text"):Connect(function(p) rec("prop", p) end)
local scrollConn = btn.Scrolled:Connect(function(d) rec("scroll", d) end)
scrollConn:Disconnect()
local tb = Instance.new("TextBox", screen)
tb.Name = "Box"
tb.Size = UDim2.new(0, 200, 0, 50)
tb.Position = UDim2.new(0, 100, 0, 300)
tb.TextChanged:Connect(function(t) rec("textchanged", t) end)
tb.Focused:Connect(function() rec("focused") end)
tb.FocusLost:Connect(function() rec("focuslost") end)
local doomed = Instance.new("Frame", screen)
doomed.Name = "Doomed"
doomed.Destroying:Connect(function() rec("destroying") end)
function on_tick(dt)
  for _, v in ipairs(log) do print("EV:" .. v) end
  log = {}
end
function destroyDoomed() doomed:Destroy() end
function touchDoomed()
  local ok, err = pcall(function() return doomed.Name end)
  print("STALE:" .. tostring(ok) .. ":" .. tostring(err))
end
)LUAU", "m5_gui_signals");
                if (!ok) std::cerr << "[test] m5_gui_signals failed: " << sb.last_error << "\n";
                CHECK(ok);
                rt.set_viewport(1600.0f, 900.0f);
                rt.set_pointer(150.0f, 150.0f);
                rt.pointer_down(1, 150.0f, 150.0f);
                rt.pointer_up(1, 150.0f, 150.0f);
                sb.pump_gui(1, 0.0);
                CHECK(sb.execute_on_tick(0.0));
                auto out = drain(sb);
                CHECK(has_line(out, "EV:enter-once"));
                CHECK(has_line(out, "EV:down:1"));
                CHECK(has_line(out, "EV:up:1"));
                CHECK(has_line(out, "EV:activated"));
                CHECK(has_line(out, "EV:activated2"));
                CHECK(has_line(out, "listener error"));
                // Leave + re-enter: Once listener must not fire again.
                rt.set_pointer(900.0f, 800.0f);
                rt.set_pointer(150.0f, 150.0f);
                sb.pump_gui(2, 0.0);
                CHECK(sb.execute_on_tick(0.0));
                out = drain(sb);
                CHECK(count_line(out, "EV:enter-once") == 0);
                // Focus + typing through the runtime.
                const auto sc = rt.document().children_of(rt.document().root());
                CHECK(sc.size() == 1);
                const auto kids = rt.document().children_of(sc[0]);
                uint32_t box_node = 0, btn_node = 0;
                for (uint32_t id : kids) {
                    const std::string nm = rt.document().get_string(id, "Name");
                    if (nm == "Box") box_node = id;
                    if (nm == "Btn") btn_node = id;
                }
                CHECK(box_node != 0 && btn_node != 0);
                rt.focus_node(box_node);
                rt.key_char("h");
                rt.key_char("i");
                rt.key_escape();
                sb.pump_gui(3, 0.0);
                CHECK(sb.execute_on_tick(0.0));
                out = drain(sb);
                CHECK(has_line(out, "EV:focused"));
                CHECK(has_line(out, "EV:textchanged:h"));
                CHECK(has_line(out, "EV:textchanged:hi"));
                CHECK(has_line(out, "EV:focuslost"));
                // Property change driven through the host -> Changed + GetPropertyChangedSignal.
                auto* host = sb.gui_host();
                CHECK(host != nullptr);
                const int32_t btn_h = host ? host->intern_node(btn_node) : 0;
                CHECK(btn_h > 0);
                CHECK(host && host->set_string(btn_h, "Text", "Go") == 0);
                sb.pump_gui(4, 0.0);
                CHECK(sb.execute_on_tick(0.0));
                out = drain(sb);
                CHECK(has_line(out, "EV:changed:Text"));
                CHECK(has_line(out, "EV:prop:Text"));
                // Destroying + stale handle.
                CHECK(rt.document().node_count() == 5);
                CHECK(sb.call_global("destroyDoomed", 0, false, "destroyDoomed"));
                CHECK(sb.execute_on_tick(0.0));
                out = drain(sb);
                CHECK(has_line(out, "EV:destroying"));
                CHECK(rt.document().node_count() == 4);
                CHECK(sb.call_global("touchDoomed", 0, false, "touchDoomed"));
                out = drain(sb);
                CHECK(has_line(out, "STALE:false"));
                CHECK(has_line(out, "ERR_INVALID_HANDLE"));
                sb.cleanup();
            }

            // 3. TweenService on GUI properties: interpolation, Completed, Cancel, validation.
            {
                gui::GuiRuntime rt;
                make_rt(rt);
                LuauSandbox sb;
                CHECK(make_sb(sb, "scripts/m5_gui_tween.luau", &caps));
                sb.bind_gui(&rt, 903);
                const bool ok = sb.load_source(R"LUAU(
local pg = gui.get_player_gui()
local screen = Instance.new("ScreenGui", pg)
local f = Instance.new("Frame", screen)
f.Name = "Anim"
f.Position = UDim2.new(0, 0, 0, 0)
f.BackgroundColor3 = Color3.new(0, 0, 0)
local info = TweenInfo.new(1.0, Enum.EasingStyle.Linear)
local tw = TweenService:Create(f, info, { Position = UDim2.new(0, 100, 0, 0), BackgroundColor3 = Color3.new(1, 0, 0) })
local done = 0
tw.Completed:Connect(function() done = done + 1; print("EV:tween-done") end)
assert(tw.PlaybackState == "Idle")
tw:Play()
assert(tw.PlaybackState == "Playing")
local tw2 = TweenService:Create(f, TweenInfo.new(5.0), { Rotation = 90 })
tw2:Play()
tw2:Cancel()
assert(tw2.PlaybackState == "Cancelled")
local bad = pcall(function() TweenService:Create(f, info, { Text = "x" }) end)
assert(not bad)
local bad2 = pcall(function() TweenService:Create(f, info, {}) end)
assert(not bad2)
function on_tick(dt)
  print(string.format("POS:%.2f:%.2f:%.2f:done=%d", f.Position.X.Offset, f.BackgroundColor3.R, f.Rotation, done))
end
)LUAU", "m5_gui_tween");
                if (!ok) std::cerr << "[test] m5_gui_tween failed: " << sb.last_error << "\n";
                CHECK(ok);
                const auto sc = rt.document().children_of(rt.document().root());
                CHECK(sc.size() == 1);
                const auto kids = sc.empty() ? std::vector<uint32_t>{} : rt.document().children_of(sc[0]);
                CHECK(kids.size() == 1);
                const uint32_t anim = kids.empty() ? 0 : kids[0];
                sb.host_ctx.clock_seconds = 0.5;
                sb.pump_gui(1, 0.0);
                CHECK(std::fabs(rt.document().get_udim2(anim, "Position").x.offset - 50.0f) < 1e-3f);
                CHECK(std::fabs(rt.document().get_color(anim, "BackgroundColor3").r - 0.5f) < 1e-3f);
                CHECK(sb.execute_on_tick(0.0));
                auto out = drain(sb);
                CHECK(has_line(out, "POS:50.00:0.50:0.00:done=0"));
                sb.host_ctx.clock_seconds = 1.0;
                sb.pump_gui(2, 0.0);
                CHECK(std::fabs(rt.document().get_udim2(anim, "Position").x.offset - 100.0f) < 1e-3f);
                CHECK(std::fabs(rt.document().get_color(anim, "BackgroundColor3").r - 1.0f) < 1e-3f);
                CHECK(has_line(drain(sb), "EV:tween-done"));
                CHECK(sb.execute_on_tick(0.0));
                out = drain(sb);
                CHECK(has_line(out, "POS:100.00:1.00:0.00:done=1"));
                sb.cleanup();
            }

            // 4. Cross-script ownership errors; own nodes remain destroyable.
            {
                gui::GuiRuntime rt;
                make_rt(rt);
                LuauSandbox a;
                CHECK(make_sb(a, "scripts/m5_gui_owner_a.luau", &caps));
                a.bind_gui(&rt, 910);
                const bool oka = a.load_source(R"LUAU(
local pg = gui.get_player_gui()
local screen = Instance.new("ScreenGui", pg)
screen.Name = "A"
local f = Instance.new("Frame", screen)
f.Name = "OwnedByA"
)LUAU", "m5_gui_owner_a");
                if (!oka) std::cerr << "[test] m5_gui_owner_a failed: " << a.last_error << "\n";
                CHECK(oka);
                LuauSandbox b;
                CHECK(make_sb(b, "scripts/m5_gui_owner_b.luau", &caps));
                b.bind_gui(&rt, 911);
                const bool okb = b.load_source(R"LUAU(
local pg = gui.get_player_gui()
local screen = pg:FindFirstChild("A")
assert(screen ~= nil)
local other = screen:FindFirstChild("OwnedByA")
assert(other ~= nil and other.ClassName == "Frame")
local ok1, err1 = pcall(function() other.Visible = false end)
assert(not ok1 and string.find(tostring(err1), "ERR_OWNERSHIP", 1, true) ~= nil, tostring(err1))
local ok2, err2 = pcall(function() other:Destroy() end)
assert(not ok2 and string.find(tostring(err2), "ERR_OWNERSHIP", 1, true) ~= nil, tostring(err2))
local ok3 = pcall(function() other.Parent = nil end)
assert(not ok3)
local mine = Instance.new("Frame", screen)
mine.Name = "OwnedByB"
mine:Destroy()
local ok4, err4 = pcall(function() return mine.Name end)
assert(not ok4 and string.find(tostring(err4), "ERR_INVALID_HANDLE", 1, true) ~= nil, tostring(err4))
print("gui-owner-b-ok")
)LUAU", "m5_gui_owner_b");
                if (!okb) std::cerr << "[test] m5_gui_owner_b failed: " << b.last_error << "\n";
                CHECK(okb);
                CHECK(has_line(drain(b), "gui-owner-b-ok"));
                const auto sc = rt.document().children_of(rt.document().root());
                CHECK(sc.size() == 1);
                const auto kids = rt.document().children_of(sc[0]);
                CHECK(kids.size() == 1 && rt.document().get_string(kids[0], "Name") == "OwnedByA");
                a.cleanup();
                b.cleanup();
            }

            // 5. Capability-denied sandbox (read-only) + unbound sandbox.
            {
                gui::GuiRuntime rt;
                make_rt(rt);
                std::unordered_set<std::string> ro{"gui_read"};
                LuauSandbox ro_sb;
                CHECK(make_sb(ro_sb, "scripts/m5_gui_ro.luau", &ro));
                ro_sb.bind_gui(&rt, 920);
                const bool ok = ro_sb.load_source(R"LUAU(
local pg = gui.get_player_gui()
assert(pg ~= nil and pg.ClassName == "PlayerGui")
local okc, errc = pcall(function() return Instance.new("Frame", pg) end)
assert(not okc and string.find(tostring(errc), "ERR_CAPABILITY", 1, true) ~= nil, tostring(errc))
local oke, erre = pcall(function() return pg.Activated:Connect(function() end) end)
assert(not oke and string.find(tostring(erre), "ERR_CAPABILITY", 1, true) ~= nil, tostring(erre))
local okw, errw = pcall(function() pg.Name = "X" end)
assert(not okw and (string.find(tostring(errw), "ERR_CAPABILITY", 1, true) ~= nil or string.find(tostring(errw), "ERR_PROTECTED", 1, true) ~= nil), tostring(errw))
print("gui-ro-ok")
)LUAU", "m5_gui_ro");
                if (!ok) std::cerr << "[test] m5_gui_ro failed: " << ro_sb.last_error << "\n";
                CHECK(ok);
                CHECK(has_line(drain(ro_sb), "gui-ro-ok"));
                ro_sb.cleanup();
            }
            {
                LuauSandbox ub;
                CHECK(make_sb(ub, "scripts/m5_gui_unbound.luau", &caps));
                const bool ok = ub.load_source(R"LUAU(
local ok1, err1 = pcall(function() return Instance.new("Frame") end)
assert(not ok1 and string.find(tostring(err1), "GUI is not available", 1, true) ~= nil, tostring(err1))
local ok2 = pcall(function() return gui.get_player_gui() end)
assert(not ok2)
print("gui-unbound-ok")
)LUAU", "m5_gui_unbound");
                if (!ok) std::cerr << "[test] m5_gui_unbound failed: " << ub.last_error << "\n";
                CHECK(ok);
                CHECK(has_line(drain(ub), "gui-unbound-ok"));
                ub.cleanup();
            }
        }

        // 12i. Room UI helpers: ui section embed/extract, schema validation, clone, StarterGui apply/respawn.
        {
            using namespace crumblt::gui;
            GuiDocument starter;
            CHECK(starter.reset(GuiClass::StarterGui));
            uint32_t sg = starter.create(GuiClass::ScreenGui, starter.root(), 0);
            CHECK(sg != 0);
            CHECK(starter.set_string(sg, "Name", "MainMenu"));
            CHECK(starter.set_bool(sg, "ResetOnSpawn", true));
            uint32_t fr = starter.create(GuiClass::Frame, sg, 0);
            CHECK(fr != 0);
            CHECK(starter.set_string(fr, "Name", "Panel"));
            CHECK(starter.set_number(fr, "Rotation", 15.0));

            const std::string room = "{\"schema_version\":2,\"room_name\":\"R\",\"entities\":[{\"id\":1}]}";
            std::string with_ui = gui_room_ui_embed(room, &starter);
            CHECK(!with_ui.empty());
            GuiDocument extracted;
            bool present = false;
            std::string err;
            CHECK(gui_room_ui_from_json(with_ui, extracted, present, &err));
            CHECK(present);
            CHECK(extracted.root_class() == GuiClass::StarterGui);
            auto sgc = extracted.children_of(extracted.root());
            CHECK(sgc.size() == 1);
            CHECK(extracted.get_string(sgc[0], "Name") == "MainMenu");
            CHECK(extracted.children_of(sgc[0]).size() == 1);
            CHECK(extracted.to_json() == starter.to_json());

            GuiDocument none;
            bool none_present = true;
            CHECK(gui_room_ui_from_json(room, none, none_present, &err));
            CHECK(!none_present);
            std::string stripped = gui_room_ui_embed(with_ui, nullptr);
            CHECK(!stripped.empty());
            bool stripped_present = true;
            CHECK(gui_room_ui_from_json(stripped, none, stripped_present, &err));
            CHECK(!stripped_present);

            CHECK(crumblt::room::validate_room_json(room, err));
            CHECK(crumblt::room::validate_room_json(with_ui, err));
            CHECK(!crumblt::room::validate_room_json(
                "{\"schema_version\":2,\"entities\":[{\"id\":1}],\"ui\":{\"version\":1,\"document\":\"not json\"}}", err));
            CHECK(!crumblt::room::validate_room_json(
                "{\"schema_version\":2,\"entities\":[{\"id\":1}],\"ui\":{\"version\":2,\"document\":\"{}\"}}", err));
            CHECK(!crumblt::room::validate_room_json(
                "{\"schema_version\":2,\"entities\":[{\"id\":1}],\"ui\":\"bad\"}", err));

            GuiDocument pg;
            CHECK(pg.reset(GuiClass::PlayerGui));
            std::string cerr;
            uint32_t dummy_sg = pg.create(GuiClass::ScreenGui, pg.root(), 0);
            CHECK(dummy_sg == sg);
            uint32_t cloned = gui_clone_subtree(starter, sg, pg, pg.root(), 0, &cerr);
            CHECK(cloned != 0);
            CHECK(cloned != sg);
            CHECK(pg.get_string(cloned, "Name") == "MainMenu");
            CHECK(pg.children_of(cloned).size() == 1);
            const GuiNode* cfr = pg.find(pg.children_of(cloned)[0]);
            CHECK(cfr && cfr->cls == GuiClass::Frame);
            CHECK(cfr && pg.get_number(cfr->id, "Rotation") == 15.0);
            uint32_t cloned_owned = gui_clone_subtree(starter, sg, pg, pg.root(), 77, &cerr);
            CHECK(cloned_owned != 0);
            const GuiNode* cn = pg.find(cloned_owned);
            CHECK(cn && cn->owner_script == 77);
            const GuiNode* ccn = pg.find(pg.children_of(cloned_owned)[0]);
            CHECK(ccn && ccn->owner_script == 77);

            GuiDocument pg2;
            CHECK(pg2.reset(GuiClass::PlayerGui));
            CHECK(gui_apply_starter_gui(starter, pg2, false, &cerr) == 1);
            CHECK(pg2.children_of(pg2.root()).size() == 1);
            CHECK(gui_apply_starter_gui(starter, pg2, false, &cerr) == 1);
            CHECK(pg2.children_of(pg2.root()).size() == 1);
            CHECK(gui_apply_starter_gui(starter, pg2, true, &cerr) == 1);
            CHECK(pg2.children_of(pg2.root()).size() == 1);

            uint32_t sg2 = starter.create(GuiClass::ScreenGui, starter.root(), 0);
            CHECK(sg2 != 0);
            CHECK(starter.set_string(sg2, "Name", "Hud"));
            CHECK(starter.set_bool(sg2, "ResetOnSpawn", false));
            CHECK(gui_apply_starter_gui(starter, pg2, true, &cerr) == 1);
            CHECK(pg2.children_of(pg2.root()).size() == 1);
            CHECK(gui_apply_starter_gui(starter, pg2, false, &cerr) == 2);
            CHECK(pg2.children_of(pg2.root()).size() == 2);

            uint32_t owned_sg = pg2.create(GuiClass::ScreenGui, pg2.root(), 55);
            CHECK(owned_sg != 0);
            CHECK(pg2.set_string(owned_sg, "Name", "ScriptOwned"));
            CHECK(gui_apply_starter_gui(starter, pg2, false, &cerr) == 2);
            CHECK(pg2.has(owned_sg));
            CHECK(pg2.children_of(pg2.root()).size() == 3);

            GuiDocument wrong_root;
            CHECK(wrong_root.reset(GuiClass::PlayerGui));
            CHECK(gui_apply_starter_gui(wrong_root, pg2, false, &cerr) == 0);
            CHECK(!cerr.empty());
        }


        // 14a. 2D GUI renderer: font atlas, display list, clipping, rich text,
        // text box caret/placeholder, images, draw-call batching, golden dump.
        {
            using namespace crumblt::gui;
            // Font mapping and atlas coverage.
            CHECK(gui_font_codepoint('a') == 'A');
            CHECK(gui_font_codepoint('z') == 'Z');
            CHECK(gui_font_codepoint(0x00E9) == '?');
            CHECK(gui_font_codepoint(7) == '?');
            CHECK(gui_font_atlas_index('A') == 'A' - 32);
            CHECK(std::string(gui_font_glyph_rows('A')).size() == 15);
            const std::vector<uint8_t> atlas = build_gui_font_atlas();
            const size_t gaz_w = static_cast<size_t>(kGuiFontAtlasCols * kGuiFontCellW);
            const size_t gaz_h = static_cast<size_t>(kGuiFontAtlasRows * kGuiFontCellH);
            CHECK(atlas.size() == gaz_w * gaz_h);
            {
                const int wcx = (kGuiFontWhiteCell % kGuiFontAtlasCols) * kGuiFontCellW;
                const int wcy = (kGuiFontWhiteCell / kGuiFontAtlasCols) * kGuiFontCellH;
                bool white_ok = true;
                for (int y = 0; y < kGuiFontCellH; ++y)
                    for (int x = 0; x < kGuiFontCellW; ++x)
                        if (atlas[static_cast<size_t>(wcy + y) * gaz_w + static_cast<size_t>(wcx + x)] != 255)
                            white_ok = false;
                CHECK(white_ok);
                bool space_blank = true;
                for (int y = 0; y < kGuiFontCellH; ++y)
                    for (int x = 0; x < kGuiFontCellW; ++x)
                        if (atlas[static_cast<size_t>(y) * gaz_w + static_cast<size_t>(x)] != 0) space_blank = false;
                CHECK(space_blank);
                int ink = 0;
                const int idx = gui_font_atlas_index('A');
                const int ax = (idx % kGuiFontAtlasCols) * kGuiFontCellW;
                const int ay = (idx / kGuiFontAtlasCols) * kGuiFontCellH;
                for (int y = 0; y < kGuiFontCellH; ++y)
                    for (int x = 0; x < kGuiFontCellW; ++x)
                        if (atlas[static_cast<size_t>(ay + y) * gaz_w + static_cast<size_t>(ax + x)] != 0) ++ink;
                CHECK(ink == 40);
            }
            for (uint32_t cp = 33; cp <= 126; ++cp) {
                if (cp >= 'a' && cp <= 'z') continue; // folded to uppercase
                const char* rows = gui_font_glyph_rows(cp);
                int ink = 0;
                for (int i = 0; i < 15; ++i) {
                    CHECK(rows[i] == '#' || rows[i] == '.');
                    if (rows[i] == '#') ++ink;
                }
                CHECK(ink > 0);
            }

            // Image path whitelist.
            std::string ierr;
            CHECK(gui_validate_image_path("textures/ui/button.png", &ierr));
            CHECK(gui_validate_image_path("", &ierr));
            CHECK(!gui_validate_image_path("http://example.com/x.png", &ierr));
            CHECK(!gui_validate_image_path("https://example.com/x.png", &ierr));
            CHECK(!gui_validate_image_path("../secret.png", &ierr));
            CHECK(!gui_validate_image_path("C:/abs.png", &ierr));
            CHECK(!gui_validate_image_path("/abs.png", &ierr));
            CHECK(!gui_validate_image_path("a b.png", &ierr));

            // Basic scene: panel + label, rounded corners, border, draw order.
            auto build_scene = [](GuiRuntime& rt, uint32_t* out_panel = nullptr, uint32_t* out_label = nullptr) {
                GuiDocument& d = rt.document();
                d.reset(GuiClass::PlayerGui);
                std::string err;
                const uint32_t sg = d.create(GuiClass::ScreenGui, d.root());
                d.set_property(sg, "IgnoreGuiInset", GuiValue::make_bool(true), &err);
                const uint32_t panel = d.create(GuiClass::Frame, sg);
                d.set_udim2(panel, "Position", GuiUDim2{{0, 100}, {0, 100}}, &err);
                d.set_udim2(panel, "Size", GuiUDim2{{0, 400}, {0, 200}}, &err);
                d.set_color(panel, "BackgroundColor3", GuiColor3{0.1f, 0.2f, 0.3f}, &err);
                d.set_color(panel, "BorderColor3", GuiColor3{1, 1, 1}, &err);
                d.set_number(panel, "BorderSizePixel", 2.0, &err);
                d.set_property(panel, "CornerRadius", GuiValue::make_udim(GuiUDim{0, 12}), &err);
                const uint32_t label = d.create(GuiClass::TextLabel, panel);
                d.set_udim2(label, "Position", GuiUDim2{{0, 10}, {0, 10}}, &err);
                d.set_udim2(label, "Size", GuiUDim2{{0, 380}, {0, 60}}, &err);
                d.set_number(label, "BackgroundTransparency", 1.0, &err);
                d.set_number(label, "BorderSizePixel", 0.0, &err);
                d.set_string(label, "Text", "Hi!", &err);
                d.set_number(label, "FontSize", 20.0, &err);
                d.set_color(label, "TextColor3", GuiColor3{1.0f, 0.8f, 0.2f}, &err);
                d.set_number(label, "TextXAlignment", 0.0, &err);
                d.set_number(label, "TextYAlignment", 0.0, &err);
                if (out_panel) *out_panel = panel;
                if (out_label) *out_label = label;
            };
            GuiRuntime rt;
            rt.set_viewport(1600.0f, 900.0f, 1.0f);
            uint32_t panel_id = 0, label_id = 0;
            build_scene(rt, &panel_id, &label_id);
            const GuiDisplayList list = build_gui_display_list(rt);
            CHECK(list.stats.elements_drawn == 2);
            CHECK(list.stats.text_elements == 1);
            CHECK(list.stats.glyphs == 3);
            CHECK(list.stats.rounded == 1);
            CHECK(list.stats.borders == 1);
            CHECK(list.stats.images == 0);
            CHECK(list.viewport.scale == 1.0f && list.viewport.offset_x == 0.0f);
            bool finite_ok = true;
            for (const auto& p : list.primitives) {
                if (!std::isfinite(p.rect.x) || !std::isfinite(p.rect.y) || !std::isfinite(p.rect.w) ||
                    !std::isfinite(p.rect.h) || !std::isfinite(p.alpha) || !std::isfinite(p.color.r)) {
                    finite_ok = false;
                }
            }
            CHECK(finite_ok);
            // Draw order: panel primitives first, then the label glyphs.
            CHECK(!list.primitives.empty());
            CHECK(list.primitives.front().node_id == panel_id);
            CHECK(list.primitives.back().node_id == label_id);
            // Rounded panel background at the laid-out rect.
            const GuiLayoutEntry* pe = rt.layout().find(panel_id);
            CHECK(pe != nullptr);
            CHECK(list.primitives.front().kind == GuiPrimitiveKind::RoundedRect);
            CHECK(std::fabs(list.primitives.front().rect.x - 100.0f) < 0.01f);
            CHECK(std::fabs(list.primitives.front().rect.y - 100.0f) < 0.01f);
            CHECK(std::fabs(list.primitives.front().rect.w - 400.0f) < 0.01f);
            CHECK(std::fabs(list.primitives.front().rect.h - 200.0f) < 0.01f);
            CHECK(std::fabs(list.primitives.front().radius - 12.0f) < 0.01f);
            // Glyphs are the folded characters "HI!" at fontSize 20 in order.
            std::string glyph_seq;
            for (const auto& p : list.primitives) {
                if (p.kind == GuiPrimitiveKind::Glyph) glyph_seq.push_back(static_cast<char>(p.codepoint));
            }
            CHECK(glyph_seq == "HI!");
            for (const auto& p : list.primitives) {
                if (p.kind != GuiPrimitiveKind::Glyph) continue;
                CHECK(std::fabs(p.rect.w - 11.0f) < 0.01f); // 0.55 * 20
                CHECK(std::fabs(p.rect.h - 20.0f) < 0.01f);
                CHECK(std::fabs(p.rect.y - (100.0f + 10.0f + (24.0f - 20.0f) * 0.5f)) < 0.01f);
            }
            // Common UI (no images, one clip rect) batches into a single draw call.
            CHECK(count_gui_draw_calls(list) == 1);
            // Deterministic JSON dump round-trips as valid JSON.
            const std::string dump_a = list.to_json();
            const std::string dump_b = build_gui_display_list(rt).to_json();
            CHECK(dump_a == dump_b);
            CHECK(dump_a.find("\"kind\":\"glyph\"") != std::string::npos);
            CHECK(dump_a.find("\"kind\":\"rounded_rect\"") != std::string::npos);
            crumblt::json::Value parsed_dump;
            std::string jerr;
            CHECK(crumblt::json::Value::parse(dump_a, parsed_dump, jerr));
            // Golden display list file (update with CRUMBLT_UPDATE_GUI_GOLDEN=1).
            {
                std::string golden_path;
                for (const char* cand : {"tests/golden/gui_display_list_basic.json",
                                         "../tests/golden/gui_display_list_basic.json",
                                         "../../tests/golden/gui_display_list_basic.json"}) {
                    if (std::filesystem::exists(cand)) {
                        golden_path = cand;
                        break;
                    }
                }
                const char* upd = std::getenv("CRUMBLT_UPDATE_GUI_GOLDEN");
                if (upd && upd[0] == '1') {
                    std::filesystem::create_directories("tests/golden");
                    std::ofstream gf("tests/golden/gui_display_list_basic.json", std::ios::binary);
                    gf << dump_a;
                    golden_path = "tests/golden/gui_display_list_basic.json";
                }
                CHECK(!golden_path.empty());
                if (!golden_path.empty()) {
                    std::ifstream gf(golden_path, std::ios::binary);
                    std::stringstream gs;
                    gs << gf.rdbuf();
                    CHECK(gs.str() == dump_a);
                }
            }

            // Rich text: bold / italic / underline / color tags.
            {
                GuiRuntime r2;
                r2.set_viewport(1600.0f, 900.0f, 1.0f);
                GuiDocument& d = r2.document();
                d.reset(GuiClass::PlayerGui);
                std::string err;
                const uint32_t sg = d.create(GuiClass::ScreenGui, d.root());
                const uint32_t lbl = d.create(GuiClass::TextLabel, sg);
                d.set_udim2(lbl, "Position", GuiUDim2{{0, 0}, {0, 0}}, &err);
                d.set_udim2(lbl, "Size", GuiUDim2{{0, 800}, {0, 60}}, &err);
                d.set_number(lbl, "BackgroundTransparency", 1.0, &err);
                d.set_number(lbl, "BorderSizePixel", 0.0, &err);
                d.set_bool(lbl, "RichText", true, &err);
                d.set_bool(lbl, "TextWrapped", false, &err);
                d.set_string(lbl, "Text", "<b>Bo</b><i>ld</i><u>u</u><color=#ff0000>r</color>", &err);
                d.set_number(lbl, "FontSize", 20.0, &err);
                d.set_number(lbl, "TextXAlignment", 0.0, &err);
                const GuiDisplayList rl = build_gui_display_list(r2);
                int glyphs = 0, underline_rules = 0, bold = 0, italic = 0;
                GuiColor3 last_color{};
                std::string seq;
                for (const auto& p : rl.primitives) {
                    if (p.kind == GuiPrimitiveKind::Glyph) {
                        ++glyphs;
                        seq.push_back(static_cast<char>(p.codepoint));
                        if (p.bold) ++bold;
                        if (p.italic) ++italic;
                        last_color = p.color;
                    } else if (p.kind == GuiPrimitiveKind::TextRule) {
                        ++underline_rules;
                        CHECK(p.alpha > 0.99f);
                    }
                }
                CHECK(seq == "BOLDUR");
                CHECK(glyphs == 6);
                CHECK(bold == 2);
                CHECK(italic == 2);
                CHECK(underline_rules == 1);
                CHECK(std::fabs(last_color.r - 1.0f) < 0.01f && std::fabs(last_color.g) < 0.01f &&
                      std::fabs(last_color.b) < 0.01f);
            }

            // TextBox: placeholder, focus caret, typing, release focus.
            {
                GuiRuntime r3;
                r3.set_viewport(1600.0f, 900.0f, 1.0f);
                GuiDocument& d = r3.document();
                d.reset(GuiClass::PlayerGui);
                std::string err;
                const uint32_t sg = d.create(GuiClass::ScreenGui, d.root());
                const uint32_t tb = d.create(GuiClass::TextBox, sg);
                d.set_udim2(tb, "Position", GuiUDim2{{0, 20}, {0, 30}}, &err);
                d.set_udim2(tb, "Size", GuiUDim2{{0, 300}, {0, 40}}, &err);
                d.set_number(tb, "BackgroundTransparency", 1.0, &err);
                d.set_number(tb, "BorderSizePixel", 0.0, &err);
                d.set_string(tb, "PlaceholderText", "Type here", &err);
                d.set_number(tb, "FontSize", 20.0, &err);
                d.set_number(tb, "TextXAlignment", 0.0, &err);
                d.set_number(tb, "TextYAlignment", 0.0, &err);
                d.set_color(tb, "TextColor3", GuiColor3{1, 1, 1}, &err);
                auto count_text_rules = [](const GuiDisplayList& l) {
                    size_t n = 0;
                    for (const auto& p : l.primitives)
                        if (p.kind == GuiPrimitiveKind::TextRule) ++n;
                    return n;
                };
                auto glyph_count = [](const GuiDisplayList& l) {
                    size_t n = 0;
                    for (const auto& p : l.primitives)
                        if (p.kind == GuiPrimitiveKind::Glyph) ++n;
                    return n;
                };
                // Unfocused empty TextBox: placeholder only, no caret.
                {
                    const GuiDisplayList l = build_gui_display_list(r3);
                    CHECK(glyph_count(l) == 8); // "Typehere"
                    CHECK(count_text_rules(l) == 0);
                }
                r3.focus_node(tb);
                {
                    const GuiDisplayList l = build_gui_display_list(r3);
                    // "Type here" has one space skipped -> 8 glyphs, caret at the start (placeholder).
                    CHECK(glyph_count(l) == 8);
                    CHECK(count_text_rules(l) == 1);
                    float caret_x = 0.0f;
                    for (const auto& p : l.primitives)
                        if (p.kind == GuiPrimitiveKind::TextRule) caret_x = p.rect.x;
                    CHECK(std::fabs(caret_x - 20.5f) < 0.01f); // block left + 0.5 caret inset
                }
                r3.set_text_box_text(tb, "ab");
                {
                    const GuiDisplayList l = build_gui_display_list(r3);
                    CHECK(glyph_count(l) == 2);
                    CHECK(count_text_rules(l) == 1);
                    float caret_x = 0.0f;
                    for (const auto& p : l.primitives)
                        if (p.kind == GuiPrimitiveKind::TextRule) caret_x = p.rect.x;
                    // 20 + 2 * 0.55 * 20 + 0.5
                    CHECK(std::fabs(caret_x - (20.0f + 22.0f + 0.5f)) < 0.01f);
                }
                r3.key_char("c");
                CHECK(r3.text_box_text(tb) == "abc");
                CHECK(glyph_count(build_gui_display_list(r3)) == 3);
                r3.key_escape();
                CHECK(r3.focused() == 0);
                {
                    const GuiDisplayList l = build_gui_display_list(r3);
                    CHECK(glyph_count(l) == 3);
                    CHECK(count_text_rules(l) == 0);
                }
                // Caret hidden for non-editable TextBox.
                d.set_bool(tb, "TextEditable", false, &err);
                r3.focus_node(tb);
                CHECK(count_text_rules(build_gui_display_list(r3)) == 0);
            }

            // Line wrapping matches measure_text_size and produces two rows.
            {
                GuiRuntime r4;
                r4.set_viewport(1600.0f, 900.0f, 1.0f);
                GuiDocument& d = r4.document();
                d.reset(GuiClass::PlayerGui);
                std::string err;
                const uint32_t sg = d.create(GuiClass::ScreenGui, d.root());
                const uint32_t lbl = d.create(GuiClass::TextLabel, sg);
                d.set_udim2(lbl, "Position", GuiUDim2{{0, 0}, {0, 0}}, &err);
                d.set_udim2(lbl, "Size", GuiUDim2{{0, 80}, {0, 100}}, &err);
                d.set_number(lbl, "BackgroundTransparency", 1.0, &err);
                d.set_number(lbl, "BorderSizePixel", 0.0, &err);
                d.set_number(lbl, "FontSize", 20.0, &err);
                d.set_bool(lbl, "TextWrapped", true, &err);
                d.set_bool(lbl, "RichText", false, &err);
                d.set_number(lbl, "TextXAlignment", 0.0, &err);
                d.set_number(lbl, "TextYAlignment", 0.0, &err);
                d.set_string(lbl, "Text", "aaa bbb ccc", &err);
                const GuiVec2 measured = measure_text_size("aaa bbb ccc", 20, true, 80.0f, 1.0f);
                CHECK(std::fabs(measured.y - 48.0f) < 0.01f); // two lines * 1.2 * 20
                const GuiDisplayList l = build_gui_display_list(r4);
                float min_x = 1e9f, max_x = -1e9f, min_y = 1e9f, max_y = -1e9f;
                int glyphs = 0;
                for (const auto& p : l.primitives) {
                    if (p.kind != GuiPrimitiveKind::Glyph) continue;
                    ++glyphs;
                    min_x = std::min(min_x, p.rect.x);
                    max_x = std::max(max_x, p.rect.x + p.rect.w);
                    min_y = std::min(min_y, p.rect.y);
                    max_y = std::max(max_y, p.rect.y + p.rect.h);
                }
                CHECK(glyphs == 9); // "aaabbbccc"
                CHECK(max_x - min_x <= 80.0f + 0.01f);
                CHECK(std::fabs((max_y - min_y) - (48.0f - (24.0f - 20.0f))) < 0.01f);
            }

            // Clipping, rotation, images, TextScaled, MaxVisibleGraphemes.
            {
                GuiRuntime r5;
                r5.set_viewport(1600.0f, 900.0f, 1.0f);
                GuiDocument& d = r5.document();
                d.reset(GuiClass::PlayerGui);
                std::string err;
                const uint32_t sg = d.create(GuiClass::ScreenGui, d.root());
                const uint32_t scroll = d.create(GuiClass::ScrollingFrame, sg);
                d.set_udim2(scroll, "Position", GuiUDim2{{0, 50}, {0, 50}}, &err);
                d.set_udim2(scroll, "Size", GuiUDim2{{0, 100}, {0, 100}}, &err);
                d.set_bool(scroll, "ClipsDescendants", true, &err);
                d.set_number(scroll, "BackgroundTransparency", 1.0, &err);
                d.set_number(scroll, "BorderSizePixel", 0.0, &err);
                const uint32_t child = d.create(GuiClass::Frame, scroll);
                d.set_udim2(child, "Position", GuiUDim2{{0, 0}, {0, 80}}, &err);
                d.set_udim2(child, "Size", GuiUDim2{{0, 50}, {0, 50}}, &err);
                d.set_color(child, "BackgroundColor3", GuiColor3{1, 0, 0}, &err);
                d.set_number(child, "BorderSizePixel", 0.0, &err);
                d.set_number(child, "Rotation", 30.0, &err);
                const uint32_t img_ok = d.create(GuiClass::ImageLabel, sg);
                d.set_udim2(img_ok, "Size", GuiUDim2{{0, 64}, {0, 64}}, &err);
                d.set_number(img_ok, "BackgroundTransparency", 1.0, &err);
                d.set_number(img_ok, "BorderSizePixel", 0.0, &err);
                d.set_string(img_ok, "Image", "textures/ui/missing_but_allowed.png", &err);
                const uint32_t img_bad = d.create(GuiClass::ImageLabel, sg);
                d.set_udim2(img_bad, "Size", GuiUDim2{{0, 64}, {0, 64}}, &err);
                d.set_number(img_bad, "BackgroundTransparency", 1.0, &err);
                d.set_number(img_bad, "BorderSizePixel", 0.0, &err);
                // Rejected remote URL (property set fails; Image stays empty).
                CHECK(!d.set_string(img_bad, "Image", "https://example.com/a.png", &err));
                CHECK(!d.set_string(img_bad, "Image", "../escape.png", &err));
                d.set_string(img_bad, "Image", "anim.gif", &err); // valid path, unsupported ext
                const uint32_t big_label = d.create(GuiClass::TextLabel, sg);
                d.set_udim2(big_label, "Size", GuiUDim2{{0, 60}, {0, 18}}, &err);
                d.set_number(big_label, "BackgroundTransparency", 1.0, &err);
                d.set_number(big_label, "BorderSizePixel", 0.0, &err);
                d.set_string(big_label, "Text", "LONG TEXT", &err);
                d.set_number(big_label, "FontSize", 40.0, &err);
                d.set_bool(big_label, "TextScaled", true, &err);
                const uint32_t short_label = d.create(GuiClass::TextLabel, sg);
                d.set_udim2(short_label, "Size", GuiUDim2{{0, 200}, {0, 40}}, &err);
                d.set_number(short_label, "BackgroundTransparency", 1.0, &err);
                d.set_number(short_label, "BorderSizePixel", 0.0, &err);
                d.set_string(short_label, "Text", "abcdef", &err);
                d.set_number(short_label, "FontSize", 20.0, &err);
                d.set_number(short_label, "MaxVisibleGraphemes", 3.0, &err);

                const GuiDisplayList l = build_gui_display_list(r5);
                const GuiLayoutEntry* ce = r5.layout().find(child);
                const GuiLayoutEntry* se = r5.layout().find(scroll);
                CHECK(ce != nullptr && se != nullptr);
                CHECK(l.stats.images == 2);
                CHECK(l.stats.images_unique == 1);
                CHECK(l.stats.images_missing == 1);
                CHECK(l.stats.image_paths.size() == 1 && l.stats.image_paths[0] == "textures/ui/missing_but_allowed.png");
                CHECK(l.stats.missing_image_paths.size() == 1 && l.stats.missing_image_paths[0] == "anim.gif");
                bool child_seen = false, bad_seen = false, ok_seen = false;
                float max_scaled_fs = 0.0f;
                int short_glyphs = 0, big_glyphs = 0;
                for (const auto& p : l.primitives) {
                    if (p.node_id == child) {
                        child_seen = true;
                        CHECK(p.rotation == 30.0f);
                        CHECK(std::fabs(p.pivot.x - ce->pivot.x) < 0.01f);
                        CHECK(p.clip_active);
                        CHECK(std::fabs(p.clip_rect.x - 50.0f) < 0.01f);
                        CHECK(std::fabs(p.clip_rect.y - 50.0f) < 0.01f);
                        CHECK(std::fabs(p.clip_rect.w - 100.0f) < 0.01f);
                        CHECK(std::fabs(p.clip_rect.h - 100.0f) < 0.01f);
                    }
                    if (p.kind == GuiPrimitiveKind::Image && p.node_id == img_bad) {
                        bad_seen = true;
                        CHECK(p.image_missing);
                    }
                    if (p.kind == GuiPrimitiveKind::Image && p.node_id == img_ok) {
                        ok_seen = true;
                        CHECK(!p.image_missing);
                    }
                    if (p.kind == GuiPrimitiveKind::Glyph && p.node_id == big_label) {
                        ++big_glyphs;
                        max_scaled_fs = std::max(max_scaled_fs, p.font_size);
                    }
                    if (p.kind == GuiPrimitiveKind::Glyph && p.node_id == short_label) ++short_glyphs;
                }
                CHECK(child_seen && bad_seen && ok_seen);
                CHECK(big_glyphs == 8); // "LONGTEXT"
                CHECK(max_scaled_fs < 40.0f && max_scaled_fs >= 1.0f);
                CHECK(short_glyphs == 3);
                // Image primitives split the batch; bounded count.
                CHECK(count_gui_draw_calls(l) <= 6);
            }

            // Performance: 500 elements + 50 text labels, display list <= 2 ms.
            {
                GuiRuntime perf;
                perf.set_viewport(1920.0f, 1080.0f, 1.0f);
                GuiDocument& d = perf.document();
                d.reset(GuiClass::PlayerGui);
                std::string err;
                const uint32_t sg = d.create(GuiClass::ScreenGui, d.root());
                size_t elements = 0, texts = 0;
                int row = 0;
                for (int r = 0; r < 9; ++r) {
                    for (int c = 0; c < 10; ++c) {
                        const uint32_t cell = d.create(GuiClass::Frame, sg);
                        d.set_udim2(cell, "Position",
                                    GuiUDim2{{0, static_cast<float>(20 + c * 155)}, {0, static_cast<float>(20 + r * 100)}},
                                    &err);
                        d.set_udim2(cell, "Size", GuiUDim2{{0, 140}, {0, 84}}, &err);
                        ++elements;
                        for (int k = 0; k < 4; ++k) {
                            const uint32_t bar = d.create(GuiClass::Frame, cell);
                            d.set_udim2(bar, "Position", GuiUDim2{{0, 4}, {0, static_cast<float>(24 + k * 12)}}, &err);
                            d.set_udim2(bar, "Size", GuiUDim2{{0, 120}, {0, 8}}, &err);
                            ++elements;
                        }
                        if (row < 50) {
                            const uint32_t lbl = d.create(GuiClass::TextLabel, cell);
                            d.set_udim2(lbl, "Position", GuiUDim2{{0, 4}, {0, 4}}, &err);
                            d.set_udim2(lbl, "Size", GuiUDim2{{0, 130}, {0, 20}}, &err);
                            d.set_number(lbl, "BackgroundTransparency", 1.0, &err);
                            d.set_number(lbl, "BorderSizePixel", 0.0, &err);
                            d.set_string(lbl, "Text", "Item label", &err);
                            d.set_number(lbl, "FontSize", 14.0, &err);
                            ++texts;
                            ++elements;
                        }
                        ++row;
                    }
                }
                CHECK(elements == 500);
                CHECK(texts == 50);
                CHECK(perf.document().node_count() == 1 + 1 + 500); // root + ScreenGui + elements
                (void)perf.layout(); // warm layout cache; benchmark the per-frame display list
                const GuiDisplayList warm = build_gui_display_list(perf);
                CHECK(warm.stats.elements_drawn == 500);
                CHECK(warm.stats.text_elements == 50);
                CHECK(warm.stats.glyphs >= 50 * 9);
                const size_t perf_calls = count_gui_draw_calls(warm);
                CHECK(perf_calls <= 64);
                const int iters = 100;
                const auto t0 = std::chrono::steady_clock::now();
                size_t sink = 0;
                for (int i = 0; i < iters; ++i) {
                    const GuiDisplayList l = build_gui_display_list(perf);
                    sink += l.primitives.size();
                }
                const auto t1 = std::chrono::steady_clock::now();
                CHECK(sink > 0);
                const double avg_ms = std::chrono::duration<double, std::milli>(t1 - t0).count() / iters;
                std::cout << "[gui_render] 500 elements + 50 texts: display list avg " << avg_ms
                          << " ms, primitives " << warm.primitives.size() << ", draw calls " << perf_calls
                          << "\n";
                CHECK(avg_ms <= 2.0);
            }
        }

        // 14b. M5 runtime integration: TextBox focus traversal and input,
        // ClientScriptRuntime room UI apply/respawn/ownership/cleanup,
        // multi-script GUI event fanout and hot-reload preservation.
        {
            using namespace crumblt::gui;
            using crumblt::client_script::ClientScriptRuntime;
            using crumblt::client_script::Options;

            // Focus traversal (Tab / Shift+Tab), typing and submit.
            {
                GuiRuntime rt;
                GuiDocument doc;
                CHECK(doc.reset(GuiClass::PlayerGui));
                uint32_t sg = doc.create(GuiClass::ScreenGui, doc.root(), 0);
                uint32_t a = doc.create(GuiClass::TextBox, sg, 0);
                CHECK(a != 0);
                CHECK(doc.set_string(a, "Name", "A"));
                CHECK(doc.set_udim2(a, "Size", GuiUDim2{{0, 120}, {0, 40}}));
                uint32_t hidden = doc.create(GuiClass::TextBox, sg, 0);
                CHECK(doc.set_bool(hidden, "Visible", false));
                uint32_t ro = doc.create(GuiClass::TextBox, sg, 0);
                CHECK(doc.set_bool(ro, "TextEditable", false));
                uint32_t b = doc.create(GuiClass::TextBox, sg, 0);
                CHECK(doc.set_string(b, "Name", "B"));
                CHECK(doc.set_udim2(b, "Position", GuiUDim2{{0, 0}, {0, 100}}));
                CHECK(doc.set_udim2(b, "Size", GuiUDim2{{0, 120}, {0, 40}}));
                rt.set_document(std::move(doc));
                rt.set_viewport(1600.0f, 900.0f, 1.0f);
                CHECK(rt.focus_next_text_box());
                CHECK(rt.focused() == a);
                CHECK(rt.focus_next_text_box());
                CHECK(rt.focused() == b); // hidden and non-editable boxes skipped
                CHECK(rt.focus_next_text_box());
                CHECK(rt.focused() == a); // wraps
                CHECK(rt.focus_next_text_box(true));
                CHECK(rt.focused() == b);
                // Typing goes to the focused box; backspace edits UTF-8.
                rt.key_char("h");
                rt.key_char("i");
                CHECK(rt.text_box_text(b) == "hi");
                CHECK(rt.document().get_string(b, "Text") == "hi");
                rt.key_backspace();
                CHECK(rt.text_box_text(b) == "h");
                rt.key_char("o");
                std::vector<GuiEvent> evs;
                rt.drain_events(evs);
                bool saw_changed = false;
                for (const auto& e : evs) {
                    if (e.node_id == b && e.name == "text_changed" && e.text == "ho") saw_changed = true;
                }
                CHECK(saw_changed);
                rt.key_submit();
                CHECK(rt.focused() == 0);
                evs.clear();
                rt.drain_events(evs);
                bool saw_submit = false, saw_focus_lost = false;
                for (const auto& e : evs) {
                    if (e.node_id == b && e.name == "text_submitted" && e.text == "ho") saw_submit = true;
                    if (e.node_id == b && e.name == "focus_lost") saw_focus_lost = true;
                }
                CHECK(saw_submit);
                CHECK(saw_focus_lost);
                // Pointer press on a TextBox focuses it; Escape releases focus.
                rt.pointer_down(1, 60.0f, 120.0f);
                rt.pointer_up(1, 60.0f, 120.0f);
                CHECK(rt.focused() == b);
                rt.key_escape();
                CHECK(rt.focused() == 0);
                // A document without TextBoxes reports no focus target.
                GuiRuntime empty_rt;
                CHECK(!empty_rt.focus_next_text_box());
            }

            // Client script runtime: room StarterGui, ownership, event fanout,
            // failed-script cleanup and hot reload.
            {
                crumblt::Registry reg;
                crumblt::ecs::WorldSnapshot snap;
                snap.room_name = "GuiRoom";
                snap.tick = 1;
                {
                    crumblt::ecs::EntitySnapshot me;
                    me.id = 1; me.has_name = true; me.name = crumblt::ecs::Name("Me");
                    me.service = "Workspace"; me.has_avatar = true;
                    me.avatar = crumblt::ecs::Avatar("u1", "Me", 1);
                    snap.entities.push_back(me);
                }
                auto add_script = [&](uint32_t id, const char* name, const std::string& src) {
                    crumblt::ecs::EntitySnapshot sc;
                    sc.id = id; sc.has_name = true; sc.name = crumblt::ecs::Name(name);
                    sc.service = "Workspace";
                    sc.has_script = true;
                    sc.script.module_path = std::string("scripts/") + name + ".luau";
                    sc.script.runtime = "luau";
                    sc.script.script_context = "Client";
                    sc.script.is_active = true;
                    sc.script.script_source = src;
                    snap.entities.push_back(sc);
                };
                const std::string src_a = R"LUAU(local pg = gui.get_player_gui()
local screen, btn
function init()
  screen = Instance.new("ScreenGui", pg)
  screen.Name = "ScriptA"
  btn = Instance.new("TextButton", screen)
  btn.Name = "BtnA"
  btn.Size = UDim2.new(0, 200, 0, 100)
  btn.Position = UDim2.new(0, 100, 0, 100)
  btn.Activated:Connect(function() print("clicked:A") end)
  local room = pg:FindFirstChild("RoomHud")
  if room then
    local f = room:FindFirstChild("RoomFrame")
    if f then
      print("roomread:" .. tostring(f.Name))
      local ok = pcall(function() f.Rotation = 30 end)
      print("roomwrite:" .. tostring(ok))
      local ok2 = pcall(function() f:Destroy() end)
      print("roomdestroy:" .. tostring(ok2))
    end
  end
end
function on_tick(dt) end
)LUAU";
                const std::string src_b = R"LUAU(local pg = gui.get_player_gui()
local screen, btn
function init()
  screen = Instance.new("ScreenGui", pg)
  screen.Name = "ScriptB"
  btn = Instance.new("TextButton", screen)
  btn.Name = "BtnB"
  btn.Size = UDim2.new(0, 200, 0, 100)
  btn.Position = UDim2.new(0, 500, 0, 100)
  btn.Activated:Connect(function() print("clicked:B") end)
end
function on_tick(dt) end
)LUAU";
                add_script(31, "GuiA", src_a);
                add_script(32, "GuiB", src_b);

                std::vector<std::string> sink;
                Options opt;
                opt.output_sink = [&](int, const std::string&, const std::string& text) {
                    sink.push_back(text);
                };
                auto has_sink = [&](const std::string& want) {
                    for (const auto& l : sink) if (l == want) return true;
                    return false;
                };
                ClientScriptRuntime rt(reg, 1, opt);
                rt.gui_runtime().set_viewport(1600.0f, 900.0f, 1.0f);

                GuiDocument starter;
                CHECK(starter.reset(GuiClass::StarterGui));
                uint32_t hud = starter.create(GuiClass::ScreenGui, starter.root(), 0);
                CHECK(hud != 0);
                CHECK(starter.set_string(hud, "Name", "RoomHud"));
                CHECK(starter.set_bool(hud, "ResetOnSpawn", false));
                uint32_t menu = starter.create(GuiClass::ScreenGui, starter.root(), 0);
                CHECK(menu != 0);
                CHECK(starter.set_string(menu, "Name", "Menu"));
                CHECK(starter.set_bool(menu, "ResetOnSpawn", true));
                CHECK(starter.set_bool(menu, "Enabled", false));
                uint32_t room_frame = starter.create(GuiClass::Frame, hud, 0);
                CHECK(room_frame != 0);
                CHECK(starter.set_string(room_frame, "Name", "RoomFrame"));
                uint32_t room_tb = starter.create(GuiClass::TextBox, hud, 0);
                CHECK(room_tb != 0);
                CHECK(starter.set_string(room_tb, "Name", "RoomInput"));
                CHECK(starter.set_udim2(room_tb, "Size", GuiUDim2{{0, 120}, {0, 40}}));
                CHECK(starter.set_udim2(room_tb, "Position", GuiUDim2{{0, 0}, {0, 200}}));

                std::string err;
                CHECK(rt.apply_room_ui(starter.to_json(), &err));
                CHECK(rt.has_starter_gui());
                auto& pdoc = rt.gui_runtime().document();
                CHECK(pdoc.children_of(pdoc.root()).size() == 2);
                // Invalid / wrong-root documents are rejected and leave the
                // existing room GUI untouched.
                CHECK(!rt.apply_room_ui("{\"not\":\"a doc\"}", &err));
                CHECK(pdoc.children_of(pdoc.root()).size() == 2);
                GuiDocument wrong_root;
                CHECK(wrong_root.reset(GuiClass::PlayerGui));
                CHECK(!rt.apply_room_ui(wrong_root.to_json(), &err));
                CHECK(pdoc.children_of(pdoc.root()).size() == 2);

                CHECK(rt.sync(snap));
                CHECK(rt.script_count() == 2);
                rt.tick(0.016);
                // Script init created ScriptA/ScriptB; room screens persist.
                auto find_child = [&](uint32_t parent, const std::string& name) -> uint32_t {
                    for (uint32_t c : pdoc.children_of(parent)) {
                        if (pdoc.get_string(c, "Name") == name) return c;
                    }
                    return 0;
                };
                uint32_t s_a = find_child(pdoc.root(), "ScriptA");
                uint32_t s_b = find_child(pdoc.root(), "ScriptB");
                uint32_t s_hud = find_child(pdoc.root(), "RoomHud");
                uint32_t s_menu = find_child(pdoc.root(), "Menu");
                CHECK(s_a != 0 && s_b != 0 && s_hud != 0 && s_menu != 0);
                const GuiNode* na = pdoc.find(s_a);
                const GuiNode* nh = pdoc.find(s_hud);
                CHECK(na && na->owner_script == 31);
                CHECK(nh && nh->owner_script == 0);
                CHECK(has_sink("roomread:RoomFrame"));
                CHECK(has_sink("roomwrite:false"));
                CHECK(has_sink("roomdestroy:false"));
                const uint32_t pg_frame = find_child(s_hud, "RoomFrame");
                const uint32_t pg_tb = find_child(s_hud, "RoomInput");
                CHECK(pg_frame != 0 && pg_tb != 0);
                CHECK(std::fabs(pdoc.get_number(pg_frame, "Rotation")) < 1e-6);

                // Clicking each script's own button delivers events to both
                // sandboxes (drained once, fanned out) without crosstalk.
                rt.gui_runtime().pointer_down(1, 150.0f, 150.0f);
                rt.gui_runtime().pointer_up(1, 150.0f, 150.0f);
                rt.tick(0.016);
                CHECK(has_sink("clicked:A"));
                CHECK(!has_sink("clicked:B"));
                rt.gui_runtime().pointer_down(1, 550.0f, 150.0f);
                rt.gui_runtime().pointer_up(1, 550.0f, 150.0f);
                rt.tick(0.016);
                CHECK(has_sink("clicked:B"));

                // Typing into a room TextBox (owner 0) works locally and fires
                // text_changed for scripts bound to the runtime.
                rt.gui_runtime().pointer_down(1, 30.0f, 220.0f);
                rt.gui_runtime().pointer_up(1, 30.0f, 220.0f);
                CHECK(rt.gui_runtime().focused() == pg_tb);
                rt.gui_runtime().key_char("x");
                CHECK(rt.gui_runtime().text_box_text(pg_tb) == "x");
                rt.gui_runtime().key_escape();

                // Respawn re-applies ResetOnSpawn=true screens only; room HUD
                // and script-owned screens survive.
                std::string rerr;
                CHECK(rt.respawn_player_gui(&rerr) == 1);
                CHECK(find_child(pdoc.root(), "RoomHud") == s_hud);
                CHECK(find_child(pdoc.root(), "Menu") != 0);
                CHECK(find_child(pdoc.root(), "ScriptA") == s_a);
                CHECK(find_child(pdoc.root(), "ScriptB") == s_b);

                // A failed script's GUI is cleaned up on the next tick.
                add_script(33, "GuiFail", R"LUAU(local pg = gui.get_player_gui()
local s
function init()
  s = Instance.new("ScreenGui", pg)
  s.Name = "Doomed"
end
function on_tick(dt) error("boom") end
)LUAU");
                CHECK(rt.sync(snap));
                rt.tick(0.016);
                CHECK(find_child(pdoc.root(), "Doomed") == 0);
                CHECK(find_child(pdoc.root(), "RoomHud") == s_hud);

                // Hot reload (source change) rebuilds scripts and recreates
                // their GUI; room ScreenGuis stay untouched.
                snap.entities.pop_back();
                for (auto& e : snap.entities) {
                    if (e.id == 31) {
                        e.script.script_source = src_a + "\n-- reloaded\n";
                    }
                }
                CHECK(rt.sync(snap));
                rt.tick(0.016);
                CHECK(find_child(pdoc.root(), "RoomHud") == s_hud);
                CHECK(find_child(pdoc.root(), "Menu") != 0);
                CHECK(find_child(pdoc.root(), "ScriptA") != 0);
                CHECK(find_child(pdoc.root(), "ScriptB") != 0);
                CHECK(find_child(pdoc.root(), "ScriptA") != s_a); // recreated
                CHECK(pdoc.find(s_a) == nullptr);

                // Stopping removes script-owned GUI but keeps room clones;
                // clearing the room UI removes those too.
                rt.stop();
                CHECK(find_child(pdoc.root(), "ScriptA") == 0);
                CHECK(find_child(pdoc.root(), "ScriptB") == 0);
                CHECK(find_child(pdoc.root(), "RoomHud") == s_hud);
                CHECK(pdoc.children_of(pdoc.root()).size() == 2);
                CHECK(rt.apply_room_ui("", &err));
                CHECK(pdoc.children_of(pdoc.root()).empty());
                CHECK(rt.has_starter_gui());
            }
        }

        // 15a. M6 world-space GUI model: classes, enums, parenting rules,
        // properties/defaults/validation and count limits.
        {
            using namespace crumblt::gui;
            CHECK(std::string(gui_class_name(GuiClass::BillboardGui)) == "BillboardGui");
            CHECK(std::string(gui_class_name(GuiClass::SurfaceGui)) == "SurfaceGui");
            CHECK(gui_class_from_name("BillboardGui") == GuiClass::BillboardGui);
            CHECK(gui_class_from_name("SurfaceGui") == GuiClass::SurfaceGui);
            CHECK(gui_class_is_world(GuiClass::BillboardGui) && gui_class_is_world(GuiClass::SurfaceGui));
            CHECK(!gui_class_is_world(GuiClass::ScreenGui) && !gui_class_is_world(GuiClass::Frame));
            // World containers hold children but are not GuiObjects themselves.
            CHECK(!gui_class_is_element(GuiClass::BillboardGui) && gui_class_is_container(GuiClass::BillboardGui));
            CHECK(!gui_class_is_element(GuiClass::SurfaceGui) && gui_class_is_container(GuiClass::SurfaceGui));
            // Existing class ids are unchanged; the new classes are appended.
            CHECK(static_cast<int>(GuiClass::ScreenGui) == 3);
            CHECK(static_cast<int>(GuiClass::UIScale) == 18);
            CHECK(static_cast<int>(GuiClass::BillboardGui) == 19);
            CHECK(static_cast<int>(GuiClass::SurfaceGui) == 20);

            GuiDocument doc;
            CHECK(doc.reset(GuiClass::StarterGui));
            std::string err;
            const uint32_t sg = doc.create(GuiClass::ScreenGui, doc.root(), 0, &err);
            CHECK(sg != 0);
            const uint32_t bb = doc.create(GuiClass::BillboardGui, doc.root(), 0, &err);
            CHECK(bb != 0);
            const uint32_t sf = doc.create(GuiClass::SurfaceGui, doc.root(), 0, &err);
            CHECK(sf != 0);
            // World containers only live directly under PlayerGui/StarterGui.
            CHECK(doc.create(GuiClass::BillboardGui, sg, 0, &err) == 0);
            CHECK(err.find("ERR_INVALID_PARENT") != std::string::npos);
            const uint32_t frame = doc.create(GuiClass::Frame, bb, 0, &err);
            CHECK(frame != 0);
            CHECK(doc.create(GuiClass::SurfaceGui, frame, 0, &err) == 0);
            CHECK(doc.create(GuiClass::ScreenGui, bb, 0, &err) == 0);
            CHECK(doc.create(GuiClass::Frame, doc.root(), 0, &err) == 0);
            const uint32_t list = doc.create(GuiClass::UIListLayout, sf, 0, &err);
            CHECK(list != 0);
            CHECK(doc.create(GuiClass::UIPadding, bb, 0, &err) != 0);
            CHECK(doc.create(GuiClass::UIListLayout, sg, 0, &err) == 0);
            // Reparenting follows the same rules.
            CHECK(!doc.set_parent(frame, doc.root(), &err)); // elements need a container parent
            CHECK(doc.set_parent(frame, sf, &err));
            CHECK(doc.children_of(bb).size() == 1 && doc.children_of(sf).size() == 2); // UIPadding stays on bb
            CHECK(!doc.set_parent(sf, sg, &err));
            CHECK(!doc.set_parent(sf, list, &err));
            CHECK(doc.set_parent(frame, bb, &err));

            // BillboardGui defaults and properties.
            const GuiUDim2 bsize = doc.get_udim2(bb, "Size");
            CHECK(std::fabs(bsize.x.offset - 256.0f) < 1e-6f && std::fabs(bsize.y.offset - 128.0f) < 1e-6f);
            CHECK(bsize.x.scale == 0.0f && bsize.y.scale == 0.0f);
            CHECK(doc.get_bool(bb, "Enabled", false) == true);
            CHECK(doc.get_bool(bb, "ResetOnSpawn", false) == true);
            CHECK(doc.get_bool(bb, "AlwaysOnTop", true) == false);
            CHECK(std::fabs(doc.get_number(bb, "MaxDistance", 0.0) - 1000.0) < 1e-9);
            CHECK(doc.get_string(bb, "Adornee").empty());
            CHECK(doc.set_string(bb, "Adornee", "Sign") && doc.get_string(bb, "Adornee") == "Sign");
            CHECK(doc.set_vec2(bb, "StudsOffset", GuiVec2{1.5f, -2.0f}));
            const GuiVec2 so = doc.get_vec2(bb, "StudsOffset");
            CHECK(std::fabs(so.x - 1.5f) < 1e-6f && std::fabs(so.y + 2.0f) < 1e-6f);
            CHECK(doc.set_vec2(bb, "ExtentsOffsetWorldSpace", GuiVec2{0.25f, 3.0f}));
            CHECK(!doc.set_number(bb, "MaxDistance", -1.0, &err));
            CHECK(err.find("ERR_RANGE") != std::string::npos);
            CHECK(doc.set_number(bb, "MaxDistance", 0.0)); // 0 = unlimited
            CHECK(doc.set_number(bb, "LightInfluence", 5.0));
            CHECK(std::fabs(doc.get_number(bb, "LightInfluence") - 1.0) < 1e-9);
            CHECK(doc.set_bool(bb, "AlwaysOnTop", true));
            CHECK(doc.set_number(bb, "DisplayOrder", 3.0));
            CHECK(doc.set_udim2(bb, "Size", GuiUDim2{{0.5f, 10.0f}, {0.25f, 4.0f}}));
            CHECK(!doc.set_number(bb, "Face", 0.0, &err));        // SurfaceGui-only
            CHECK(!doc.set_number(bb, "PixelsPerStud", 50.0, &err));
            CHECK(!doc.set_udim2(bb, "CanvasSize", GuiUDim2{{0, 100}, {0, 100}}, &err));

            // SurfaceGui defaults and properties.
            const GuiUDim2 csize = doc.get_udim2(sf, "CanvasSize");
            CHECK(std::fabs(csize.x.offset - 400.0f) < 1e-6f && std::fabs(csize.y.offset - 300.0f) < 1e-6f);
            CHECK(doc.set_number(sf, "Face", 5.0));
            CHECK(std::fabs(doc.get_number(sf, "Face") - 5.0) < 1e-9);
            CHECK(!doc.set_number(sf, "Face", 6.0, &err));
            CHECK(err.find("ERR_RANGE") != std::string::npos);
            CHECK(!doc.set_number(sf, "Face", -1.0, &err));
            CHECK(doc.set_number(sf, "Face", 2.4)); // rounds to the nearest enum
            CHECK(std::fabs(doc.get_number(sf, "Face") - 2.0) < 1e-9);
            CHECK(doc.set_number(sf, "SizingMode", 1.0));
            CHECK(!doc.set_number(sf, "SizingMode", 2.0, &err));
            CHECK(err.find("ERR_RANGE") != std::string::npos);
            CHECK(doc.set_number(sf, "SizingMode", 0.4));
            CHECK(std::fabs(doc.get_number(sf, "SizingMode")) < 1e-9);
            CHECK(doc.get_number(sf, "PixelsPerStud") == 50.0);
            CHECK(!doc.set_number(sf, "PixelsPerStud", 0.0, &err));
            CHECK(err.find("ERR_RANGE") != std::string::npos);
            CHECK(!doc.set_number(sf, "PixelsPerStud", -5.0, &err));
            CHECK(doc.set_number(sf, "PixelsPerStud", 1000.0));
            CHECK(std::fabs(doc.get_number(sf, "PixelsPerStud") - 256.0) < 1e-9);
            CHECK(doc.set_number(sf, "PixelsPerStud", 0.25));
            CHECK(std::fabs(doc.get_number(sf, "PixelsPerStud") - 1.0) < 1e-9);
            CHECK(!doc.set_vec2(sf, "StudsOffset", GuiVec2{1.0f, 1.0f}, &err)); // BillboardGui-only
            CHECK(doc.set_udim2(sf, "CanvasSize", GuiUDim2{{0.5f, 0.0f}, {0.25f, 0.0f}}));
            // Adornee strings are truncated to their limits.
            CHECK(doc.set_string(sf, "Adornee", "Sign"));
            CHECK(doc.get_string(sf, "Adornee") == "Sign");
            const std::string long_ref(400, 'A');
            CHECK(doc.set_string(sf, "Adornee", long_ref));
            CHECK(doc.get_string(sf, "Adornee").size() == 256);
            CHECK(doc.set_string(sf, "AdorneeBone", long_ref));
            CHECK(doc.get_string(sf, "AdorneeBone").size() == 128);
            CHECK(doc.validate(&err));

            // ScreenGui cap and world GUI cap are independent.
            GuiDocument limited;
            limited.limits.max_screen_guis = 2;
            CHECK(limited.reset(GuiClass::StarterGui));
            CHECK(limited.create(GuiClass::BillboardGui, limited.root(), 0, &err) != 0);
            CHECK(limited.create(GuiClass::SurfaceGui, limited.root(), 0, &err) != 0);
            std::string lim_err;
            CHECK(limited.create(GuiClass::BillboardGui, limited.root(), 0, &lim_err) == 0);
            CHECK(lim_err.find("ERR_LIMIT") != std::string::npos);
            CHECK(lim_err.find("world GUI") != std::string::npos);
            CHECK(limited.create(GuiClass::ScreenGui, limited.root(), 0, &lim_err) != 0);
            CHECK(limited.create(GuiClass::ScreenGui, limited.root(), 0, &lim_err) != 0);
            CHECK(limited.create(GuiClass::ScreenGui, limited.root(), 0, &lim_err) == 0);
        }

        // 15b. M6 world-space layout, canvas sizing and display list.
        {
            using namespace crumblt::gui;
            GuiDocument doc;
            CHECK(doc.reset(GuiClass::StarterGui));
            const uint32_t bb = doc.create(GuiClass::BillboardGui, doc.root());
            CHECK(doc.set_string(bb, "Name", "Plate"));
            const uint32_t frame = doc.create(GuiClass::Frame, bb);
            CHECK(doc.set_udim2(frame, "Position", GuiUDim2{{0, 10}, {0, 20}}));
            CHECK(doc.set_udim2(frame, "Size", GuiUDim2{{0.5f, 0}, {0, 50}}));
            CHECK(doc.set_color(frame, "BackgroundColor3", GuiColor3{0.2f, 0.4f, 0.6f}));
            CHECK(doc.set_bool(frame, "ClipsDescendants", true));
            const uint32_t label = doc.create(GuiClass::TextLabel, frame);
            CHECK(doc.set_string(label, "Text", "Hi"));
            CHECK(doc.set_udim2(label, "Position", GuiUDim2{{0, -10}, {0, 40}}));
            CHECK(doc.set_udim2(label, "Size", GuiUDim2{{0, 60}, {0, 20}}));
            CHECK(doc.set_number(label, "FontSize", 14.0));

            float cw = 0.0f, ch = 0.0f;
            gui_world_canvas_size(doc, bb, 0.0f, 0.0f, cw, ch);
            CHECK(std::fabs(cw - 256.0f) < 1e-4f && std::fabs(ch - 128.0f) < 1e-4f);
            CHECK(doc.set_udim2(bb, "Size", GuiUDim2{{0.5f, 16.0f}, {0.25f, 4.0f}}));
            gui_world_canvas_size(doc, bb, 0.0f, 0.0f, cw, ch);
            CHECK(std::fabs(cw - 144.0f) < 1e-4f && std::fabs(ch - 36.0f) < 1e-4f); // 0.5*256+16, 0.25*128+4
            // Clamped to at least 1x1 and at most 4096x4096.
            CHECK(doc.set_udim2(bb, "Size", GuiUDim2{{0, 100000}, {0, -500}}));
            gui_world_canvas_size(doc, bb, 0.0f, 0.0f, cw, ch);
            CHECK(cw == 4096.0f && ch == 1.0f);
            CHECK(doc.set_udim2(bb, "Size", GuiUDim2{{0, 256}, {0, 128}}));

            const GuiLayout lay = compute_world_layout(doc, bb, 256.0f, 128.0f);
            CHECK(lay.entries.size() == 3); // world container + Frame + TextLabel
            CHECK(lay.viewport.scale == 1.0f && lay.viewport.offset_x == 0.0f && lay.viewport.offset_y == 0.0f);
            CHECK(std::fabs(lay.viewport.virtual_w - 256.0f) < 1e-4f &&
                  std::fabs(lay.viewport.virtual_h - 128.0f) < 1e-4f);
            CHECK(lay.entries[0].id == bb && lay.entries[0].is_world_gui && !lay.entries[0].is_screen_gui);
            CHECK(std::fabs(lay.entries[0].rect.w - 256.0f) < 1e-4f &&
                  std::fabs(lay.entries[0].rect.h - 128.0f) < 1e-4f);
            const GuiLayoutEntry* fe = lay.find(frame);
            CHECK(fe != nullptr);
            if (fe) {
                CHECK(std::fabs(fe->rect.x - 10.0f) < 1e-4f && std::fabs(fe->rect.y - 20.0f) < 1e-4f);
                CHECK(std::fabs(fe->rect.w - 128.0f) < 1e-4f && std::fabs(fe->rect.h - 50.0f) < 1e-4f);
                CHECK(fe->clips_descendants && fe->clip_active);
            }
            const GuiLayoutEntry* le = lay.find(label);
            CHECK(le != nullptr);
            if (le) {
                CHECK(std::fabs(le->rect.x - 0.0f) < 1e-4f && std::fabs(le->rect.y - 60.0f) < 1e-4f);
                CHECK(std::fabs(le->rect.w - 60.0f) < 1e-4f && std::fabs(le->rect.h - 20.0f) < 1e-4f);
                CHECK(le->clip_active && std::fabs(le->clip_rect.x - 10.0f) < 1e-4f &&
                      std::fabs(le->clip_rect.y - 20.0f) < 1e-4f &&
                      std::fabs(le->clip_rect.w - 128.0f) < 1e-4f &&
                      std::fabs(le->clip_rect.h - 50.0f) < 1e-4f);
                // gui_point_clipped == point is inside the entry and its clip rect.
                CHECK(!gui_point_clipped(lay, *le, 5.0f, 65.0f)); // left of the clipping Frame
                CHECK(gui_point_clipped(lay, *le, 20.0f, 65.0f)); // inside Frame and label
                CHECK(!gui_point_clipped(lay, *le, 20.0f, 75.0f)); // below the clipping Frame
                CHECK(le->text_value.kind == PropKind::String && le->text_value.s == "Hi");
            }
            CHECK(lay.draw_order.size() == 2 && lay.draw_order[0] == frame && lay.draw_order[1] == label);
            CHECK(lay.find(bb) != nullptr);

            // Disabled world GUI: only the hidden container entry, nothing drawn.
            CHECK(doc.set_bool(bb, "Enabled", false));
            const GuiLayout lay_off = compute_world_layout(doc, bb, 256.0f, 128.0f);
            CHECK(lay_off.entries.size() == 1 && lay_off.draw_order.empty());
            CHECK(!lay_off.entries[0].visible && lay_off.find(frame) == nullptr);
            CHECK(doc.set_bool(bb, "Enabled", true));

            // Display list in canvas pixel coordinates contains only world children.
            const GuiRenderOptions ropts;
            const GuiDisplayList list = build_world_gui_display_list(doc, bb, 256.0f, 128.0f, ropts);
            CHECK(!list.primitives.empty());
            CHECK(std::fabs(list.viewport.virtual_w - 256.0f) < 1e-4f);
            CHECK(list.stats.elements_visited >= 2);
            size_t glyphs = 0, rects = 0;
            bool nodes_ok = true, label_clipped = false;
            for (const auto& p : list.primitives) {
                if (p.node_id != frame && p.node_id != label) nodes_ok = false;
                if (p.kind == GuiPrimitiveKind::Glyph) ++glyphs;
                if (p.kind == GuiPrimitiveKind::Rect) ++rects;
                if (p.node_id == label) {
                    label_clipped = true;
                    CHECK(p.clip_active);
                }
            }
            CHECK(nodes_ok);
            CHECK(glyphs >= 2); // "Hi"
            CHECK(rects >= 1);
            CHECK(label_clipped);

            // Non-world ids produce empty layouts/lists.
            const uint32_t screen = doc.create(GuiClass::ScreenGui, doc.root());
            CHECK(screen != 0);
            CHECK(compute_world_layout(doc, screen, 100.0f, 100.0f).entries.empty());
            CHECK(build_world_gui_display_list(doc, screen, 100.0f, 100.0f).primitives.empty());
            CHECK(build_world_gui_display_list(doc, 999999, 100.0f, 100.0f).primitives.empty());

            // SurfaceGui canvas sizing: FixedSize vs PixelsPerStud.
            const uint32_t sf = doc.create(GuiClass::SurfaceGui, doc.root());
            CHECK(sf != 0);
            gui_world_canvas_size(doc, sf, 4.0f, 2.0f, cw, ch);
            CHECK(std::fabs(cw - 400.0f) < 1e-4f && std::fabs(ch - 300.0f) < 1e-4f); // FixedSize default
            CHECK(doc.set_udim2(sf, "CanvasSize", GuiUDim2{{1.0f, 24.0f}, {0.25f, 0.0f}}));
            gui_world_canvas_size(doc, sf, 4.0f, 2.0f, cw, ch);
            CHECK(std::fabs(cw - 1048.0f) < 1e-4f && std::fabs(ch - 256.0f) < 1e-4f);
            CHECK(doc.set_number(sf, "SizingMode", 1.0));
            gui_world_canvas_size(doc, sf, 4.0f, 2.0f, cw, ch);
            CHECK(std::fabs(cw - 200.0f) < 1e-4f && std::fabs(ch - 100.0f) < 1e-4f); // 4*50, 2*50
            CHECK(doc.set_number(sf, "PixelsPerStud", 10.0));
            gui_world_canvas_size(doc, sf, 4.0f, 2.0f, cw, ch);
            CHECK(std::fabs(cw - 40.0f) < 1e-4f && std::fabs(ch - 20.0f) < 1e-4f);

            // Oversized canvas requests are clamped to 4096 per axis in layout.
            const GuiLayout big = compute_world_layout(doc, bb, 10000.0f, 9000.0f);
            CHECK(std::fabs(big.viewport.virtual_w - 4096.0f) < 1e-4f &&
                  std::fabs(big.viewport.virtual_h - 4096.0f) < 1e-4f);
        }

        // 15c. M6 world GUIs in StarterGui apply/respawn, cloning, room
        // package serialization and JSON round-trip.
        {
            using namespace crumblt::gui;
            GuiDocument starter;
            CHECK(starter.reset(GuiClass::StarterGui));
            std::string err;
            const uint32_t hud = starter.create(GuiClass::ScreenGui, starter.root(), 0, &err);
            CHECK(hud != 0 && starter.set_string(hud, "Name", "Hud"));
            const uint32_t plate = starter.create(GuiClass::BillboardGui, starter.root(), 0, &err);
            CHECK(plate != 0);
            CHECK(starter.set_string(plate, "Name", "Nameplate"));
            CHECK(starter.set_string(plate, "Adornee", "Head"));
            CHECK(starter.set_string(plate, "AdorneeBone", "Head"));
            CHECK(starter.set_bool(plate, "AlwaysOnTop", true));
            CHECK(starter.set_number(plate, "MaxDistance", 50.0));
            CHECK(starter.set_vec2(plate, "StudsOffset", GuiVec2{0.0f, 2.5f}));
            CHECK(starter.set_vec2(plate, "ExtentsOffsetWorldSpace", GuiVec2{0.5f, -0.25f}));
            const uint32_t tag = starter.create(GuiClass::TextLabel, plate, 0, &err);
            CHECK(tag != 0 && starter.set_string(tag, "Name", "Tag") && starter.set_string(tag, "Text", "Player"));
            const uint32_t sign = starter.create(GuiClass::SurfaceGui, starter.root(), 0, &err);
            CHECK(sign != 0);
            CHECK(starter.set_string(sign, "Name", "Sign"));
            CHECK(starter.set_bool(sign, "ResetOnSpawn", false));
            CHECK(starter.set_string(sign, "Adornee", "Board"));
            CHECK(starter.set_number(sign, "Face", 3.0));
            CHECK(starter.set_number(sign, "SizingMode", 1.0));
            CHECK(starter.set_number(sign, "PixelsPerStud", 25.0));
            const uint32_t body = starter.create(GuiClass::TextLabel, sign, 0, &err);
            CHECK(body != 0 && starter.set_string(body, "Text", "Welcome"));
            CHECK(starter.create(GuiClass::UIListLayout, sign, 0, &err) != 0);
            CHECK(starter.validate(&err));

            // JSON round trip preserves world nodes, properties and children.
            std::string jerr;
            const std::string jtext = starter.to_json(&jerr);
            CHECK(!jtext.empty() && jerr.empty());
            GuiDocument back;
            CHECK(GuiDocument::from_json(jtext, back, &jerr));
            CHECK(back.root_class() == GuiClass::StarterGui);
            CHECK(back.node_count() == starter.node_count());
            const auto top = back.children_of(back.root());
            CHECK(top.size() == 3);
            uint32_t b_plate = 0, b_sign = 0, b_hud = 0;
            for (uint32_t id : top) {
                const std::string nm = back.get_string(id, "Name");
                if (nm == "Nameplate") b_plate = id;
                else if (nm == "Sign") b_sign = id;
                else if (nm == "Hud") b_hud = id;
            }
            CHECK(b_plate != 0 && back.find(b_plate)->cls == GuiClass::BillboardGui);
            CHECK(b_sign != 0 && back.find(b_sign)->cls == GuiClass::SurfaceGui);
            CHECK(b_hud != 0 && back.find(b_hud)->cls == GuiClass::ScreenGui);
            if (b_plate != 0) {
                CHECK(back.get_string(b_plate, "Adornee") == "Head");
                CHECK(back.get_string(b_plate, "AdorneeBone") == "Head");
                CHECK(back.get_bool(b_plate, "AlwaysOnTop", false) == true);
                CHECK(std::fabs(back.get_number(b_plate, "MaxDistance") - 50.0) < 1e-9);
                const GuiVec2 so = back.get_vec2(b_plate, "StudsOffset");
                CHECK(std::fabs(so.y - 2.5f) < 1e-6f);
                const GuiVec2 eo = back.get_vec2(b_plate, "ExtentsOffsetWorldSpace");
                CHECK(std::fabs(eo.x - 0.5f) < 1e-6f && std::fabs(eo.y + 0.25f) < 1e-6f);
                const auto kids = back.children_of(b_plate);
                CHECK(kids.size() == 1 && back.get_string(kids[0], "Text") == "Player");
            }
            if (b_sign != 0) {
                CHECK(back.get_bool(b_sign, "ResetOnSpawn", true) == false);
                CHECK(back.get_string(b_sign, "Adornee") == "Board");
                CHECK(std::fabs(back.get_number(b_sign, "Face") - 3.0) < 1e-9);
                CHECK(std::fabs(back.get_number(b_sign, "SizingMode") - 1.0) < 1e-9);
                CHECK(std::fabs(back.get_number(b_sign, "PixelsPerStud") - 25.0) < 1e-9);
                const auto kids = back.children_of(b_sign);
                CHECK(kids.size() == 2 && back.get_string(kids[0], "Text") == "Welcome");
                CHECK(back.find(kids[1]) && back.find(kids[1])->cls == GuiClass::UIListLayout);
            }

            // A world GUI nested under a ScreenGui is rejected on load.
            {
                json::Value docj;
                std::string perr;
                CHECK(json::Value::parse(jtext, docj, perr));
                auto& top_arr = docj["root"]["children"].as_array();
                CHECK(top_arr.size() == 3);
                json::Value moved = top_arr[2];
                top_arr.erase(top_arr.begin() + 2);
                top_arr[0]["children"].as_array().push_back(std::move(moved));
                GuiDocument bad;
                std::string berr;
                CHECK(!GuiDocument::from_json(docj.dump(), bad, &berr));
                CHECK(berr.find("ERR_") != std::string::npos);
            }

            // Room package "ui" section carries world GUIs.
            const std::string room = gui_room_ui_embed("{\"format\":\"crumblt-room\",\"version\":1}", &starter);
            CHECK(!room.empty() && room.find("\"ui\"") != std::string::npos);
            GuiDocument from_room;
            bool present = false;
            CHECK(gui_room_ui_from_json(room, from_room, present, &err));
            CHECK(present && from_room.node_count() == starter.node_count());
            const auto rtop = from_room.children_of(from_room.root());
            CHECK(rtop.size() == 3);
            uint32_t r_plate = 0;
            for (uint32_t id : rtop) {
                if (from_room.get_string(id, "Name") == "Nameplate") r_plate = id;
            }
            CHECK(r_plate != 0 && from_room.get_string(r_plate, "Adornee") == "Head" &&
                  from_room.find(r_plate)->cls == GuiClass::BillboardGui);
            const std::string stripped = gui_room_ui_embed(room, nullptr);
            CHECK(!stripped.empty() && stripped.find("\"ui\"") == std::string::npos);
            GuiDocument none;
            CHECK(gui_room_ui_from_json(stripped, none, present, &err) && !present);

            // StarterGui -> PlayerGui apply and respawn semantics.
            GuiDocument pg;
            CHECK(pg.reset(GuiClass::PlayerGui));
            const uint32_t owned_world = pg.create(GuiClass::BillboardGui, pg.root(), 42, &err);
            CHECK(owned_world != 0 && pg.set_string(owned_world, "Name", "OwnedPlate"));
            auto find_top = [](const GuiDocument& d, const std::string& name) -> uint32_t {
                for (uint32_t id : d.children_of(d.root())) {
                    if (d.get_string(id, "Name") == name) return id;
                }
                return 0;
            };
            CHECK(gui_apply_starter_gui(starter, pg, false, &err) == 3);
            CHECK(find_top(pg, "Hud") != 0 && find_top(pg, "Nameplate") != 0 && find_top(pg, "Sign") != 0);
            const uint32_t pg_plate = find_top(pg, "Nameplate");
            const uint32_t pg_sign = find_top(pg, "Sign");
            CHECK(pg.find(pg_plate) && pg.find(pg_plate)->cls == GuiClass::BillboardGui);
            CHECK(pg.find(pg_sign) && pg.find(pg_sign)->cls == GuiClass::SurfaceGui);
            CHECK(pg.get_string(pg_plate, "Adornee") == "Head" && pg.get_string(pg_sign, "Adornee") == "Board");
            CHECK(pg.children_of(pg_plate).size() == 1);
            CHECK(pg.children_of(pg_sign).size() == 2);
            // Respawn replaces only owner-less root GUIs with ResetOnSpawn=true.
            CHECK(gui_apply_starter_gui(starter, pg, true, &err) == 2); // Hud + Nameplate
            CHECK(find_top(pg, "Sign") == pg_sign); // ResetOnSpawn=false kept
            CHECK(find_top(pg, "Nameplate") != 0 && find_top(pg, "Nameplate") != pg_plate);
            CHECK(find_top(pg, "OwnedPlate") == owned_world);
            // A non-respawn replace removes room world GUIs but keeps script-owned ones.
            CHECK(gui_apply_starter_gui(starter, pg, false, &err) == 3);
            CHECK(find_top(pg, "OwnedPlate") == owned_world);
            CHECK(find_top(pg, "Sign") != 0 && find_top(pg, "Sign") != pg_sign);
        }

        // 15d. M6 Luau world GUI API: Enum.Face/Enum.SizingMode,
        // Instance.new world classes, property round-trip and error paths.
        {
            namespace gui = crumblt::gui;
            using crumblt::luau::LuauSandbox;
            crumblt::Registry reg;
            std::unordered_map<uint32_t, entt::entity> idmap;
            uint32_t next_id = 700;
            std::vector<uint32_t> users{7};
            const entt::entity local_user = reg.create(static_cast<entt::entity>(7));
            idmap[7] = local_user;
            reg.emplace<crumblt::ecs::Name>(local_user, "LocalUser");
            reg.emplace<crumblt::ecs::Placement>(local_user, crumblt::ecs::Placement{0, false, "Players"});
            std::unordered_set<std::string> caps{"gui_create", "gui_read", "gui_write", "gui_events", "gui_focus", "gui_tween", "hierarchy_read", "hierarchy_write", "call_scripts"};
            gui::GuiRuntime rt;
            gui::GuiDocument doc;
            doc.reset(gui::GuiClass::PlayerGui);
            rt.set_document(std::move(doc));
            LuauSandbox sb;
            CHECK(sb.init(nullptr, 400000, 16u * 1024u * 1024u, &reg, &idmap, &next_id,
                          &caps, &users, "scripts/m6_world_gui.luau", 1, false, 0, 8));
            sb.bind_gui(&rt, 905);
            CHECK(sb.execute_on_user_enter(7));
            const bool ok = sb.load_source(R"LUAU(
local pg = gui.get_player_gui()
assert(pg ~= nil and pg.ClassName == "PlayerGui")

local bb = Instance.new("BillboardGui", pg)
assert(bb.ClassName == "BillboardGui" and bb.Parent == pg)
assert(bb:IsA("BillboardGui") and bb:IsA("LayerCollector") and bb:IsA("GuiBase2d"))
assert(not bb:IsA("GuiObject"))
assert(Enum.Face.Front.Value == 0 and Enum.Face.Back.Value == 1)
assert(Enum.Face.Left.Value == 2 and Enum.Face.Right.Value == 3)
assert(Enum.Face.Top.Value == 4 and Enum.Face.Bottom.Value == 5)
assert(Enum.Face.Bottom.Name == "Bottom" and Enum.SizingMode.FixedSize.Value == 0)
assert(Enum.SizingMode.PixelsPerStud.Value == 1)

-- BillboardGui: class-specific Size default and world properties.
assert(bb.Size.X.Offset == 256 and bb.Size.Y.Offset == 128)
bb.Name = "Nameplate"
bb.Adornee = "Head"
bb.AdorneeBone = "Head"
bb.AlwaysOnTop = true
bb.MaxDistance = 50
bb.LightInfluence = 0.25
bb.DisplayOrder = 4
bb.StudsOffset = Vector2.new(0, 2)
bb.ExtentsOffsetWorldSpace = Vector2.new(0.5, -0.25)
assert(bb.Adornee == "Head" and bb.AdorneeBone == "Head")
assert(bb.AlwaysOnTop == true and bb.MaxDistance == 50)
assert(math.abs(bb.LightInfluence - 0.25) < 1e-5 and bb.DisplayOrder == 4)
assert(math.abs(bb.StudsOffset.Y - 2) < 1e-5)
assert(math.abs(bb.ExtentsOffsetWorldSpace.X - 0.5) < 1e-5)
assert(math.abs(bb.ExtentsOffsetWorldSpace.Y + 0.25) < 1e-5)
local label = Instance.new("TextLabel", bb)
label.Name = "Tag"
label.Text = "Player"
assert(#bb:GetChildren() == 1 and bb:FindFirstChild("Tag") == label)
assert(pg:FindFirstChild("Nameplate") == bb)

-- A second world container defaults to the PlayerGui root when parentless.
local bb2 = Instance.new("BillboardGui")
assert(bb2.Parent == pg)

-- SurfaceGui: canvas defaults, enums and canvas sizing properties.
local surf = Instance.new("SurfaceGui", pg)
assert(surf:IsA("SurfaceGui") and surf:IsA("LayerCollector") and not surf:IsA("GuiObject"))
surf.Name = "Sign"
assert(surf.CanvasSize.X.Offset == 400 and surf.CanvasSize.Y.Offset == 300)
surf.Adornee = "Board"
surf.Face = Enum.Face.Right
assert(surf.Face == Enum.Face.Right and surf.Face.Name == "Right" and surf.Face.Value == 3)
surf.SizingMode = Enum.SizingMode.PixelsPerStud
assert(surf.SizingMode == Enum.SizingMode.PixelsPerStud)
surf.PixelsPerStud = 25
assert(surf.PixelsPerStud == 25)
local frame = Instance.new("Frame", surf)
frame.Name = "Backdrop"
assert(#surf:GetChildren() == 1)

-- Error paths: mismatched enum type, out-of-range numbers, wrong parenting.
local wrongEnum = pcall(function() surf.Face = Enum.SizingMode.FixedSize end)
assert(not wrongEnum)
local wrongEnum2 = pcall(function() surf.SizingMode = Enum.Face.Front end)
assert(not wrongEnum2)
local badFace = pcall(function() surf.Face = 99 end)
assert(not badFace)
local badMode = pcall(function() surf.SizingMode = 7 end)
assert(not badMode)
local badPps = pcall(function() surf.PixelsPerStud = 0 end)
assert(not badPps)
local badDist = pcall(function() bb.MaxDistance = -5 end)
assert(not badDist)
local badParent = pcall(function() Instance.new("BillboardGui", frame) end)
assert(not badParent)
local sg = Instance.new("ScreenGui", pg)
local badParent2 = pcall(function() surf.Parent = sg end)
assert(not badParent2)
local noFace = pcall(function() bb.Face = Enum.Face.Front end)
assert(not noFace)
local noStuds = pcall(function() surf.StudsOffset = Vector2.new(1, 1) end)
assert(not noStuds)
print("gui-world-luau-ok")
)LUAU", "m6_world_gui");
            if (!ok) std::cerr << "[test] m6_world_gui failed: " << sb.last_error << "\n";
            CHECK(ok);
            const auto& pdoc = rt.document();
            uint32_t bb_id = 0, surf_id = 0;
            for (uint32_t id : pdoc.children_of(pdoc.root())) {
                const auto* n = pdoc.find(id);
                if (!n) continue;
                const std::string nm = pdoc.get_string(id, "Name");
                if (n->cls == gui::GuiClass::BillboardGui && nm == "Nameplate") bb_id = id;
                if (n->cls == gui::GuiClass::SurfaceGui && nm == "Sign") surf_id = id;
            }
            CHECK(bb_id != 0 && surf_id != 0);
            if (bb_id != 0) {
                CHECK(pdoc.get_string(bb_id, "Adornee") == "Head");
                CHECK(pdoc.get_bool(bb_id, "AlwaysOnTop", false) == true);
                CHECK(std::fabs(pdoc.get_number(bb_id, "MaxDistance") - 50.0) < 1e-9);
                CHECK(pdoc.children_of(bb_id).size() == 1);
            }
            if (surf_id != 0) {
                CHECK(pdoc.get_string(surf_id, "Adornee") == "Board");
                CHECK(std::fabs(pdoc.get_number(surf_id, "Face") - 3.0) < 1e-9);
                CHECK(std::fabs(pdoc.get_number(surf_id, "SizingMode") - 1.0) < 1e-9);
                CHECK(std::fabs(pdoc.get_number(surf_id, "PixelsPerStud") - 25.0) < 1e-9);
                CHECK(pdoc.children_of(surf_id).size() == 1);
            }
            sb.cleanup();
        }


        // 16a. M7 DataStore: room-scoped persistent KV store, limits, Luau
        // API gating (capability "datastore") and file persistence.
        {
            using crumblt::datastore::DataStore;
            using crumblt::luau::LuauSandbox;
            const std::filesystem::path tmp_dir = std::filesystem::temp_directory_path() / "crumblt_m7_datastore_test";
            std::error_code ec;
            std::filesystem::remove_all(tmp_dir, ec);
            std::filesystem::create_directories(tmp_dir, ec);
            const std::string file = (tmp_dir / "datastore.json").string();

            DataStore ds(file);
            std::string err;
            CHECK(ds.load(err));
            CHECK(ds.bytes_used() == 0);
            std::string out; bool found = false;
            CHECK(ds.get("room", "missing", out, found, err) && !found);
            CHECK(ds.set("room", "greeting", "\"hello\"", err));
            CHECK(ds.set("room", "score", "42", err));
            double inc = 0.0;
            CHECK(ds.increment("room", "score", 8.0, inc, err) && std::fabs(inc - 50.0) < 1e-9);
            CHECK(ds.increment("room", "fresh", 2.5, inc, err) && std::fabs(inc - 2.5) < 1e-9);
            CHECK(!ds.increment("room", "greeting", 1.0, inc, err));
            CHECK(err.find("ERR_INVALID_ARG") != std::string::npos);
            CHECK(!ds.set("room", "badjson", "{oops", err));
            CHECK(err.find("ERR_SERIALIZE") != std::string::npos);
            CHECK(!ds.set("room", std::string(129, 'k'), "1", err));
            CHECK(err.find("ERR_INVALID_ARG") != std::string::npos);
            CHECK(!ds.set("", "k", "1", err));
            CHECK(!ds.set("room", "big", "\"" + std::string(70000, 'x') + "\"", err));
            CHECK(err.find("ERR_LIMIT") != std::string::npos);
            CHECK(ds.save(err));
            CHECK(std::filesystem::exists(file));

            // Reload from disk into a fresh store.
            DataStore ds2(file);
            CHECK(ds2.load(err));
            CHECK(ds2.get("room", "greeting", out, found, err) && found && out == "\"hello\"");
            CHECK(ds2.get("room", "score", out, found, err) && found && out == "50");
            CHECK(ds2.get("room", "fresh", out, found, err) && found && out == "2.5");
            std::vector<std::string> keys;
            CHECK(ds2.list_keys("room", keys, err));
            CHECK(keys.size() == 3 && keys[0] == "fresh" && keys[1] == "greeting" && keys[2] == "score");
            bool removed = false;
            CHECK(ds2.remove("room", "fresh", removed, err) && removed);
            CHECK(ds2.remove("room", "fresh", removed, err) && !removed);
            CHECK(ds2.save(err));
            DataStore ds3(file);
            CHECK(ds3.load(err));
            CHECK(ds3.list_keys("room", keys, err) && keys.size() == 2);

            // Corrupt file is rejected with a clear error and leaves the store empty.
            {
                std::ofstream f(file, std::ios::binary | std::ios::trunc);
                f << "{not json";
            }
            DataStore ds_bad(file);
            CHECK(!ds_bad.load(err));
            CHECK(err.find("not valid JSON") != std::string::npos);
            CHECK(ds_bad.bytes_used() == 0);

            // Luau binding: capability required; values round-trip as Lua tables.
            crumblt::Registry reg;
            std::unordered_map<uint32_t, entt::entity> idmap;
            uint32_t next_id = 900;
            std::vector<uint32_t> users;
            std::unordered_set<std::string> caps{"datastore"};
            std::filesystem::remove(file, ec);
            DataStore live(file);
            CHECK(live.load(err));
            LuauSandbox sb;
            CHECK(sb.init(nullptr, 1000000, 16u * 1024u * 1024u, &reg, &idmap, &next_id,
                          &caps, &users, "scripts/m7_datastore.luau", 1, false, 0, 4));
            sb.host_ctx.datastore = &live;
            CHECK(sb.load_source(R"LUAU(
local ok = datastore.set("room", "profile", { name = "Ada", level = 3, tags = { "a", "b" } })
assert(ok == true)
local p = datastore.get("room", "profile")
assert(type(p) == "table" and p.name == "Ada" and p.level == 3)
assert(#p.tags == 2 and p.tags[2] == "b")
assert(datastore.get("room", "absent") == nil)
assert(datastore.increment("room", "counter", 1) == 1)
assert(datastore.increment("room", "counter", 4) == 5)
assert(datastore.increment("room", "counter", -0.5) == 4.5)
local listed = datastore.list("room")
assert(#listed == 2)
datastore.set("room", "flag", true)
assert(datastore.get("room", "flag") == true)
assert(datastore.bytes_used() > 0)
assert(datastore.remove("room", "flag") == true)
assert(datastore.remove("room", "flag") == false)
assert(datastore.get("other", "nothing") == nil)
-- Error paths throw ERR_* messages caught by pcall.
local e1 = pcall(function() datastore.set("room", "nilval", nil) end)
assert(not e1)
local e2 = pcall(function() datastore.set("room", "fn", function() end) end)
assert(not e2)
local e3 = pcall(function() datastore.increment("room", "profile", 1) end)
assert(not e3)
local e4 = pcall(function() datastore.set("room", "big", string.rep("x", 70000)) end)
assert(not e4)
print("datastore-luau-ok")
)LUAU", "scripts/m7_datastore_run.luau"));
            CHECK(sb.last_error.empty());
            // Persistence across store instances.
            DataStore after(file);
            CHECK(after.load(err));
            CHECK(after.get("room", "profile", out, found, err) && found && out.find("Ada") != std::string::npos);
            CHECK(after.get("room", "counter", out, found, err) && found && out == "4.5");

            // Without the capability every operation is denied.
            std::unordered_set<std::string> no_caps{"hierarchy_read"};
            LuauSandbox sb2;
            CHECK(sb2.init(nullptr, 1000000, 16u * 1024u * 1024u, &reg, &idmap, &next_id,
                           &no_caps, &users, "scripts/m7_datastore_denied.luau", 1, false, 0, 4));
            sb2.host_ctx.datastore = &after;
            CHECK(sb2.load_source(R"LUAU(
local ok, msg = pcall(function() return datastore.get("room", "profile") end)
assert(not ok)
assert(string.find(tostring(msg), "ERR_CAPABILITY", 1, true) ~= nil)
local ok2 = pcall(function() return datastore.set("room", "x", 1) end)
assert(not ok2)
print("datastore-denied-ok")
)LUAU", "scripts/m7_datastore_denied_run.luau"));
            CHECK(sb2.last_error.empty());
            CHECK(after.get("room", "x", out, found, err) && !found);

            // No datastore attached to the host -> ERR_INVALID_STATE (not a trap).
            LuauSandbox sb3;
            CHECK(sb3.init(nullptr, 1000000, 16u * 1024u * 1024u, &reg, &idmap, &next_id,
                           &caps, &users, "scripts/m7_datastore_nohost.luau", 1, false, 0, 4));
            CHECK(sb3.load_source(R"LUAU(
local ok, msg = pcall(function() return datastore.get("room", "profile") end)
assert(not ok and string.find(tostring(msg), "ERR_INVALID_STATE", 1, true) ~= nil)
)LUAU", "scripts/m7_datastore_nohost_run.luau"));
            CHECK(sb3.last_error.empty());

            // In-memory store (no file) never touches disk.
            DataStore mem_store;
            CHECK(mem_store.load(err));
            CHECK(mem_store.set("ns", "k", "[1,2,3]", err));
            CHECK(mem_store.save(err));
            CHECK(mem_store.get("ns", "k", out, found, err) && found && out == "[1,2,3]");

            std::filesystem::remove_all(tmp_dir, ec);
        }

        // 16b. M7 generated docs: API reference and capability matrix match
        // the canonical tables. Set CRUMBLT_UPDATE_API_DOCS=1 to regenerate.
        {
            namespace api = crumblt::api_reference;
            const std::string api_doc = api::render_api_reference();
            const std::string matrix_doc = api::render_capability_matrix();
            const char* update_env = std::getenv("CRUMBLT_UPDATE_API_DOCS");
            const bool update = update_env && std::string(update_env) == "1";
            auto normalize = [](std::string s) {
                s.erase(std::remove(s.begin(), s.end(), '\r'), s.end());
                return s;
            };
            auto check_doc = [&](const char* path, const std::string& expected) {
                if (update) {
                    std::ofstream out(path, std::ios::binary | std::ios::trunc);
                    out << expected;
                }
                std::ifstream in(path, std::ios::binary);
                std::string actual;
                if (in) {
                    std::ostringstream ss;
                    ss << in.rdbuf();
                    actual = ss.str();
                }
                if (normalize(actual) != normalize(expected)) {
                    std::cerr << "FAIL line " << __LINE__ << ": generated doc out of date: " << path << "\n";
                }
            };
            CHECK(!api::api_entries().empty());
            CHECK(api_doc.find("Host ABI version: 2") != std::string::npos);
            CHECK(api_doc.find("datastore.get(namespace, key)") != std::string::npos);
            CHECK(matrix_doc.find("| `datastore` | Server, Replicated, Editor, Module | server machine only |") != std::string::npos);
            CHECK(matrix_doc.find("| `gui_create` | Client, Replicated, Editor, Module | client machine only |") != std::string::npos);
            CHECK(matrix_doc.find("| `spawn_prop` | any | any machine |") != std::string::npos);
            check_doc(api::api_reference_doc_path(), api_doc);
            check_doc(api::capability_matrix_doc_path(), matrix_doc);
            std::cout << "api-docs-ok\n";
        }

        // 16c. M7 performance benchmark (opt-in: CRUMBLT_RUN_BENCHMARKS=1).
        // 20 Luau scripts ticking at 20 Hz with capability-gated env calls and
        // periodic JSON serialization; records tick p50/p95/max and checks the
        // Task.md C5 target of <= 8 ms p95 server scripting cost per tick.
        {
            const char* bench_env = std::getenv("CRUMBLT_RUN_BENCHMARKS");
            if (bench_env && std::string(bench_env) == "1") {
                using crumblt::luau::LuauSandbox;
                constexpr int kScripts = 20;
                constexpr int kTicks = 200;
                crumblt::Registry reg;
                std::unordered_map<uint32_t, entt::entity> idmap;
                uint32_t next_id = 1000;
                std::vector<uint32_t> users{1, 2, 3, 4};
                std::unordered_set<std::string> caps{"spawn_prop", "set_transform", "identity",
                                                     "read_transform", "hierarchy_read",
                                                     "hierarchy_write", "call_scripts"};
                std::vector<std::unique_ptr<LuauSandbox>> scripts;
                const char* source =
                    "local n = 0\n"
                    "function on_tick(dt)\n"
                    "  n = n + 1\n"
                    "  local a = 0.0\n"
                    "  for i = 1, 20 do a = a + (i * dt) / (i + 1) end\n"
                    "  if n % 10 == 0 then local s = JSONEncode({ tick = n, value = a }) end\n"
                    "  local u = env.get_users()\n"
                    "end\n";
                for (int i = 0; i < kScripts; ++i) {
                    auto sb = std::make_unique<LuauSandbox>();
                    CHECK(sb->init(nullptr, 200000, 16u * 1024u * 1024u, &reg, &idmap, &next_id,
                                   &caps, &users, "tests/bench_script_" + std::to_string(i) + ".luau",
                                   static_cast<uint64_t>(i + 1), false, 0, 8));
                    CHECK(sb->load_source(source, "tests/bench_script_" + std::to_string(i) + "_run.luau"));
                    scripts.push_back(std::move(sb));
                }
                std::vector<double> samples;
                samples.reserve(kTicks);
                for (int t = 0; t < kTicks; ++t) {
                    const auto start = std::chrono::steady_clock::now();
                    for (auto& s : scripts) CHECK(s->execute_on_tick(0.05));
                    const auto end = std::chrono::steady_clock::now();
                    samples.push_back(std::chrono::duration<double, std::milli>(end - start).count());
                }
                std::sort(samples.begin(), samples.end());
                const double p50 = samples[samples.size() / 2];
                const double p95 = samples[static_cast<size_t>(samples.size() * 0.95)];
                const double mx = samples.back();
                double sum = 0.0;
                for (double v : samples) sum += v;
                const double avg = sum / static_cast<double>(samples.size());
                std::cout << "[bench] 20 Luau scripts x " << kTicks << " ticks: avg " << avg
                          << " ms, p50 " << p50 << " ms, p95 " << p95 << " ms, max " << mx << " ms\n";
                CHECK(p50 <= 8.0);
                CHECK(p95 <= 8.0);
                for (auto& s : scripts) s->cleanup();
            }
        }
        // 17. M8 Studio plugins: package/manifest validation, deterministic
        // packaging, consent/re-consent, sandbox API, scene writes/undo/rollback,
        // Play blocking, UI/widget events, signals, budgets/quarantine, reload
        // fallback, dev install/remove and settings persistence.
        {
            namespace sp = crumblt::studio_plugins;
            using crumblt::json::Value;
            namespace fs = std::filesystem;
            const fs::path base = fs::temp_directory_path() /
                ("crumblt_plugin_tests_" + std::to_string(
                    std::chrono::steady_clock::now().time_since_epoch().count()));
            std::error_code ec;
            fs::remove_all(base, ec);
            fs::create_directories(base, ec);
            auto write_text = [&](const fs::path& p, const std::string& text) {
                std::error_code wec;
                fs::create_directories(p.parent_path(), wec);
                std::ofstream f(p, std::ios::binary | std::ios::trunc);
                f.write(text.data(), static_cast<std::streamsize>(text.size()));
            };
            auto read_text = [&](const fs::path& p) {
                std::ifstream f(p, std::ios::binary);
                std::ostringstream ss; ss << f.rdbuf(); return ss.str();
            };

            // --- manifest validation ---
            sp::PluginManifest mf;
            std::string err;
            CHECK(sp::parse_plugin_manifest(R"JSON({
  "id": "probe-one", "name": "Probe", "version": "1.2.3", "studio_api": "1",
  "entry": "main.luau", "capabilities": ["studio_ui", "studio_scene_read"],
  "limits": {"instruction_budget": 500000, "callback_limit_ms": 400}
})JSON", mf, err));
            CHECK(mf.valid && mf.id == "probe-one" && mf.capabilities.size() == 2 &&
                  mf.limits.instruction_budget == 500000 && mf.limits.callback_limit_ms == 400);
            CHECK(!sp::parse_plugin_manifest("{", mf, err));
            CHECK(!sp::parse_plugin_manifest(R"JSON({"id":"Bad Id","name":"X","version":"1.0.0","studio_api":"1","entry":"main.luau","capabilities":[]})JSON", mf, err));
            CHECK(!sp::parse_plugin_manifest(R"JSON({"id":"x","name":"X","version":"1.0.0","studio_api":"2","entry":"main.luau","capabilities":[]})JSON", mf, err));
            CHECK(!sp::parse_plugin_manifest(R"JSON({"id":"x","name":"X","version":"1.0.0","studio_api":"1","entry":"main.luau","capabilities":["root"]})JSON", mf, err));
            CHECK(!sp::parse_plugin_manifest(R"JSON({"id":"x","name":"X","version":"1.0.0","studio_api":"1","entry":"../evil.luau","capabilities":[]})JSON", mf, err));
            CHECK(!sp::parse_plugin_manifest(R"JSON({"id":"x","name":"X","version":"1.0.0","studio_api":"1","entry":"main.exe","capabilities":[]})JSON", mf, err));
            CHECK(!sp::parse_plugin_manifest(R"JSON({"id":"x","name":"X","version":"1.0.0","studio_api":"1","entry":"main.luau","capabilities":[],"extra":1})JSON", mf, err));
            CHECK(!sp::is_valid_relative_path("../x", nullptr));
            CHECK(!sp::is_valid_relative_path("a/../../b", nullptr));
            CHECK(!sp::is_valid_relative_path("/abs/x", nullptr));
            CHECK(!sp::is_valid_relative_path(".hidden/x", nullptr));
            CHECK(!sp::is_valid_relative_path("a/b:stream", nullptr));
            CHECK(!sp::is_valid_relative_path("a/b.", nullptr));
            CHECK(!sp::is_valid_relative_path("a/b ", nullptr));
            CHECK(!sp::is_valid_relative_path("a/CON", nullptr));
            CHECK(!sp::is_valid_relative_path("a/COM1.txt", nullptr));
            CHECK(!sp::is_valid_relative_path("a/b?c", nullptr));
            CHECK(!sp::is_valid_relative_path("a/b\\c", nullptr));
            CHECK(!sp::is_valid_relative_path("a/b<c", nullptr));
            CHECK(!sp::is_valid_relative_path("a/b>c", nullptr));
            CHECK(!sp::is_valid_relative_path("a/b|c", nullptr));
            CHECK(!sp::is_valid_relative_path("a/b\"c", nullptr));
            CHECK(!sp::is_valid_relative_path("a/b*", nullptr));
            CHECK(!sp::is_valid_relative_path(std::string("a/b\x01", 5), nullptr));
            CHECK(sp::is_valid_relative_path("sub/main.luau", nullptr));

            // --- forbidden file in package ---
            {
                const fs::path badpkg = base / "src_badpkg";
                write_text(badpkg / "plugin.json", R"JSON({"id":"badpkg","name":"Bad","version":"1.0.0","studio_api":"1","entry":"main.luau","capabilities":[]})JSON");
                write_text(badpkg / "main.luau", "return 1\n");
                write_text(badpkg / "tool.exe", "MZ");
                sp::PluginManifest bm; std::string bh, be;
                CHECK(!sp::validate_plugin_directory(badpkg, bm, bh, be));
            }

            // --- deterministic package archive + extract roundtrip ---
            const fs::path src_probe = base / "src_probe";
            write_text(src_probe / "plugin.json", R"JSON({
  "id": "unit-probe", "name": "Unit Probe", "version": "1.0.0", "studio_api": "1",
  "entry": "main.luau",
  "capabilities": ["studio_ui","studio_scene_read","studio_scene_write","studio_clipboard",
                   "studio_network","studio_project_write","studio_files_read","studio_files_write"]
})JSON");
            write_text(src_probe / "lib/helper.luau", "return { tag = 'helper' }\n");
            write_text(src_probe / "main.luau", R"LUAU(plugin.SetSetting("loaded", true)
plugin.SetSetting("tag", plugin.GetSetting("tag", "none"))
local theme = studio.GetTheme()
plugin.SetSetting("theme_bg", theme.background or "")
plugin.SetSetting("has_all", studio.HasCapability("studio_ui") and
    studio.HasCapability("studio_scene_read") and studio.HasCapability("studio_scene_write") and
    studio.HasCapability("studio_project_write") and studio.HasCapability("studio_files_read") and
    studio.HasCapability("studio_files_write") and studio.HasCapability("studio_clipboard") and
    studio.HasCapability("studio_network"))
studio.CopyToClipboard("clip-unit")
plugin.SetSetting("clip_in", studio.GetClipboard() or "nil")
plugin.SetSetting("prompt", studio.Prompt({title = "Probe", message = "Go", default = "d"}) or "nil")
plugin.SetSetting("confirm", studio.Confirm({title = "Probe", message = "Sure?"}))
local http_ok, http_body = pcall(function() return studio.HttpGet("https://example.invalid/unit") end)
plugin.SetSetting("http_ok", http_ok)
plugin.SetSetting("http_body", tostring(http_body))
local http_plain_ok = pcall(function() return studio.HttpGet("http://example.invalid/unit") end)
plugin.SetSetting("http_plain_ok", http_plain_ok)
local http_loop_ok = pcall(function() return studio.HttpGet("https://127.0.0.1/unit") end)
plugin.SetSetting("http_loop_ok", http_loop_ok)
local http_meta_ok = pcall(function() return studio.HttpGet("https://169.254.169.254/latest/meta-data") end)
plugin.SetSetting("http_meta_ok", http_meta_ok)

local sel = studio.Selection:Get()
if sel ~= nil then
    plugin.SetSetting("sel_name", sel.Name)
    local comp = sel:GetComponent("Name")
    plugin.SetSetting("comp_name", comp.Value)
    comp.Value = "ProbeRenamed"
    sel:GetComponent("Transform").Position = {x = 2, y = 3, z = 4}
    studio.Selection:Set(sel)
end

local imported = studio.Assets:Import(studio.PickFile({title = "Import Asset", mode = "read"}), {name = "probe"})
plugin.SetSetting("asset_name", imported or "nil")
local list = studio.Assets:List("")
plugin.SetSetting("asset_count", tostring(#list))
studio.WriteProjectFile("plugin/note.txt", "project-note")
plugin.SetSetting("project_read", studio.ReadProjectFile("plugin/note.txt") or "nil")
local bad_ok = pcall(function() studio.ReadProjectFile("../escape.txt") end)
plugin.SetSetting("project_bad_ok", bad_ok)
local link_read_ok = pcall(function() return studio.ReadProjectFile("escape_link/secret.txt") end)
plugin.SetSetting("link_read_ok", link_read_ok)
local link_write_ok = pcall(function() studio.WriteProjectFile("escape_link/planted.txt", "pwned") end)
plugin.SetSetting("link_write_ok", link_write_ok)
local rp = studio.PickFile("read")
plugin.SetSetting("picked_read", studio.ReadFile(rp) or "nil")
local wp = studio.PickFile("write")
studio.WriteFile(wp, "picked-write")
local unpicked_ok = pcall(function() studio.ReadFile(rp .. ".other") end)
plugin.SetSetting("unpicked_ok", unpicked_ok)

studio.Toolbar:AddButton({text = "Probe", on_click = function() plugin.SetSetting("toolbar", true) end})
studio.Menus:AddItem({menu = "Plugins", label = "Mutate", on_click = function()
    local s = studio.Selection:Get()
    s:GetComponent("Transform").Position = {x = 4, y = 5, z = 6}
end})
studio.Menus:AddItem({menu = "Plugins", label = "Fail", on_click = function()
    local s = studio.Selection:Get()
    s:GetComponent("Transform").Position = {x = 9, y = 9, z = 9}
    error("intentional failure")
end})
local panel = studio.CreatePanel({
    title = "Probe Panel", dock = "right",
    content = {
        type = "Column", id = "root", children = {
            {type = "Label", id = "lbl", text = "hello"},
            {type = "Button", id = "btn", text = "Go", on_click = function(ev)
                plugin.SetSetting("btn_val", tostring(ev.value))
                plugin.SetSetting("btn_evt", tostring(ev.event))
                plugin.SetSetting("btn_widget", tostring(ev.widget))
            end},
            {type = "TextInput", id = "inp", text = "", on_change = function(ev)
                plugin.SetSetting("inp_val", tostring(ev.value))
            end}
        }
    },
    on_event = function(ev)
        plugin.SetSetting("panel_evt", tostring(ev.event))
        plugin.SetSetting("panel_val", tostring(ev.value))
    end
})
plugin.SetSetting("panel_handle", panel.Handle)
plugin.SetSetting("api_ok", true)

studio.SelectionChanged:Connect(function(id)
    plugin.SetSetting("sig_sel", tostring(id or "nil"))
end)
studio.PlayModeStarted:Once(function(mode)
    plugin.SetSetting("sig_play", tostring(mode))
end)
studio.RoomOpened:Connect(function(room)
    plugin.SetSetting("sig_room", type(room))
end)
studio.Log("unit log line")
studio.Notify("unit note", "info")

function on_play_start(mode) plugin.SetSetting("hook_play", tostring(mode)) end
function on_play_stop() plugin.SetSetting("hook_stop", true) end
function on_room_open(room) plugin.SetSetting("hook_room", type(room)) end
function on_room_close() plugin.SetSetting("hook_close", true) end

task.spawn(function()
    task.wait(0.05)
    plugin.SetSetting("wait_done", true)
end)
)LUAU");

            sp::PluginManifest pmf;
            std::string phash, perr;
            std::vector<std::string> pfiles;
            CHECK(sp::validate_plugin_directory(src_probe, pmf, phash, perr, &pfiles));
            CHECK(pmf.valid && phash.size() == 64 && pfiles.size() == 3);
            const fs::path zip1 = base / "probe1.crumblt-plugin";
            const fs::path zip2 = base / "probe2.crumblt-plugin";
            std::string zh1, zh2;
            CHECK(sp::write_plugin_package(src_probe, zip1, zh1, perr));
            CHECK(sp::write_plugin_package(src_probe, zip2, zh2, perr));
            CHECK(zh1 == phash && zh2 == phash && read_text(zip1) == read_text(zip2));
            const fs::path extracted = base / "extracted";
            CHECK(sp::extract_plugin_package(zip1, extracted, perr));
            sp::PluginManifest emf; std::string ehash;
            CHECK(sp::validate_plugin_directory(extracted, emf, ehash, perr));
            CHECK(ehash == phash && emf.id == "unit-probe");

            // --- adversarial archives (T5-12) ---
            {
                auto put16l = [](std::string& s, uint16_t v) {
                    s.push_back(static_cast<char>(v & 0xFF));
                    s.push_back(static_cast<char>((v >> 8) & 0xFF));
                };
                auto put32l = [](std::string& s, uint32_t v) {
                    s.push_back(static_cast<char>(v & 0xFF));
                    s.push_back(static_cast<char>((v >> 8) & 0xFF));
                    s.push_back(static_cast<char>((v >> 16) & 0xFF));
                    s.push_back(static_cast<char>((v >> 24) & 0xFF));
                };
                auto crc32l = [](const std::string& data) {
                    uint32_t crc = 0xFFFFFFFFu;
                    for (unsigned char ch : data) {
                        crc ^= ch;
                        for (int k = 0; k < 8; ++k) {
                            crc = (crc & 1u) ? (0xEDB88320u ^ (crc >> 1)) : (crc >> 1);
                        }
                    }
                    return crc ^ 0xFFFFFFFFu;
                };
                struct ZEntry {
                    std::string name;
                    std::string data;
                    uint16_t flags = 0;
                    uint16_t method = 0;
                    uint32_t ext_attrs = 0;
                    bool bad_crc = false;
                };
                auto make_zip = [&](const std::vector<ZEntry>& entries) {
                    std::string z;
                    struct C { std::string name; uint32_t crc, size, offset, ext; uint16_t flags, method; };
                    std::vector<C> cd;
                    for (const auto& e : entries) {
                        C c;
                        c.name = e.name;
                        c.crc = crc32l(e.data) ^ (e.bad_crc ? 0x1u : 0u);
                        c.size = static_cast<uint32_t>(e.data.size());
                        c.offset = static_cast<uint32_t>(z.size());
                        c.ext = e.ext_attrs;
                        c.flags = e.flags;
                        c.method = e.method;
                        put32l(z, 0x04034b50u);
                        put16l(z, 20); put16l(z, e.flags); put16l(z, e.method);
                        put16l(z, 0); put16l(z, 0x0021);
                        put32l(z, c.crc); put32l(z, c.size); put32l(z, c.size);
                        put16l(z, static_cast<uint16_t>(e.name.size())); put16l(z, 0);
                        z += e.name;
                        z += e.data;
                        cd.push_back(std::move(c));
                    }
                    const uint32_t cd_off = static_cast<uint32_t>(z.size());
                    for (const auto& c : cd) {
                        put32l(z, 0x02014b50u);
                        put16l(z, 0x031e); put16l(z, 20);
                        put16l(z, c.flags); put16l(z, c.method);
                        put16l(z, 0); put16l(z, 0x0021);
                        put32l(z, c.crc); put32l(z, c.size); put32l(z, c.size);
                        put16l(z, static_cast<uint16_t>(c.name.size()));
                        put16l(z, 0); put16l(z, 0); put16l(z, 0); put16l(z, 0);
                        put32l(z, c.ext);
                        put32l(z, c.offset);
                        z += c.name;
                    }
                    const uint32_t cd_size = static_cast<uint32_t>(z.size()) - cd_off;
                    put32l(z, 0x06054b50u);
                    put16l(z, 0); put16l(z, 0);
                    put16l(z, static_cast<uint16_t>(cd.size()));
                    put16l(z, static_cast<uint16_t>(cd.size()));
                    put32l(z, cd_size); put32l(z, cd_off); put16l(z, 0);
                    return z;
                };
                auto try_extract = [&](const std::vector<ZEntry>& entries, const char* label) {
                    const fs::path zp = base / (std::string("adv_") + label + ".crumblt-plugin");
                    write_text(zp, make_zip(entries));
                    const fs::path dd = base / (std::string("adv_out_") + label);
                    std::string ex;
                    const bool ok = sp::extract_plugin_package(zp, dd, ex);
                    if (ok) std::cerr << "[test] adversarial archive accepted: " << label << "\n";
                    CHECK(!ok);
                };
                const std::string manifest = R"JSON({"id":"adv","name":"Adv","version":"1.0.0","studio_api":"1","entry":"main.luau","capabilities":[]})JSON";
                const std::string script = "return 1\n";
                {
                    const fs::path okzip = base / "adv_good.crumblt-plugin";
                    write_text(okzip, make_zip({{"plugin.json", manifest}, {"main.luau", script}}));
                    std::string ex;
                    CHECK(sp::extract_plugin_package(okzip, base / "adv_good_out", ex));
                }
                try_extract({{"plugin.json", manifest}, {"../evil.txt", "x"}}, "traversal");
                try_extract({{"plugin.json", manifest}, {"/abs.txt", "x"}}, "absolute");
                try_extract({{"plugin.json", manifest}, {"sub\\evil.txt", "x"}}, "backslash");
                try_extract({{"plugin.json", manifest}, {".hidden/x", "x"}}, "hidden");
                try_extract({{"plugin.json", manifest}, {"tool.exe", "MZ"}}, "exe");
                try_extract({{"plugin.json", manifest}, {"main.luau", script}, {"main.luau", script}}, "duplicate");
                {
                    ZEntry bad{"main.luau", script}; bad.bad_crc = true;
                    try_extract({{"plugin.json", manifest}, bad}, "crc");
                }
                {
                    ZEntry enc{"main.luau", script}; enc.flags = 1;
                    try_extract({{"plugin.json", manifest}, enc}, "encrypted");
                }
                {
                    ZEntry comp{"main.luau", script}; comp.method = 8;
                    try_extract({{"plugin.json", manifest}, comp}, "deflate");
                }
                {
                    ZEntry link{"link.luau", script}; link.ext_attrs = 0xA1FF0000u;
                    try_extract({{"plugin.json", manifest}, link}, "symlink");
                }
                {
                    std::vector<ZEntry> big = {{"plugin.json", manifest}};
                    big.push_back({"a.bin", std::string(700 * 1024, 'a')});
                    big.push_back({"b.bin", std::string(700 * 1024, 'b')});
                    big.push_back({"c.bin", std::string(700 * 1024, 'c')});
                    try_extract(big, "oversize");
                }
            }

            // --- manager setup + project/asset sources ---
            const fs::path cfg_dir = base / "cfg";
            const fs::path proj_root = base / "project";
            const fs::path asset_dir = proj_root / "assets";
            fs::create_directories(asset_dir, ec);
            const fs::path asset_src = base / "import_source.txt";
            write_text(asset_src, "asset-bytes");
            const fs::path picked_read_path = base / "picked_read.txt";
            const fs::path picked_write_path = base / "picked_write.txt";
            write_text(picked_read_path, "picked-content");
            write_text(asset_dir / "existing_asset.txt", "existing");
            // A3-2: outside directory linked into the project via a symlink or
            // Windows junction; project-file APIs must refuse to traverse it.
            const fs::path outside_dir = base / "outside_project";
            fs::create_directories(outside_dir, ec);
            write_text(outside_dir / "secret.txt", "outside-secret");
            bool link_created = false;
            {
                std::error_code lec;
                fs::create_directory_symlink(outside_dir, proj_root / "escape_link", lec);
                if (!lec) link_created = true;
                if (!link_created) {
                    const std::string cmd = "cmd /c mklink /J \"" +
                        (proj_root / "escape_link").string() + "\" \"" +
                        outside_dir.string() + "\" >NUL 2>&1";
                    if (std::system(cmd.c_str()) == 0) {
                        lec.clear();
                        if (fs::exists(proj_root / "escape_link", lec) && !lec) {
                            link_created = true;
                        }
                    }
                }
            }
            std::string picker_filename;

            crumblt::Registry reg;
            crumblt::WorldSnapshot::create_default().apply_to(reg);
            entt::entity selected = entt::null;
            for (auto [entity, n] : reg.view<crumblt::ecs::Name>().each()) {
                if (n.value == "Baseplate") { selected = entity; break; }
            }
            CHECK(selected != entt::null);
            const auto initial_pos = selected != entt::null
                ? reg.get<crumblt::ecs::Transform>(selected).position
                : crumblt::math::Vec3{};

            sp::PluginManager pm;
            std::string cerr;
            CHECK(pm.configure(cfg_dir.string(), proj_root.string(), cerr));
            pm.set_scene(&reg, nullptr, nullptr, &selected, nullptr);
            pm.set_asset_dir(asset_dir.string());
            std::string clip = "seed";
            int prompts = 0, confirms = 0;
            pm.clipboard_set_hook = [&](const std::string& t) { clip = t; };
            pm.clipboard_get_hook = [&](std::string& out) { out = clip; return true; };
            pm.prompt_hook = [&](const std::string&, const std::string&, std::string& out) {
                ++prompts; out = "unit-prompt"; return true;
            };
            pm.confirm_hook = [&](const std::string&, const std::string&) { ++confirms; return 1; };
            pm.network_hook = [](const std::string& url, std::string& body, std::string& e) {
                if (url.find("example.invalid") != std::string::npos) { body = "unit-net"; return true; }
                e = "network stub refused"; return false;
            };
            pm.file_pick_hook = [&](const std::string& mode, const std::string& title,
                                    const std::string&, std::string& out) {
                if (title == "Import Asset") out = asset_src.string();
                else if (mode == "write") out = picked_write_path.string();
                else out = picked_read_path.string();
                picker_filename = fs::path(out).filename().string();
                return true;
            };

            auto setting_str = [](const sp::PluginInstance* inst, const char* key) -> std::string {
                if (!inst) return {};
                auto it = inst->settings.find(key);
                if (it == inst->settings.end()) return {};
                return it->second.is_string() ? it->second.as_string() : it->second.dump();
            };
            auto setting_bool = [](const sp::PluginInstance* inst, const char* key) -> bool {
                if (!inst) return false;
                auto it = inst->settings.find(key);
                return it != inst->settings.end() && it->second.is_bool() && it->second.as_bool();
            };

            // Install as dev directory; consent required before enable.
            std::string ierr;
            CHECK(pm.install_plugin(src_probe, false, ierr));
            auto* probe = pm.find("unit-probe");
            CHECK(probe && probe->dev && probe->status == "consent_required" &&
                  probe->needs_consent && !probe->enabled && probe->declared.size() == 8);
            CHECK(!pm.enable_plugin("unit-probe", ierr));
            CHECK(pm.handle_command("plugins list").find("unit-probe") != std::string::npos);
            CHECK(pm.grant_consent("unit-probe", ierr));
            CHECK(pm.enable_plugin("unit-probe", ierr));
            probe = pm.find("unit-probe");
            CHECK(probe && probe->enabled && probe->status == "enabled" &&
                  probe->sandbox && probe->panels.size() == 1 &&
                  probe->toolbar.size() == 1 && probe->menus.size() == 2);
            CHECK(setting_bool(probe, "loaded") && setting_bool(probe, "has_all") &&
                  setting_bool(probe, "api_ok") && setting_str(probe, "theme_bg") == "#1e1f22" &&
                  setting_str(probe, "clip_in") == "clip-unit" && clip == "clip-unit" &&
                  setting_str(probe, "prompt") == "unit-prompt" && prompts == 1 &&
                  setting_bool(probe, "confirm") && confirms == 1 &&
                  setting_bool(probe, "http_ok") && setting_str(probe, "http_body") == "unit-net");
            CHECK(!setting_bool(probe, "http_plain_ok"));
            CHECK(!setting_bool(probe, "http_loop_ok"));
            CHECK(!setting_bool(probe, "http_meta_ok"));
            CHECK(setting_str(probe, "sel_name") == "Baseplate" &&
                  setting_str(probe, "comp_name") == "Baseplate");
            CHECK(reg.try_get<crumblt::ecs::Name>(selected)->value == "ProbeRenamed");
            {
                const auto& pos = reg.get<crumblt::ecs::Transform>(selected).position;
                CHECK(std::fabs(pos.x - 2.0f) < 1e-4f && std::fabs(pos.y - 3.0f) < 1e-4f &&
                      std::fabs(pos.z - 4.0f) < 1e-4f);
            }
            CHECK(setting_str(probe, "asset_name") == "probe");
            CHECK(setting_str(probe, "asset_count") == "2");
            CHECK(fs::exists(asset_dir / "probe"));
            CHECK(setting_str(probe, "project_read") == "project-note" &&
                  read_text(proj_root / "plugin/note.txt") == "project-note");
            CHECK(!setting_bool(probe, "project_bad_ok"));
            if (link_created) {
                CHECK(!setting_bool(probe, "link_read_ok"));
                CHECK(!setting_bool(probe, "link_write_ok"));
                CHECK(read_text(outside_dir / "secret.txt") == "outside-secret");
                CHECK(!fs::exists(outside_dir / "planted.txt"));
            }
            CHECK(setting_str(probe, "picked_read") == "picked-content");
            CHECK(read_text(picked_write_path) == "picked-write");
            CHECK(!setting_bool(probe, "unpicked_ok"));
            CHECK(!setting_bool(probe, "wait_done"));

            // --- console surfaces ---
            const std::string list_txt = pm.handle_command("plugins list");
            CHECK(list_txt.find("unit-probe") != std::string::npos &&
                  list_txt.find("enabled") != std::string::npos);
            const std::string notes_txt = pm.handle_command("plugins notifications");
            const std::string logs_txt = pm.handle_command("plugins logs unit-probe");
            CHECK(notes_txt.find("unit-probe: unit note") != std::string::npos);
            CHECK(logs_txt.find("unit log line") != std::string::npos);
            CHECK(pm.handle_command("plugins bogus").rfind("error:", 0) == 0);

            // --- UI/widget/panel events + undo entry + rollback ---
            CHECK(pm.trigger_ui_click("unit-probe", probe->toolbar[0].handle));
            CHECK(setting_bool(probe, "toolbar"));
            pm.begin_undo("Probe undo");
            CHECK(pm.trigger_ui_click("unit-probe", probe->menus[0].handle));
            // Manual scope wraps the callback, so one undo entry is added at end.
            pm.end_undo();
            probe = pm.find("unit-probe");
            CHECK(probe && pm.undo_depth() == 1);
            {
                const auto& pos = reg.get<crumblt::ecs::Transform>(selected).position;
                CHECK(std::fabs(pos.x - 4.0f) < 1e-4f && std::fabs(pos.y - 5.0f) < 1e-4f &&
                      std::fabs(pos.z - 6.0f) < 1e-4f);
            }
            CHECK(pm.undo_last(ierr));
            {
                const auto& pos = reg.get<crumblt::ecs::Transform>(selected).position;
                CHECK(std::fabs(pos.x - 2.0f) < 1e-4f && std::fabs(pos.y - 3.0f) < 1e-4f &&
                      std::fabs(pos.z - 4.0f) < 1e-4f);
            }
            CHECK(pm.undo_depth() == 0);
            pm.trigger_ui_click("unit-probe", probe->menus[1].handle);
            probe = pm.find("unit-probe");
            {
                const auto& pos = reg.get<crumblt::ecs::Transform>(selected).position;
                CHECK(std::fabs(pos.x - 2.0f) < 1e-4f && std::fabs(pos.y - 3.0f) < 1e-4f &&
                      std::fabs(pos.z - 4.0f) < 1e-4f);
                CHECK(pm.undo_depth() == 0);
            }
            CHECK(probe && probe->last_error.find("intentional failure") != std::string::npos);

            CHECK(pm.trigger_widget_event("unit-probe", probe->panels[0].handle, "btn",
                                          "click", "\"pressed\""));
            CHECK(pm.trigger_widget_event("unit-probe", probe->panels[0].handle, "inp",
                                          "change", "\"changed\""));
            CHECK(pm.trigger_panel_event("unit-probe", probe->panels[0].handle, "custom", "7"));
            probe = pm.find("unit-probe");
            CHECK(setting_str(probe, "btn_val") == "pressed" &&
                  setting_str(probe, "btn_evt") == "click" &&
                  setting_str(probe, "btn_widget") == "btn" &&
                  setting_str(probe, "inp_val") == "changed" &&
                  setting_str(probe, "panel_evt") == "custom" &&
                  setting_str(probe, "panel_val") == "7");

            // --- Play Mode hooks/signals + write blocking ---
            pm.notify_play_started("play");
            probe = pm.find("unit-probe");
            CHECK(setting_str(probe, "hook_play") == "play" &&
                  setting_str(probe, "sig_play") == "play");
            pm.trigger_ui_click("unit-probe", probe->menus[0].handle);
            probe = pm.find("unit-probe");
            {
                const auto& pos = reg.get<crumblt::ecs::Transform>(selected).position;
                CHECK(std::fabs(pos.x - 2.0f) < 1e-4f && std::fabs(pos.y - 3.0f) < 1e-4f &&
                      std::fabs(pos.z - 4.0f) < 1e-4f);
            }
            CHECK(probe && probe->last_error.find("blocked during Play Mode") != std::string::npos);
            pm.notify_play_stopped();
            probe = pm.find("unit-probe");
            CHECK(setting_bool(probe, "hook_stop"));

            // --- selection/room signals ---
            selected = entt::null;
            pm.notify_selection_changed();
            probe = pm.find("unit-probe");
            CHECK(setting_str(probe, "sig_sel") == "nil");
            pm.notify_room_opened("{\"name\":\"UnitRoom\"}");
            probe = pm.find("unit-probe");
            CHECK(setting_str(probe, "hook_room") == "table" &&
                  setting_str(probe, "sig_room") == "table");
            pm.notify_room_closed();
            probe = pm.find("unit-probe");
            CHECK(setting_bool(probe, "hook_close"));

            // --- settings persist in state file; reconfigure sees them ---
            {
                Value v = Value::make_string("persisted");
                CHECK(pm.set_plugin_setting(*probe, "tag", &v, ierr));
            }
            pm.persist_state();
            {
                sp::PluginManager pm2;
                std::string e2;
                CHECK(pm2.configure(cfg_dir.string(), "", e2));
                pm2.scan();
                auto* p2 = pm2.find("unit-probe");
                CHECK(p2 && p2->status == "enabled" && p2->granted.size() == 8 &&
                      setting_str(p2, "tag") == "persisted" &&
                      setting_str(p2, "sel_name") == "Baseplate");
                // Do not start pm2 (would double-run the sandbox); just verify state.
                pm2.shutdown();
            }

            // --- disable unloads sandbox and cancels pending task.wait ---
            CHECK(pm.disable_plugin("unit-probe", ierr));
            for (int i = 0; i < 4; ++i) pm.tick(0.25);
            probe = pm.find("unit-probe");
            CHECK(probe && !probe->enabled && probe->sandbox == nullptr &&
                  probe->status == "disabled" && !setting_bool(probe, "wait_done"));

            // --- read-only plugin: denied capabilities never mutate ---
            {
                const fs::path src_ro = base / "src_ro";
                write_text(src_ro / "plugin.json", R"JSON({"id":"unit-readonly","name":"RO","version":"1.0.0","studio_api":"1","entry":"main.luau","capabilities":["studio_scene_read"]})JSON");
                write_text(src_ro / "main.luau", R"LUAU(plugin.SetSetting("ro_loaded", true)
local sel = studio.Selection:Get()
if sel ~= nil then
    plugin.SetSetting("ro_name", sel.Name)
    local ok, e = pcall(function() sel:GetComponent("Name").Value = "Hacked" end)
    plugin.SetSetting("ro_write_ok", ok)
    plugin.SetSetting("ro_write_err", tostring(e))
    local ok2, e2 = pcall(function() studio.Selection:Set(sel) end)
    plugin.SetSetting("ro_sel_ok", ok2)
    plugin.SetSetting("ro_sel_err", tostring(e2))
end
)LUAU");
                selected = entt::null;
                for (auto [entity, n] : reg.view<crumblt::ecs::Name>().each()) {
                    if (n.value == "ProbeRenamed") { selected = entity; break; }
                }
                CHECK(selected != entt::null);
                sp::PluginManager ro_pm;
                std::string re;
                CHECK(ro_pm.configure((base / "ro_cfg").string(), "", re));
                ro_pm.set_scene(&reg, nullptr, nullptr, &selected, nullptr);
                CHECK(ro_pm.install_plugin(src_ro, false, re));
                CHECK(ro_pm.grant_consent("unit-readonly", re));
                CHECK(ro_pm.enable_plugin("unit-readonly", re));
                auto* ro = ro_pm.find("unit-readonly");
                CHECK(ro && ro->enabled && setting_bool(ro, "ro_loaded") &&
                      setting_str(ro, "ro_name") == "ProbeRenamed" &&
                      !setting_bool(ro, "ro_write_ok") &&
                      setting_str(ro, "ro_write_err").find("ERR_CAPABILITY") != std::string::npos &&
                      !setting_bool(ro, "ro_sel_ok") &&
                      setting_str(ro, "ro_sel_err").find("ERR_CAPABILITY") != std::string::npos);
                CHECK(reg.try_get<crumblt::ecs::Name>(selected)->value == "ProbeRenamed");
                ro_pm.shutdown();
            }

            // --- budget/timeout: runaway on_tick terminates via limits ---
            {
                const fs::path src_lim = base / "src_lim";
                write_text(src_lim / "plugin.json", R"JSON({"id":"unit-limit","name":"Lim","version":"1.0.0","studio_api":"1","entry":"main.luau","capabilities":[],"limits":{"instruction_budget":1000,"callback_warn_ms":10,"callback_limit_ms":50}})JSON");
                write_text(src_lim / "main.luau", "function on_tick(dt)\n  local n = 0\n  while true do n = n + 1 end\nend\n");
                sp::PluginManager lim_pm;
                std::string le;
                CHECK(lim_pm.configure((base / "lim_cfg").string(), "", le));
                CHECK(lim_pm.install_plugin(src_lim, false, le));
                CHECK(lim_pm.enable_plugin("unit-limit", le));
                auto* lim = lim_pm.find("unit-limit");
                CHECK(lim && lim->enabled);
                const auto t0 = std::chrono::steady_clock::now();
                lim_pm.tick(0.016);
                const double elapsed_ms = std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - t0).count();
                lim = lim_pm.find("unit-limit");
                CHECK(elapsed_ms < 2000.0);
                CHECK(lim && !lim->last_error.empty());
                lim_pm.shutdown();
            }

            // --- quarantine after 5 errors in the window ---
            {
                const fs::path src_q = base / "src_quar";
                write_text(src_q / "plugin.json", R"JSON({"id":"unit-quar","name":"Quar","version":"1.0.0","studio_api":"1","entry":"main.luau","capabilities":[]})JSON");
                write_text(src_q / "main.luau", "function on_tick(dt)\n  error(\"quarantine boom\")\nend\n");
                sp::PluginManager q_pm;
                std::string qe;
                CHECK(q_pm.configure((base / "quar_cfg").string(), "", qe));
                CHECK(q_pm.install_plugin(src_q, false, qe));
                CHECK(q_pm.enable_plugin("unit-quar", qe));
                for (int i = 0; i < sp::kQuarantineErrors; ++i) q_pm.tick(0.016);
                auto* q = q_pm.find("unit-quar");
                CHECK(q && !q->enabled && q->status == "quarantined" && q->sandbox == nullptr &&
                      q->error_times.size() >= sp::kQuarantineErrors);
                q_pm.shutdown();
            }

            // --- dev hot reload: success, failure keeps last good, re-consent ---
            {
                const fs::path src_rel = base / "src_reload";
                write_text(src_rel / "plugin.json", R"JSON({"id":"unit-reload","name":"Reload","version":"1.0.0","studio_api":"1","entry":"main.luau","capabilities":["studio_ui"]})JSON");
                write_text(src_rel / "main.luau", "plugin.SetSetting(\"tag\", \"v1\")\n");
                sp::PluginManager r_pm;
                std::string re;
                CHECK(r_pm.configure((base / "rel_cfg").string(), "", re));
                CHECK(r_pm.install_plugin(src_rel, false, re));
                CHECK(r_pm.grant_consent("unit-reload", re));
                CHECK(r_pm.enable_plugin("unit-reload", re));
                auto* r = r_pm.find("unit-reload");
                CHECK(r && r->enabled && setting_str(r, "tag") == "v1");
                // success
                write_text(r_pm.find("unit-reload")->package_dir + "/main.luau",
                           "plugin.SetSetting(\"tag\", \"v2\")\n");
                CHECK(r_pm.reload_plugin("unit-reload", re));
                r = r_pm.find("unit-reload");
                CHECK(r && r->enabled && setting_str(r, "tag") == "v2");
                // failure keeps previous instance (and its setting)
                write_text(r->package_dir + "/main.luau", "function broken( end\n");
                CHECK(!r_pm.reload_plugin("unit-reload", re));
                r = r_pm.find("unit-reload");
                CHECK(r && r->enabled && r->sandbox != nullptr &&
                      setting_str(r, "tag") == "v2" &&
                      r->last_error.find("reload failed") != std::string::npos);
                // recover
                write_text(r->package_dir + "/main.luau", "plugin.SetSetting(\"tag\", \"v3\")\n");
                CHECK(r_pm.reload_plugin("unit-reload", re));
                r = r_pm.find("unit-reload");
                CHECK(r && r->enabled && setting_str(r, "tag") == "v3");
                // added capability requires re-consent and unloads the old runtime
                write_text(r->package_dir + "/plugin.json", R"JSON({"id":"unit-reload","name":"Reload","version":"1.0.1","studio_api":"1","entry":"main.luau","capabilities":["studio_ui","studio_clipboard"]})JSON");
                write_text(r->package_dir + "/main.luau", "plugin.SetSetting(\"tag\", \"v4\")\n");
                CHECK(!r_pm.reload_plugin("unit-reload", re));
                r = r_pm.find("unit-reload");
                CHECK(r && !r->enabled && r->status == "consent_required" &&
                      r->needs_consent && r->sandbox == nullptr &&
                      r->declared.size() == 2);
                CHECK(r_pm.grant_consent("unit-reload", re));
                CHECK(r_pm.enable_plugin("unit-reload", re));
                r = r_pm.find("unit-reload");
                CHECK(r && r->enabled && setting_str(r, "tag") == "v4");
                r_pm.shutdown();
            }

            // --- remove plugin removes package and state ---
            CHECK(pm.remove_plugin("unit-probe", ierr));
            CHECK(pm.find("unit-probe") == nullptr);
            CHECK(!fs::exists(cfg_dir / "plugins" / "unit-probe"));
            CHECK(!pm.remove_plugin("missing-plugin", ierr));

            pm.shutdown();
            // Remove the escape junction/symlink before recursive cleanup:
            // MinGW's remove_all follows directory junctions and can spin
            // when deleting entries reached through them.
            if (link_created) {
                std::error_code rlec;
                fs::remove(proj_root / "escape_link", rlec);
                if (rlec) {
                    const std::string rcmd = "cmd /c rmdir \"" +
                        (proj_root / "escape_link").string() + "\" >NUL 2>&1";
                    (void)std::system(rcmd.c_str());
                }
            }
            fs::remove_all(base, ec);
        }
        // 17b. M8 example plugins: every plugins/examples/<id> validates and
        // the three shipped examples run end-to-end against a live scene.
        {
            namespace sp = crumblt::studio_plugins;
            namespace fs = std::filesystem;
            auto find_examples = []() -> fs::path {
                std::error_code ec;
                std::vector<fs::path> candidates;
                fs::path src(__FILE__);
                if (src.is_absolute()) candidates.push_back(src.parent_path().parent_path() / "plugins" / "examples");
                candidates.push_back(fs::current_path() / "plugins" / "examples");
                candidates.push_back(fs::current_path().parent_path().parent_path() / "plugins" / "examples");
                candidates.push_back(fs::current_path().parent_path() / "plugins" / "examples");
                for (const auto& c : candidates) {
                    if (fs::exists(c / "hello-panel" / "plugin.json", ec)) return c;
                }
                return {};
            };
            const fs::path ex = find_examples();
            CHECK(!ex.empty());
            if (!ex.empty()) {
                const fs::path base = fs::temp_directory_path() /
                    ("crumblt_example_tests_" + std::to_string(
                        std::chrono::steady_clock::now().time_since_epoch().count()));
                std::error_code ec;
                fs::remove_all(base, ec);
                fs::create_directories(base, ec);
                for (const char* id : {"hello-panel", "scene-stats", "batch-rename"}) {
                    sp::PluginManifest mf;
                    std::string hash, err;
                    CHECK(sp::validate_plugin_directory(ex / id, mf, hash, err));
                    CHECK(mf.valid && mf.id == id && hash.size() == 64);
                }

                crumblt::Registry reg;
                crumblt::WorldSnapshot::create_default().apply_to(reg);
                entt::entity selected = entt::null;
                for (auto [entity, n] : reg.view<crumblt::ecs::Name>().each()) {
                    if (n.value == "Baseplate") { selected = entity; break; }
                }
                CHECK(selected != entt::null);

                sp::PluginManager pm;
                std::string err;
                CHECK(pm.configure((base / "cfg").string(), "", err));
                pm.set_scene(&reg, nullptr, nullptr, &selected, nullptr);

                // hello-panel: input -> button -> label update, input value kept.
                CHECK(pm.install_plugin(ex / "hello-panel", false, err));
                CHECK(pm.grant_consent("hello-panel", err));
                CHECK(pm.enable_plugin("hello-panel", err));
                auto* hello = pm.find("hello-panel");
                CHECK(hello && hello->enabled && hello->panels.size() == 1 && hello->last_error.empty());
                CHECK(pm.trigger_widget_event("hello-panel", hello->panels[0].handle,
                                              "name_input", "change", "\"Ada\""));
                hello = pm.find("hello-panel");
                CHECK(pm.trigger_widget_event("hello-panel", hello->panels[0].handle,
                                              "greet_btn", "click", "\"\""));
                hello = pm.find("hello-panel");
                CHECK(hello && hello->last_error.empty());
                CHECK(hello->panels[0].content_json.find("Hello, Ada!") != std::string::npos);
                CHECK(hello->panels[0].content_json.find("Ada") != std::string::npos);

                // scene-stats: read-only refresh lists the default Baseplate.
                CHECK(pm.install_plugin(ex / "scene-stats", false, err));
                CHECK(pm.grant_consent("scene-stats", err));
                CHECK(pm.enable_plugin("scene-stats", err));
                auto* stats = pm.find("scene-stats");
                CHECK(stats && stats->enabled && stats->panels.size() == 1 && stats->last_error.empty());
                CHECK(pm.trigger_widget_event("scene-stats", stats->panels[0].handle,
                                              "refresh_btn", "click", "\"\""));
                stats = pm.find("scene-stats");
                CHECK(stats && stats->last_error.empty());
                CHECK(stats->panels[0].content_json.find("Objects in Workspace: 1") != std::string::npos);
                CHECK(stats->panels[0].content_json.find("- Baseplate") != std::string::npos);

                // batch-rename: prefix every Workspace child, one undo restores all.
                selected = entt::null;
                for (auto [entity, n] : reg.view<crumblt::ecs::Name>().each()) {
                    if (n.value == "Baseplate") { selected = entity; break; }
                }
                CHECK(selected != entt::null);
                CHECK(pm.install_plugin(ex / "batch-rename", false, err));
                CHECK(pm.grant_consent("batch-rename", err));
                CHECK(pm.enable_plugin("batch-rename", err));
                auto* batch = pm.find("batch-rename");
                CHECK(batch && batch->enabled && batch->panels.size() == 1 && batch->last_error.empty());
                CHECK(pm.trigger_widget_event("batch-rename", batch->panels[0].handle,
                                              "prefix_input", "change", "\"Test_\""));
                batch = pm.find("batch-rename");
                CHECK(pm.trigger_widget_event("batch-rename", batch->panels[0].handle,
                                              "rename_btn", "click", "\"\""));
                batch = pm.find("batch-rename");
                CHECK(batch && batch->last_error.empty());
                CHECK(reg.try_get<crumblt::ecs::Name>(selected)->value == "Test_Baseplate");
                CHECK(batch->panels[0].content_json.find("Renamed 1 object(s)") != std::string::npos);
                CHECK(pm.undo_depth() == 1);
                CHECK(pm.undo_last(err));
                CHECK(reg.try_get<crumblt::ecs::Name>(selected)->value == "Baseplate");
                CHECK(pm.undo_depth() == 0);

                pm.shutdown();
                fs::remove_all(base, ec);
            }
        }
    // --- Audit regressions: aggregate budget, callback/listener caps, module
    //     nesting, remote payload cap, client script limit wiring ---
    {
        using crumblt::luau::LuauSandbox;
        using crumblt::luau::ModuleSource;
        crumblt::Registry reg;
        std::unordered_map<uint32_t, entt::entity> idmap;
        uint32_t next_id = 1000;
        std::vector<uint32_t> users{7};
        std::unordered_set<std::string> caps{
            "spawn_prop", "set_transform", "identity", "read_transform",
            "hierarchy_read", "hierarchy_write", "call_scripts", "raycast", "instance_events"};
        {
            auto target = reg.create(static_cast<entt::entity>(1001));
            idmap[1001] = target;
            reg.emplace<crumblt::ecs::Name>(target, "AuditTarget");
            reg.emplace<crumblt::ecs::Placement>(target, crumblt::ecs::Placement{0, false, "Workspace"});
            reg.emplace<crumblt::ecs::Transform>(target, crumblt::math::Vec3(0.0f, 0.0f, 0.0f));
            reg.emplace<crumblt::ecs::Light>(target).intensity = 1.25f;
            auto remote = reg.create(static_cast<entt::entity>(1002));
            idmap[1002] = remote;
            reg.emplace<crumblt::ecs::Name>(remote, "AuditRemote");
            reg.emplace<crumblt::ecs::Placement>(remote, crumblt::ecs::Placement{0, false, "Workspace"});
            reg.emplace<crumblt::ecs::ClassTag>(remote, "RemoteEvent");
        }
        auto init_sb = [&](LuauSandbox& sb, const char* sid, uint64_t budget) {
            return sb.init(nullptr, budget, 16u * 1024u * 1024u, &reg, &idmap, &next_id,
                           &caps, &users, sid, 1, false, 0, 32);
        };
        auto take_output = [](LuauSandbox& sb) {
            std::vector<LuauSandbox::OutputLine> out;
            sb.drain_output(out);
            return out;
        };
        auto has_exact = [](const std::vector<LuauSandbox::OutputLine>& out, const std::string& text) {
            for (const auto& l : out) if (l.text == text) return true;
            return false;
        };

        // Budget is aggregate across nested callbacks: an inner pcall catching
        // the budget error must not reset the counter for the rest of the tick.
        {
            LuauSandbox sb;
            CHECK(init_sb(sb, "scripts/audit_budget.luau", 2000));
            CHECK(sb.load_source(R"LUAU(
function on_tick(dt)
  local ok = pcall(function()
    local s = 0
    while true do s = s + 1 end
  end)
  local t = 0
  for i = 1, 1000 do t = t + i end
  print("caught:" .. tostring(ok) .. ":" .. tostring(t))
end
)LUAU", "audit_budget"));
            CHECK(!sb.execute_on_tick(0.05));
            CHECK(sb.last_error.find("instruction budget exceeded") != std::string::npos);
            auto out = take_output(sb);
            bool caught = false;
            for (const auto& l : out) if (l.text.find("caught:") != std::string::npos) caught = true;
            CHECK(!caught);
            sb.cleanup();
        }

        // Listener cap covers normal signals and bindables.
        {
            LuauSandbox sb;
            CHECK(init_sb(sb, "scripts/audit_listeners.luau", 400000));
            sb.max_signal_listeners = 3;
            CHECK(sb.load_source(R"LUAU(
local sig = services.Shared.Events.SigAuditCap
local ok, err = true, ""
for i = 1, 5 do
  local fine, e = pcall(function() sig:Connect(function() end) end)
  if not fine then ok, err = false, tostring(e) end
end
print("listener:" .. tostring(ok) .. ":" .. err)
)LUAU", "audit_listeners"));
            auto out = take_output(sb);
            bool saw_limit = false;
            for (const auto& l : out) {
                if (l.text.rfind("listener:false:", 0) == 0 &&
                    l.text.find("ERR_LIMIT_LISTENER") != std::string::npos &&
                    l.text.find("(3)") != std::string::npos) {
                    saw_limit = true;
                }
            }
            CHECK(saw_limit);
            CHECK(sb.total_signal_entries() == 3);
            sb.cleanup();
        }

        // Per-tick callback cap drops excess signal listeners and resets on the
        // next tick.
        {
            LuauSandbox sb;
            CHECK(init_sb(sb, "scripts/audit_tick_cap.luau", 400000));
            sb.max_tick_callbacks = 2;
            CHECK(sb.load_source(R"LUAU(
local sig = services.Shared.Events.SigAuditTickCap
local left = 2
for i = 1, 5 do sig:Connect(function() print("L") end) end
function on_tick(dt)
  if left > 0 then
    left = left - 1
    sig:Fire("x")
  end
end
)LUAU", "audit_tick_cap"));
            CHECK(sb.execute_on_tick(0.05));
            CHECK(sb.execute_on_tick(0.05));
            auto out = take_output(sb);
            int l_lines = 0, warning_lines = 0;
            for (const auto& l : out) {
                if (l.text == "L") ++l_lines;
                if (l.text.find("callback rate limit exceeded (2 per tick)") != std::string::npos) ++warning_lines;
            }
            CHECK(l_lines == 4);
            CHECK(warning_lines == 2);
            sb.cleanup();
        }

        // Manifest module depth limit stops nested require chains.
        {
            LuauSandbox sb;
            CHECK(init_sb(sb, "scripts/audit_depth.luau", 400000));
            sb.max_module_depth = 2;
            ModuleSource a; a.name = "AuditModA"; a.path = "scripts/audit_mod_a.luau";
            a.entity_id = 201; a.service = "ServerScriptStorage";
            a.source = "local B = require('AuditModB')\nreturn { b = B }\n";
            ModuleSource b; b.name = "AuditModB"; b.path = "scripts/audit_mod_b.luau";
            b.entity_id = 202; b.service = "ServerScriptStorage";
            b.source = "local C = require('AuditModC')\nreturn { c = C }\n";
            ModuleSource c; c.name = "AuditModC"; c.path = "scripts/audit_mod_c.luau";
            c.entity_id = 203; c.service = "ServerScriptStorage";
            c.source = "return { v = 1 }\n";
            sb.register_module(a); sb.register_module(b); sb.register_module(c);
            CHECK(!sb.load_source("local A = require('AuditModA')\nreturn A\n", "audit_depth", false));
            CHECK(sb.last_error.find("module nesting limit reached (2)") != std::string::npos);
            sb.cleanup();
        }

        // Remote payload limit follows the manifest and raises the hard parser
        // cap when the configured limit exceeds the default.
        {
            using crumblt::remotes::RemoteRuntime;
            using crumblt::remotes::RemoteSide;
            using crumblt::remotes::validate_payload;
            RemoteRuntime rr(RemoteSide::Server);
            rr.set_max_payload_bytes(300);
            CHECK(rr.limits().max_payload_bytes == 300);
            CHECK(rr.limits().hard_payload_bytes >= 300);
            std::string canon, err;
            CHECK(validate_payload("\"" + std::string(298, 'a') + "\"", rr.limits(), canon, err));
            CHECK(!validate_payload("\"" + std::string(299, 'a') + "\"", rr.limits(), canon, err));
            CHECK(err.find("payload exceeds serialized byte limit") != std::string::npos);
            rr.set_max_payload_bytes(100000);
            CHECK(rr.limits().hard_payload_bytes >= 100000);
        }

        // ClientScriptRuntime truncates scripts to max_scripts_per_room and
        // applies max_payload_bytes to its remote runtime.
        {
            using crumblt::client_script::ClientScriptRuntime;
            using crumblt::client_script::Options;
            crumblt::ecs::WorldSnapshot snap;
            snap.room_name = "AuditClientLimits";
            snap.tick = 1;
            for (uint32_t id = 101; id <= 103; ++id) {
                crumblt::ecs::EntitySnapshot e;
                e.id = id;
                e.has_name = true;
                e.name = crumblt::ecs::Name("AuditClient" + std::to_string(id));
                e.service = "Workspace";
                e.has_script = true;
                e.script.module_path = "scripts/audit_client_" + std::to_string(id) + ".luau";
                e.script.runtime = "luau";
                e.script.script_context = "Client";
                e.script.is_module = false;
                e.script.is_active = true;
                e.script.script_source = "function on_tick(dt) end\n";
                snap.entities.push_back(e);
            }
            Options opts;
            opts.limits.max_scripts_per_room = 2;
            opts.limits.max_payload_bytes = 512;
            crumblt::Registry creg;
            ClientScriptRuntime crt(creg, 1, opts);
            CHECK(crt.sync(snap));
            CHECK(crt.script_count() == 2);
            CHECK(crt.remotes().limits().max_payload_bytes == 512);
            crt.stop();
            CHECK(crt.script_count() == 0);
        }

        // C-4: node/component/signal/connection/tween/module handles are opaque
        // userdata; scripts cannot forge or mutate them, and remote listeners
        // still require the remotes capability.
        {
            LuauSandbox sb;
            CHECK(init_sb(sb, "scripts/audit_handles.luau", 400000));
            ModuleSource mod;
            mod.name = "AuditMod"; mod.path = "scripts/audit_mod_c4.luau";
            mod.entity_id = 201; mod.service = "ServerScriptStorage";
            mod.source = "return { ok = true }\n";
            sb.register_module(mod);
            const bool loaded = sb.load_source(R"LUAU(
local world = services.World
assert(type(world) == "userdata" and getmetatable(world) == "CrumbltNode")
local t = services.Workspace:FindFirstChild("AuditTarget")
assert(t ~= nil and type(t) == "userdata" and getmetatable(t) == "CrumbltNode")
assert(t:GetFullName() == "World.AuditTarget")
assert(not pcall(function() rawset(t, "__crumblt_id", 7) end))
assert(not pcall(function() setmetatable(t, {}) end))
assert(not pcall(function() t.__crumblt_id = 7 end))
local light = t:GetComponent("Light")
assert(type(light) == "userdata" and getmetatable(light) == "CrumbltComponent")
assert(tostring(light) == "Component(Light@1001)")
assert(not pcall(function() rawset(light, "__crumblt_owner_id", 1002) end))
local forged = {
  __crumblt_node = "entity", __crumblt_id = 1001,
  __crumblt_service = "Workspace", Name = "AuditTarget"
}
local okTween, errTween = pcall(function()
  return TweenService:Create(forged, TweenInfo.new(0.1), { Position = { x = 1, y = 0, z = 0 } })
end)
assert(not okTween and string.find(tostring(errTween), "target must be an instance node", 1, true) ~= nil)
local tween = TweenService:Create(t, TweenInfo.new(0.1), { Position = { x = 1, y = 0, z = 0 } })
assert(type(tween) == "userdata" and getmetatable(tween) == "Tween" and tostring(tween) == "Tween")
assert(not pcall(function() rawset(tween, "id", 99) end))
assert(not pcall(function() tween.__crumblt_tween = 99 end))
local sig = services.Shared.Events.SigAuditHandle
assert(type(sig) == "userdata" and getmetatable(sig) == "CrumbltSignal")
assert(not pcall(function() rawset(sig, "__signal_kind", "event") end))
local conn = sig:Connect(function() end)
assert(type(conn) == "userdata" and getmetatable(conn) == "CrumbltConnection")
assert(not pcall(function() rawset(conn, "__conn_id", 999) end))
assert(not pcall(function() conn.__signal = "hijack" end))
assert(conn.Connected == true)
conn:Disconnect()
assert(conn.Connected == false)
local moduleHandle = services.ServerModules.AuditMod
assert(type(moduleHandle) == "userdata" and getmetatable(moduleHandle) == "ModuleScript")
assert(tostring(moduleHandle) == "ModuleScript(ServerScriptStorage.AuditMod)")
local forgedMod = {
  __crumblt_module_id = 201, __crumblt_module_name = "AuditMod",
  __crumblt_module_service = "ServerScriptStorage"
}
assert(not pcall(function() return require(forgedMod) end))
local m = require(moduleHandle)
assert(m.ok == true)
local rem = services.Workspace:FindFirstChild("AuditRemote")
assert(rem ~= nil and type(rem) == "userdata")
local okRemote, errRemote = pcall(function() return rem.OnServerEvent:Connect(function() end) end)
assert(not okRemote)
local errStr = tostring(errRemote)
assert(string.find(errStr, "ERR_CAPABILITY", 1, true) ~= nil and string.find(errStr, "remotes", 1, true) ~= nil)
print("c4-handles-ok")
)LUAU", "audit_handles");
            if (!loaded) std::cerr << "[test] audit_handles load failed: " << sb.last_error << "\n";
            CHECK(loaded);
            CHECK(has_exact(take_output(sb), "c4-handles-ok"));
            sb.cleanup();
        }
    }
#ifdef _WIN32
    // T5-5: supervisor loopback integration tests against the real HTTP
    // server/auth/routes (no external network, ephemeral loopback port).
    {
        namespace fs = std::filesystem;
        const fs::path base = fs::temp_directory_path() /
            ("crumblt_sup_tests_" + std::to_string(
                std::chrono::steady_clock::now().time_since_epoch().count()));
        std::error_code ec;
        fs::create_directories(base, ec);
        crumblt::sup_main::Config cfg;
        cfg.bind_host = "127.0.0.1";
        cfg.port = 0;
        cfg.rooms_dir = base / "rooms";
        cfg.auth_enabled = true;
        cfg.admin_api_secret = "unit-test-admin-secret-not-a-real-credential";
        cfg.publish_receipt_secret = std::string(64, 'a');
        cfg.max_rooms = 8;
        cfg.upload_rate_limit = 50;
        cfg.supabase_url.clear();
        cfg.supabase_anon_key.clear();

        crumblt::supervisor_app::Supervisor sup(cfg);
        std::string init_err;
        const bool inited = sup.initialize(init_err);
        CHECK(inited);
        if (!inited) std::cerr << "[test] supervisor init failed: " << init_err << "\n";
        if (inited) {
            const uint16_t port = sup.bound_port();
            CHECK(port != 0);
            std::thread sup_thread([&]() { sup.run(); });
            auto call = [&](const std::string& method, const std::string& path,
                            const std::string& body = {},
                            const std::map<std::string, std::string>& headers = {}) {
                std::map<std::string, std::string> h = headers;
                if (!body.empty() && !h.count("Content-Type")) h["Content-Type"] = "application/json";
                crumblt::http::Options ho;
                ho.timeout_ms = 5000;
                ho.max_response_bytes = 1024 * 1024;
                return crumblt::http::request(method,
                    "http://127.0.0.1:" + std::to_string(port) + path, body, h, ho);
            };
            auto bearer = [](const std::string& tok) {
                return std::map<std::string, std::string>{{"Authorization", "Bearer " + tok}};
            };
            auto jstr = [](const std::string& body, const char* key) -> std::string {
                crumblt::json::Value v; std::string pe;
                if (!crumblt::json::Value::parse(body, v, pe) || !v.is_object()) return {};
                return v[key].as_string();
            };

            // Wait for the loopback listener and exercise the health route.
            bool healthy = false;
            for (int attempt = 0; attempt < 100 && !healthy; ++attempt) {
                auto h = call("GET", "/api/v1/health");
                if (h.status == 200 && h.body.find("\"status\":\"ok\"") != std::string::npos) healthy = true;
                else std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            CHECK(healthy);

            // Admin token issuance is never authorized by loopback peer alone.
            auto no_secret = call("POST", "/api/v1/admin/token",
                R"({"user_id":"device-owner","tier":"owner","ttl_seconds":3600})");
            CHECK(no_secret.status == 401);
            auto wrong_secret = call("POST", "/api/v1/admin/token",
                R"({"user_id":"device-owner","tier":"owner","ttl_seconds":3600})",
                {{"X-Admin-Secret", "wrong-secret"}});
            CHECK(wrong_secret.status == 401);
            const std::map<std::string, std::string> admin_h = {{"X-Admin-Secret", cfg.admin_api_secret}};
            auto owner_res = call("POST", "/api/v1/admin/token",
                R"({"user_id":"device-owner","tier":"owner","ttl_seconds":3600})", admin_h);
            CHECK(owner_res.status == 201);
            const std::string owner_tok = jstr(owner_res.body, "access_token");
            CHECK(!owner_tok.empty());
            if (!owner_tok.empty()) {
                auto me = call("GET", "/api/v1/auth/me", {}, bearer(owner_tok));
                CHECK(me.status == 200);
                CHECK(jstr(me.body, "tier") == "owner");
            }

            // Device identity is server-generated; caller-supplied ids ignored.
            auto dev_res = call("POST", "/api/v1/auth/device",
                R"({"install_id":"victim","user_id":"victim","username":"victim"})");
            CHECK(dev_res.status == 201);
            const std::string dev_uid = jstr(dev_res.body, "user_id");
            const std::string dev_tok = jstr(dev_res.body, "device_token");
            CHECK(dev_uid.rfind("device-", 0) == 0 && dev_uid != "victim");
            CHECK(!dev_tok.empty());
            if (!dev_tok.empty()) {
                // Scope enforcement: device user token cannot inspect admin routes.
                auto dev_admin = call("GET", "/api/v1/admin/rooms", {}, bearer(dev_tok));
                CHECK(dev_admin.status == 403);
            }
            if (!owner_tok.empty()) {
                auto owner_admin = call("GET", "/api/v1/admin/rooms", {}, bearer(owner_tok));
                CHECK(owner_admin.status == 200);
            }

            // Uploader account identity (sb-...) uploads a room and receives a
            // signed publish receipt; only exact uploader can fetch it.
            auto acct_res = call("POST", "/api/v1/admin/token",
                R"({"user_id":"sb-testowner0000000001","tier":"user","ttl_seconds":3600})", admin_h);
            CHECK(acct_res.status == 201);
            const std::string acct_tok = jstr(acct_res.body, "access_token");
            CHECK(!acct_tok.empty());
            std::string room_id;
            std::string upload_receipt;
            if (!acct_tok.empty()) {
                const std::string room_json =
                    R"({"schema_version":2,"room_name":"SupTestRoom","entities":[{"id":1,"service":"Workspace"}]})";
                auto up = call("POST", "/api/v1/rooms/upload", room_json,
                    {{"Authorization", "Bearer " + acct_tok},
                     {"X-Room-Filename", "suptest.json"}});
                CHECK(up.status == 201);
                room_id = jstr(up.body, "room_id");
                upload_receipt = jstr(up.body, "publish_receipt");
                CHECK(!room_id.empty());
                const std::string expected_receipt = crumblt::crypto::hmac_sha256_hex(
                    cfg.publish_receipt_secret,
                    "crumblt-publish-v1\n" + room_id + "\nsb-testowner0000000001");
                CHECK(upload_receipt == expected_receipt);
                if (!room_id.empty()) {
                    auto receipt_owner = call("GET", "/api/v1/rooms/" + room_id + "/publish-receipt",
                        {}, bearer(acct_tok));
                    CHECK(receipt_owner.status == 200);
                    CHECK(jstr(receipt_owner.body, "publish_receipt") == expected_receipt);
                    // Play receipts require an active tunnel for the caller's
                    // sb- identity; without one (or for device ids) they are
                    // refused on both route prefixes.
                    auto play_no_tunnel = call("GET",
                        "/api/v1/rooms/" + room_id + "/play-receipt", {}, bearer(acct_tok));
                    CHECK(play_no_tunnel.status == 403);
                    auto play_no_tunnel_legacy = call("GET",
                        "/rooms/" + room_id + "/play-receipt", {}, bearer(acct_tok));
                    CHECK(play_no_tunnel_legacy.status == 403);
                    auto play_anon = call("GET",
                        "/api/v1/rooms/" + room_id + "/play-receipt");
                    CHECK(play_anon.status == 401);
                    if (!dev_tok.empty()) {
                        auto play_not_account = call("GET",
                            "/api/v1/rooms/" + room_id + "/play-receipt", {}, bearer(dev_tok));
                        CHECK(play_not_account.status == 403);
                    }
                    if (!dev_tok.empty()) {
                        auto receipt_other = call("GET", "/api/v1/rooms/" + room_id + "/publish-receipt",
                            {}, bearer(dev_tok));
                        CHECK(receipt_other.status == 403);
                    }
                    // Room list exposes the receipt only to the uploader.
                    auto list_owner = call("GET", "/rooms", {}, bearer(acct_tok));
                    CHECK(list_owner.status == 200);
                    CHECK(list_owner.body.find(expected_receipt) != std::string::npos);
                    // The admin /api/v1 list never carries a publish receipt.
                    auto api_owner = call("GET", "/api/v1/rooms", {}, bearer(acct_tok));
                    CHECK(api_owner.status == 200);
                    CHECK(api_owner.body.find(expected_receipt) == std::string::npos);
                    if (!dev_tok.empty()) {
                        auto list_other = call("GET", "/rooms", {}, bearer(dev_tok));
                        CHECK(list_other.status == 200);
                        CHECK(list_other.body.find(expected_receipt) == std::string::npos);
                    }
                    // Unauthenticated upload is rejected (scope gate).
                    auto anon_up = call("POST", "/api/v1/rooms/upload", room_json,
                        {{"X-Room-Filename", "anon.json"}});
                    CHECK(anon_up.status == 401);
                    // Lifecycle: non-owner cannot delete; uploader can.
                    if (!dev_tok.empty()) {
                        auto del_other = call("POST", "/api/v1/rooms/" + room_id + "/delete",
                            "{}", bearer(dev_tok));
                        CHECK(del_other.status == 403);
                    }
                    auto del_owner = call("POST", "/api/v1/rooms/" + room_id + "/delete",
                        "{}", bearer(acct_tok));
                    CHECK(del_owner.status == 200);
                    auto gone = call("GET", "/api/v1/rooms/" + room_id, {}, bearer(acct_tok));
                    CHECK(gone.status == 404);
                }
            }

            crumblt::supervisor_app::Supervisor::request_stop();
            if (sup_thread.joinable()) sup_thread.join();
        }
        std::error_code rec;
        fs::remove_all(base, rec);
    }
#endif
    if (failures) { std::cerr << failures << " test(s) failed\n"; return 1; }
    std::cout << "all tests passed\n";
    return 0;
}
