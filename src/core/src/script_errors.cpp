#include "crumblt/core/script_errors.hpp"

#include <chrono>
#include <cstdio>

namespace crumblt::script_errors {

const char* code_name(ErrorCode code) {
    switch (code) {
        case ErrorCode::Parse: return "ERR_PARSE";
        case ErrorCode::Load: return "ERR_LOAD";
        case ErrorCode::Capability: return "ERR_CAPABILITY";
        case ErrorCode::LimitMemory: return "ERR_LIMIT_MEMORY";
        case ErrorCode::LimitFuel: return "ERR_LIMIT_FUEL";
        case ErrorCode::LimitRate: return "ERR_LIMIT_RATE";
        case ErrorCode::LimitSpawn: return "ERR_LIMIT_SPAWN";
        case ErrorCode::InvalidArg: return "ERR_INVALID_ARG";
        case ErrorCode::InvalidHandle: return "ERR_INVALID_HANDLE";
        case ErrorCode::Ownership: return "ERR_OWNERSHIP";
        case ErrorCode::NotFound: return "ERR_NOT_FOUND";
        case ErrorCode::Cycle: return "ERR_CYCLE";
        case ErrorCode::Timeout: return "ERR_TIMEOUT";
        case ErrorCode::Trap: return "ERR_TRAP";
        case ErrorCode::Serialize: return "ERR_SERIALIZE";
        case ErrorCode::Internal: return "ERR_INTERNAL";
    }
    return "ERR_INTERNAL";
}

bool parse_code(const std::string& name, ErrorCode& out) {
    static const ErrorCode all[] = {
        ErrorCode::Parse, ErrorCode::Load, ErrorCode::Capability,
        ErrorCode::LimitMemory, ErrorCode::LimitFuel, ErrorCode::LimitRate,
        ErrorCode::LimitSpawn, ErrorCode::InvalidArg, ErrorCode::InvalidHandle,
        ErrorCode::Ownership, ErrorCode::NotFound, ErrorCode::Cycle,
        ErrorCode::Timeout, ErrorCode::Trap, ErrorCode::Serialize,
        ErrorCode::Internal
    };
    for (ErrorCode code : all) {
        if (name == code_name(code)) {
            out = code;
            return true;
        }
    }
    return false;
}

const char* level_name(int level) {
    switch (level) {
        case 0: return "debug";
        case 1: return "info";
        case 2: return "warn";
        case 3: return "error";
        default: return "info";
    }
}

std::string sanitize_log_text(const std::string& text, size_t max_len) {
    std::string clean;
    clean.reserve(text.size());
    for (unsigned char c : text) {
        if (c == '\n' || c == '\r') clean += ' ';
        else if (c == '\t') clean += '\t';
        else if (c >= 0x20 && c != 0x7f) clean += static_cast<char>(c);
    }
    if (clean.size() > max_len) clean.resize(max_len);
    return clean;
}

std::string format_log_line(const std::string& script_name, const std::string& context,
                            const char* level, const std::string& message,
                            uint32_t entity_id, uint64_t tick) {
    const std::string name = script_name.empty() ? std::string("?") : script_name;
    const std::string ctx = context.empty() ? std::string("Server") : context;
    const char* lvl = (level && *level) ? level : "info";
    std::string out = "[script:" + name + "/" + ctx + "] " + lvl + ": " + message;
    out += " (entity=" + std::to_string(entity_id) + " tick=" + std::to_string(tick) + ")";
    return out;
}

std::string format_error(const ScriptError& error) {
    std::string name = error.context.script_name.empty()
        ? error.context.script_id : error.context.script_name;
    if (name.empty()) name = "?";
    std::string out = format_log_line(name, error.context.context, "error",
        std::string("[") + code_name(error.code) + "] " + error.detail,
        error.context.entity_id, error.context.tick);
    std::string extra;
    if (!error.context.script_id.empty() && error.context.script_id != name) {
        extra += " script_id=" + error.context.script_id;
    }
    if (!error.context.runtime.empty()) extra += " runtime=" + error.context.runtime;
    if (!error.context.export_or_event.empty()) extra += " export=" + error.context.export_or_event;
    if (!error.context.correlation_id.empty()) extra += " correlation=" + error.context.correlation_id;
    if (!error.context.call_stack.empty()) extra += " stack=" + error.context.call_stack;
    if (!extra.empty()) out += extra;
    return out;
}

LogRateLimiter::LogRateLimiter(uint32_t max_lines_per_window, double window_seconds) {
    set_limits(max_lines_per_window, window_seconds);
}

void LogRateLimiter::set_limits(uint32_t max_lines, double window_seconds) {
    limit_ = max_lines;
    window_seconds_ = window_seconds > 0.0 ? window_seconds : 1.0;
}

void LogRateLimiter::reset() {
    has_window_start_ = false;
    window_start_ = 0.0;
    used_ = 0;
    dropped_ = 0;
    pending_dropped_ = 0;
}

bool LogRateLimiter::admit(double now_seconds) {
    if (!has_window_start_ || now_seconds < window_start_ ||
        (now_seconds - window_start_) >= window_seconds_) {
        // Roll unsummarized drops from the finished window into the pending
        // summary (counted once).
        if (dropped_ > 0) {
            pending_dropped_ += dropped_;
            dropped_ = 0;
        }
        window_start_ = now_seconds;
        has_window_start_ = true;
        used_ = 0;
    }
    if (limit_ == 0 || used_ >= limit_) {
        ++dropped_;
        return false;
    }
    ++used_;
    return true;
}

std::string LogRateLimiter::take_dropped_summary() {
    if (dropped_ > 0) {
        pending_dropped_ += dropped_;
        dropped_ = 0;
    }
    if (pending_dropped_ == 0) return "";
    const uint32_t n = pending_dropped_;
    pending_dropped_ = 0;
    return std::to_string(n) + " log line(s) dropped (rate limit " +
           std::to_string(limit_) + "/" + std::to_string(static_cast<int>(window_seconds_ * 1000.0)) +
           (window_seconds_ == 1.0 ? "s)" : "ms)");
}

double monotonic_seconds() {
    using clock = std::chrono::steady_clock;
    static const auto start = clock::now();
    return std::chrono::duration<double>(clock::now() - start).count();
}

} // namespace crumblt::script_errors
