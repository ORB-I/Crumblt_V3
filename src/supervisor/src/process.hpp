#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace crumblt::sup {

struct ChildProcess {
    bool running{false};
    bool exited{false};
    int exit_code{-1};
    int64_t pid{0};

    // Windows handles (opaque here so this header stays portable).
    void* process_handle{nullptr};
    void* job_handle{nullptr};
    void* stdin_handle{nullptr};

    // POSIX descriptors.
    int stdin_fd{-1};
};

// Spawns a child process with stdin connected to a pipe (for graceful "quit"
// commands) and stdout/stderr appended to log_path. On Windows the child is
// placed in a Job Object with kill-on-close, process memory cap, and hard CPU
// rate cap when the OS permits it; on POSIX setrlimit limits are applied.
bool spawn_child(const std::filesystem::path& executable,
                 const std::vector<std::string>& args,
                 const std::filesystem::path& working_directory,
                 const std::filesystem::path& log_path,
                 int memory_limit_mb,
                 int cpu_rate_percent,
                 ChildProcess& out,
                 std::string& error);

// Non-blocking poll. Returns true while the process is still running.
bool child_running(ChildProcess& child);

// Waits up to timeout_ms for exit. Returns true once exited.
bool wait_child(ChildProcess& child, int timeout_ms);

bool write_child_stdin(ChildProcess& child, const std::string& text);

// Requests termination. force=true terminates immediately; otherwise an
// implementation may send a softer signal before the caller force-kills.
void terminate_child(ChildProcess& child, bool force);

// Closes handles/descriptors; does not terminate a still-running process
// unless the platform's container closes it.
void close_child(ChildProcess& child);

} // namespace crumblt::sup
