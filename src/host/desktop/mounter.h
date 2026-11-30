#pragma once
#include <d3d11.h>
#include <dcomp.h>
#include <dxgi1_2.h>

#include <mutex>
#include <string>
#include <vector>

#include "common/raii.h"
#include "desktop/monitors.h"
#include "desktop/topology.h"
#include "render/d3d.h"

namespace tw {

enum class MountLevel { None = 0, RaisedBlt, RaisedFlip, RaisedDComp, Classic, Static, Solid };
const char* MountLevelName(MountLevel l);
bool IsDynamicLevel(MountLevel l);

// One desktop-attached window per monitor. Non-copyable on purpose: a copy would own the same HWND
// and the second destructor would call DestroyWindow on a recycled handle.
class WallWindow {
 public:
  WallWindow() = default;
  WallWindow(const WallWindow&) = delete;
  WallWindow& operator=(const WallWindow&) = delete;
  WallWindow(WallWindow&& o) noexcept { MoveFrom(o); }
  WallWindow& operator=(WallWindow&& o) noexcept {
    if (this != &o) {
      Destroy();
      MoveFrom(o);
    }
    return *this;
  }
  ~WallWindow() { Destroy(); }

  bool Create(const MonitorInfo& m, bool layered, bool nodirBit);
  void Destroy();
  HWND hwnd() const { return hwnd_; }
  const MonitorInfo& monitor() const { return mon_; }

  bool Attach(HWND parent, HWND insertAfter);
  bool CreateSwapchain(D3dDevice& d3d, bool flip);
  bool CreateDComp(D3dDevice& d3d);
  bool AcquireBackbuffer(D3dDevice& d3d);
  bool Present(bool vsync);
  bool TestFirstFrame(D3dDevice& d3d);
  static LRESULT CALLBACK WndProc(HWND, UINT, WPARAM, LPARAM);

  ID3D11RenderTargetView* rtv() const { return rtv_.get(); }
  UINT width() const { return w_; }
  UINT height() const { return h_; }

 private:
  void MoveFrom(WallWindow& o) {
    hwnd_ = o.hwnd_;
    o.hwnd_ = nullptr;
    mon_ = o.mon_;
    w_ = o.w_;
    h_ = o.h_;
    swap_ = std::move(o.swap_);
    bb_ = std::move(o.bb_);
    rtv_ = std::move(o.rtv_);
    dcompDevice_ = std::move(o.dcompDevice_);
    dcompTarget_ = std::move(o.dcompTarget_);
    dcompVisual_ = std::move(o.dcompVisual_);
  }

  HWND hwnd_ = nullptr;
  MonitorInfo mon_{};
  UINT w_ = 0, h_ = 0;
  ComPtr<IDXGISwapChain1> swap_;
  ComPtr<ID3D11Texture2D> bb_;
  ComPtr<ID3D11RenderTargetView> rtv_;
  ComPtr<IDCompositionDevice> dcompDevice_;
  ComPtr<IDCompositionTarget> dcompTarget_;
  ComPtr<IDCompositionVisual> dcompVisual_;
};

// Mount/unmount happens on the UI thread while the render thread draws into the windows, so every
// entry point takes the same recursive-free mutex and window iteration goes through ForEachWindow.
class WallMounter {
 public:
  bool Mount(D3dDevice& d3d, const std::vector<MonitorInfo>& monitors, std::string* err);
  void Unmount();
  MountLevel level() const {
    std::lock_guard<std::mutex> lk(mu_);
    return level_;
  }
  Topology topology() const {
    std::lock_guard<std::mutex> lk(mu_);
    return topo_;
  }
  bool mounted() const { return IsDynamicLevel(level()); }
  bool ParentAlive() const;
  // Present keeps failing: drop to the next level on the following Mount().
  void Escalate();
  bool ApplyStaticFallback(const std::wstring& imageUtf16, std::string* err);
  void ApplySolidFallback(COLORREF rgb);
  size_t windowCount() const {
    std::lock_guard<std::mutex> lk(mu_);
    return windows_.size();
  }

  // Runs `fn(WallWindow&)` for every attached window while holding the lock. The renderer must use
  // this instead of touching the window vector, otherwise a concurrent remount invalidates it.
  template <class Fn>
  void ForEachWindow(Fn&& fn) {
    std::lock_guard<std::mutex> lk(mu_);
    for (auto& w : windows_) fn(w);
  }

 private:
  bool MountRaised(D3dDevice& d3d, bool flip, bool dcomp, HWND parent, HWND insertAfter,
                   std::string* err);
  bool MountClassic(D3dDevice& d3d, const std::vector<MonitorInfo>& monitors, std::string* err);
  bool BuildWindows(D3dDevice& d3d, const std::vector<MonitorInfo>& monitors, bool layered,
                    bool nodirBit, bool flip, bool dcomp, HWND parent, HWND insertAfter,
                    std::string* err);

  mutable std::mutex mu_;
  std::vector<WallWindow> windows_;
  std::vector<MonitorInfo> monitors_;
  MountLevel level_ = MountLevel::None;
  Topology topo_ = Topology::Unknown;
  TopologyProbe probe_;
  HWND parent_ = nullptr;
  int startLevel_ = 0;  // 0..3 raised variants, 4 = classic, 5 = static, 6 = solid
};

}  // namespace tw
