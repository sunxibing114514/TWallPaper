#include <windows.h>

#include "common/log.h"
#include "common/paths.h"
#include "common/util.h"
#include "common/win_version.h"
#include "host_app.h"

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int) {
  tw::LogInit(L"host");
  if (!tw::EnsureOsSupported()) {
    tw::LogShutdown();
    return 1;
  }
  HANDLE mutex = CreateMutexW(nullptr, TRUE, L"Local\\TWallPaper.Host.SingleInstance");
  if (mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
    // Another Host already owns the desktop. Launching the Host again should feel like "show me the
    // settings" instead of silently doing nothing.
    LOGI("second instance detected, opening settings");
    CloseHandle(mutex);
    const std::wstring exe = tw::JoinPath(tw::DirOf(tw::ExePath()), L"TWallPaper.Settings.exe");
    if (tw::FileExists(exe)) {
      std::wstring cmd = L"\"" + exe + L"\"";
      STARTUPINFOW si{};
      si.cb = sizeof(si);
      PROCESS_INFORMATION pi{};
      if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si,
                         &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
      }
    }
    tw::LogShutdown();
    return 0;
  }
  HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  int rc = 0;
  {
    tw::HostApp app;
    rc = app.Run(inst);
  }
  if (SUCCEEDED(hr)) CoUninitialize();
  if (mutex) CloseHandle(mutex);
  tw::LogShutdown();
  return rc;
}
