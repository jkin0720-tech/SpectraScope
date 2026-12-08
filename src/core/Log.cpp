#include "core/Log.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <atomic>
#include <cstring>
#include <ctime>
#include <exception>
#include <filesystem>
#include <mutex>
#include <string>

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace ss {
namespace {

std::mutex g_mu;
std::FILE* g_fp = nullptr;
std::string g_path;
std::string g_dir;
LogLevel g_minLevel = LogLevel::Info;
bool g_inited = false;

constexpr long long kMaxBytes = 8LL * 1024 * 1024;   // 单文件 8 MB
constexpr int kKeepDays = 14;

char levelChar(LogLevel l) {
    switch (l) {
        case LogLevel::Debug: return 'D';
        case LogLevel::Info: return 'I';
        case LogLevel::Warn: return 'W';
        case LogLevel::Error: return 'E';
    }
    return 'I';
}

const char* levelName(LogLevel l) {
    switch (l) {
        case LogLevel::Debug: return "debug";
        case LogLevel::Info: return "info";
        case LogLevel::Warn: return "warn";
        case LogLevel::Error: return "error";
    }
    return "info";
}

LogLevel parseLevel(const std::string& s) {
    if (s == "debug" || s == "DEBUG") return LogLevel::Debug;
    if (s == "warn" || s == "WARN") return LogLevel::Warn;
    if (s == "error" || s == "ERROR") return LogLevel::Error;
    return LogLevel::Info;
}

// 2026-12-07 15:42:01.123 —— 毫秒要自己拼，strftime 没有。
void stamp(char* buf, size_t n) {
    using namespace std::chrono;
    const auto now = system_clock::now();
    const std::time_t t = system_clock::to_time_t(now);
    const auto ms = duration_cast<milliseconds>(now.time_since_epoch()).count() % 1000;
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    char base[32];
    std::strftime(base, sizeof(base), "%Y-%m-%d %H:%M:%S", &tm);
    std::snprintf(buf, n, "%s.%03d", base, int(ms));
}

std::string defaultDir() {
#ifdef _WIN32
    if (const char* base = std::getenv("LOCALAPPDATA")) return std::string(base) + "\\SpectraScope\\logs";
    if (const char* tmp = std::getenv("TEMP")) return std::string(tmp) + "\\SpectraScope\\logs";
    return ".\\logs";
#else
    if (const char* xdg = std::getenv("XDG_STATE_HOME"))
        return std::string(xdg) + "/spectrascope/logs";
    if (const char* home = std::getenv("HOME"))
        return std::string(home) + "/.local/state/spectrascope/logs";
    return "./logs";
#endif
}

void cleanupOld(const std::string& dir) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const auto cutoff = fs::file_time_type::clock::now() - std::chrono::hours(24 * kKeepDays);
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file(ec)) continue;
        const std::string name = it->path().filename().string();
        if (name.rfind("SpectraScope-", 0) != 0) continue;
        std::error_code ec2;
        const auto wt = it->last_write_time(ec2);
        if (!ec2 && wt < cutoff) fs::remove(it->path(), ec2);
    }
}

// 超过上限就滚到 .1（覆盖旧的 .1）。调用方持锁。
void rollIfNeeded() {
    if (!g_fp) return;
    const long long size = std::ftell(g_fp);
    if (size < kMaxBytes) return;
    std::fclose(g_fp);
    g_fp = nullptr;
    const std::string old = g_path + ".1";
    std::error_code ec;
    std::filesystem::remove(old, ec);
    std::filesystem::rename(g_path, old, ec);
    g_fp = std::fopen(g_path.c_str(), "wb");
    if (!g_fp) std::fprintf(stderr, "[log] 滚动后打不开新日志 %s\n", g_path.c_str());
}

void writeRaw(const char* line, bool alsoStderr) {
    if (alsoStderr) std::fputs(line, stderr);
    if (!g_fp) return;
    std::fputs(line, g_fp);
    std::fflush(g_fp);   // 立刻落盘：崩溃时最后一行必须还在
}

}  // namespace

std::string logInit(const std::string& dirOverride, const std::string& level) {
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_inited) return g_dir;
    g_minLevel = parseLevel(level);
    g_dir = dirOverride.empty() ? defaultDir() : dirOverride;

    std::error_code ec;
    std::filesystem::create_directories(g_dir, ec);
    if (ec) {
        std::fprintf(stderr, "[log] 建不了日志目录 %s: %s\n", g_dir.c_str(), ec.message().c_str());
        g_dir.clear();
        return std::string();
    }
    cleanupOld(g_dir);

    char day[16];
    std::time_t t = std::time(nullptr);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    std::strftime(day, sizeof(day), "%Y%m%d", &tm);
    g_path = (std::filesystem::path(g_dir) / (std::string("SpectraScope-") + day + ".log")).string();

    g_fp = std::fopen(g_path.c_str(), "ab");
    if (!g_fp) {
        std::fprintf(stderr, "[log] 打不开日志文件 %s\n", g_path.c_str());
        g_path.clear();
        g_dir.clear();
        return std::string();
    }
    std::fseek(g_fp, 0, SEEK_END);
    g_inited = true;
    return g_dir;
}

void logShutdown() {
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_fp) {
        std::fflush(g_fp);
        std::fclose(g_fp);
        g_fp = nullptr;
    }
    g_inited = false;
}

std::string logFilePath() { return g_path; }

void logWriteV(LogLevel level, const char* fmt, std::va_list ap) {
    if (level < g_minLevel) return;
    char msg[2048];
    std::vsnprintf(msg, sizeof(msg), fmt, ap);

    char ts[40];
    stamp(ts, sizeof(ts));
#ifdef _WIN32
    const unsigned long tid = GetCurrentThreadId();
#else
    const unsigned long tid = 0;
#endif
    char line[2240];
    std::snprintf(line, sizeof(line), "%s [%c] [t:%lu] %s\n", ts, levelChar(level), tid, msg);

    std::lock_guard<std::mutex> lk(g_mu);
    rollIfNeeded();
    writeRaw(line, level >= LogLevel::Warn);   // 警告和错误同时上 stderr
}

void logWrite(LogLevel level, const char* fmt, ...) {
    std::va_list ap;
    va_start(ap, fmt);
    logWriteV(level, fmt, ap);
    va_end(ap);
}

void logLine(LogLevel level, const std::string& text) { logWrite(level, "%s", text.c_str()); }

void logInstallCrashHandlers() {
    std::set_terminate([] {
        // 这里不能再拿锁（可能死在锁里），直接往已打开的 FILE* 写并 flush。
        char ts[40];
        stamp(ts, sizeof(ts));
        std::fprintf(stderr, "%s [E] terminate：进程被 std::terminate 终止\n", ts);
        if (g_fp) {
            std::fprintf(g_fp, "%s [E] terminate：进程被 std::terminate 终止\n", ts);
            if (auto ep = std::current_exception()) {
                try {
                    std::rethrow_exception(ep);
                } catch (const std::exception& e) {
                    std::fprintf(g_fp, "%s [E] 未捕获异常: %s\n", ts, e.what());
                    std::fprintf(stderr, "%s [E] 未捕获异常: %s\n", ts, e.what());
                } catch (...) {
                    std::fprintf(g_fp, "%s [E] 未捕获异常: 非 std::exception\n", ts);
                }
            }
            std::fflush(g_fp);
        }
        std::abort();
    });

#ifdef _WIN32
    // 崩溃取证走两层：
    //  1) 向量化异常处理器（first-chance）：一定能在栈还完整时拿到 code/addr/module，
    //     写盘后继续搜索，进程照旧崩，但日志里已经有现场。
    //  2) SetUnhandledExceptionFilter 兜底（有些启动期异常不经 VEH）。
    AddVectoredExceptionHandler(1, [](EXCEPTION_POINTERS* info)->LONG {
        static std::atomic<bool> once{false};
        if (once.exchange(true)) return EXCEPTION_CONTINUE_SEARCH;
        const DWORD code = info && info->ExceptionRecord ? info->ExceptionRecord->ExceptionCode : 0;
        // 只记致命码，别把 C++ 异常 / 断点 / 调试事件也写进来
        const bool fatal = (code == 0xC0000005u) || (code == 0xC000001Du) || (code == 0xC00000FDu) ||
                           (code == 0xC0000409u) || (code == 0xC0000374u) || (code == 0x80000003u);
        if (!fatal) { once.store(false); return EXCEPTION_CONTINUE_SEARCH; }
        char ts[40];
        stamp(ts, sizeof(ts));
        const void* addr = info->ExceptionRecord->ExceptionAddress;
        char mod[MAX_PATH] = {0};
        HMODULE h = nullptr;
        if (addr && GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                       static_cast<LPCSTR>(const_cast<void*>(addr)), &h))
            GetModuleFileNameA(h, mod, MAX_PATH);
        char line[1024];
        std::snprintf(line, sizeof(line), "%s [E] 未处理异常 code=0x%08lX addr=%p module=%s\n", ts,
                      static_cast<unsigned long>(code), addr, mod[0] ? mod : "?");
        if (g_fp) { std::fwrite(line, 1, std::strlen(line), g_fp); std::fflush(g_fp); }
        HANDLE err = GetStdHandle(STD_ERROR_HANDLE);
        if (err && err != INVALID_HANDLE_VALUE) { DWORD n = 0; WriteFile(err, line, (DWORD)std::strlen(line), &n, nullptr); }
        return EXCEPTION_CONTINUE_SEARCH;
    });

    SetUnhandledExceptionFilter([](EXCEPTION_POINTERS* info) -> LONG {
        char ts[40];
        stamp(ts, sizeof(ts));
        const DWORD code = info && info->ExceptionRecord ? info->ExceptionRecord->ExceptionCode : 0;
        const void* addr = info && info->ExceptionRecord ? info->ExceptionRecord->ExceptionAddress : nullptr;
        char mod[MAX_PATH] = {0};
        HMODULE h = nullptr;
        if (addr && GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                       static_cast<LPCSTR>(const_cast<void*>(addr)), &h))
            GetModuleFileNameA(h, mod, MAX_PATH);
        char line[1024];
        std::snprintf(line, sizeof(line),
                      "%s [E] 未处理异常 code=0x%08lX addr=%p module=%s\n", ts,
                      static_cast<unsigned long>(code), addr, mod[0] ? mod : "?");
        if (g_fp) { std::fwrite(line, 1, std::strlen(line), g_fp); std::fflush(g_fp); }
        HANDLE err = GetStdHandle(STD_ERROR_HANDLE);
        if (err && err != INVALID_HANDLE_VALUE) { DWORD n = 0; WriteFile(err, line, (DWORD)std::strlen(line), &n, nullptr); }
        return EXCEPTION_EXECUTE_HANDLER;
    });
#endif
}

}  // namespace ss
