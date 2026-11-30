#pragma once
#include <d3d11.h>
#include <dcomp.h>
#include <dxgi1_2.h>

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

class WallWindow {
 public:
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

class WallMounter {
 public:
  bool Mount(D3dDevice& d3d, const std::vector<MonitorInfo>& monitors, std::string* err);
  void Unmount();
  MountLevel level() const { return level_; }
  Topology topology() const { return topo_; }
  bool mounted() const { return IsDynamicLevel(level_); }
  std::vector<WallWindow>& windows() { return windows_; }
  bool ParentAlive() const;
  // Present keeps failing: drop to the next level on the following Mount().
  void Escalate();
  bool ApplyStaticFallback(const std::wstring& imageUtf16, std::string* err);
  void ApplySolidFallback(COLORREF rgb);

 private:
  bool MountRaised(D3dDevice& d3d, bool flip, bool dcomp, HWND parent, HWND insertAfter,
                   std::string* err);
  bool MountClassic(D3dDevice& d3d, const std::vector<MonitorInfo>& monitors, std::string* err);
  bool BuildWindows(D3dDevice& d3d, const std::vector<MonitorInfo>& monitors, bool layered,
                    bool nodirBit, bool flip, bool dcomp, HWND parent, HWND insertAfter,
                    std::string* err);

  std::vector<WallWindow> windows_;
  std::vector<MonitorInfo> monitors_;
  MountLevel level_ = MountLevel::None;
  Topology topo_ = Topology::Unknown;
  TopologyProbe probe_;
  HWND parent_ = nullptr;
  int startLevel_ = 0;  // 0..3 raised variants, 4 = classic, 5 = static, 6 = solid
};

}  // namespace tw
