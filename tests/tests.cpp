#include "crumblt/core/http_client.hpp"
#include "crumblt/core/identity.hpp"
#include "crumblt/core/io.hpp"
#include "crumblt/core/json.hpp"
#include "crumblt/core/auth.hpp"

#include <cmath>
#include <iostream>
#include <string>

static int failures = 0;
#define CHECK(cond) do { if (!(cond)) { ++failures; std::cerr << "FAIL line " << __LINE__ << ": " #cond "\n"; } } while (0)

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
    if (failures) { std::cerr << failures << " test(s) failed\n"; return 1; }
    std::cout << "all tests passed\n";
    return 0;
}
