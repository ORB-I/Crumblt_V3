#include "process.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <sstream>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace crumblt::sup {

#ifdef _WIN32

namespace {

std::wstring widen(const std::string& text) {
    if (text.empty()) return {};
    const int size = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (size <= 0) return {};
    std::wstring out(static_cast<size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size);
    return out;
}

std::wstring quote_arg(const std::wstring& arg) {
    if (arg.empty()) return L"\"\"";
    if (arg.find_first_of(L" \t\n\v\"") == std::wstring::npos) return arg;
    std::wstring out = L"\"";
    size_t backslashes = 0;
    for (wchar_t c : arg) {
        if (c == L'\\') {
            ++backslashes;
        } else if (c == L'"') {
            out.append(backslashes * 2 + 1, L'\\');
            out.push_back(L'"');
            backslashes = 0;
        } else {
            out.append(backslashes, L'\\');
            backslashes = 0;
            out.push_back(c);
        }
    }
    out.append(backslashes * 2, L'\\');
    out.push_back(L'"');
    return out;
}

void close_handle_if(void*& handle) {
    if (handle) {
        CloseHandle(static_cast<HANDLE>(handle));
        handle = nullptr;
    }
}

void reap(ChildProcess& child) {
    if (!child.process_handle || child.exited) return;
    DWORD code = 0;
    if (GetExitCodeProcess(static_cast<HANDLE>(child.process_handle), &code) && code != STILL_ACTIVE) {
        child.exit_code = static_cast<int>(code);
        child.exited = true;
        child.running = false;
        close_handle_if(child.process_handle);
    }
}

} // namespace

bool spawn_child(const std::filesystem::path& executable,
                 const std::vector<std::string>& args,
                 const std::filesystem::path& working_directory,
                 const std::filesystem::path& log_path,
                 int memory_limit_mb,
                 int cpu_rate_percent,
                 ChildProcess& out,
                 std::string& error) {
    out = ChildProcess{};
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE stdin_read = nullptr;
    HANDLE stdin_write = nullptr;
    if (!CreatePipe(&stdin_read, &stdin_write, &sa, 0)) {
        error = "CreatePipe failed";
        return false;
    }
    SetHandleInformation(stdin_write, HANDLE_FLAG_INHERIT, 0);

    std::error_code ec;
    if (!log_path.parent_path().empty()) {
        std::filesystem::create_directories(log_path.parent_path(), ec);
    }
    std::wstring log_w = widen(log_path.generic_string());
    HANDLE log_handle = CreateFileW(log_w.c_str(), FILE_APPEND_DATA | SYNCHRONIZE,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                                    OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (log_handle == INVALID_HANDLE_VALUE) {
        CloseHandle(stdin_read);
        CloseHandle(stdin_write);
        error = "could not open child log file " + log_path.generic_string();
        return false;
    }

    std::wstring command = quote_arg(widen(executable.generic_string()));
    for (const auto& arg : args) {
        command += L" ";
        command += quote_arg(widen(arg));
    }
    std::vector<wchar_t> command_buffer(command.begin(), command.end());
    command_buffer.push_back(L'\0');

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = stdin_read;
    si.hStdOutput = log_handle;
    si.hStdError = log_handle;

    PROCESS_INFORMATION pi{};
    const std::wstring cwd_w = widen(working_directory.generic_string());
    const BOOL created = CreateProcessW(
        nullptr,
        command_buffer.data(),
        nullptr,
        nullptr,
        TRUE,
        CREATE_NO_WINDOW | CREATE_SUSPENDED,
        nullptr,
        cwd_w.empty() ? nullptr : cwd_w.c_str(),
        &si,
        &pi);
    CloseHandle(stdin_read);
    CloseHandle(log_handle);
    if (!created) {
        CloseHandle(stdin_write);
        error = "CreateProcess failed (" + std::to_string(GetLastError()) + ")";
        return false;
    }

    auto fail_spawn = [&](const std::string& message) {
        TerminateProcess(pi.hProcess, 1);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        CloseHandle(stdin_write);
        error = message;
        return false;
    };

    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (!job) {
        return fail_spawn("CreateJobObject failed (" + std::to_string(GetLastError()) + ")");
    }
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (memory_limit_mb > 0) {
        limits.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_PROCESS_MEMORY;
        limits.ProcessMemoryLimit = static_cast<SIZE_T>(memory_limit_mb) * 1024u * 1024u;
    }
    if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits))) {
        CloseHandle(job);
        return fail_spawn("SetInformationJobObject memory limit failed (" +
                          std::to_string(GetLastError()) + ")");
    }
    if (cpu_rate_percent > 0 && cpu_rate_percent <= 100) {
        JOBOBJECT_CPU_RATE_CONTROL_INFORMATION cpu{};
        cpu.ControlFlags = JOB_OBJECT_CPU_RATE_CONTROL_ENABLE | JOB_OBJECT_CPU_RATE_CONTROL_HARD_CAP;
        cpu.CpuRate = static_cast<DWORD>(cpu_rate_percent * 100);
        if (!SetInformationJobObject(job, JobObjectCpuRateControlInformation, &cpu, sizeof(cpu))) {
            CloseHandle(job);
            return fail_spawn("SetInformationJobObject CPU limit failed (" +
                              std::to_string(GetLastError()) + ")");
        }
    }
    if (!AssignProcessToJobObject(job, pi.hProcess)) {
        // Fail closed: never run a room process without its resource
        // container when limits were requested.
        CloseHandle(job);
        return fail_spawn("AssignProcessToJobObject failed (" +
                          std::to_string(GetLastError()) + ")");
    }

    if (ResumeThread(pi.hThread) == static_cast<DWORD>(-1)) {
        CloseHandle(job);
        return fail_spawn("ResumeThread failed (" + std::to_string(GetLastError()) + ")");
    }
    CloseHandle(pi.hThread);

    out.running = true;
    out.exited = false;
    out.exit_code = -1;
    out.pid = static_cast<int64_t>(pi.dwProcessId);
    out.process_handle = pi.hProcess;
    out.job_handle = job;
    out.stdin_handle = stdin_write;
    return true;
}

bool child_running(ChildProcess& child) {
    if (!child.running) return false;
    reap(child);
    return child.running;
}

bool wait_child(ChildProcess& child, int timeout_ms) {
    if (!child.running) return true;
    if (!child.process_handle) {
        child.running = false;
        child.exited = true;
        return true;
    }
    const DWORD result = WaitForSingleObject(static_cast<HANDLE>(child.process_handle),
                                             static_cast<DWORD>(std::max(0, timeout_ms)));
    if (result == WAIT_OBJECT_0) {
        reap(child);
        return true;
    }
    return false;
}

bool write_child_stdin(ChildProcess& child, const std::string& text) {
    if (!child.stdin_handle) return false;
    DWORD written = 0;
    return WriteFile(static_cast<HANDLE>(child.stdin_handle), text.data(),
                     static_cast<DWORD>(text.size()), &written, nullptr) != 0;
}

void terminate_child(ChildProcess& child, bool force) {
    if (!child.running) return;
    if (child.job_handle) {
        TerminateJobObject(static_cast<HANDLE>(child.job_handle), force ? 137 : 1);
    } else if (child.process_handle) {
        TerminateProcess(static_cast<HANDLE>(child.process_handle), force ? 137 : 1);
    }
    (void)wait_child(child, 2000);
}

void close_child(ChildProcess& child) {
    close_handle_if(child.stdin_handle);
    close_handle_if(child.process_handle);
    close_handle_if(child.job_handle);
    child.running = false;
}

#else // POSIX

namespace {
void reap(ChildProcess& child) {
    if (!child.running || child.pid <= 0) return;
    int status = 0;
    const pid_t result = waitpid(static_cast<pid_t>(child.pid), &status, WNOHANG);
    if (result == static_cast<pid_t>(child.pid)) {
        child.exited = true;
        child.running = false;
        if (WIFEXITED(status)) child.exit_code = WEXITSTATUS(status);
        else if (WIFSIGNALED(status)) child.exit_code = 128 + WTERMSIG(status);
        else child.exit_code = 1;
    }
}
} // namespace

bool spawn_child(const std::filesystem::path& executable,
                 const std::vector<std::string>& args,
                 const std::filesystem::path& working_directory,
                 const std::filesystem::path& log_path,
                 int memory_limit_mb,
                 int cpu_rate_percent,
                 ChildProcess& out,
                 std::string& error) {
    out = ChildProcess{};
    int stdin_pipe[2] = {-1, -1};
    if (pipe(stdin_pipe) != 0) {
        error = "pipe failed";
        return false;
    }
    std::error_code ec;
    if (!log_path.parent_path().empty()) std::filesystem::create_directories(log_path.parent_path(), ec);
    const pid_t pid = fork();
    if (pid < 0) {
        close(stdin_pipe[0]);
        close(stdin_pipe[1]);
        error = "fork failed";
        return false;
    }
    if (pid == 0) {
        setsid();
        close(stdin_pipe[1]);
        if (dup2(stdin_pipe[0], STDIN_FILENO) < 0) _exit(126);
        close(stdin_pipe[0]);
        const int log_fd = open(log_path.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (log_fd >= 0) {
            if (dup2(log_fd, STDOUT_FILENO) < 0 || dup2(log_fd, STDERR_FILENO) < 0) _exit(126);
            if (log_fd > 2) close(log_fd);
        }
        if (!working_directory.empty()) {
            if (chdir(working_directory.c_str()) != 0) _exit(126);
        }
        if (memory_limit_mb > 0) {
            rlimit mem{};
            mem.rlim_cur = mem.rlim_max = static_cast<rlim_t>(memory_limit_mb) * 1024u * 1024u;
            if (setrlimit(RLIMIT_AS, &mem) != 0) _exit(126);
        }
        if (cpu_rate_percent > 0) {
            // CPU time cap approximating the desired share over a day. Both
            // limits are set and verified fail-closed before exec.
            rlimit cpu{};
            const rlim_t seconds = static_cast<rlim_t>(86400.0 * cpu_rate_percent / 100.0);
            cpu.rlim_cur = seconds;
            cpu.rlim_max = seconds;
            if (setrlimit(RLIMIT_CPU, &cpu) != 0) _exit(126);
        }
        std::vector<std::string> argv_storage;
        argv_storage.push_back(executable.string());
        for (const auto& arg : args) argv_storage.push_back(arg);
        std::vector<char*> argv;
        argv.reserve(argv_storage.size() + 1);
        for (auto& item : argv_storage) argv.push_back(item.data());
        argv.push_back(nullptr);
        execvp(executable.c_str(), argv.data());
        _exit(127);
    }
    close(stdin_pipe[0]);
    out.running = true;
    out.pid = pid;
    out.stdin_fd = stdin_pipe[1];
    return true;
}

bool child_running(ChildProcess& child) {
    if (!child.running) return false;
    reap(child);
    return child.running;
}

bool wait_child(ChildProcess& child, int timeout_ms) {
    if (!child.running) return true;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(0, timeout_ms));
    while (std::chrono::steady_clock::now() < deadline) {
        reap(child);
        if (!child.running) return true;
        usleep(20000);
    }
    reap(child);
    return !child.running;
}

bool write_child_stdin(ChildProcess& child, const std::string& text) {
    if (child.stdin_fd < 0) return false;
    const ssize_t written = write(child.stdin_fd, text.data(), text.size());
    return written == static_cast<ssize_t>(text.size());
}

void terminate_child(ChildProcess& child, bool force) {
    if (!child.running || child.pid <= 0) return;
    if (child.stdin_fd >= 0) {
        close(child.stdin_fd);
        child.stdin_fd = -1;
    }
    kill(static_cast<pid_t>(child.pid), force ? SIGKILL : SIGTERM);
    (void)wait_child(child, 2000);
}

void close_child(ChildProcess& child) {
    if (child.stdin_fd >= 0) {
        close(child.stdin_fd);
        child.stdin_fd = -1;
    }
    child.running = false;
}

#endif

} // namespace crumblt::sup
