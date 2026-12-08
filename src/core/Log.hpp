// 落盘日志（v4.2）。
//
// 目的只有一个：现场出问题时能拿到东西，而不是"你复现一下"。
// 所以刻意做成最笨的样子——纯 C++、无 Qt、无异步队列：
//   · 每条写完立刻 flush，进程被强杀前最后一行也在；
//   · 单文件 8 MB 滚动，最多 3 个历史文件，启动时清掉 14 天前的；
//   · 目录默认 %LOCALAPPDATA%\SpectraScope\logs（Linux: $XDG_STATE_HOME 或 ~/.local/state）。
//
// 不接管 std::printf：--selftest / --scan 的输出还要被 ctest 判读，
// 想让某条信息进日志就显式调用 SS_LOGI/W/E。
#pragma once

#include <cstdarg>
#include <string>

namespace ss {

enum class LogLevel { Debug = 0, Info, Warn, Error };

// 启动日志。dirOverride 为空则用默认目录；level 取 "debug"/"info"/"warn"/"error"。
// 返回最终使用的目录（失败时返回空串，此时日志降级为只写 stderr）。
std::string logInit(const std::string& dirOverride = std::string(),
                    const std::string& level = std::string("info"));

// 关掉文件（进程正常退出时调用；不调用也能靠 flush 保证内容完整）。
void logShutdown();

// 当前日志文件绝对路径；未初始化时为空。
std::string logFilePath();

// 记录崩溃：注册 std::terminate 与（Windows）未处理异常过滤器。
// 只写日志，不生成 minidump——够定位到"哪一行、哪个异常码"就行。
void logInstallCrashHandlers();

void logWrite(LogLevel level, const char* fmt, ...);
void logWriteV(LogLevel level, const char* fmt, std::va_list ap);
void logLine(LogLevel level, const std::string& text);

// 版本号（日志头、--version 共用一处，避免两处对不上）
constexpr const char* kAppVersion = "4.3";

}  // namespace ss

#define SS_LOGD(...) ::ss::logWrite(::ss::LogLevel::Debug, __VA_ARGS__)
#define SS_LOGI(...) ::ss::logWrite(::ss::LogLevel::Info, __VA_ARGS__)
#define SS_LOGW(...) ::ss::logWrite(::ss::LogLevel::Warn, __VA_ARGS__)
#define SS_LOGE(...) ::ss::logWrite(::ss::LogLevel::Error, __VA_ARGS__)
