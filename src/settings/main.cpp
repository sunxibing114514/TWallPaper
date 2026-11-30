#include <windows.h>
#include <shellapi.h>

#include <cstdlib>
#include <string>

#include "app.h"
#include "common/log.h"
#include "common/win_version.h"

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int) {
  tw::LogInit(L"settings");
  if (!tw::EnsureOsSupported()) {
    tw::LogShutdown();
    return 1;
  }
  int attachPid = 0;
  int argc = 0;
  LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
  if (argv) {
    for (int i = 1; i + 1 < argc; ++i) {
      if (_wcsicmp(argv[i], L"--attach") == 0) attachPid = _wtoi(argv[i + 1]);
    }
    LocalFree(argv);
  }

  HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
  int rc = 0;
  {
    tw::App app;
    rc = app.Run(inst, attachPid);
  }
  if (SUCCEEDED(hr)) CoUninitialize();
  tw::LogShutdown();
  return rc;
}
