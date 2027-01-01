#pragma once
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>
namespace crumblt::launcher {
enum class AppKind { Client, Studio };
struct AppEntry { std::string url; std::string sha256; };
struct Manifest { std::string version; AppEntry client; AppEntry studio; std::string notes; };
struct CurrentPointer { std::string client_version; std::string studio_version; int64_t installed_at{0}; };
struct Options {
    std::string manifest_url{"https://crumblt.com/latest.json"};
    std::string manifest_fallback{"https://github.com/ORB-I/Crumblt_V3/releases/latest/download/latest.json"};
    AppKind app{AppKind::Client};
    bool skip_other{false};
    std::string root_override; // test isolation (env CRUMBLT_LAUNCHER_ROOT)
};
struct Progress {
    std::string status;
    double fraction{0.0}; // 0..1, -1 indeterminate
    bool done{false};
    bool failed{false};
    bool warning{false};
    std::string error;
    std::filesystem::path launch_exe;
};
using ProgressFn = std::function<void(const Progress&)>;
const char* app_dir_name(AppKind a);
const char* app_exe_name(AppKind a);
const char* app_display_name(AppKind a);
std::filesystem::path install_root(const Options& o);
std::filesystem::path version_dir(const std::filesystem::path& root, AppKind a, const std::string& v);
std::filesystem::path app_exe(const std::filesystem::path& root, AppKind a, const std::string& v);
std::filesystem::path pointer_path(const std::filesystem::path& root);
bool parse_manifest(const std::string& body, Manifest& out, std::string& error);
bool parse_pointer(const std::string& body, CurrentPointer& out);
std::string dump_pointer(const CurrentPointer& p);
std::string current_version(const std::filesystem::path& root, AppKind a);
bool version_newer(const std::string& a, const std::string& b);
bool verify_download_checksum(const std::filesystem::path& file, const std::string& expected_sha256);
bool download_file(const std::string& url, const std::filesystem::path& dest, const std::function<void(double)>& on_frac, std::string& error);
std::string sha256_file_hex(const std::filesystem::path& path);
bool extract_zip(const std::filesystem::path& zip, const std::filesystem::path& dest_dir, std::string& error);
Progress run_update(const Options& opts, const ProgressFn& on_progress);
// Verified-account token handoff: refresh saved Supabase session, mint via
// supervisor POST /api/v1/auth/account, write owner-only token file.
bool acquire_launcher_token(const std::filesystem::path& supabase_json,
                            const std::filesystem::path& session_path,
                            const std::filesystem::path& token_out,
                            const std::string& supervisor_url,
                            std::string& error);
bool register_installed_app(const std::filesystem::path& launcher_exe, AppKind app, const std::string& version, std::string& error);
bool unregister_installed_app(AppKind app);
} // namespace crumblt::launcher
