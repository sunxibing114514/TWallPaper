#pragma once
#include <windows.h>

#include <string>
#include <vector>

namespace tw {

struct MonitorInfo {
  HMONITOR handle = nullptr;
  RECT rect{};      // physical pixels, virtual-screen coordinates
  UINT dpi = 96;
  std::wstring device;  // \\.\DISPLAY1
  bool primary = false;
};

class MonitorSet {
 public:
  void Refresh();
  const std::vector<MonitorInfo>& all() const { return monitors_; }
  const MonitorInfo* primary() const;
  RECT virtualRect() const;

 private:
  std::vector<MonitorInfo> monitors_;
};

UINT DpiOfMonitor(HMONITOR mon);

}  // namespace tw
