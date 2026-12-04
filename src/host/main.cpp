#include <windows.h>  // must come first: WIN32_LEAN_AND_MEAN keeps shellapi.h out of it
#include <shellapi.h>

#include <cwchar>

#include "common/log.h"
#include "common/paths.h"
#include "common/util.h"
#include "common/window_msg.h"
#include "common/win_version.h"
#include "host_app.h"

namespace {

// 自启路径（Run 键带 --autostart）与用户双击的区分：前者在系统不受支持时静默退出，
// 不会每次开机都弹一个没人看的错误框。
bool LaunchedFromAutostart() {
  int argc = 0;
  LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
  if (!argv) return false;
  bool autostart = false;
  for (int i = 1; i < argc; ++i)
    if (_wcsicmp(argv[i], L"--autostart") == 0) autostart = true;
  LocalFree(argv);
  return autostart;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int) {
  tw::LogInit(L"host");
  tw::InstallCrashHandlers();
  if (!tw::EnsureOsSupported(LaunchedFromAutostart())) {
    tw::LogShutdown();
    return 1;
  }
  HANDLE mutex = CreateMutexW(nullptr, TRUE, L"Local\\TWallPaper.Host.SingleInstance");
  if (mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
    // Another Host already owns the desktop. Launching the Host again should feel like "show me the
    // settings" instead of silently doing nothing.
    LOGI("second instance detected, opening settings");
    CloseHandle(mutex);
    if (HWND existing = FindWindowW(tw::kSettingsClass, nullptr)) {
      DWORD pid = 0;
      GetWindowThreadProcessId(existing, &pid);
      if (pid) AllowSetForegroundWindow(pid);
      if (PostMessageW(existing, tw::kMsgShowSettings, 0, 0)) {
        tw::LogShutdown();
        return 0;
      }
    }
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
