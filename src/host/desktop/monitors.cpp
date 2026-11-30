#include "monitors.h"

#include <shellscalingapi.h>

#include <algorithm>

#include "common/log.h"

#pragma comment(lib, "shcore.lib")

namespace tw {
namespace {

BOOL CALLBACK EnumMon(HMONITOR h, HDC, LPRECT, LPARAM lp) {
  auto* out = reinterpret_cast<std::vector<MonitorInfo>*>(lp);
  MONITORINFOEXW mi{};
  mi.cbSize = sizeof(mi);
  if (!GetMonitorInfoW(h, &mi)) return TRUE;
  MonitorInfo info;
  info.handle = h;
  info.rect = mi.rcMonitor;
  info.device = mi.szDevice;
  info.primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
  info.dpi = DpiOfMonitor(h);
  out->push_back(std::move(info));
  return TRUE;
}

}  // namespace

UINT DpiOfMonitor(HMONITOR mon) {
  UINT x = 96, y = 96;
  if (SUCCEEDED(GetDpiForMonitor(mon, MDT_EFFECTIVE_DPI, &x, &y))) return x;
  return 96;
}

void MonitorSet::Refresh() {
  std::vector<MonitorInfo> next;
  EnumDisplayMonitors(nullptr, nullptr, &EnumMon, (LPARAM)&next);
  // Stable order: primary first, then by x/y so window ids stay stable across refreshes.
  std::sort(next.begin(), next.end(), [](const MonitorInfo& a, const MonitorInfo& b) {
    if (a.primary != b.primary) return a.primary;
    if (a.rect.left != b.rect.left) return a.rect.left < b.rect.left;
    return a.rect.top < b.rect.top;
  });
  monitors_.swap(next);
  LOGI("monitors: %zu", monitors_.size());
}

const MonitorInfo* MonitorSet::primary() const {
  for (const auto& m : monitors_)
    if (m.primary) return &m;
  return monitors_.empty() ? nullptr : &monitors_.front();
}

RECT MonitorSet::virtualRect() const {
  RECT r{};
  if (monitors_.empty()) {
    r.right = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    r.bottom = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    return r;
  }
  r = monitors_.front().rect;
  for (const auto& m : monitors_) {
    r.left = std::min(r.left, m.rect.left);
    r.top = std::min(r.top, m.rect.top);
    r.right = std::max(r.right, m.rect.right);
    r.bottom = std::max(r.bottom, m.rect.bottom);
  }
  return r;
}

}  // namespace tw
