#pragma once

#include <cstdint>
#include <string>

#ifdef ERROR
#undef ERROR
#endif

namespace crumblt::log {

enum class Level { DEBUG_LVL, INFO_LVL, WARN_LVL, ERROR_LVL };

struct CorrelationContext {
    uint64_t tick{0};
    int32_t entity_id{-1};
    int32_t client_id{-1};
};

const char* level_to_string(Level lvl);
// Minimum level emitted; set via CRUMBLT_LOG_LEVEL env (debug/info/warn/error)
// or set_min_level(). Default: info.
void set_min_level(Level lvl);
Level min_level();
bool parse_level(const std::string& text, Level& out);
void structured_log(Level lvl, const CorrelationContext& ctx, const std::string& component, const std::string& message);
void info(uint64_t tick, int32_t client_id, int32_t entity_id, const std::string& comp, const std::string& msg);
void warn(uint64_t tick, int32_t client_id, int32_t entity_id, const std::string& comp, const std::string& msg);
void error(uint64_t tick, int32_t client_id, int32_t entity_id, const std::string& comp, const std::string& msg);
void debug(uint64_t tick, int32_t client_id, int32_t entity_id, const std::string& comp, const std::string& msg);

} // namespace crumblt::log
