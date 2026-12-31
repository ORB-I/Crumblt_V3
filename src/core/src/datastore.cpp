#include "crumblt/core/datastore.hpp"

#include <cmath>
#include <filesystem>

#include "crumblt/core/io.hpp"
#include "crumblt/core/json.hpp"

namespace crumblt::datastore {

namespace {
constexpr const char* kErrPrefix = "ERR_INVALID_ARG ";
constexpr const char* kLimitPrefix = "ERR_LIMIT ";
constexpr size_t kMaxFileBytes = kMaxRoomBytes * 2u + 64u * 1024u;
} // namespace

bool DataStore::validate_ns_key(const std::string& ns, const std::string& key,
                                std::string& error) {
    if (ns.empty() || ns.size() > kMaxNamespaceBytes) {
        error = std::string(kErrPrefix) + "datastore namespace must be 1.." +
                std::to_string(kMaxNamespaceBytes) + " bytes";
        return false;
    }
    if (key.empty() || key.size() > kMaxKeyBytes) {
        error = std::string(kErrPrefix) + "datastore key must be 1.." +
                std::to_string(kMaxKeyBytes) + " bytes";
        return false;
    }
    for (unsigned char c : ns) {
        if (c < 0x20 || c == 0x7f) { error = std::string(kErrPrefix) + "datastore namespace has control characters"; return false; }
    }
    for (unsigned char c : key) {
        if (c < 0x20 || c == 0x7f) { error = std::string(kErrPrefix) + "datastore key has control characters"; return false; }
    }
    return true;
}

size_t DataStore::entry_bytes(const std::string& key, const std::string& value) {
    return key.size() + value.size();
}

size_t DataStore::bytes_used() const {
    size_t total = 0;
    for (const auto& [ns, entries] : data_) {
        total += ns.size();
        for (const auto& [k, v] : entries) total += entry_bytes(k, v);
    }
    return total;
}

void DataStore::clear() { data_.clear(); }

bool DataStore::load(std::string& error) {
    data_.clear();
    if (file_path_.empty()) return true;
    std::error_code ec;
    if (!std::filesystem::exists(file_path_, ec)) return true;
    std::string text;
    if (!io::read_file(file_path_, text, &error, kMaxFileBytes)) return false;
    if (text.empty()) return true;
    json::Value root;
    if (!json::Value::parse(text, root, error)) {
        error = "datastore file is not valid JSON: " + error;
        data_.clear();
        return false;
    }
    if (!root.is_object()) {
        error = "datastore file root must be an object";
        data_.clear();
        return false;
    }
    const json::Value* vers = root.find("version");
    if (!vers || !vers->is_number() || vers->as_number() != 1.0) {
        error = "datastore file has unsupported version";
        data_.clear();
        return false;
    }
    const json::Value* nss = root.find("namespaces");
    if (nss && !nss->is_object()) {
        error = "datastore file namespaces must be an object";
        data_.clear();
        return false;
    }
    if (nss) {
        if (nss->as_object().size() > kMaxNamespaces) {
            error = std::string(kLimitPrefix) + "datastore file has too many namespaces";
            data_.clear();
            return false;
        }
        for (const auto& [ns, ns_val] : nss->as_object()) {
            if (!ns_val.is_object()) {
                error = "datastore file namespace entries must be objects";
                data_.clear();
                return false;
            }
            if (ns_val.as_object().size() > kMaxKeysPerNamespace) {
                error = std::string(kLimitPrefix) + "datastore file namespace has too many keys";
                data_.clear();
                return false;
            }
            for (const auto& [key, val] : ns_val.as_object()) {
                std::string e;
                if (!validate_ns_key(ns, key, e)) { error = e; data_.clear(); return false; }
                std::string canon = val.dump(0);
                if (canon.size() > kMaxValueBytes) {
                    error = std::string(kLimitPrefix) + "datastore value exceeds 65536 bytes";
                    data_.clear();
                    return false;
                }
                data_[ns][key] = std::move(canon);
            }
        }
    }
    if (bytes_used() > kMaxRoomBytes) {
        error = std::string(kLimitPrefix) + "datastore exceeds 1048576 bytes per room";
        data_.clear();
        return false;
    }
    return true;
}

bool DataStore::save(std::string& error) const {
    if (file_path_.empty()) return true;
    json::Value root = json::Value::make_object();
    root["version"] = json::Value::make_number(1);
    json::Value nss = json::Value::make_object();
    for (const auto& [ns, entries] : data_) {
        json::Value obj = json::Value::make_object();
        for (const auto& [k, v] : entries) {
            json::Value parsed;
            std::string perr;
            if (json::Value::parse(v, parsed, perr)) obj[k] = parsed;
            else obj[k] = json::Value();
        }
        nss[ns] = obj;
    }
    root["namespaces"] = nss;
    const std::filesystem::path path(file_path_);
    if (path.has_parent_path()) {
        if (!io::ensure_directory(path.parent_path(), &error)) return false;
    }
    return io::atomic_write_file(path, root.dump(0), &error);
}

bool DataStore::get(const std::string& ns, const std::string& key, std::string& out_json,
                    bool& found, std::string& error) const {
    found = false;
    out_json.clear();
    if (!validate_ns_key(ns, key, error)) return false;
    const auto ns_it = data_.find(ns);
    if (ns_it == data_.end()) return true;
    const auto key_it = ns_it->second.find(key);
    if (key_it == ns_it->second.end()) return true;
    out_json = key_it->second;
    found = true;
    return true;
}

bool DataStore::set(const std::string& ns, const std::string& key,
                    const std::string& json_value, std::string& error) {
    if (!validate_ns_key(ns, key, error)) return false;
    json::Value parsed;
    if (!json::Value::parse(json_value, parsed, error)) {
        error = std::string("ERR_SERIALIZE ") + error;
        return false;
    }
    const std::string canon = parsed.dump(0);
    if (canon.size() > kMaxValueBytes) {
        error = std::string(kLimitPrefix) + "datastore value exceeds 65536 bytes";
        return false;
    }
    if (data_.find(ns) == data_.end() && data_.size() >= kMaxNamespaces) {
        error = std::string(kLimitPrefix) + "datastore namespace limit (64) reached";
        return false;
    }
    auto& entries = data_[ns];
    const auto existing = entries.find(key);
    const size_t old_bytes = existing != entries.end() ? entry_bytes(key, existing->second) : 0;
    if (existing == entries.end() && entries.size() >= kMaxKeysPerNamespace) {
        error = std::string(kLimitPrefix) + "datastore key limit (1024) reached for namespace";
        return false;
    }
    const size_t new_total = bytes_used() - old_bytes + entry_bytes(key, canon);
    if (new_total > kMaxRoomBytes) {
        error = std::string(kLimitPrefix) + "datastore exceeds 1048576 bytes per room";
        return false;
    }
    entries[key] = canon;
    return true;
}

bool DataStore::remove(const std::string& ns, const std::string& key, bool& removed,
                       std::string& error) {
    removed = false;
    if (!validate_ns_key(ns, key, error)) return false;
    const auto ns_it = data_.find(ns);
    if (ns_it == data_.end()) return true;
    removed = ns_it->second.erase(key) > 0;
    if (ns_it->second.empty()) data_.erase(ns_it);
    return true;
}

bool DataStore::increment(const std::string& ns, const std::string& key, double delta,
                          double& out_value, std::string& error) {
    out_value = 0.0;
    if (!validate_ns_key(ns, key, error)) return false;
    if (!std::isfinite(delta)) {
        error = std::string(kErrPrefix) + "datastore increment delta must be finite";
        return false;
    }
    double current = 0.0;
    const auto ns_it = data_.find(ns);
    if (ns_it != data_.end()) {
        const auto key_it = ns_it->second.find(key);
        if (key_it != ns_it->second.end()) {
            json::Value parsed;
            std::string perr;
            if (!json::Value::parse(key_it->second, parsed, perr) || !parsed.is_number()) {
                error = std::string(kErrPrefix) + "datastore value is not a number";
                return false;
            }
            current = parsed.as_number();
        }
    }
    const double updated = current + delta;
    if (!std::isfinite(updated)) {
        error = std::string(kErrPrefix) + "datastore increment overflow";
        return false;
    }
    json::Value nv = json::Value::make_number(updated);
    if (!set(ns, key, nv.dump(0), error)) return false;
    out_value = updated;
    return true;
}

bool DataStore::list_keys(const std::string& ns, std::vector<std::string>& keys,
                          std::string& error) const {
    keys.clear();
    if (ns.empty() || ns.size() > kMaxNamespaceBytes) {
        error = std::string(kErrPrefix) + "datastore namespace must be 1..64 bytes";
        return false;
    }
    const auto ns_it = data_.find(ns);
    if (ns_it == data_.end()) return true;
    keys.reserve(ns_it->second.size());
    for (const auto& [k, v] : ns_it->second) keys.push_back(k);
    return true;
}

} // namespace crumblt::datastore