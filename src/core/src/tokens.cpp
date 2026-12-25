#include "crumblt/core/tokens.hpp"
#include "crumblt/core/json.hpp"
#include "crumblt/core/sha256.hpp"
#include <algorithm>
#include <cctype>
namespace crumblt::auth {
bool has_scope(const TokenRecord& rec, const std::string& scope){
    for(const auto& s: rec.scopes) if(s==scope) return true; return false;
}
std::string issue_token(TokenStore& store, const std::string& user_id,
                        const std::vector<std::string>& scopes, int64_t ttl_seconds, int64_t now){
    std::string plain = crypto::generate_opaque_token(); if(plain.empty()) return {};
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