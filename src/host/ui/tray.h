#pragma once
#include <windows.h>
#include <shellapi.h>

#include <string>

namespace tw {

class Tray {
 public:
  enum Command {
    kCmdOpenSettings = 100,
    kCmdToggleWallpaper = 101,
    kCmdNext = 102,
    kCmdPauseResume = 103,
    kCmdAutostart = 104,
    kCmdExit = 105,
  };

  static constexpr UINT kCallbackMsg = WM_APP + 40;
  static constexpr UINT kMenuBase = 0x7100;

  bool Add(HWND owner, HICON icon, const std::wstring& tip);
  void Remove();
  void SetTip(const std::wstring& tip);
  bool added() const { return added_; }
  // Shows the context menu; returns false if the user dismissed it.
  void ShowMenu(POINT pt, bool wallpaperOn, bool rotationPaused, bool autostart);

 private:
  NOTIFYICONDATAW nid_{};
  bool added_ = false;
  // NIM_MODIFY is a synchronous message to the tray window: with a busy shell each call costs tens
  // of milliseconds, and UpdateTrayState() runs on every item change. Only send it on a real change.
  std::wstring tip_;
};

}  // namespace tw
