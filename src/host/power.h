#pragma once
#include <windows.h>

#include <functional>

namespace tw {

// Fullscreen / lock / display-off / battery detection, all event driven.
class PowerMonitor {
 public:
  using Notify = std::function<void()>;

  ~PowerMonitor() { Stop(); }
  bool Start(HWND owner, Notify notify);
  void Stop();
  void HandlePowerBroadcast(WPARAM wp, LPARAM lp);
  void HandleSessionChange(WPARAM wp);
  void Refresh();

  bool fullscreenExclusive() const { return fullscreen_; }
  bool sessionLocked() const { return sessionLocked_; }
  bool onBattery() const { return onBattery_; }
  bool displayOff() const { return displayOff_; }
  bool shouldPause() const { return displayOff_ || fullscreen_; }

 private:
  void QueryForeground();

  HWND owner_ = nullptr;
  Notify notify_;
  HDEVNOTIFY displayNotify_ = nullptr;
  HDEVNOTIFY powerNotify_ = nullptr;
  HWINEVENTHOOK fgHook_ = nullptr;
  bool fullscreen_ = false;
  bool onBattery_ = false;
  bool displayOff_ = false;
  bool sessionLocked_ = false;
};

}  // namespace tw
