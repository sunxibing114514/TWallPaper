#pragma once
#include <windows.h>

#include <string>

namespace tw {

struct OsInfo {
  DWORD major = 0;
  DWORD minor = 0;
  DWORD build = 0;
  bool IsWindows11() const { return major >= 10 && build >= 22000; }
};

// Real build number (GetVersionEx lies under the compatibility shim).
OsInfo GetOsInfo();
// Windows 10 2004 (19041) or newer, x64.
bool IsSupportedOs(const OsInfo& os);
std::wstring OsDisplayName(const OsInfo& os);
// Returns false (and calls ShowUnsupportedDialog unless `fromAutostart`) when the OS is unsupported.
// Call this as the very first thing after LogInit, before windows/threads/registry are touched.
bool EnsureOsSupported(bool fromAutostart = false);

}  // namespace tw
