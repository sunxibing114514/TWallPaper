#include <windows.h>
#include <shellapi.h>

#include <cstdlib>
#include <string>

#include "app.h"
#include "common/log.h"
#include "common/window_msg.h"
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

  // 只允许一个设置窗口：第二次启动（托盘重复点击、第二个 Host 实例拉起）只把已有窗口叫到前面，
  // 否则用户会看到两个一模一样的设置界面，还都连着同一个 Host。
  HANDLE one = CreateMutexW(nullptr, TRUE, L"Local\\TWallPaper.Settings.SingleInstance");
  if (one && GetLastError() == ERROR_ALREADY_EXISTS) {
    for (int i = 0; i < 30; ++i) {
      HWND existing = FindWindowW(tw::kSettingsClass, nullptr);
      if (existing) {
        DWORD pid = 0;
        GetWindowThreadProcessId(existing, &pid);
        if (pid) AllowSetForegroundWindow(pid);
        // Ask the window itself to come forward: SetForegroundWindow from this dying process is
        // often refused by the foreground lock, which made repeated tray clicks look dead.
        if (!PostMessageW(existing, tw::kMsgShowSettings, 0, 0)) {
          if (IsIconic(existing)) ShowWindow(existing, SW_RESTORE);
          ShowWindow(existing, SW_SHOW);
          SetForegroundWindow(existing);
        }
        break;
      }
      Sleep(100);  // the first instance may still be creating its window
    }
    CloseHandle(one);
    tw::LogShutdown();
    return 0;
  }

  HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
  int rc = 0;
  {
    tw::App app;
    rc = app.Run(inst, attachPid);
  }
  if (SUCCEEDED(hr)) CoUninitialize();
  if (one) CloseHandle(one);
  tw::LogShutdown();
  return rc;
}
