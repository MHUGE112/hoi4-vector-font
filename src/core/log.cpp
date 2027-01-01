#include "core/log.h"
#include "core/paths.h"

#include <windows.h>

#include <cstdarg>
#include <cstdio>
#include <mutex>
#include <string>

namespace hvf::log {

namespace {

std::mutex g_mutex;
FILE* g_file = nullptr;

void WriteLine(const char* level, std::string_view msg) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_file) {
        return;
    }

    SYSTEMTIME st = {};
    GetLocalTime(&st);

    std::fprintf(g_file, "[%02u:%02u:%02u.%03u] [%s] %.*s\n",
                 st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
                 level, static_cast<int>(msg.size()), msg.data());
    std::fflush(g_file);
}

void WriteFormatted(const char* level, const char* fmt, va_list args) {
    char stack_buf[1024];
    va_list copy;
    va_copy(copy, args);
    int needed = std::vsnprintf(stack_buf, sizeof(stack_buf), fmt, copy);
    va_end(copy);

    if (needed < 0) {
        return;
    }
    if (needed < static_cast<int>(sizeof(stack_buf))) {
        WriteLine(level, std::string_view(stack_buf, static_cast<size_t>(needed)));
        return;
    }

    std::string heap_buf(static_cast<size_t>(needed) + 1, '\0');
    std::vsnprintf(heap_buf.data(), heap_buf.size(), fmt, args);
    WriteLine(level, std::string_view(heap_buf.data(), static_cast<size_t>(needed)));
}

} // namespace

void Init() {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_file) {
        std::fclose(g_file);
        g_file = nullptr;
    }
    const std::wstring path = paths::LogPath().wstring();
    g_file = _wfopen(path.c_str(), L"wb");
    if (g_file) {
        std::fputs("=== HOI4 Vector Font (v1.0.0) ===\n", g_file);
        std::fflush(g_file);
    }
}

void Shutdown() {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_file) {
        std::fputs("=== Shutdown ===\n", g_file);
        std::fflush(g_file);
        std::fclose(g_file);
        g_file = nullptr;
    }
}

void Info(std::string_view msg)  { WriteLine("INFO", msg); }
void Warn(std::string_view msg)  { WriteLine("WARN", msg); }
void Error(std::string_view msg) { WriteLine("ERROR", msg); }

void Infof(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    WriteFormatted("INFO", fmt, args);
    va_end(args);
}

void Warnf(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    WriteFormatted("WARN", fmt, args);
    va_end(args);
}

void Errorf(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    WriteFormatted("ERROR", fmt, args);
    va_end(args);
}

} // namespace hvf::log
