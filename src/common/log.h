#pragma once
#include <string>

namespace tw {

enum LogLevel { kLogInfo = 0, kLogWarn = 1, kLogErr = 2 };

void LogInit(const wchar_t* appTag);
void LogShutdown();
// Logs std::terminate and unhandled SEH exceptions (with a module-relative backtrace) instead of
// dying silently. Install once per process, right after LogInit.
void InstallCrashHandlers();
void LogMsg(LogLevel level, const char* fmt, ...);
void LogMsgW(LogLevel level, const wchar_t* fmt, ...);
// Last N lines (for the About/Performance page diagnostics).
std::string LogTail(int maxLines);

#define LOGI(...) ::tw::LogMsg(::tw::kLogInfo, __VA_ARGS__)
#define LOGW(...) ::tw::LogMsg(::tw::kLogWarn, __VA_ARGS__)
#define LOGE(...) ::tw::LogMsg(::tw::kLogErr, __VA_ARGS__)

}  // namespace tw
