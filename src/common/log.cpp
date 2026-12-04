#include "log.h"

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <exception>
#include <mutex>
#include <string>
#include <vector>

#include <windows.h>

#include "paths.h"
#include "util.h"

namespace tw {
namespace {

std::mutex g_mu;
FILE* g_file = nullptr;
std::wstring g_path;
std::deque<std::string> g_tail;
constexpr size_t kTailMax = 300;
// 单个日志文件的硬上限。正常运行一天也就几百 KB；一旦某个循环开始刷屏，
// 没有这个上限就会把用户系统盘写满——那才是真正的“把电脑搞坏”。
constexpr long long kMaxLogBytes = 16ll * 1024 * 1024;
long long g_bytes = 0;

std::string Stamp() {
  SYSTEMTIME st;
  GetLocalTime(&st);
  return Format("%04d-%02d-%02d %02d:%02d:%02d.%03d", st.wYear, st.wMonth, st.wDay, st.wHour,
                st.wMinute, st.wSecond, st.wMilliseconds);
}

void Emit(int level, const std::string& text) {
  const char* tag = level == kLogErr ? "E" : (level == kLogWarn ? "W" : "I");
  std::string line = Stamp() + " " + tag + " " + text;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    g_tail.push_back(line);
    while (g_tail.size() > kTailMax) g_tail.pop_front();
    if (g_file) {
      const long long need = (long long)line.size() + 1;
      if (g_bytes + need > kMaxLogBytes) {
        fputs("[log size limit reached - file logging disabled for this session]\n", g_file);
        fclose(g_file);
        g_file = nullptr;
        g_tail.push_back("[log size limit reached - file logging disabled]");
      } else {
        fputs(line.c_str(), g_file);
        fputc('\n', g_file);
        fflush(g_file);  // logs must survive a crash
        g_bytes += need;
      }
    }
  }
  if (IsDebuggerPresent()) {
    OutputDebugStringA(line.c_str());
    OutputDebugStringA("\n");
  }
}

void PruneOldLogs() {
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW((LogsDir() + L"\\*.log").c_str(), &fd);
  if (h == INVALID_HANDLE_VALUE) return;
  const int64_t cutoff = NowUnixMs() - 7ll * 24 * 3600 * 1000;
  do {
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
    int64_t t = FileTimeToUnixMs(fd.ftLastWriteTime);
    if (t < cutoff) DeleteFileW((LogsDir() + L"\\" + fd.cFileName).c_str());
  } while (FindNextFileW(h, &fd));
  FindClose(h);
}

}  // namespace

void LogInit(const wchar_t* appTag) {
  EnsureDir(LocalAppDataDir());
  EnsureDir(LogsDir());
  PruneOldLogs();
  SYSTEMTIME st;
  GetLocalTime(&st);
  g_path = LogsDir() + L"\\" + std::wstring(appTag) + L"-" + FormatW(L"%04d%02d%02d", st.wYear,
                                                                     st.wMonth, st.wDay) + L".log";
  _wfopen_s(&g_file, g_path.c_str(), L"ab");
  if (g_file) {
    _fseeki64(g_file, 0, SEEK_END);
    g_bytes = _ftelli64(g_file);
    if (g_bytes < 0) g_bytes = 0;
  }
  LogMsg(kLogInfo, "---- session start (pid=%lu) ----", GetCurrentProcessId());
}

void LogShutdown() {
  std::lock_guard<std::mutex> lk(g_mu);
  if (g_file) {
    fclose(g_file);
    g_file = nullptr;
  }
}

void LogMsg(LogLevel level, const char* fmt, ...) {
  char buf[2048];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  Emit(level, buf);
}

void LogMsgW(LogLevel level, const wchar_t* fmt, ...) {
  wchar_t buf[2048];
  va_list ap;
  va_start(ap, fmt);
  _vsnwprintf_s(buf, _countof(buf), _TRUNCATE, fmt, ap);
  va_end(ap);
  Emit(level, Narrow(buf));
}

std::string LogTail(int maxLines) {
  std::lock_guard<std::mutex> lk(g_mu);
  std::string out;
  size_t start = g_tail.size() > (size_t)maxLines ? g_tail.size() - (size_t)maxLines : 0;
  for (size_t i = start; i < g_tail.size(); ++i) {
    out += g_tail[i];
    out += '\n';
  }
  return out;
}

// Called when the process is about to die. The logger mutex may well be held by the thread that
// crashed, so this writes straight to the file without taking it - a garbled line beats none.
void CrashLine(const char* what, const void* addr) {
  if (!g_file) return;
  const HMODULE base = GetModuleHandleW(nullptr);
  const unsigned off = addr ? (unsigned)((uintptr_t)addr - (uintptr_t)base) : 0;
  std::vector<void*> stack(32);
  const USHORT n = CaptureStackBackTrace(0, (unsigned)stack.size(), stack.data(), nullptr);
  char buf[512];
  snprintf(buf, sizeof(buf), "CRASH %s on thread %lu, code/addr %p (module+0x%x)", what,
           (unsigned long)GetCurrentThreadId(), addr, off);
  fputs(buf, g_file);
  fputc('\n', g_file);
  for (USHORT i = 0; i < n; ++i) {
    const unsigned so = (unsigned)((uintptr_t)stack[i] - (uintptr_t)base);
    snprintf(buf, sizeof(buf), "CRASH   #%-2d module+0x%x", i, so);
    fputs(buf, g_file);
    fputc('\n', g_file);
  }
  fflush(g_file);
}

void InstallCrashHandlers() {
  std::set_terminate([] {
    CrashLine("std::terminate (unhandled C++ exception or std::terminate)", nullptr);
    fflush(g_file);
    abort();  // keep the original exit code so WER still records it
  });
  SetUnhandledExceptionFilter([](EXCEPTION_POINTERS* ep) -> LONG {
    const DWORD code = ep && ep->ExceptionRecord ? ep->ExceptionRecord->ExceptionCode : 0;
    const void* addr = ep && ep->ExceptionRecord ? ep->ExceptionRecord->ExceptionAddress : nullptr;
    char buf[256];
    snprintf(buf, sizeof(buf), "unhandled exception 0x%08lx", (unsigned long)code);
    CrashLine(buf, addr);
    return EXCEPTION_CONTINUE_SEARCH;
  });
}

}  // namespace tw
