#include "mounter.h"

#include <shobjidl.h>

#include <algorithm>

#include "common/log.h"
#include "common/paths.h"
#include "common/util.h"

#pragma comment(lib, "dcomp.lib")

namespace tw {
namespace {

constexpr wchar_t kWallClass[] = L"TWallPaperWall";

bool EnsureClass() {
  static bool registered = false;
  if (registered) return true;
  WNDCLASSEXW wc{};
  wc.cbSize = sizeof(wc);
  wc.style = 0;
  wc.lpfnWndProc = WallWindow::WndProc;
  wc.hInstance = GetModuleHandleW(nullptr);
  wc.hCursor = nullptr;
  wc.hbrBackground = nullptr;
  wc.lpszClassName = kWallClass;
  if (!RegisterClassExW(&wc)) {
    if (GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return false;
  }
  registered = true;
  return true;
}

}  // namespace

const char* MountLevelName(MountLevel l) {
  switch (l) {
    case MountLevel::RaisedBlt: return "L0 Raised/Blt";
    case MountLevel::RaisedFlip: return "L1 Raised/Flip";
    case MountLevel::RaisedDComp: return "L2 Raised/DComp";
    case MountLevel::Classic: return "L3 Classic/WorkerW";
    case MountLevel::Static: return "L4 StaticFallback";
    case MountLevel::Solid: return "L5 SolidFallback";
    default: return "None";
  }
}

bool IsDynamicLevel(MountLevel l) {
  return l == MountLevel::RaisedBlt || l == MountLevel::RaisedFlip ||
         l == MountLevel::RaisedDComp || l == MountLevel::Classic;
}

LRESULT CALLBACK WallWindow::WndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
  switch (msg) {
    case WM_ERASEBKGND:
      return 1;  // never let GDI paint over the swapchain
    case WM_NCHITTEST:
      return HTTRANSPARENT;  // clicks belong to the desktop/DefView below
    default:
      return DefWindowProcW(h, msg, wp, lp);
  }
}

bool WallWindow::Create(const MonitorInfo& m, bool layered, bool nodirBit) {
  if (!EnsureClass()) return false;
  mon_ = m;
  w_ = (UINT)(m.rect.right - m.rect.left);
  h_ = (UINT)(m.rect.bottom - m.rect.top);
  if (w_ == 0 || h_ == 0) return false;
  DWORD ex = WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE;
  if (layered) ex |= WS_EX_LAYERED;
  if (nodirBit) ex |= WS_EX_NOREDIRECTIONBITMAP;
  hwnd_ = CreateWindowExW(ex, kWallClass, L"", WS_POPUP, m.rect.left, m.rect.top, (int)w_, (int)h_,
                          nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
  if (!hwnd_) {
    LOGE("CreateWindowEx(wall) failed %lu", GetLastError());
    return false;
  }
  if (layered) {
    // Must be applied while hidden: toggling WS_EX_LAYERED while visible bakes the current
    // frame into the desktop composition and leaves a permanent ghost.
    SetLayeredWindowAttributes(hwnd_, 0, 0xFF, LWA_ALPHA);
  }
  return true;
}

bool WallWindow::Attach(HWND parent, HWND insertAfter) {
  if (!hwnd_ || !parent) return false;
  // Style first, then reparent: doing it the other way round leaves a half-mounted window.
  LONG_PTR style = GetWindowLongPtrW(hwnd_, GWL_STYLE);
  style &= ~(WS_POPUP | WS_CAPTION | WS_THICKFRAME);
  style |= WS_CHILD | WS_VISIBLE;
  SetWindowLongPtrW(hwnd_, GWL_STYLE, style);
  // SetParent returns the *previous* parent, i.e. NULL for our still-top-level window, so success and
  // failure both look like NULL. Reset the last error first and only fail on a real error code.
  SetLastError(0);
  HWND prev = SetParent(hwnd_, parent);
  if (prev == nullptr) {
    const DWORD e = GetLastError();
    if (e != 0) {
      LOGE("SetParent failed %lu", e);
      return false;
    }
  }
  // Convert the monitor rect from screen space to parent-client space.
  RECT r = mon_.rect;
  MapWindowPoints(HWND_DESKTOP, parent, reinterpret_cast<POINT*>(&r), 2);
  SetWindowPos(hwnd_, insertAfter ? insertAfter : HWND_BOTTOM, r.left, r.top, (int)w_, (int)h_,
               SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_FRAMECHANGED);
  return GetParent(hwnd_) == parent;
}

bool WallWindow::CreateSwapchain(D3dDevice& d3d, bool flip) {
  ComPtr<IDXGIFactory2> factory;
  ComPtr<IDXGIAdapter> adapter;
  if (!d3d.dxgi() || FAILED(d3d.dxgi()->GetAdapter(adapter.put())) || !adapter) return false;
  if (FAILED(adapter->GetParent(__uuidof(IDXGIFactory2), factory.put_void()))) return false;

  DXGI_SWAP_CHAIN_DESC1 d{};
  d.Width = w_;
  d.Height = h_;
  d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  d.SampleDesc.Count = 1;
  d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
  d.BufferCount = 2;
  d.Scaling = DXGI_SCALING_STRETCH;
  d.SwapEffect = flip ? DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL : DXGI_SWAP_EFFECT_DISCARD;
  // Constant-alpha layered windows must use IGNORE; per-pixel alpha is never used here.
  d.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
  HRESULT hr = factory->CreateSwapChainForHwnd(d3d.dev(), hwnd_, &d, nullptr, nullptr, swap_.put());
  if (FAILED(hr)) {
    LOGW("CreateSwapChainForHwnd(flip=%d) failed 0x%08lx", flip ? 1 : 0, (unsigned long)hr);
    return false;
  }
  factory->MakeWindowAssociation(hwnd_, DXGI_MWA_NO_ALT_ENTER);
  return AcquireBackbuffer(d3d);
}

bool WallWindow::AcquireBackbuffer(D3dDevice& d3d) {
  bb_.reset();
  rtv_.reset();
  if (!swap_) return false;
  if (FAILED(swap_->GetBuffer(0, __uuidof(ID3D11Texture2D), bb_.put_void()))) return false;
  if (FAILED(d3d.dev()->CreateRenderTargetView(bb_.get(), nullptr, rtv_.put()))) return false;
  return true;
}

bool WallWindow::CreateDComp(D3dDevice& d3d) {
  if (FAILED(DCompositionCreateDevice(d3d.dxgi(), __uuidof(IDCompositionDevice),
                                      dcompDevice_.put_void())))
    return false;
  if (FAILED(dcompDevice_->CreateTargetForHwnd(hwnd_, TRUE, dcompTarget_.put()))) return false;
  if (FAILED(dcompDevice_->CreateVisual(dcompVisual_.put()))) return false;
  if (FAILED(dcompVisual_->SetContent(swap_.get()))) return false;
  if (FAILED(dcompTarget_->SetRoot(dcompVisual_.get()))) return false;
  return SUCCEEDED(dcompDevice_->Commit());
}

bool WallWindow::Present(bool vsync) {
  if (!swap_) return false;
  HRESULT hr = swap_->Present(vsync ? 1 : 0, 0);
  if (hr == DXGI_STATUS_OCCLUDED) return true;
  return SUCCEEDED(hr);
}

bool WallWindow::TestFirstFrame(D3dDevice& d3d) {
  if (!rtv_ || !d3d.ctx()) return false;
  const float c[4] = {0.02f, 0.02f, 0.03f, 1.0f};
  d3d.ctx()->ClearRenderTargetView(rtv_.get(), c);
  d3d.ctx()->Flush();
  // No vsync: this only asks whether the swapchain can present at all. Waiting for a vblank per
  // monitor made every mount (which runs on the UI thread, where Windows also waits on us) up to a
  // full refresh longer for no benefit.
  return Present(false);
}

void WallWindow::Destroy() {
  dcompVisual_.reset();
  dcompTarget_.reset();
  dcompDevice_.reset();
  rtv_.reset();
  bb_.reset();
  swap_.reset();
  if (hwnd_) {
    // Hide before destroying: SetParent(hwnd, nullptr) turns the child back into a top-level
    // WS_VISIBLE popup, which flashes a full-screen window for a frame on every remount. Destroying
    // a child directly also removes it from WorkerW/Progman, so the detach step is not needed.
    ShowWindow(hwnd_, SW_HIDE);
    DestroyWindow(hwnd_);
    hwnd_ = nullptr;
  }
}

bool WallMounter::BuildWindows(D3dDevice& d3d, const std::vector<MonitorInfo>& monitors, bool layered,
                               bool nodirBit, bool flip, bool dcomp, HWND parent,
                               HWND insertAfter, std::string* err) {
  windows_.clear();
  windows_.reserve(monitors.size());
  for (size_t i = 0; i < monitors.size(); ++i) {
    auto w = std::make_shared<WallWindow>();
    if (!w->Create(monitors[i], layered, nodirBit) || !w->Attach(parent, insertAfter)) {
      if (err) *err = "window create/attach failed";
      windows_.clear();
      return false;
    }
    if (!w->CreateSwapchain(d3d, flip)) {
      if (err) *err = "swapchain creation failed";
      windows_.clear();
      return false;
    }
    if (dcomp && !w->CreateDComp(d3d)) {
      if (err) *err = "DirectComposition init failed";
      windows_.clear();
      return false;
    }
    if (!w->TestFirstFrame(d3d)) {
      if (err) *err = "first Present failed";
      windows_.clear();
      return false;
    }
    windows_.push_back(std::move(w));
  }
  return !windows_.empty();
}

bool WallMounter::MountRaised(D3dDevice& d3d, bool flip, bool dcomp, HWND parent, HWND insertAfter,
                              std::string* err) {
  // Two mutually exclusive window flavours:
  //  - DXGI swapchain (blt/flip): WS_EX_LAYERED, no redirection bitmap.
  //  - DirectComposition: WS_EX_NOREDIRECTIONBITMAP and *not* layered (layered + DComp is invalid).
  const bool layered = !dcomp;
  if (!BuildWindows(d3d, monitors_, layered, dcomp, flip, dcomp, parent, insertAfter, err)) {
    return false;
  }
  parent_ = parent;
  return true;
}

bool WallMounter::Mount(D3dDevice& d3d, const std::vector<MonitorInfo>& monitors, std::string* err) {
  // Take the draw lock first: the render thread may be inside Present() for the windows that are
  // about to be destroyed. Timed, because a wedged Present (driver reset, TDR in progress) would
  // otherwise freeze the UI thread here for as long as the driver takes — the exact "everything
  // stopped responding" state.
  std::unique_lock<std::timed_mutex> draw(drawMu_, std::defer_lock);
  if (!draw.try_lock_for(std::chrono::milliseconds(1500))) {
    if (err) *err = kRendererBusy;
    LOGW("mount skipped: the renderer has been inside Present for over 1.5 s");
    return false;
  }
  std::lock_guard<std::mutex> lk(mu_);
  windows_.clear();
  level_ = MountLevel::None;
  parent_ = nullptr;

  monitors_ = monitors;
  probe_ = ProbeTopology();
  topo_ = probe_.topo;
  if (monitors_.empty()) {
    if (err) *err = "no monitors";
    return false;
  }
  if (!probe_.progman) {
    if (err) *err = "Progman not found (explorer not running?)";
    return false;
  }

  if (topo_ == Topology::Raised) {
    if (startLevel_ <= 0 && MountRaised(d3d, false, false, probe_.progman, probe_.defView, err)) {
      level_ = MountLevel::RaisedBlt;
      LOGI("mounted: %s", MountLevelName(level_));
      return true;
    }
    if (startLevel_ <= 1 && MountRaised(d3d, true, false, probe_.progman, probe_.defView, err)) {
      level_ = MountLevel::RaisedFlip;
      LOGI("mounted: %s", MountLevelName(level_));
      return true;
    }
    if (startLevel_ <= 2 && MountRaised(d3d, true, true, probe_.progman, probe_.defView, err)) {
      level_ = MountLevel::RaisedDComp;
      LOGI("mounted: %s", MountLevelName(level_));
      return true;
    }
    LOGW("all Raised variants failed, degrading to Classic chain");
  }
  if (startLevel_ <= 4 && MountClassic(d3d, monitors_, err)) {
    level_ = MountLevel::Classic;
    LOGI("mounted: %s", MountLevelName(level_));
    return true;
  }
  level_ = MountLevel::None;
  return false;
}

bool WallMounter::MountClassic(D3dDevice& d3d, const std::vector<MonitorInfo>& monitors,
                               std::string* err) {
  HWND progman = probe_.progman ? probe_.progman : FindWindowW(L"Progman", nullptr);
  if (!progman) {
    if (err) *err = "Progman missing";
    return false;
  }
  NudgeProgman(progman);
  TopologyProbe p = ProbeTopology();

  std::vector<HWND> candidates;
  if (p.wallpaperWorker && IsWindow(p.wallpaperWorker)) candidates.push_back(p.wallpaperWorker);
  HWND workerChild = FindWindowExW(progman, nullptr, L"WorkerW", nullptr);
  while (workerChild && !IsExplorerWindow(workerChild))
    workerChild = FindWindowExW(progman, workerChild, L"WorkerW", nullptr);
  if (workerChild) candidates.push_back(workerChild);
  // Reparenting into Progman while SHELLDLL_DefView lives there covers the icons with our surface
  // (a black desktop that looks like a broken machine). Only use it when there is no DefView at all,
  // i.e. a shell we do not recognise; otherwise it is better to fall through to the static fallback.
  // The same rule applies to the Raised desktop: there the DefView sits under a Progman WorkerW, so
  // reparenting into Progman puts our surface in front of the icons rather than behind them.
  if (!p.defView || !p.defUnderProgman) candidates.push_back(progman);

  for (HWND cand : candidates) {
    if (!BuildWindows(d3d, monitors, false, false, false, false, cand, HWND_BOTTOM, err)) continue;
    // Verify: ours must be a visible child that is still parented to the candidate.
    bool ok = true;
    for (auto& w : windows_) {
      if (!w || !IsWindowVisible(w->hwnd()) || GetParent(w->hwnd()) != cand) {
        ok = false;
        break;
      }
    }
    if (ok) {
      parent_ = cand;
      LOGI("classic attach ok, parent=%p (%s)", (void*)cand,
           cand == progman ? "Progman fallback" : "WorkerW");
      return true;
    }
    windows_.clear();
  }
  if (err) *err = "no usable WorkerW candidate";
  return false;
}

void WallMounter::Unmount() {
  // Timed: unmount is called from the UI thread (switch off, quit, remount). If the renderer is
  // stuck inside the driver, freeze the wallpaper instead of the whole app — the windows are still
  // destroyed by the process exit.
  std::unique_lock<std::timed_mutex> draw(drawMu_, std::defer_lock);
  if (!draw.try_lock_for(std::chrono::milliseconds(1500))) {
    std::lock_guard<std::mutex> lk(mu_);
    // Hide them so the user's own wallpaper shows through; DestroyWindow needs the window thread and
    // the renderer may still be presenting into them.
    for (auto& w : windows_)
      if (w && w->hwnd()) ShowWindow(w->hwnd(), SW_HIDE);
    RestoreDesktopLocked();
    level_ = MountLevel::None;  // stop rendering into them; the handles go away with the process
    parent_ = nullptr;
    LOGW("unmount skipped: the renderer is wedged inside Present");
    return;
  }
  std::lock_guard<std::mutex> lk(mu_);
  windows_.clear();
  RestoreDesktopLocked();
  level_ = MountLevel::None;
  parent_ = nullptr;
}

// Give the desktop back. Destroying our child windows removes them from WorkerW/Progman, but the shell
// is left however NudgeProgman arranged it, and anything we raised out of the way stays raised: the
// user's icons can end up behind the wallpaper layer, or the wallpaper layer in front of the icons,
// until Explorer happens to re-lay them out. Put the layer we mounted into back at the bottom and make
// sure the icon view is visible again. Runs on the UI thread, so every call here has to be bounded —
// a hung shell must not turn "关闭壁纸" into a frozen app.
void WallMounter::RestoreDesktopLocked() {
  HWND worker = probe_.wallpaperWorker;
  if (!worker || !IsWindow(worker)) worker = FindWindowExW(nullptr, nullptr, L"WorkerW", nullptr);
  if (worker && IsExplorerWindow(worker)) {
    // No SWP_SHOWWINDOW: a hidden WorkerW is how Windows shows a plain background, and forcing it
    // visible would draw a second wallpaper layer over the DefView.
    SetWindowPos(worker, HWND_BOTTOM, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_ASYNCWINDOWPOS);
  }
  HWND progman = probe_.progman;
  if (!progman || !IsWindow(progman)) progman = FindWindowW(L"Progman", nullptr);
  if (!progman) return;
  HWND defView = FindWindowExW(progman, nullptr, L"SHELLDLL_DefView", nullptr);
  if (!defView) {
    // Raised desktops keep the icon view under one of Progman's WorkerW children.
    HWND w = FindWindowExW(progman, nullptr, L"WorkerW", nullptr);
    int guard = 0;
    while (w && !defView && ++guard < 16) {
      defView = FindWindowExW(w, nullptr, L"SHELLDLL_DefView", nullptr);
      w = FindWindowExW(progman, w, L"WorkerW", nullptr);
    }
  }
  if (!defView || !IsWindow(defView)) return;
  if (!IsWindowVisible(defView)) {
    ShowWindowAsync(defView, SW_SHOW);
    LOGW("desktop icon view was hidden; asked the shell to show it again");
  }
  // Keep the icons above the wallpaper layer if the shell put them the other way round.
  SetWindowPos(defView, HWND_TOP, 0, 0, 0, 0,
               SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_ASYNCWINDOWPOS);
}

bool WallMounter::ParentAlive() const {
  std::lock_guard<std::mutex> lk(mu_);
  if (!IsDynamicLevel(level_)) return false;
  if (!parent_ || !IsWindow(parent_)) return false;
  for (const auto& w : windows_)
    if (!w || !w->hwnd() || GetParent(w->hwnd()) != parent_) return false;
  return true;
}

void WallMounter::Escalate() {
  std::lock_guard<std::mutex> lk(mu_);
  startLevel_ = std::min(6, startLevel_ + 1);
  LOGW("mount escalate -> startLevel=%d", startLevel_);
}

bool WallMounter::ApplyStaticFallback(const std::wstring& imageUtf16, std::string* err) {
  ComPtr<IDesktopWallpaper> dw;
  if (FAILED(CoCreateInstance(CLSID_DesktopWallpaper, nullptr, CLSCTX_ALL,
                              IID_PPV_ARGS(dw.put())))) {
    if (err) *err = "IDesktopWallpaper unavailable";
    return false;
  }
  HRESULT hr = dw->SetWallpaper(nullptr, imageUtf16.c_str());
  if (FAILED(hr)) {
    if (err) *err = "SetWallpaper failed";
    return false;
  }
  std::lock_guard<std::mutex> lk(mu_);
  level_ = MountLevel::Static;
  LOGI("static fallback applied");
  return true;
}

// 说明：这里**故意**没有“纯色壁纸”降级。把用户的桌面涂黑与系统故障无法区分，
// 一旦被误触发就是“这台电脑坏了”的观感，所以宁可什么都不改。

}  // namespace tw
