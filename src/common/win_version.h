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
// Shows a blocking message and returns false when the OS is unsupported.
bool EnsureOsSupported();

}  // namespace tw
