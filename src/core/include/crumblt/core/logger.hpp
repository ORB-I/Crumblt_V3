#pragma once

#include <iostream>
#include <string>
#include <sstream>
#include <cstdint>
#include <chrono>
#include <iomanip>

#ifdef ERROR
#undef ERROR
#endif

namespace crumblt::log {

enum class Level {
    DEBUG_LVL,
    INFO_LVL,
    WARN_LVL,
    ERROR_LVL
};

struct CorrelationContext {
    uint64_t tick{0};
    int32_t entity_id{-1};
    int32_t client_id{-1};
};

inline const char* level_to_string(Level lvl) {
    switch (lvl) {
        case Level::DEBUG_LVL: return "DEBUG";
        case Level::INFO_LVL:  return "INFO";
        case Level::WARN_LVL:  return "WARN";
        case Level::ERROR_LVL: return "ERROR";
        default:               return "INFO";
    }
}

inline void structured_log(
    Level lvl,
    const CorrelationContext& ctx,
    const std::string& component,
    const std::string& message
) {
    auto now = std::chrono::system_clock::now();
    auto in_time_t = std::chrono::system_clock::to_time_t(now);
    std::stringstream time_ss;
    time_ss << std::put_time(std::localtime(&in_time_t), "%H:%M:%S");

    std::cout << "[" << time_ss.str() << "] "
              << "[" << level_to_string(lvl) << "] "
              << "[" << component << "] "
              << "[Tick=" << ctx.tick;

    if (ctx.client_id >= 0) {
        std::cout << " | ClientID=" << ctx.client_id;
    } else {
        std::cout << " | ClientID=-";
    }

    if (ctx.entity_id >= 0) {
        std::cout << " | EntityID=" << ctx.entity_id;
    } else {
        std::cout << " | EntityID=-";
    }

    std::cout << "] " << message << std::endl;
}

inline void info(uint64_t tick, int32_t client_id, int32_t entity_id, const std::string& comp, const std::string& msg) {
    structured_log(Level::INFO_LVL, {tick, entity_id, client_id}, comp, msg);
}

inline void warn(uint64_t tick, int32_t client_id, int32_t entity_id, const std::string& comp, const std::string& msg) {
    structured_log(Level::WARN_LVL, {tick, entity_id, client_id}, comp, msg);
}

inline void error(uint64_t tick, int32_t client_id, int32_t entity_id, const std::string& comp, const std::string& msg) {
    structured_log(Level::ERROR_LVL, {tick, entity_id, client_id}, comp, msg);
}

} // namespace crumblt::log
