#pragma once

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <algorithm>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <cstdarg>
#include <cstring>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace diag {
using u32 = uint32_t;
using u64 = uint64_t;
constexpr u64 MiB = 1024 * 1024;
inline volatile LONG stopping = 0;

inline BOOL WINAPI stopHandler(DWORD code) {
    if (code != CTRL_C_EVENT && code != CTRL_BREAK_EVENT) return FALSE;
    InterlockedExchange(&stopping, 1);
    return TRUE;
}
inline bool stopped() { return InterlockedCompareExchange(&stopping, 0, 0) != 0; }

inline std::runtime_error winError(const char* where) {
    DWORD code = GetLastError();
    return std::runtime_error(std::string(where) + " failed, Windows error " + std::to_string(code));
}

inline u32 number(int& i, int argc, char** argv, u32 min, u32 max) {
    const auto key = argv[i];
    if (++i == argc) throw std::runtime_error(std::string("Missing value for ") + key);
    const char* end = argv[i] + strlen(argv[i]);
    u32 value = 0;
    auto parse = std::from_chars(argv[i], end, value);
    if (parse.ec != std::errc() || parse.ptr != end || value < min || value > max)
        throw std::runtime_error(std::string(key) + " requires an integer from " +
                                 std::to_string(min) + " to " + std::to_string(max));
    return value;
}

// Each program owns a separate file. Force even the heartbeat to disk so the
// last completed phase can be identified after an unexpected guest reset.
class Log {
    HANDLE file = INVALID_HANDLE_VALUE;
    u64 start = GetTickCount64();
public:
    Log() = default;
    Log(const Log&) = delete;
    Log& operator=(const Log&) = delete;
    ~Log() { if (file != INVALID_HANDLE_VALUE) CloseHandle(file); }

    void open(const char* name) {
        SYSTEMTIME s;
        GetSystemTime(&s);
        char path[180];
        sprintf_s(path, "logs\\%s-%04u%02u%02u-%02u%02u%02u-%03u-%lu.log", name,
                  s.wYear, s.wMonth, s.wDay, s.wHour, s.wMinute, s.wSecond,
                  s.wMilliseconds, GetCurrentProcessId());
        std::filesystem::create_directories("logs");
        file = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_NEW,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) throw winError("Create log in current directory");
        if (!SetConsoleCtrlHandler(stopHandler, TRUE)) throw winError("SetConsoleCtrlHandler");
        printf("Log file: %s\n", path);
        write("START %s v1 x64 pid=%lu  Ctrl+C to stop", name, GetCurrentProcessId());
    }
    void write(const char* format, ...) {
        char msg[3072], line[3200];
        va_list ap;
        va_start(ap, format);
        _vsnprintf_s(msg, sizeof(msg), _TRUNCATE, format, ap);
        va_end(ap);
        SYSTEMTIME s;
        GetSystemTime(&s);
        int len = sprintf_s(line, "%04u-%02u-%02uT%02u:%02u:%02u.%03uZ  +%llums  %s\r\n",
                            s.wYear, s.wMonth, s.wDay, s.wHour, s.wMinute, s.wSecond,
                            s.wMilliseconds, GetTickCount64() - start, msg);
        puts(msg);
        fflush(stdout);
        if (file != INVALID_HANDLE_VALUE) {
            DWORD written = 0;
            if (!WriteFile(file, line, DWORD(len), &written, nullptr) ||
                written != DWORD(len) || !FlushFileBuffers(file)) {
                CloseHandle(file);
                file = INVALID_HANDLE_VALUE;
                throw std::runtime_error("Could not persist diagnostic log");
            }
        }
    }
    void error(const std::exception& ex) noexcept {
        try { write("ERROR %s", ex.what()); }
        catch (...) { fputs("ERROR Could not persist diagnostic log\n", stderr); }
    }
};

inline std::string memoryStatus() {
    MEMORYSTATUSEX mem{};
    mem.dwLength = sizeof(mem);
    if (!GlobalMemoryStatusEx(&mem)) return "memory_status=unavailable";
    return "free_ram_MiB=" + std::to_string(mem.ullAvailPhys / MiB) +
           " commit_headroom_MiB=" + std::to_string(mem.ullAvailPageFile / MiB);
}
} // namespace diag
