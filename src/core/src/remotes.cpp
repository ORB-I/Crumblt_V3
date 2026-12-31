#include "crumblt/core/remotes.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace crumblt::remotes {
namespace {

std::string error_with(const char* code, const std::string& message) {
    std::string out = code;
    out += ": ";
    out += message;
    return out;
}

bool read_string(const json::Value& obj, const char* key, std::string& out, bool required = true) {
    const json::Value* v = obj.find(key);
    if (!v) return !required;
    if (!v->is_string()) return false;
    out = v->as_string();
    return true;
}

bool read_bool(const json::Value& obj, const char* key, bool& out, bool fallback, bool required = false) {
    const json::Value* v = obj.find(key);
    if (!v) {
        if (required) return false;
        out = fallback;
        return true;
    }
    if (!v->is_bool()) return false;
    out = v->as_bool();
    return true;
}

bool read_cid(const json::Value& obj, uint32_t& out, bool required = true) {
    const json::Value* v = obj.find("cid");
    if (!v) return !required;
    if (!v->is_number()) return false;
    const double d = v->as_number();
    if (!std::isfinite(d) || d < 0.0 || d > 4294967295.0 || std::floor(d) != d) return false;
    out = static_cast<uint32_t>(d);
    return true;
}

bool parse_kind(const std::string& s, RemoteKind& out) {
    if (s == "event") { out = RemoteKind::Event; return true; }
    if (s == "function") { out = RemoteKind::Function; return true; }
    return false;
}

json::Value payload_value_from(const std::string& canonical, bool& ok) {
    json::Value v;
    std::string err;
    ok = json::Value::parse(canonical, v, err);
    if (!ok) v = json::Value();
    return v;
}

bool validate_value_recursive(const json::Value& v, const RemoteLimits& limits, int depth,
                              size_t& entries, std::string& error) {
    if (depth > limits.max_depth) {
        error = error_with("ERR_SERIALIZE", "payload nesting exceeds depth limit");
        return false;
    }
    switch (v.type()) {
        case json::Value::Type::Null:
        case json::Value::Type::Bool:
            return true;
        case json::Value::Type::Number:
            if (!std::isfinite(v.as_number())) {
                error = error_with("ERR_SERIALIZE", "non-finite number in payload");
                return false;
            }
            return true;
        case json::Value::Type::String:
            if (v.as_string().size() > limits.max_string_bytes) {
                error = error_with("ERR_SERIALIZE", "payload string exceeds byte limit");
                return false;
            }
            return true;
        case json::Value::Type::Array: {
            const auto& arr = v.as_array();
            if (entries + arr.size() > limits.max_table_entries) {
                error = error_with("ERR_SERIALIZE", "payload table exceeds entry limit");
                return false;
            }
            entries += arr.size();
            for (const auto& item : arr) {
                if (!validate_value_recursive(item, limits, depth + 1, entries, error)) return false;
            }
            return true;
        }
        case json::Value::Type::Object: {
            const auto& obj = v.as_object();
            if (entries + obj.size() > limits.max_table_entries) {
                error = error_with("ERR_SERIALIZE", "payload table exceeds entry limit");
                return false;
            }
            entries += obj.size();
            for (const auto& [k, item] : obj) {
                if (k.size() > limits.max_string_bytes) {
                    error = error_with("ERR_SERIALIZE", "payload key exceeds byte limit");
                    return false;
                }
                if (!validate_value_recursive(item, limits, depth + 1, entries, error)) return false;
            }
            return true;
        }
    }
    return true;
}

} // namespace

bool validate_payload_value(const json::Value& value, const RemoteLimits& limits,
                            std::string& canonical_out, std::string& error) {
    size_t entries = 0;
    if (!validate_value_recursive(value, limits, 0, entries, error)) return false;
    const std::string compact = value.dump(0);
    if (compact.size() > limits.max_payload_bytes) {
        error = error_with("ERR_SERIALIZE", "payload exceeds serialized byte limit");
        return false;
    }
    canonical_out = compact;
    return true;
}

bool validate_payload(const std::string& payload_json, const RemoteLimits& limits,
                      std::string& canonical_out, std::string& error) {
    if (payload_json.size() > limits.hard_payload_bytes) {
        error = error_with("ERR_SERIALIZE", "payload exceeds hard byte cap");
        return false;
    }
    json::Value v;
    std::string parse_error;
    if (!json::Value::parse(payload_json, v, parse_error)) {
        error = error_with("ERR_SERIALIZE", "invalid payload JSON: " + parse_error);
        return false;
    }
    return validate_payload_value(v, limits, canonical_out, error);
}

RemoteRuntime::RemoteRuntime(RemoteSide side, RemoteLimits limits)
    : side_(side), limits_(limits) {}

void RemoteRuntime::set_time(double seconds) {
    if (std::isfinite(seconds)) now_ = seconds;
}

std::string RemoteRuntime::key_for(const std::string& name, RemoteKind kind) {
    std::string key;
    key.reserve(name.size() + 2);
    key += kind == RemoteKind::Function ? 'f' : 'e';
    key += ':';
    key += name;
    return key;
}

void RemoteRuntime::register_remote(uint32_t entity_id, const std::string& name, RemoteKind kind) {
    unregister_remote(entity_id);
    RemoteInfo info;
    info.entity_id = entity_id;
    info.name = name;
    info.kind = kind;
    registry_by_id_[entity_id] = info;
    registry_by_key_[key_for(name, kind)] = entity_id;
}

void RemoteRuntime::unregister_remote(uint32_t entity_id) {
    auto it = registry_by_id_.find(entity_id);
    if (it == registry_by_id_.end()) return;
    const std::string key = key_for(it->second.name, it->second.kind);
    auto kit = registry_by_key_.find(key);
    if (kit != registry_by_key_.end() && kit->second == entity_id) registry_by_key_.erase(kit);
    registry_by_id_.erase(it);
}

bool RemoteRuntime::has_registered_remote(const std::string& name, RemoteKind kind) const {
    return registry_by_key_.find(key_for(name, kind)) != registry_by_key_.end();
}

uint32_t RemoteRuntime::registered_remote_id(const std::string& name, RemoteKind kind) const {
    auto it = registry_by_key_.find(key_for(name, kind));
    return it == registry_by_key_.end() ? 0 : it->second;
}

bool RemoteRuntime::validate_name(const std::string& name, std::string& error) const {
    if (name.empty() || name.size() > 128) {
        error = error_with("ERR_INVALID_ARG", "remote name must be 1..128 bytes");
        return false;
    }
    for (unsigned char c : name) {
        if (c < 0x20 || c == 0x7f) {
            error = error_with("ERR_INVALID_ARG", "remote name contains control characters");
            return false;
        }
    }
    return true;
}

bool RemoteRuntime::resolve_remote(const std::string& name, RemoteKind kind, uint32_t& out_id,
                                   std::string& error) const {
    if (!validate_name(name, error)) return false;
    auto it = registry_by_key_.find(key_for(name, kind));
    if (it != registry_by_key_.end()) {
        out_id = it->second;
        return true;
    }
    if (remote_resolver_) {
        uint32_t resolved = 0;
        if (remote_resolver_(name, kind, resolved) && resolved != 0) {
            out_id = resolved;
            return true;
        }
        uint32_t other = 0;
        const RemoteKind other_kind = kind == RemoteKind::Event ? RemoteKind::Function : RemoteKind::Event;
        if (remote_resolver_(name, other_kind, other) && other != 0) {
            error = error_with("ERR_INVALID_ARG", "remote '" + name + "' kind mismatch");
            return false;
        }
    } else {
        uint32_t other = 0;
        const RemoteKind other_kind = kind == RemoteKind::Event ? RemoteKind::Function : RemoteKind::Event;
        auto oit = registry_by_key_.find(key_for(name, other_kind));
        if (oit != registry_by_key_.end()) {
            other = oit->second;
            if (other != 0) {
                error = error_with("ERR_INVALID_ARG", "remote '" + name + "' kind mismatch");
                return false;
            }
        }
    }
    error = error_with("ERR_OWNERSHIP", "remote '" + name + "' is not available here");
    return false;
}

bool RemoteRuntime::check_rate(uint32_t peer_id, uint32_t remote_id, std::string& error) {
    auto refill = [&](Bucket& b, double rate, double burst) {
        if (!b.initialized) {
            b.tokens = burst;
            b.last_time = now_;
            b.initialized = true;
        } else if (now_ > b.last_time) {
            b.tokens = std::min(burst, b.tokens + (now_ - b.last_time) * rate);
            b.last_time = now_;
        }
    };
    Bucket& player = player_buckets_[peer_id];
    refill(player, limits_.player_rate, limits_.player_burst);
    if (player.tokens < 1.0) {
        ++stats_.rejected_rate;
        error = error_with("ERR_LIMIT_RATE", "player remote rate limit exceeded");
        return false;
    }
    Bucket& entity = entity_buckets_[remote_id];
    refill(entity, limits_.entity_rate, limits_.entity_burst);
    if (entity.tokens < 1.0) {
        ++stats_.rejected_rate;
        error = error_with("ERR_LIMIT_RATE", "remote entity rate limit exceeded");
        return false;
    }
    player.tokens -= 1.0;
    entity.tokens -= 1.0;
    return true;
}

void RemoteRuntime::notify_error(uint32_t cid, const std::string& error) {
    if (!hooks_.on_error) return;
    try {
        hooks_.on_error(cid, error);
    } catch (...) {
    }
}

void RemoteRuntime::notify_result(uint32_t cid, bool ok, const std::string& payload_json,
                                  const std::string& error) {
    if (!hooks_.on_result) return;
    try {
        hooks_.on_result(cid, ok, payload_json.empty() ? std::string("null") : payload_json, error);
    } catch (...) {
    }
}

void RemoteRuntime::fail_pending(uint32_t cid, const std::string& error) {
    auto it = pending_local_.find(cid);
    if (it == pending_local_.end()) return;
    pending_local_.erase(it);
    notify_result(cid, false, "null", error);
}

void RemoteRuntime::send_remote_error_to_server(uint32_t cid, const std::string& error) {
    if (!send_to_server_) return;
    json::Value v = json::Value::make_object();
    v["type"] = json::Value::make_string("remote_error");
    v["cid"] = json::Value::make_unsigned(cid);
    v["error"] = json::Value::make_string(error);
    const std::string text = v.dump(0);
    stats_.bytes_out += text.size();
    send_to_server_(text, true);
}

void RemoteRuntime::send_remote_error_to_client(uint32_t peer_id, uint32_t cid, const std::string& error) {
    if (!send_to_client_) return;
    json::Value v = json::Value::make_object();
    v["type"] = json::Value::make_string("remote_error");
    v["cid"] = json::Value::make_unsigned(cid);
    v["error"] = json::Value::make_string(error);
    const std::string text = v.dump(0);
    stats_.bytes_out += text.size();
    send_to_client_(peer_id, text, true);
}

void RemoteRuntime::send_remote_result_to_client(uint32_t peer_id, uint32_t cid, bool ok,
                                                 const std::string& payload_json,
                                                 const std::string& error) {
    if (!send_to_client_) return;
    json::Value v = json::Value::make_object();
    v["type"] = json::Value::make_string("remote_result");
    v["cid"] = json::Value::make_unsigned(cid);
    v["ok"] = json::Value::make_bool(ok);
    if (ok) {
        bool parsed = false;
        json::Value payload = payload_value_from(payload_json.empty() ? "null" : payload_json, parsed);
        v["payload"] = payload;
    } else {
        v["error"] = json::Value::make_string(error.empty() ? error_with("ERR_NO_HANDLER", "remote invoke failed") : error);
    }
    const std::string text = v.dump(0);
    stats_.bytes_out += text.size();
    send_to_client_(peer_id, text, true);
}

void RemoteRuntime::send_remote_result_to_server(uint32_t cid, bool ok, const std::string& payload_json,
                                                 const std::string& error) {
    if (!send_to_server_) return;
    json::Value v = json::Value::make_object();
    v["type"] = json::Value::make_string("remote_result");
    v["cid"] = json::Value::make_unsigned(cid);
    v["ok"] = json::Value::make_bool(ok);
    if (ok) {
        bool parsed = false;
        json::Value payload = payload_value_from(payload_json.empty() ? "null" : payload_json, parsed);
        v["payload"] = payload;
    } else {
        v["error"] = json::Value::make_string(error.empty() ? error_with("ERR_NO_HANDLER", "remote invoke failed") : error);
    }
    const std::string text = v.dump(0);
    stats_.bytes_out += text.size();
    send_to_server_(text, true);
}

bool RemoteRuntime::client_fire_server(const std::string& name, RemoteKind kind,
                                       const std::string& payload_json, bool reliable,
                                       std::string& error) {
    if (side_ != RemoteSide::Client) {
        error = error_with("ERR_OWNERSHIP", "client call on non-client remote runtime");
        return false;
    }
    if (kind != RemoteKind::Event) {
        error = error_with("ERR_INVALID_ARG", "FireServer requires a RemoteEvent");
        return false;
    }
    uint32_t rid = 0;
    if (!resolve_remote(name, kind, rid, error)) return false;
    std::string canonical;
    if (!validate_payload(payload_json, limits_, canonical, error)) {
        ++stats_.rejected_payload;
        return false;
    }
    if (!send_to_server_) {
        error = error_with("ERR_NOT_CONNECTED", "no remote transport");
        return false;
    }
    const uint32_t cid = next_cid_++;
    json::Value v = json::Value::make_object();
    v["type"] = json::Value::make_string("remote_call");
    v["action"] = json::Value::make_string("fire");
    v["cid"] = json::Value::make_unsigned(cid);
    v["name"] = json::Value::make_string(name);
    v["kind"] = json::Value::make_string(kind_name(kind));
    bool parsed = false;
    v["payload"] = payload_value_from(canonical, parsed);
    v["reliable"] = json::Value::make_bool(reliable);
    const std::string text = v.dump(0);
    stats_.bytes_out += text.size();
    ++stats_.sent_fire;
    send_to_server_(text, reliable);
    return true;
}

uint32_t RemoteRuntime::client_invoke_server(const std::string& name, RemoteKind kind,
                                             const std::string& payload_json, std::string& error) {
    if (side_ != RemoteSide::Client) {
        error = error_with("ERR_OWNERSHIP", "client call on non-client remote runtime");
        return 0;
    }
    if (kind != RemoteKind::Function) {
        error = error_with("ERR_INVALID_ARG", "InvokeServer requires a RemoteFunction");
        return 0;
    }
    uint32_t rid = 0;
    if (!resolve_remote(name, kind, rid, error)) return 0;
    std::string canonical;
    if (!validate_payload(payload_json, limits_, canonical, error)) {
        ++stats_.rejected_payload;
        return 0;
    }
    if (!send_to_server_) {
        error = error_with("ERR_NOT_CONNECTED", "no remote transport");
        return 0;
    }
    if (pending_local_.size() >= limits_.max_pending_invokes) {
        ++stats_.rejected_rate;
        error = error_with("ERR_LIMIT_RATE", "too many pending remote invokes");
        return 0;
    }
    const uint32_t cid = next_cid_++;
    json::Value v = json::Value::make_object();
    v["type"] = json::Value::make_string("remote_call");
    v["action"] = json::Value::make_string("invoke");
    v["cid"] = json::Value::make_unsigned(cid);
    v["name"] = json::Value::make_string(name);
    v["kind"] = json::Value::make_string(kind_name(kind));
    bool parsed = false;
    v["payload"] = payload_value_from(canonical, parsed);
    v["reliable"] = json::Value::make_bool(true);
    Pending p;
    p.peer_id = 0;
    p.kind = kind;
    p.is_invoke = true;
    pending_local_[cid] = p;
    const std::string text = v.dump(0);
    stats_.bytes_out += text.size();
    ++stats_.sent_invoke;
    send_to_server_(text, true);
    return cid;
}

bool RemoteRuntime::server_fire_clients(uint32_t peer_id, const std::string& name,
                                        const std::string& payload_json, bool reliable,
                                        std::string& error) {
    if (side_ != RemoteSide::Server) {
        error = error_with("ERR_OWNERSHIP", "server call on non-server remote runtime");
        return false;
    }
    if (peer_id == 0) {
        error = error_with("ERR_INVALID_ARG", "invalid target player");
        return false;
    }
    uint32_t rid = 0;
    if (!resolve_remote(name, RemoteKind::Event, rid, error)) return false;
    std::string canonical;
    if (!validate_payload(payload_json, limits_, canonical, error)) {
        ++stats_.rejected_payload;
        return false;
    }
    if (!send_to_client_) {
        error = error_with("ERR_NOT_CONNECTED", "no remote transport");
        return false;
    }
    const uint32_t cid = next_cid_++;
    json::Value v = json::Value::make_object();
    v["type"] = json::Value::make_string("remote_fire");
    v["cid"] = json::Value::make_unsigned(cid);
    v["name"] = json::Value::make_string(name);
    v["kind"] = json::Value::make_string("event");
    bool parsed = false;
    v["payload"] = payload_value_from(canonical, parsed);
    v["reliable"] = json::Value::make_bool(reliable);
    const std::string text = v.dump(0);
    stats_.bytes_out += text.size();
    ++stats_.sent_fire;
    send_to_client_(peer_id, text, reliable);
    return true;
}

bool RemoteRuntime::server_fire_all(const std::string& name, const std::string& payload_json,
                                    bool reliable, std::string& error) {
    if (side_ != RemoteSide::Server) {
        error = error_with("ERR_OWNERSHIP", "server call on non-server remote runtime");
        return false;
    }
    if (!peer_provider_) {
        error = error_with("ERR_NOT_CONNECTED", "no peer provider");
        return false;
    }
    std::vector<uint32_t> peers = peer_provider_();
    for (uint32_t peer_id : peers) {
        if (!server_fire_clients(peer_id, name, payload_json, reliable, error)) return false;
    }
    return true;
}

bool RemoteRuntime::server_fire_radius(const math::Vec3& center, float radius, const std::string& name,
                                       const std::string& payload_json, bool reliable,
                                       std::string& error) {
    if (side_ != RemoteSide::Server) {
        error = error_with("ERR_OWNERSHIP", "server call on non-server remote runtime");
        return false;
    }
    if (!std::isfinite(radius) || radius < 0.0f) {
        error = error_with("ERR_INVALID_ARG", "invalid radius");
        return false;
    }
    if (!peer_provider_ || !peer_position_) {
        error = error_with("ERR_NOT_CONNECTED", "no peer position provider");
        return false;
    }
    // Validate once even when no peers are in range.
    uint32_t rid = 0;
    if (!resolve_remote(name, RemoteKind::Event, rid, error)) return false;
    std::string canonical;
    if (!validate_payload(payload_json, limits_, canonical, error)) {
        ++stats_.rejected_payload;
        return false;
    }
    std::vector<uint32_t> peers = peer_provider_();
    const float r2 = radius * radius;
    for (uint32_t peer_id : peers) {
        math::Vec3 pos{};
        if (!peer_position_(peer_id, pos)) continue;
        const float dx = pos.x - center.x;
        const float dy = pos.y - center.y;
        const float dz = pos.z - center.z;
        if (dx * dx + dy * dy + dz * dz > r2) continue;
        if (!server_fire_clients(peer_id, name, canonical, reliable, error)) return false;
    }
    return true;
}

uint32_t RemoteRuntime::server_invoke_client(uint32_t peer_id, const std::string& name,
                                             const std::string& payload_json, std::string& error) {
    if (side_ != RemoteSide::Server) {
        error = error_with("ERR_OWNERSHIP", "server call on non-server remote runtime");
        return 0;
    }
    if (peer_id == 0) {
        error = error_with("ERR_INVALID_ARG", "invalid target player");
        return 0;
    }
    uint32_t rid = 0;
    if (!resolve_remote(name, RemoteKind::Function, rid, error)) return 0;
    std::string canonical;
    if (!validate_payload(payload_json, limits_, canonical, error)) {
        ++stats_.rejected_payload;
        return 0;
    }
    if (!send_to_client_) {
        error = error_with("ERR_NOT_CONNECTED", "no remote transport");
        return 0;
    }
    if (pending_local_.size() >= limits_.max_pending_invokes) {
        ++stats_.rejected_rate;
        error = error_with("ERR_LIMIT_RATE", "too many pending remote invokes");
        return 0;
    }
    const uint32_t cid = next_cid_++;
    json::Value v = json::Value::make_object();
    v["type"] = json::Value::make_string("remote_invoke");
    v["cid"] = json::Value::make_unsigned(cid);
    v["name"] = json::Value::make_string(name);
    v["kind"] = json::Value::make_string("function");
    bool parsed = false;
    v["payload"] = payload_value_from(canonical, parsed);
    Pending p;
    p.peer_id = peer_id;
    p.kind = RemoteKind::Function;
    p.is_invoke = true;
    pending_local_[cid] = p;
    const std::string text = v.dump(0);
    stats_.bytes_out += text.size();
    ++stats_.sent_invoke;
    send_to_client_(peer_id, text, true);
    return cid;
}

void RemoteRuntime::handle_remote_call(const json::Value& root, uint32_t peer_id) {
    uint32_t cid = 0;
    if (!read_cid(root, cid, false)) {
        ++stats_.rejected_payload;
        return;
    }
    std::string action;
    if (!read_string(root, "action", action, true)) {
        send_remote_error_to_client(peer_id, cid, error_with("ERR_INVALID_ARG", "missing remote action"));
        return;
    }
    const bool is_invoke = action == "invoke";
    if (!is_invoke && action != "fire") {
        send_remote_error_to_client(peer_id, cid, error_with("ERR_INVALID_ARG", "unknown remote action"));
        return;
    }
    auto respond_error = [&](const std::string& err) {
        if (is_invoke) send_remote_result_to_client(peer_id, cid, false, "null", err);
        else send_remote_error_to_client(peer_id, cid, err);
    };
    std::string name;
    if (!read_string(root, "name", name, true)) {
        respond_error(error_with("ERR_INVALID_ARG", "missing remote name"));
        return;
    }
    std::string kind_s;
    if (!read_string(root, "kind", kind_s, true)) {
        respond_error(error_with("ERR_INVALID_ARG", "missing remote kind"));
        return;
    }
    RemoteKind kind{};
    if (!parse_kind(kind_s, kind)) {
        respond_error(error_with("ERR_INVALID_ARG", "invalid remote kind"));
        return;
    }
    const json::Value* payload_v = root.find("payload");
    json::Value null_payload;
    if (!payload_v) payload_v = &null_payload;
    std::string canonical;
    std::string err;
    if (!validate_payload_value(*payload_v, limits_, canonical, err)) {
        ++stats_.rejected_payload;
        respond_error(err);
        return;
    }
    uint32_t rid = 0;
    if (!resolve_remote(name, kind, rid, err)) {
        ++stats_.rejected_remote;
        respond_error(err);
        return;
    }
    const RemoteKind expected_kind = is_invoke ? RemoteKind::Function : RemoteKind::Event;
    if (kind != expected_kind) {
        ++stats_.rejected_remote;
        respond_error(error_with("ERR_INVALID_ARG", "remote kind does not match action"));
        return;
    }
    if (!check_rate(peer_id, rid, err)) {
        respond_error(err);
        return;
    }
    if (is_invoke) {
        ++stats_.received_invoke;
        if (!hooks_.on_invoke) {
            respond_error(error_with("ERR_NO_HANDLER", "no remote invoke handler"));
            return;
        }
        std::string result = "null";
        std::string hook_error;
        bool ok = false;
        try {
            ok = hooks_.on_invoke(name, canonical, peer_id, result, hook_error);
        } catch (const std::exception& ex) {
            hook_error = error_with("ERR_SCRIPT", std::string("invoke handler failed: ") + ex.what());
        } catch (...) {
            hook_error = error_with("ERR_SCRIPT", "invoke handler failed");
        }
        if (!ok) {
            if (hook_error.empty()) hook_error = error_with("ERR_NO_HANDLER", "no remote invoke handler");
            send_remote_result_to_client(peer_id, cid, false, "null", hook_error);
            return;
        }
        std::string result_canonical;
        std::string result_err;
        if (!validate_payload(result.empty() ? "null" : result, limits_, result_canonical, result_err)) {
            ++stats_.rejected_payload;
            send_remote_result_to_client(peer_id, cid, false, "null", result_err);
            return;
        }
        send_remote_result_to_client(peer_id, cid, true, result_canonical, "");
    } else {
        ++stats_.received_fire;
        if (hooks_.on_event) {
            try {
                hooks_.on_event(name, canonical, peer_id);
            } catch (const std::exception& ex) {
                send_remote_error_to_client(peer_id, cid,
                    error_with("ERR_SCRIPT", std::string("event handler failed: ") + ex.what()));
            } catch (...) {
                send_remote_error_to_client(peer_id, cid,
                    error_with("ERR_SCRIPT", "event handler failed"));
            }
        }
    }
}

void RemoteRuntime::handle_remote_fire(const json::Value& root) {
    uint32_t cid = 0;
    read_cid(root, cid, false);
    std::string name;
    std::string err;
    if (!read_string(root, "name", name, true)) {
        notify_error(cid, error_with("ERR_INVALID_ARG", "missing remote name"));
        return;
    }
    std::string kind_s;
    if (!read_string(root, "kind", kind_s, true)) kind_s = "event";
    RemoteKind kind{};
    if (!parse_kind(kind_s, kind) || kind != RemoteKind::Event) {
        notify_error(cid, error_with("ERR_INVALID_ARG", "remote fire requires a RemoteEvent"));
        return;
    }
    const json::Value* payload_v = root.find("payload");
    json::Value null_payload;
    if (!payload_v) payload_v = &null_payload;
    std::string canonical;
    if (!validate_payload_value(*payload_v, limits_, canonical, err)) {
        ++stats_.rejected_payload;
        notify_error(cid, err);
        return;
    }
    uint32_t rid = 0;
    if (!resolve_remote(name, kind, rid, err)) {
        ++stats_.rejected_remote;
        notify_error(cid, err);
        return;
    }
    ++stats_.received_fire;
    if (!hooks_.on_event) return;
    try {
        hooks_.on_event(name, canonical, 0);
    } catch (const std::exception& ex) {
        notify_error(cid, error_with("ERR_SCRIPT", std::string("event handler failed: ") + ex.what()));
    } catch (...) {
        notify_error(cid, error_with("ERR_SCRIPT", "event handler failed"));
    }
}

void RemoteRuntime::handle_remote_invoke(const json::Value& root) {
    uint32_t cid = 0;
    if (!read_cid(root, cid, true)) {
        notify_error(0, error_with("ERR_INVALID_ARG", "missing remote invoke correlation id"));
        return;
    }
    auto respond_error = [&](const std::string& err) {
        send_remote_result_to_server(cid, false, "null", err);
    };
    std::string name;
    if (!read_string(root, "name", name, true)) {
        respond_error(error_with("ERR_INVALID_ARG", "missing remote name"));
        return;
    }
    const json::Value* payload_v = root.find("payload");
    json::Value null_payload;
    if (!payload_v) payload_v = &null_payload;
    std::string canonical;
    std::string err;
    if (!validate_payload_value(*payload_v, limits_, canonical, err)) {
        ++stats_.rejected_payload;
        respond_error(err);
        return;
    }
    uint32_t rid = 0;
    if (!resolve_remote(name, RemoteKind::Function, rid, err)) {
        ++stats_.rejected_remote;
        respond_error(err);
        return;
    }
    ++stats_.received_invoke;
    if (!hooks_.on_invoke) {
        respond_error(error_with("ERR_NO_HANDLER", "no remote invoke handler"));
        return;
    }
    std::string result = "null";
    std::string hook_error;
    bool ok = false;
    try {
        ok = hooks_.on_invoke(name, canonical, 0, result, hook_error);
    } catch (const std::exception& ex) {
        hook_error = error_with("ERR_SCRIPT", std::string("invoke handler failed: ") + ex.what());
    } catch (...) {
        hook_error = error_with("ERR_SCRIPT", "invoke handler failed");
    }
    if (!ok) {
        if (hook_error.empty()) hook_error = error_with("ERR_NO_HANDLER", "no remote invoke handler");
        send_remote_result_to_server(cid, false, "null", hook_error);
        return;
    }
    std::string result_canonical;
    std::string result_err;
    if (!validate_payload(result.empty() ? "null" : result, limits_, result_canonical, result_err)) {
        ++stats_.rejected_payload;
        send_remote_result_to_server(cid, false, "null", result_err);
        return;
    }
    send_remote_result_to_server(cid, true, result_canonical, "");
}

void RemoteRuntime::handle_remote_result(const json::Value& root, bool from_client, uint32_t peer_id) {
    uint32_t cid = 0;
    if (!read_cid(root, cid, true)) {
        notify_error(0, error_with("ERR_INVALID_ARG", "missing remote_result correlation id"));
        return;
    }
    auto it = pending_local_.find(cid);
    if (it == pending_local_.end()) {
        notify_error(cid, error_with("ERR_OWNERSHIP", "remote_result for unknown correlation id"));
        return;
    }
    if (from_client && it->second.peer_id != peer_id) {
        notify_error(cid, error_with("ERR_OWNERSHIP", "remote_result from unexpected peer"));
        return;
    }
    const bool was_invoke = it->second.is_invoke;
    pending_local_.erase(it);
    bool ok = false;
    if (!read_bool(root, "ok", ok, false, true)) {
        notify_result(cid, false, "null", error_with("ERR_INVALID_ARG", "malformed remote_result"));
        return;
    }
    if (ok) {
        const json::Value* payload_v = root.find("payload");
        std::string canonical = "null";
        if (payload_v) {
            std::string err;
            if (!validate_payload_value(*payload_v, limits_, canonical, err)) {
                ++stats_.rejected_payload;
                notify_result(cid, false, "null", err);
                return;
            }
        }
        if (!was_invoke) {
            notify_error(cid, error_with("ERR_INVALID_ARG", "unexpected remote_result"));
            return;
        }
        notify_result(cid, true, canonical, "");
    } else {
        std::string error;
        if (!read_string(root, "error", error, true)) {
            error = error_with("ERR_NO_HANDLER", "remote invoke failed");
        }
        notify_result(cid, false, "null", error);
    }
}

void RemoteRuntime::handle_remote_error(const json::Value& root, bool from_client, uint32_t peer_id) {
    uint32_t cid = 0;
    if (!read_cid(root, cid, true)) {
        notify_error(0, error_with("ERR_INVALID_ARG", "missing remote_error correlation id"));
        return;
    }
    std::string error;
    if (!read_string(root, "error", error, true) || error.empty()) {
        error = error_with("ERR_INVALID_ARG", "malformed remote_error");
    }
    auto it = pending_local_.find(cid);
    if (it != pending_local_.end()) {
        if (from_client && it->second.peer_id != peer_id) {
            notify_error(cid, error_with("ERR_OWNERSHIP", "remote_error from unexpected peer"));
            return;
        }
        pending_local_.erase(it);
        notify_result(cid, false, "null", error);
        return;
    }
    notify_error(cid, error);
}

void RemoteRuntime::handle_client_packet_inner(uint32_t peer_id, const std::string& json) {
    json::Value root;
    std::string parse_error;
    if (!json::Value::parse(json, root, parse_error)) {
        ++stats_.rejected_payload;
        send_remote_error_to_client(peer_id, 0, error_with("ERR_SERIALIZE", "malformed remote packet: " + parse_error));
        return;
    }
    if (!root.is_object()) {
        ++stats_.rejected_payload;
        send_remote_error_to_client(peer_id, 0, error_with("ERR_INVALID_ARG", "remote packet must be an object"));
        return;
    }
    const json::Value* t = root.find("type");
    if (!t || !t->is_string()) {
        ++stats_.rejected_payload;
        send_remote_error_to_client(peer_id, 0, error_with("ERR_INVALID_ARG", "remote packet missing type"));
        return;
    }
    const std::string& type = t->as_string();
    if (type == "remote_call") {
        handle_remote_call(root, peer_id);
    } else if (type == "remote_result") {
        handle_remote_result(root, true, peer_id);
    } else if (type == "remote_error") {
        handle_remote_error(root, true, peer_id);
    } else {
        ++stats_.rejected_remote;
        send_remote_error_to_client(peer_id, 0, error_with("ERR_INVALID_ARG", "unexpected client remote packet type"));
    }
}

void RemoteRuntime::handle_server_packet_inner(const std::string& json) {
    json::Value root;
    std::string parse_error;
    if (!json::Value::parse(json, root, parse_error)) {
        ++stats_.rejected_payload;
        notify_error(0, error_with("ERR_SERIALIZE", "malformed remote packet: " + parse_error));
        return;
    }
    if (!root.is_object()) {
        ++stats_.rejected_payload;
        notify_error(0, error_with("ERR_INVALID_ARG", "remote packet must be an object"));
        return;
    }
    const json::Value* t = root.find("type");
    if (!t || !t->is_string()) {
        ++stats_.rejected_payload;
        notify_error(0, error_with("ERR_INVALID_ARG", "remote packet missing type"));
        return;
    }
    const std::string& type = t->as_string();
    if (type == "remote_fire") {
        handle_remote_fire(root);
    } else if (type == "remote_invoke") {
        handle_remote_invoke(root);
    } else if (type == "remote_result") {
        handle_remote_result(root, false, 0);
    } else if (type == "remote_error") {
        handle_remote_error(root, false, 0);
    } else {
        ++stats_.rejected_remote;
        notify_error(0, error_with("ERR_INVALID_ARG", "unexpected server remote packet type"));
    }
}

void RemoteRuntime::on_client_packet(uint32_t peer_id, const std::string& json) {
    if (side_ != RemoteSide::Server) return;
    stats_.bytes_in += json.size();
    if (json.size() > limits_.hard_payload_bytes) {
        ++stats_.rejected_payload;
        send_remote_error_to_client(peer_id, 0, error_with("ERR_SERIALIZE", "remote packet exceeds hard byte cap"));
        return;
    }
    handle_client_packet_inner(peer_id, json);
}

void RemoteRuntime::on_server_packet(const std::string& json) {
    if (side_ != RemoteSide::Client) return;
    stats_.bytes_in += json.size();
    if (json.size() > limits_.hard_payload_bytes) {
        ++stats_.rejected_payload;
        notify_error(0, error_with("ERR_SERIALIZE", "remote packet exceeds hard byte cap"));
        return;
    }
    handle_server_packet_inner(json);
}

void RemoteRuntime::on_peer_disconnect(uint32_t peer_id) {
    player_buckets_.erase(peer_id);
    if (side_ != RemoteSide::Server) return;
    std::vector<uint32_t> cids;
    for (const auto& [cid, p] : pending_local_) {
        if (p.peer_id == peer_id) cids.push_back(cid);
    }
    for (uint32_t cid : cids) {
        fail_pending(cid, error_with("ERR_DISCONNECT", "peer disconnected"));
    }
}

void RemoteRuntime::on_disconnect(const std::string& reason) {
    std::string err = error_with("ERR_DISCONNECT", reason.empty() ? "disconnected" : reason);
    std::vector<uint32_t> cids;
    cids.reserve(pending_local_.size());
    for (const auto& [cid, p] : pending_local_) cids.push_back(cid);
    for (uint32_t cid : cids) {
        auto it = pending_local_.find(cid);
        if (it == pending_local_.end()) continue;
        pending_local_.erase(it);
        notify_result(cid, false, "null", err);
    }
    player_buckets_.clear();
    entity_buckets_.clear();
}


bool find_remote_entity_in_registry(const crumblt::Registry& registry,
                                    const std::unordered_map<uint32_t, entt::entity>* id_to_entity,
                                    const std::string& name, RemoteKind kind, uint32_t& out_id) {
    out_id = 0;
    const char* want_class = kind == RemoteKind::Function ? "RemoteFunction" : "RemoteEvent";
    auto matches = [&](entt::entity e) -> bool {
        if (e == entt::null || !registry.valid(e)) return false;
        const auto* tag = registry.try_get<crumblt::ecs::ClassTag>(e);
        if (!tag || tag->name != want_class) return false;
        const auto* nm = registry.try_get<crumblt::ecs::Name>(e);
        return nm && nm->value == name;
    };
    if (id_to_entity && !id_to_entity->empty()) {
        std::vector<uint32_t> ids;
        ids.reserve(id_to_entity->size());
        for (const auto& kv : *id_to_entity) ids.push_back(kv.first);
        std::sort(ids.begin(), ids.end());
        for (uint32_t id : ids) {
            auto it = id_to_entity->find(id);
            if (it != id_to_entity->end() && matches(it->second)) {
                out_id = id;
                return true;
            }
        }
    }
    std::vector<std::pair<uint32_t, entt::entity>> hits;
    for (auto [e, tag] : registry.view<const crumblt::ecs::ClassTag>().each()) {
        if (tag.name != want_class) continue;
        if (matches(e)) hits.emplace_back(static_cast<uint32_t>(e), e);
    }
    if (hits.empty()) return false;
    std::sort(hits.begin(), hits.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    out_id = hits.front().first;
    return true;
}

} // namespace crumblt::remotes
