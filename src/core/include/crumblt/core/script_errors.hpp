#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace crumblt::script_errors {

// Canonical runtime error taxonomy (Task.md Addendum C4). Every runtime
// diagnostic carries a stable ERR_* code plus the script/context/tick/entity
// info needed to correlate it with a log line.
enum class ErrorCode {
    Parse,
    Load,
    Capability,
    LimitMemory,
    LimitFuel,
    LimitRate,
    LimitSpawn,
    InvalidArg,
    InvalidHandle,
    Ownership,
    NotFound,
    Cycle,
    Timeout,
    Trap,
    Serialize,
    Internal
};

const char* code_name(ErrorCode code);
bool parse_code(const std::string& name, ErrorCode& out);

struct ErrorContext {
    std::string script_name;
    std::string script_id;
    std::string context{"Server"};
    std::string runtime{"luau"};
    uint32_t entity_id{0};
    uint64_t tick{0};
    std::string export_or_event;
    std::string call_stack;
    std::string correlation_id;
};

struct ScriptError {
    ErrorCode code{ErrorCode::Internal};
    ErrorContext context;
    std::string detail;
};

// Stable, greppable script output line:
//   [script:<name>/<context>] level: message (entity=<id> tick=<n>)
// Hosts that provide a script_name override get the display name; otherwise
// the stable script_id is used.
std::string format_log_line(const std::string& script_name, const std::string& context,
                            const char* level, const std::string& message,
                            uint32_t entity_id, uint64_t tick);

// Structured error line:
//   [script:...] error: [ERR_<CODE>] <detail> (export=<x> correlation=<id>)
// with script_id/runtime/call stack appended when present.
std::string format_error(const ScriptError& error);

// Level names for script output: 0=debug, 1=info, 2=warn, 3=error.
const char* level_name(int level);

// Sanitizes control characters/newlines and truncates. Shared by Luau output
// and the WASM log import so both runtimes produce identical clean lines.
std::string sanitize_log_text(const std::string& text, size_t max_len = 1024);

// Fixed-window per-script log rate limiter (default 64 lines/second). Pending
// dropped counts are summarized once when the next line is admitted or when
// the host asks for a summary.
class LogRateLimiter {
public:
    explicit LogRateLimiter(uint32_t max_lines_per_window = 64, double window_seconds = 1.0);

    // Returns true when the line may be emitted now. now_seconds must be
    // monotonic (callers may inject a deterministic clock in tests).
    bool admit(double now_seconds);
    uint32_t dropped_in_window() const { return dropped_; }
    // Non-empty once after a window in which lines were dropped; resets the
    // pending summary.
    std::string take_dropped_summary();
    void set_limits(uint32_t max_lines, double window_seconds);
    void reset();

private:
    uint32_t limit_{64};
    double window_seconds_{1.0};
    double window_start_{0.0};
    bool has_window_start_{false};
    uint32_t used_{0};
    uint32_t dropped_{0};
    uint32_t pending_dropped_{0};
};

// Monotonic host clock in seconds (steady_clock). Overridable in tests by
// passing explicit times to the limiter.
double monotonic_seconds();

} // namespace crumblt::script_errors
