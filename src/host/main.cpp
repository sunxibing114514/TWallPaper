#include <windows.h>

#include "common/log.h"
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
    // Another Host owns the desktop; hand over to Settings instead of fighting for WorkerW.
    tw::LOGI("second instance detected, exiting");
    CloseHandle(mutex);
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
