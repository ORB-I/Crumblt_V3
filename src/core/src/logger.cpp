#include "crumblt/core/logger.hpp"
#include "crumblt/core/io.hpp"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <sstream>

namespace crumblt::log {
namespace {
std::mutex g_mutex;
std::atomic<int> g_min_level{static_cast<int>(Level::INFO_LVL)};
std::atomic<bool> g_explicit{false};
int env_level_once() {
    static const int lvl = [] {
        const char* e = std::getenv("CRUMBLT_LOG_LEVEL");
        if (!e || !*e) return static_cast<int>(Level::INFO_LVL);
        Level parsed;
        if (parse_level(e, parsed)) return static_cast<int>(parsed);
        return static_cast<int>(Level::INFO_LVL);
    }();
    return lvl;
}
int effective_min() {
    if (g_explicit.load()) return g_min_level.load();
    return env_level_once();
}
} // namespace

const char* level_to_string(Level lvl) {
    switch (lvl) {
        case Level::DEBUG_LVL: return "DEBUG";
        case Level::INFO_LVL: return "INFO";
        case Level::WARN_LVL: return "WARN";
        case Level::ERROR_LVL: return "ERROR";
        default: return "INFO";
    }
}
bool parse_level(const std::string& text, Level& out) {
    const std::string v = crumblt::io::ascii_lower(crumblt::io::trim_copy(text));
    if (v == "debug") out = Level::DEBUG_LVL;
    else if (v == "info") out = Level::INFO_LVL;
    else if (v == "warn" || v == "warning") out = Level::WARN_LVL;
    else if (v == "error") out = Level::ERROR_LVL;
    else return false;
    return true;
}
void set_min_level(Level lvl) { g_min_level.store(static_cast<int>(lvl)); g_explicit.store(true); }
Level min_level() { return static_cast<Level>(effective_min()); }

void structured_log(Level lvl, const CorrelationContext& ctx, const std::string& component, const std::string& message) {
    if (static_cast<int>(lvl) < effective_min()) return;
    const auto now = std::chrono::system_clock::now();
    const std::time_t in_time_t = std::chrono::system_clock::to_time_t(now);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &in_time_t);
#else
    localtime_r(&in_time_t, &tm);
#endif
    std::ostringstream time_ss;
    time_ss << std::put_time(&tm, "%H:%M:%S");
    std::ostringstream line;
    line << "[" << time_ss.str() << "] [" << level_to_string(lvl) << "] [" << component << "] "
         << "[Tick=" << ctx.tick
         << " | ClientID=" << (ctx.client_id >= 0 ? std::to_string(ctx.client_id) : std::string("-"))
         << " | EntityID=" << (ctx.entity_id >= 0 ? std::to_string(ctx.entity_id) : std::string("-"))
         << "] " << crumblt::io::sanitize_log_text(message, 4096);
    std::lock_guard<std::mutex> lock(g_mutex);
    std::cout << line.str() << std::endl;
}
void info(uint64_t tick, int32_t client_id, int32_t entity_id, const std::string& comp, const std::string& msg) {
    structured_log(Level::INFO_LVL, {tick, entity_id, client_id}, comp, msg);
}
void warn(uint64_t tick, int32_t client_id, int32_t entity_id, const std::string& comp, const std::string& msg) {
    structured_log(Level::WARN_LVL, {tick, entity_id, client_id}, comp, msg);
}
void error(uint64_t tick, int32_t client_id, int32_t entity_id, const std::string& comp, const std::string& msg) {
    structured_log(Level::ERROR_LVL, {tick, entity_id, client_id}, comp, msg);
}
void debug(uint64_t tick, int32_t client_id, int32_t entity_id, const std::string& comp, const std::string& msg) {
    structured_log(Level::DEBUG_LVL, {tick, entity_id, client_id}, comp, msg);
}
} // namespace crumblt::log
