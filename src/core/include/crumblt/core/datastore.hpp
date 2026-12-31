#pragma once

// M7 room-scoped persistent key-value store (Task.md C2 "datastore",
// capability "datastore", server-only). Backed by one JSON file under the
// room data directory (atomic write through io::atomic_write_file) or memory
// only when no file path is given. Values are canonical JSON text; the Luau
// API is installed by luau_sandbox.cpp (global table `datastore`).

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace crumblt::datastore {

inline constexpr size_t kMaxNamespaceBytes = 64;
inline constexpr size_t kMaxKeyBytes = 128;
inline constexpr size_t kMaxValueBytes = 64u * 1024u;   // per key
inline constexpr size_t kMaxRoomBytes = 1024u * 1024u;  // whole store
inline constexpr size_t kMaxKeysPerNamespace = 1024;
inline constexpr size_t kMaxNamespaces = 64;

class DataStore {
public:
    explicit DataStore(std::string file_path = {}) : file_path_(std::move(file_path)) {}

    // Loads an existing file into memory. A missing file is an empty store
    // (returns true). Corrupt/oversized files return false with error set and
    // leave the store empty.
    bool load(std::string& error);

    // Writes the current contents to file_path_ (no-op when empty). Atomic.
    bool save(std::string& error) const;

    bool get(const std::string& ns, const std::string& key, std::string& out_json,
             bool& found, std::string& error) const;

    // Validates and canonicalizes json_value via json::parse; enforces caps.
    bool set(const std::string& ns, const std::string& key, const std::string& json_value,
             std::string& error);
    bool remove(const std::string& ns, const std::string& key, bool& removed,
                std::string& error);
    // Atomic numeric increment; missing key starts at 0. Only an existing
    // numeric (finite) value can be incremented.
    bool increment(const std::string& ns, const std::string& key, double delta,
                   double& out_value, std::string& error);
    // Sorted key list for a namespace.
    bool list_keys(const std::string& ns, std::vector<std::string>& keys,
                   std::string& error) const;

    size_t bytes_used() const;
    const std::string& file_path() const { return file_path_; }
    // Drops every namespace/key from memory (does not touch the file).
    void clear();

private:
    static bool validate_ns_key(const std::string& ns, const std::string& key,
                                std::string& error);
    static size_t entry_bytes(const std::string& key, const std::string& value);

    std::string file_path_;
    std::map<std::string, std::map<std::string, std::string>> data_;
};

} // namespace crumblt::datastore