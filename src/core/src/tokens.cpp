#include "crumblt/core/tokens.hpp"
#include "crumblt/core/json.hpp"
#include "crumblt/core/sha256.hpp"
#include <algorithm>
#include <cctype>
namespace crumblt::auth {
bool has_scope(const TokenRecord& rec, const std::string& scope){
    for(const auto& s: rec.scopes) if(s==scope) return true; return false;
}
static void prune_token_store(TokenStore& store, int64_t now) {
    // Expired or revoked records are indistinguishable from absent tokens to
    // authorize(), so dropping them is safe and keeps the store bounded.
    store.records.erase(
        std::remove_if(store.records.begin(), store.records.end(),
                       [now](const TokenRecord& r) {
                           if (r.revoked_at != 0) return true;
                           return r.expires_at != 0 && now >= r.expires_at;
                       }),
        store.records.end());
    while (store.records.size() >= kMaxTokenRecords) {
        auto oldest = std::min_element(
            store.records.begin(), store.records.end(),
            [](const TokenRecord& a, const TokenRecord& b) { return a.issued_at < b.issued_at; });
        if (oldest == store.records.end()) break;
        store.records.erase(oldest);
    }
}
std::string issue_token(TokenStore& store, const std::string& user_id,
                        const std::vector<std::string>& scopes, int64_t ttl_seconds, int64_t now){
    std::string plain = crypto::generate_opaque_token(); if(plain.empty()) return {};
    prune_token_store(store, now);
    TokenRecord rec; rec.token_hash = crypto::sha256_hex(plain); rec.user_id = user_id;
    rec.scopes = scopes; rec.issued_at = now;
    rec.expires_at = ttl_seconds>0 ? now+ttl_seconds : 0; rec.revoked_at = 0;
    store.records.push_back(std::move(rec)); return plain;
}
bool authorize(const TokenStore& store, const std::string& presented_token,
               const std::string& required_scope, int64_t now, TokenRecord* matched){
    if(presented_token.empty()) return false;
    const std::string hash = crypto::sha256_hex(presented_token);
    for(const auto& rec: store.records){
        if(!crypto::constant_time_equal(rec.token_hash, hash)) continue;
        if(rec.revoked_at!=0) return false;
        if(rec.expires_at!=0 && now>=rec.expires_at) return false;
        if(!required_scope.empty() && !has_scope(rec, required_scope)) return false;
        if(matched) *matched = rec; return true;
    }
    return false;
}
int revoke_tokens_for_user(TokenStore& store, const std::string& user_id, int64_t now) {
    int n = 0;
    for (auto& rec : store.records) {
        if (rec.user_id != user_id) continue;
        if (rec.revoked_at != 0 || (rec.expires_at != 0 && rec.expires_at <= now)) continue;
        rec.revoked_at = now;
        ++n;
    }
    return n;
}

bool revoke_token(TokenStore& store, const std::string& presented_token, int64_t now){
    if(presented_token.empty()) return false;
    const std::string hash = crypto::sha256_hex(presented_token);
    for(auto& rec: store.records){ if(crypto::constant_time_equal(rec.token_hash, hash)){ rec.revoked_at=now; return true; } }
    return false;
}
std::string tokens_to_json(const TokenStore& store){
    using crumblt::json::Value; Value root=Value::make_object(); root["version"]=Value::make_integer(1);
    Value arr=Value::make_array();
    for(const auto& r: store.records){ Value o=Value::make_object(); o["token_hash"]=Value::make_string(r.token_hash); o["user_id"]=Value::make_string(r.user_id); Value sc=Value::make_array(); for(const auto& s: r.scopes) sc.push_back(Value::make_string(s)); o["scopes"]=std::move(sc); o["issued_at"]=Value::make_integer(r.issued_at); o["expires_at"]=Value::make_integer(r.expires_at); o["revoked_at"]=Value::make_integer(r.revoked_at); arr.push_back(std::move(o)); }
    root["tokens"]=std::move(arr); return root.dump(2);
}
bool tokens_from_json(const std::string& text, TokenStore& store){
    using crumblt::json::Value; store.records.clear(); Value root; std::string err;
    if(!Value::parse(text, root, err) || !root.is_object()) return false;
    const Value* arr = root.find("tokens"); if(!arr) return true;
    for(const auto& o: arr->as_array()){ if(!o.is_object()) continue; TokenRecord r; r.token_hash=o["token_hash"].as_string(); r.user_id=o["user_id"].as_string(); if(const Value* sc=o.find("scopes")) for(const auto& s: sc->as_array()) r.scopes.push_back(s.as_string()); r.issued_at=o["issued_at"].as_int64(0); r.expires_at=o["expires_at"].as_int64(0); r.revoked_at=o["revoked_at"].as_int64(0); if(!r.token_hash.empty()) store.records.push_back(std::move(r)); }
    return true;
}

Tier tier_of(const TokenRecord& rec){
    if (has_scope(rec, kScopeAdmin)) return Tier::Owner;
    if (has_scope(rec, kScopeInspect)) return Tier::Tester;
    return Tier::User;
}
const char* tier_name(Tier tier){
    switch (tier) {
        case Tier::Owner: return "owner";
        case Tier::Tester: return "tester";
        case Tier::User: return "user";
    }
    return "user";
}
std::vector<std::string> scopes_for_tier(const std::string& tier){
    std::string t;
    for (char ch : tier) t.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    if (t == "owner" || t == "admin")
        return {kScopeRead, kScopeJoin, kScopeUpload, kScopeInspect, kScopeAdmin};
    if (t == "tester")
        return {kScopeRead, kScopeJoin, kScopeUpload, kScopeInspect};
    return {kScopeRead, kScopeJoin, kScopeUpload};
}
bool can_inspect_room(const TokenRecord& rec, const std::string& uploaded_by){
    const Tier tier = tier_of(rec);
    if (tier == Tier::Owner || tier == Tier::Tester) return true;
    return !rec.user_id.empty() && rec.user_id == uploaded_by;
}
bool can_stop_room(const TokenRecord& rec, const std::string& uploaded_by){
    const Tier tier = tier_of(rec);
    if (tier == Tier::Owner || tier == Tier::Tester) return true;
    return !rec.user_id.empty() && rec.user_id == uploaded_by;
}
bool can_take_down_room(const TokenRecord& rec, const std::string& uploaded_by){
    if (tier_of(rec) == Tier::Owner) return true;
    return !rec.user_id.empty() && rec.user_id == uploaded_by;
}
bool can_spawn_room(const TokenRecord& rec){
    return has_scope(rec, kScopeJoin);
}

std::string bearer_from_header(const std::string& h){
    size_t i=0; while(i<h.size() && std::isspace(static_cast<unsigned char>(h[i]))) i++;
    if(h.size()-i < 7) return {};
    std::string low; for(size_t k=i;k<i+6;k++) low.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(h[k]))));
    if(low!="bearer") return {}; size_t j=i+6; if(!std::isspace(static_cast<unsigned char>(h[j]))) return {};
    while(j<h.size() && std::isspace(static_cast<unsigned char>(h[j]))) j++;
    size_t e=j; while(e<h.size() && !std::isspace(static_cast<unsigned char>(h[e]))) e++;
    std::string tok=h.substr(j,e-j); if(tok.size()>512) return {}; return tok;
}
} // namespace crumblt::auth