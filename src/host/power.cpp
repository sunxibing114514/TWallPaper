#include "power.h"

#include <shellapi.h>
#include <wtsapi32.h>

#include <algorithm>

#include "common/log.h"

#pragma comment(lib, "wtsapi32.lib")
#pragma comment(lib, "shell32.lib")

namespace tw {
namespace {

PowerMonitor* g_active = nullptr;

void CALLBACK ForegroundProc(HWINEVENTHOOK, DWORD event, HWND, LONG, LONG, DWORD, DWORD) {
  if (g_active && event == EVENT_SYSTEM_FOREGROUND) g_active->Refresh();
}

}  // namespace

bool PowerMonitor::Start(HWND owner, Notify notify) {
  owner_ = owner;
  notify_ = std::move(notify);
  g_active = this;

  displayNotify_ = RegisterPowerSettingNotification(owner, &GUID_CONSOLE_DISPLAY_STATE,
                                                    DEVICE_NOTIFY_WINDOW_HANDLE);
  powerNotify_ =
      RegisterPowerSettingNotification(owner, &GUID_ACDC_POWER_SOURCE, DEVICE_NOTIFY_WINDOW_HANDLE);
  // These three used to fail silently. A missing display/AC notification only costs battery-aware
  // pausing, but a missing WinEvent hook kills fullscreen detection outright (Refresh() is only re-run
  // from it and on resume), and "pause on fullscreen" would just stop working with nothing in the log.
  if (!displayNotify_ || !powerNotify_)
    LOGW("power notification registration failed (%lu)", GetLastError());
  if (!WTSRegisterSessionNotification(owner, NOTIFY_FOR_THIS_SESSION))
    LOGW("session notification registration failed (%lu)", GetLastError());
  fgHook_ = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr,
                            ForegroundProc, 0, 0, WINEVENT_OUTOFCONTEXT);
  if (!fgHook_) LOGW("foreground hook failed (%lu); fullscreen detection disabled", GetLastError());
  Refresh();
  return true;
}

void PowerMonitor::Stop() {
  if (g_active == this) g_active = nullptr;
  if (displayNotify_) UnregisterPowerSettingNotification(displayNotify_);
  if (powerNotify_) UnregisterPowerSettingNotification(powerNotify_);
  displayNotify_ = powerNotify_ = nullptr;
  if (fgHook_) UnhookWinEvent(fgHook_);
  fgHook_ = nullptr;
  if (owner_) WTSUnRegisterSessionNotification(owner_);
  owner_ = nullptr;
}

void PowerMonitor::HandlePowerBroadcast(WPARAM wp, LPARAM lp) {
  if (wp == PBT_POWERSETTINGCHANGE && lp) {
    auto* s = reinterpret_cast<POWERBROADCAST_SETTING*>(lp);
    if (s->PowerSetting == GUID_CONSOLE_DISPLAY_STATE && s->DataLength >= 4) {
      DWORD state = *reinterpret_cast<DWORD*>(s->Data);
      displayOff_ = (state == 0);
      if (notify_) notify_();
    } else if (s->PowerSetting == GUID_ACDC_POWER_SOURCE && s->DataLength >= 4) {
      DWORD src = *reinterpret_cast<DWORD*>(s->Data);
      onBattery_ = (src == 1);  // 0 = AC, 1 = DC
      if (notify_) notify_();
    }
  } else if (wp == PBT_APMSUSPEND) {
    displayOff_ = true;
    if (notify_) notify_();
  } else if (wp == PBT_APMRESUMEAUTOMATIC || wp == PBT_APMRESUMESUSPEND ||
             wp == PBT_APMRESUMECRITICAL) {
    // Wake-up clears the display-off flag: PBT_APMSUSPEND set it, and Refresh() only re-queries the
    // fullscreen and battery state, so without this the wallpaper stayed frozen ("paused") for the
    // rest of the session after the machine was put to sleep. If the screen really is still off, the
    // console display-state notification that follows sets it again.
    displayOff_ = false;
    Refresh();
    if (notify_) notify_();
  }
}

void PowerMonitor::HandleSessionChange(WPARAM wp) {
  if (wp == WTS_SESSION_LOCK) {
    sessionLocked_ = true;
    if (notify_) notify_();
  } else if (wp == WTS_SESSION_UNLOCK) {
    sessionLocked_ = false;
    if (notify_) notify_();
  }
}

void PowerMonitor::QueryForeground() {
  QUERY_USER_NOTIFICATION_STATE st = QUNS_ACCEPTS_NOTIFICATIONS;
  if (SUCCEEDED(SHQueryUserNotificationState(&st))) {
    fullscreen_ = (st == QUNS_RUNNING_D3D_FULL_SCREEN || st == QUNS_PRESENTATION_MODE ||
                   st == QUNS_BUSY);
  }
  SYSTEM_POWER_STATUS sps{};
  if (GetSystemPowerStatus(&sps)) onBattery_ = (sps.ACLineStatus == 0);
}

void PowerMonitor::Refresh() {
  bool prevFs = fullscreen_, prevBatt = onBattery_;
  QueryForeground();
  if (prevFs != fullscreen_ || prevBatt != onBattery_) {
    LOGI("power: fullscreen=%d battery=%d", fullscreen_ ? 1 : 0, onBattery_ ? 1 : 0);
    if (notify_) notify_();
  }
}

}  // namespace tw
