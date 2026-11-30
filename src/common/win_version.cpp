#include "win_version.h"

#include <windows.h>

#include "log.h"
#include "util.h"

namespace tw {
namespace {

constexpr DWORD kMinBuild = 19041;  // Windows 10 2004

using RtlGetVersionFn = LONG(WINAPI*)(PRTL_OSVERSIONINFOW);

}  // namespace

OsInfo GetOsInfo() {
  OsInfo info;
  HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
  if (ntdll) {
    auto fn = (RtlGetVersionFn)GetProcAddress(ntdll, "RtlGetVersion");
    if (fn) {
      RTL_OSVERSIONINFOW vi{};
      vi.dwOSVersionInfoSize = sizeof(vi);
      if (fn(&vi) == 0) {
        info.major = vi.dwMajorVersion;
        info.minor = vi.dwMinorVersion;
        info.build = vi.dwBuildNumber;
        return info;
      }
    }
  }
  info.major = 0;
  info.minor = 0;
  info.build = 0;
  return info;
}

bool IsSupportedOs(const OsInfo& os) {
  if (os.major < 10) return false;
  if (os.major == 10 && os.build < kMinBuild) return false;
  return true;
}

std::wstring OsDisplayName(const OsInfo& os) {
  if (os.build == 0) return L"未知系统";
  if (os.IsWindows11())
    return FormatW(L"Windows 11 (build %lu)", os.build);
  if (os.major == 10) return FormatW(L"Windows 10 (build %lu)", os.build);
  return FormatW(L"Windows %lu.%lu (build %lu)", os.major, os.minor, os.build);
}

bool EnsureOsSupported() {
  OsInfo os = GetOsInfo();
  if (IsSupportedOs(os)) {
    LOGI("os: %s", Narrow(OsDisplayName(os)).c_str());
    return true;
  }
  std::wstring msg =
      L"TWallPaper 需要 Windows 10 版本 2004（内部版本 19041）或更高版本，\n"
      L"以及 Windows 11 的全部版本。\n\n"
      L"当前系统：" +
      OsDisplayName(os) +
      L"\n\n程序将退出。建议升级系统后重试。";
  MessageBoxW(nullptr, msg.c_str(), L"TWallPaper - 系统版本不受支持",
              MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
  return false;
}

}  // namespace tw
