#include "app.h"

#include <dwmapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>

#include "common/config.h"
#include "common/ipc.h"
#include "common/log.h"
#include "common/util.h"
#include "common/window_msg.h"
#include "common/win_version.h"

#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "windowscodecs.lib")

namespace tw {
namespace {

constexpr const wchar_t* kClass = kSettingsClass;
constexpr UINT WM_APP_IPC = WM_APP + 60;
constexpr UINT WM_APP_THUMB = WM_APP + 61;  // worker -> UI: decoded thumbnail pixels are ready
constexpr UINT WM_APP_CLOSE = WM_APP + 62;  // deferred close (the button lives inside the paint pass)
constexpr UINT_PTR kAnimTimer = 1;
constexpr UINT_PTR kPatchTimer = 2;
constexpr UINT_PTR kReconnectTimer = 3;
constexpr UINT_PTR kRepaintTimer = 4;
constexpr UINT_PTR kThumbSweepTimer = 5;
// Slow retry for a lost D2D target. Giving up after five fast attempts left the window permanently
// blank (no repaint is ever scheduled again) when the device stayed lost — a driver update or a
// remote-desktop switch — which reads as a frozen window.
constexpr UINT_PTR kRecreateTimer = 6;
// Windows hands out WM_PAINT only when the queue is empty, so a stream of mouse moves repaints back
// to back and the frame time is spent entirely on painting. Repaints are floored at ~80 Hz, which is
// faster than the eye and leaves the thread time to answer clicks.
constexpr ULONGLONG kMinPaintGapMs = 12;
constexpr ULONGLONG kSlowMsgMs = 400;
constexpr size_t kMaxThumbs = 200;
constexpr UINT kThumbMaxDim = 320;
constexpr float kRailW = 236.0f;
constexpr float kTopH = 64.0f;
constexpr float kPad = 28.0f;

const wchar_t* kNavGlyphs[] = {L"▤", L"▥", L"⟳", L"▶", L"◉", L"◐", L"⚙", L"◫", L"i"};

// Times one dispatched message; anything that keeps this thread busy for a noticeable moment is what
// the user feels as a freeze, and the log then names the message that did it.
struct SlowMsg {
  ULONGLONG t0;
  UINT msg;
  ~SlowMsg() {
    const ULONGLONG dt = GetTickCount64() - t0;
    if (dt >= kSlowMsgMs) {
      LOGW("slow message 0x%04x held the UI thread for %llu ms", msg, (unsigned long long)dt);
    }
  }
};

void SetCornerPreference(HWND hwnd) {
  // Win11 only; the attribute simply fails on Windows 10, which is fine (square corners there).
  if (GetOsInfo().build < 22000) return;
  enum { DWMWA_WINDOW_CORNER_PREFERENCE_LOCAL = 33 };
  int pref = 2;  // DWMWCP_ROUND
  DwmSetWindowAttribute(hwnd, DWMWA_WINDOW_CORNER_PREFERENCE_LOCAL, &pref, sizeof(pref));
}

// Primary-monitor work area, in the same (DPI-scaled) coordinate space GetSystemMetrics uses. Falls
// back to the whole virtual screen if the query fails.
RECT WorkArea() {
  RECT r{};
  MONITORINFO mi{};
  mi.cbSize = sizeof(mi);
  POINT pt{0, 0};
  HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY);
  if (mon && GetMonitorInfoW(mon, &mi)) return mi.rcWork;
  r.left = r.top = 0;
  r.right = GetSystemMetrics(SM_CXSCREEN);
  r.bottom = GetSystemMetrics(SM_CYSCREEN);
  return r;
}

// Decodes one image to a max-kThumbMaxDim BGRA buffer. Runs on the thumbnail worker thread, so it
// uses the caller's WIC factory and never touches the D2D target.
bool DecodeThumbPixels(IWICImagingFactory* wic, const std::wstring& path, std::vector<BYTE>& out,
                       UINT& outW, UINT& outH) {
  if (!wic) return false;
  ComPtr<IWICBitmapDecoder> dec;
  if (FAILED(wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
                                            WICDecodeMetadataCacheOnDemand, dec.put())))
    return false;
  ComPtr<IWICBitmapFrameDecode> frame;
  if (FAILED(dec->GetFrame(0, frame.put()))) return false;
  UINT iw = 0, ih = 0;
  if (FAILED(frame->GetSize(&iw, &ih)) || !PixelsWithinLimit(iw, ih)) return false;
  ComPtr<IWICFormatConverter> conv;
  if (FAILED(wic->CreateFormatConverter(conv.put())) ||
      FAILED(conv->Initialize(frame.get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone,
                              nullptr, 0.0, WICBitmapPaletteTypeCustom)))
    return false;
  ComPtr<IWICBitmapSource> src;
  src.attach(conv.detach());
  UINT sw = iw, sh = ih;
  if (sw > kThumbMaxDim || sh > kThumbMaxDim) {
    // Keep the aspect ratio: min(dim, w) / min(dim, h) would squash non-square photos.
    const float k = (float)kThumbMaxDim / (float)(sw > sh ? sw : sh);
    const UINT tw = sw > 1 ? (UINT)(sw * k + 0.5f) : 1;
    const UINT th = sh > 1 ? (UINT)(sh * k + 0.5f) : 1;
    ComPtr<IWICBitmapScaler> scaler;
    if (SUCCEEDED(wic->CreateBitmapScaler(scaler.put())) &&
        SUCCEEDED(scaler->Initialize(src.get(), tw ? tw : 1, th ? th : 1,
                                     WICBitmapInterpolationModeFant))) {
      src.reset();
      src.attach(scaler.detach());
      sw = tw ? tw : 1;
      sh = th ? th : 1;
    }
  }
  const UINT stride = sw * 4;
  out.resize((size_t)stride * sh);
  if (FAILED(src->CopyPixels(nullptr, stride, (UINT)out.size(), out.data()))) return false;
  outW = sw;
  outH = sh;
  return true;
}

}  // namespace

App::~App() {
  StopThumbWorker();
  ReleaseThumbs();
  if (ui_.dwrite()) {
    // text formats are owned by the cache inside Ui; released with the process
  }
}

int App::Run(HINSTANCE inst, int attachPid) {
  inst_ = inst;
  attachPid_ = attachPid;
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  dpi_ = GetDpiForSystem();

  WNDCLASSEXW wc{};
  wc.cbSize = sizeof(wc);
  wc.lpfnWndProc = &App::WndProc;
  wc.hInstance = inst;
  wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
  wc.lpszClassName = kClass;
  wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
  if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
    LOGE("window class registration failed (0x%08lx)", GetLastError());
    return 1;
  }

  // Size the window to the work area instead of a fixed 1040x760: on a scaled/remote/smaller
  // screen the fixed size is wider than the virtual screen (GetSystemMetrics(SM_CX*) is
  // DPI-scaled for a PerMonitorV2 process) and the window is created partly off-screen, which makes
  // the buttons near the right edge unreachable. GetSystemMetrics and the monitor work area agree
  // here (both scaled), so mixing them is consistent; we only clamp the physical-pixel desired size
  // into that space.
  const RECT wa = WorkArea();
  const int availW = std::max(640, (int)(wa.right - wa.left));
  const int availH = std::max(480, (int)(wa.bottom - wa.top));
  const int wantW = (int)(1040 * dpi_ / 96.0);
  const int wantH = (int)(760 * dpi_ / 96.0);
  const int w = std::min(wantW, availW);
  const int h = std::min(wantH, availH);
  const int x = wa.left + std::max(0, (availW - w) / 2);
  const int y = wa.top + std::max(0, (availH - h) / 2);
  hwnd_ = CreateWindowExW(WS_EX_APPWINDOW | WS_EX_ACCEPTFILES, kClass, L"TWallPaper 设置",
                          WS_OVERLAPPEDWINDOW, x, y, w, h, nullptr, nullptr, inst, this);
  if (!hwnd_) {
    LOGE("window creation failed (0x%08lx)", GetLastError());
    return 2;
  }
  // GetDpiForSystem() is the DPI the session booted with, not the one of the monitor we landed on;
  // re-measure from the window and resize to the intended logical size if they differ.
  {
    const UINT wdpi = GetDpiForWindow(hwnd_);
    if (wdpi && wdpi != dpi_) {
      dpi_ = wdpi;
      const int w2 = std::min((int)(1040 * dpi_ / 96.0), availW);
      const int h2 = std::min((int)(760 * dpi_ / 96.0), availH);
      SetWindowPos(hwnd_, nullptr, wa.left + std::max(0, (availW - w2) / 2),
                   wa.top + std::max(0, (availH - h2) / 2), w2, h2,
                   SWP_NOZORDER | SWP_NOACTIVATE);
    }
  }
  // Frameless look: drop the caption but keep the resize border.
  LONG_PTR style = GetWindowLongPtrW(hwnd_, GWL_STYLE);
  SetWindowLongPtrW(hwnd_, GWL_STYLE, (style & ~WS_CAPTION));
  SetCornerPreference(hwnd_);
  ShowWindow(hwnd_, SW_SHOW);
  UpdateWindow(hwnd_);

  if (!InitGraphics()) {
    LOGE("graphics init failed; exiting");
    return 3;
  }

  ConnectToHost();
  StartWatchdog();

  MSG msg;
  while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }
  StopWatchdog();
  ipc_.Close();
  return 0;
}

bool App::EnsureTarget(const RECT& rc) {
  if (rt_) return true;
  if (!d2d_) return false;
  const UINT w = (UINT)std::max<LONG>(1, rc.right - rc.left);
  const UINT h = (UINT)std::max<LONG>(1, rc.bottom - rc.top);
  // Keep the render target at 96 DPI: layout is expressed in logical units and Ui::Dev() multiplies
  // by scale_ once at draw time, with fonts created at size*scale_. If the target also carried the
  // monitor DPI, DrawText would convert those fonts again (DPI/96) on top of the scale_ already
  // applied, so every glyph rendered ~scale_ too large for its box — text overflowed/crammed and
  // hit-testing no longer matched what the user saw. At 96 DPI the DIP and pixel spaces coincide.
  const HRESULT hr = d2d_->CreateHwndRenderTarget(
      D2D1::RenderTargetProperties(
          D2D1_RENDER_TARGET_TYPE_DEFAULT,
          D2D1::PixelFormat(DXGI_FORMAT_UNKNOWN, D2D1_ALPHA_MODE_IGNORE), 96.0f, 96.0f),
      D2D1::HwndRenderTargetProperties(hwnd_, D2D1::SizeU(w, h)), rt_.put());
  if (FAILED(hr)) {
    // The HRESULT is what identifies this: e.g. a window whose desktop never gets composited (a service
    // session, a disconnected RDP session) fails here, and the caller used to drop through to a bare
    // exit code 3 with nothing in the log.
    LOGW("CreateHwndRenderTarget failed (hr=0x%08lx, %ux%u)", (unsigned long)hr, w, h);
    return false;
  }
  rt_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
  rt_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
  return true;
}

bool App::InitGraphics() {
  if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2d_.put()))) {
    LOGE("Direct2D factory unavailable (0x%08lx); no settings window", GetLastError());
    return false;
  }
  if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                 reinterpret_cast<IUnknown**>(dw_.put_void())))) {
    LOGE("DirectWrite factory unavailable (0x%08lx); no settings window", GetLastError());
    return false;
  }
  if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                              IID_PPV_ARGS(wic_.put()))))
    LOGW("WIC unavailable; thumbnails disabled");

  // Pick a font that exists: Segoe UI Variable on Win11, Segoe UI on Win10.
  std::wstring family = L"Segoe UI";
  ComPtr<IDWriteFontCollection> coll;
  if (SUCCEEDED(dw_->GetSystemFontCollection(coll.put(), FALSE)) && coll) {
    UINT32 index = 0;
    BOOL exists = FALSE;
    if (SUCCEEDED(coll->FindFamilyName(L"Segoe UI Variable Text", &index, &exists)) && exists)
      family = L"Segoe UI Variable Text";
  }
  if (!ui_.init(d2d_.get(), dw_.get(), family)) {
    LOGE("UI layer init failed; no settings window");
    return false;
  }
  ui_.focusId = 0;

  RECT rc{};
  GetClientRect(hwnd_, &rc);
  if (!EnsureTarget(rc)) {
    // EnsureTarget logs the HRESULT; this line just records that startup ends here.
    LOGE("render target creation failed; no settings window");
    return false;
  }
  targetRetries_ = 0;
  scale_ = dpi_ / 96.0f;

  RebuildPalette();
  state_.toast = [this](const std::wstring& t) { Toast(t); };
  state_.thumb = [this](const std::wstring& p) { return Thumb(p); };
  state_.pickFolder = [this] { return PickFolder(); };
  state_.pickFiles = [this] { return PickFiles(); };

  actions_.patch = [this](const Json& p) { SendPatch(p); };
  actions_.command = [this](const char* n, Json a) { Command(n, std::move(a)); };
  actions_.toast = [this](const std::wstring& t) { Toast(t); };
  actions_.goPage = [this](int p) {
    page_ = p;
    scroll_ = 0;
    KickAnimation();
  };
  actions_.hwnd = hwnd_;
  return true;
}

void App::RebuildPalette() {
  pal_ = MakePalette(state_.cfg.appearance.seedColor,
                     IsDarkTheme(state_.cfg.appearance.themeMode));
}

void App::ConnectToHost() {
  ipc_.Connect(
      attachPid_,
      [this](const Json& msg) {
        auto* text = new std::string(msg.Dump(0));
        if (!PostMessageW(hwnd_, WM_APP_IPC, 1, reinterpret_cast<LPARAM>(text))) delete text;
      },
      [this](bool ok) {
        if (!PostMessageW(hwnd_, WM_APP_IPC, ok ? 2 : 3, 0))
          LOGW("settings: connect state post failed");
      });
}

void App::KickAnimation() {
  lastInput_ = GetTickCount64();
  if (!animating_) {
    animating_ = true;
    SetTimer(hwnd_, kAnimTimer, 16, nullptr);
  }
  InvalidateRect(hwnd_, nullptr, FALSE);
}

void App::RequestRepaint() {
  if (!hwnd_) return;
  const ULONGLONG now = GetTickCount64();
  if (now - lastPaintAt_ >= kMinPaintGapMs) {
    InvalidateRect(hwnd_, nullptr, FALSE);
    return;
  }
  // Too soon after the last frame: let one deferred invalidate cover this and any further moves.
  if (!repaintTimer_) repaintTimer_ = SetTimer(hwnd_, kRepaintTimer, (UINT)kMinPaintGapMs, nullptr);
}

void App::StartWatchdog() {
  if (watchdog_.joinable()) return;
  watchdogStop_ = false;
  uiTick_.store(GetTickCount64(), std::memory_order_relaxed);
  watchdog_ = std::thread([this] {
    constexpr ULONGLONG kStallMs = 5000;
    ULONGLONG last = uiTick_.load(std::memory_order_relaxed);
    ULONGLONG since = last;
    ULONGLONG nextReport = 0;
    while (!watchdogStop_.load()) {
      Sleep(1000);
      const ULONGLONG now = uiTick_.load(std::memory_order_relaxed);
      if (now != last) {
        last = now;
        since = now;
        nextReport = 0;
        continue;
      }
      if (now - since >= kStallMs && now >= nextReport) {
        LOGW("UI thread has not dispatched a message for %llu s (stuck in 0x%04x)",
             (unsigned long long)((now - since) / 1000), uiLastMsg_.load());
        nextReport = now + kStallMs;
      }
    }
  });
}

void App::StopWatchdog() {
  watchdogStop_ = true;
  if (watchdog_.joinable()) watchdog_.join();
}

void App::Toast(const std::wstring& text) {
  pendingToast_ = text;
  toastUntil_ = GetTickCount64() + 2600;
  // Arm the snackbar once here. Re-arming it from Paint() on every frame kept pushing its expiry
  // forward, so a toast outlived `toastUntil_` by another 2.6 s.
  ui_.snackbar(text);
  KickAnimation();
}

void App::BringToFront() {
  if (!hwnd_) return;
  if (IsIconic(hwnd_))
    ShowWindow(hwnd_, SW_RESTORE);
  else
    ShowWindow(hwnd_, SW_SHOW);
  SetForegroundWindow(hwnd_);
  // A background process cannot always steal the foreground; flashing the taskbar button is the
  // documented fallback so the click never looks like it did nothing.
  if (GetForegroundWindow() != hwnd_) {
    FLASHWINFO fi{};
    fi.cbSize = sizeof(fi);
    fi.hwnd = hwnd_;
    fi.dwFlags = FLASHW_ALL | FLASHW_TIMERNOFG;
    fi.uCount = 3;
    FlashWindowEx(&fi);
  }
  KickAnimation();
}

void App::ConsumeInput() {
  input_.pressed = false;
  input_.released = false;
  input_.key = 0;
  input_.wheel = 0;
}

namespace {
// Applies {path:[...], value:...} patches to a JSON tree (same semantics as ConfigStore).
void PatchJson(Json& root, const Json& patches) {
  const auto* arr = patches.arrayPtr();
  if (!arr) return;
  for (const auto& p : *arr) {
    const auto* path = p["path"].arrayPtr();
    if (!path || path->empty()) continue;
    Json* cur = &root;
    for (size_t i = 0; i + 1 < path->size() && cur; ++i) {
      const std::string key = (*path)[i].AsString();
      if (cur->IsArray()) {
        const bool numeric =
            !key.empty() && key.find_first_not_of("0123456789") == std::string::npos;
        if (numeric) {
          const size_t idx = (size_t)atoi(key.c_str());
          cur = idx < cur->Size() ? &(*cur)[idx] : nullptr;
        } else {
          Json* found = nullptr;
          for (size_t j = 0; j < cur->Size(); ++j)
            if ((*cur)[j]["id"].AsString() == key) {
              found = &(*cur)[j];
              break;
            }
          if (!found) {
            // Same rule as the Host: an entry without overrides is created on first edit, so the
            // local copy shows the change instead of silently dropping it.
            Json stub = Json::MakeObject();
            stub.Set("id", key);
            cur->Push(std::move(stub));
            found = &(*cur)[cur->Size() - 1];
          }
          cur = found;
        }
      } else {
        cur = &(*cur)[key];
      }
    }
    if (!cur) continue;
    const std::string leaf = path->back().AsString();
    if (cur->IsArray())
      *cur = p["value"];
    else
      (*cur)[leaf] = p["value"];
  }
}
}  // namespace

void App::ApplyLocalPatch(const Json& patches) {
  Json root = state_.cfg.ToJson();
  PatchJson(root, patches);
  Config next = Config::FromJson(root);
  next.Normalize();
  state_.cfg = std::move(next);
}

void App::SendPatch(const Json& patches) {
  ApplyLocalPatch(patches);
  const auto* arr = patches.arrayPtr();
  if (arr) {
    if (!pendingPatches_.IsArray()) pendingPatches_ = Json::MakeArray();
    for (const auto& p : *arr) pendingPatches_.Push(p);
  }
  const ULONGLONG now = GetTickCount64();
  if (now - lastPatchSent_ >= 90) {
    FlushPatches();
    return;
  }
  // A drag sends a patch per mouse move; coalesce them into ~11 Hz so the Host is not asked to
  // rewrite config.json and rebuild the playlist 60 times a second.
  if (!patchTimer_) patchTimer_ = SetTimer(hwnd_, kPatchTimer, 60, nullptr);
}

void App::FlushPatches() {
  if (patchTimer_) {
    KillTimer(hwnd_, kPatchTimer);
    patchTimer_ = 0;
  }
  if (!pendingPatches_.IsArray() || pendingPatches_.Size() == 0) return;
  ipc_.Patch(pendingPatches_);
  pendingPatches_ = Json::MakeArray();
  lastPatchSent_ = GetTickCount64();
}

void App::ReleaseThumbs() {
  for (auto& kv : thumbs_)
    if (kv.second) kv.second->Release();
  thumbs_.clear();
  thumbOrder_.clear();
  // Everything queued/decoded belongs to the old target too; let the next paint re-request it.
  std::lock_guard<std::mutex> lk(thumbMu_);
  thumbQueued_.clear();
  thumbPixels_.clear();
  thumbPixelSize_.clear();
}

void App::Command(const char* name, Json args) { ipc_.Command(name, args); }

void App::OnSnapshot(Json& msg) {
  Json& payload = msg["payload"];
  // Moved, not copied: with a few thousand items the payload is a megabyte-sized tree and the extra
  // copy per snapshot was pure allocation churn on the UI thread.
  state_.snapshot = std::move(payload);
  state_.ReindexItems();
  if (state_.snapshot.Has("config")) {
    const std::string seed = state_.cfg.appearance.seedColor;
    const std::string theme = state_.cfg.appearance.themeMode;
    state_.cfg = Config::FromJson(state_.snapshot["config"]);
    state_.cfg.Normalize();
    // 还有没发出去的补丁时，快照里的旧值不能盖掉用户刚拖动的结果（否则滑块会“弹回”）。
    if (pendingPatches_.IsArray() && pendingPatches_.Size() > 0)
      ApplyLocalPatch(pendingPatches_);
    // Regenerating the MD3 palette is expensive; only do it when its inputs actually changed.
    if (seed != state_.cfg.appearance.seedColor || theme != state_.cfg.appearance.themeMode)
      RebuildPalette();
  }
  // The selected folder can disappear (removed here or from another panel): fall back to the first
  // one instead of keeping a dangling id that makes the folder page render "未选择文件夹".
  if (!state_.selectedFolder.empty()) {
    bool exists = false;
    for (const auto& f : state_.cfg.folders)
      if (f.id == state_.selectedFolder) {
        exists = true;
        break;
      }
    if (!exists) state_.selectedFolder.clear();
  }
  if (state_.selectedFolder.empty() && !state_.cfg.folders.empty())
    state_.selectedFolder = state_.cfg.folders[0].id;
  // A folder that was just added: switch to its grid as soon as the Host reports it, so the pick
  // visibly does something instead of dropping the user back on the library list.
  if (!pendingFolderPath_.empty()) {
    for (const auto& f : state_.cfg.folders) {
      // Case-insensitive: the Host stores the string it was given, and Windows paths are not
      // case-sensitive, so "C:\Video" and "c:\video" are the same folder.
      if (_stricmp(f.path.c_str(), pendingFolderPath_.c_str()) == 0) {
        state_.selectedFolder = f.id;
        page_ = kPageFolder;
        scroll_ = 0;
        // The grid is empty until the Host's rescan lands; say so instead of "没有可用的图片或视频".
        state_.scanningFolderId = f.id;
        state_.scanningUntil = GetTickCount64() + 8000;
        pendingFolderPath_.clear();
        break;
      }
    }
    // Give up after a while: if the Host rejected the path (missing folder, or already in the
    // library) there is no id to wait for, and the flag must not hijack a later unrelated snapshot.
    const ULONGLONG now = GetTickCount64();
    if (pendingFolderAt_ == 0) pendingFolderAt_ = now;
    if (!pendingFolderPath_.empty() && now - pendingFolderAt_ > 8000) {
      LOGW("folder %s never appeared in the library", pendingFolderPath_.c_str());
      pendingFolderPath_.clear();
      pendingFolderAt_ = 0;
    }
  }
  if (pendingFolderPath_.empty()) pendingFolderAt_ = 0;
}

void App::OnConfigOnly(const Json& cfgJson) {
  const std::string seed = state_.cfg.appearance.seedColor;
  const std::string theme = state_.cfg.appearance.themeMode;
  state_.cfg = Config::FromJson(cfgJson);
  state_.cfg.Normalize();
  if (pendingPatches_.IsArray() && pendingPatches_.Size() > 0) ApplyLocalPatch(pendingPatches_);
  if (seed != state_.cfg.appearance.seedColor || theme != state_.cfg.appearance.themeMode)
    RebuildPalette();
}

void App::OnEvent(const Json& msg) {
  const Json& p = msg["payload"];
  const std::string kind = p["kind"].AsString();
  if (kind == "import_done") {
    Toast(FormatW(L"导入完成：成功 %d，失败 %d", p["data"]["ok"].AsInt(0),
                  p["data"]["failed"].AsInt(0)));
  } else if (kind == "import_progress") {
    Toast(FormatW(L"导入中 %d/%d", p["data"]["done"].AsInt(0), p["data"]["total"].AsInt(1)));
  } else if (kind == "error") {
    Toast(Utf8ToWide(p["data"].AsString()));
  } else if (kind == "config_export") {
    std::wstring text = Utf8ToWide(p["data"].AsString());
    if (OpenClipboard(hwnd_)) {
      EmptyClipboard();
      size_t bytes = (text.size() + 1) * sizeof(wchar_t);
      HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
      // GlobalLock returning null was ignored and memcpy'd into, and a failed SetClipboardData leaked
      // the block. Both are only reachable when the machine is already out of memory, which is exactly
      // when crashing the settings window is least welcome.
      void* dst = mem ? GlobalLock(mem) : nullptr;
      if (dst && bytes) {
        memcpy(dst, text.c_str(), bytes);
        GlobalUnlock(mem);
        if (!SetClipboardData(CF_UNICODETEXT, mem)) {
          GlobalFree(mem);
        } else {
          Toast(L"配置已复制到剪贴板");
        }
      } else {
        if (mem) GlobalFree(mem);
        Toast(L"内存不足，未能复制配置");
      }
      CloseClipboard();
    }
  } else if (kind == "thumb") {
    // The Host generated cached thumbnails. Only the "this file has none" markers whose file has
    // actually appeared are dropped: clearing the whole negative cache re-queued hundreds of decodes,
    // failed them all again and repainted for each one — a self-sustaining loop while a scan ran. The
    // sweep is deferred so a scan's burst of events costs one pass instead of one per event.
    if (!thumbSweepTimer_) thumbSweepTimer_ = SetTimer(hwnd_, kThumbSweepTimer, 250, nullptr);
  } else if (kind == "now_playing" || kind == "folder_state") {
    KickAnimation();
  }
  RequestRepaint();
}

void App::DrawRail(Ui& ui, float w, float h) {
  ui.fill({0, 0, w, h}, 0, pal_.surfaceContainer);
  ui.text({20, 18, w - 16, 52}, L"TWallPaper", 17, pal_.onSurface);
  ui.text({20, 46, w - 16, 68}, L"动态壁纸", 11, pal_.onSurfaceVariant);

  // The rail holds nine entries plus the connection chip. On a short window (1366x768 at 150% has
  // ~480 logical pixels of height) a fixed 46px row pushed the last entries under the chip, so the
  // step shrinks with the available height instead of overlapping.
  const float navTop = 78.0f;
  const float navSpace = std::max(120.0f, h - navTop - 68.0f);
  const float step = std::clamp(navSpace / (float)kPageCount, 30.0f, 48.0f);
  const float itemH = step - 2.0f;
  float y = navTop;
  for (int i = 0; i < kPageCount; ++i) {
    Rect r{12, y, w - 12, y + itemH};
    bool sel = (i == page_);
    if (sel) ui.fill(r, itemH * 0.5f, pal_.secondaryContainer);
    int id = 9000 + i;
    bool hit = ui.rowButton(id, r);
    if (sel) {
      ui.fill({r.l, r.t + 6, r.l + 3, r.b - 6}, 2, pal_.primary);
    }
    ui.text({r.l + 18, r.t, r.l + 44, r.b}, kNavGlyphs[i], 14,
            sel ? pal_.onSecondaryContainer : pal_.onSurfaceVariant, 1);
    ui.text({r.l + 46, r.t, r.r - 10, r.b}, PageName(i), 13.5f,
            sel ? pal_.onSecondaryContainer : pal_.onSurfaceVariant);
    if (hit) {
      page_ = i;
      scroll_ = 0;
    }
    y += step;
  }

  // Connection chip at the bottom.
  Rect chip{16, h - 56, w - 16, h - 16};
  ui.fill(chip, 20, state_.connected ? pal_.secondaryContainer : pal_.surfaceContainerHigh);
  ui.circle(chip.l + 18, (chip.t + chip.b) * 0.5f, 4,
            state_.connected ? pal_.primary : pal_.error);
  ui.text({chip.l + 30, chip.t, chip.r - 8, chip.b},
          state_.connected ? L"已连接 Host" : L"Host 未连接", 12,
          state_.connected ? pal_.onSecondaryContainer : pal_.onSurfaceVariant);
}

float App::DrawContent(Ui& ui, float x, float y, float w) {
  float h = DrawPage(ui, pal_, state_, actions_, page_, x, y, w);
  contentH_ = h;
  return h;
}

void App::Paint() {
  PAINTSTRUCT ps;
  BeginPaint(hwnd_, &ps);
  if (painting_) {
    // Re-entered from the message loop of a dialog opened inside the pass. The dialog covers the
    // window, so there is nothing to redraw; drawing here would BeginDraw twice on one target.
    EndPaint(hwnd_, &ps);
    return;
  }
  painting_ = true;
  struct PaintGuard {
    bool& flag;
    ~PaintGuard() { flag = false; }
  } guard{painting_};

  RECT rc{};
  GetClientRect(hwnd_, &rc);
  // 显卡驱动重置 / 远程桌面切换会丢掉 D2D 目标：这里重建一次，避免窗口永久空白。
  if (!rt_) EnsureTarget(rc);
  if (!rt_) {
    // Still consume the one-shot input flags, otherwise a click queued while the target was gone
    // is replayed into the first frame that does paint.
    ConsumeInput();
    // Arm the slow retry. The EndDraw path below does this for the device-loss case, but this early
    // return is the one taken when the rebuild itself keeps failing — and once the 700 ms animation
    // timer stops (there is no animation because nothing paints) nothing would ever paint again: the
    // window stayed blank until the user moved the mouse over it.
    if (!recreateTimer_) recreateTimer_ = SetTimer(hwnd_, kRecreateTimer, 2000, nullptr);
    EndPaint(hwnd_, &ps);
    DrainDeferred();
    return;
  }
  static ULONGLONG last = GetTickCount64();
  ULONGLONG now = GetTickCount64();
  float dt = std::min(0.05f, (now - last) / 1000.0f);
  last = now;

  rt_->BeginDraw();
  // Everything below is laid out in logical (96-DPI) units; Ui::Dev() applies scale_ once, at draw
  // time. Mouse coordinates are divided by scale_ in the message handlers, so layout, painting and
  // hit-testing all live in this one space.
  const D2D1_SIZE_F px = rt_->GetSize();
  const D2D1_SIZE_F size{px.width / scale_, px.height / scale_};

  // begin() binds the target (and drops the brush if the target changed), so it must come before
  // anything that draws — including the background fill.
  ui_.begin(rt_.get(), pal_, input_, dt, scale_);
  ConsumeInput();  // ui_ owns a snapshot; the pending flags must not leak into the next frame
  ui_.fill({0, 0, size.width, size.height}, 0, pal_.surface);
  DrawRail(ui_, kRailW, size.height);

  const float contentX = kRailW + kPad;
  const float contentW = size.width - contentX - kPad;
  const float top = kTopH;

  // Top bar with page name + window buttons.
  ui_.text({contentX, 12, contentX + contentW * 0.6f, top - 6}, PageName(page_), 15,
          pal_.onSurface);
  if (!state_.connected)
    ui_.text({contentX, top - 22, contentX + contentW, top - 2},
            L"未连接 Host：请确认 TWallPaper.Host.exe 正在运行", 11, pal_.error);

  Rect closeBtn{size.width - 46, 10, size.width - 14, 42};
  Rect minBtn{size.width - 88, 10, size.width - 56, 42};
  if (ui_.button(9500, closeBtn, L"✕", BtnStyle::Text)) RequestClose();
  if (ui_.button(9501, minBtn, L"—", BtnStyle::Text)) ShowWindow(hwnd_, SW_MINIMIZE);

  // Scrollable content area. Clip once to the view rectangle (both axes) so nothing draws over the
  // top bar or below the client area; the horizontal left edge excludes the nav rail.
  const float viewTop = top + 8;
  const float viewH = std::max(40.0f, size.height - viewTop - 8);
  ui_.pushClip({contentX - 4, viewTop, size.width, size.height - 4});
  state_.viewTop = viewTop;
  state_.viewBottom = size.height - 8;
  const float h = DrawContent(ui_, contentX, viewTop + 6 - scroll_, contentW);
  state_.contentH = h;
  ui_.popClip();

  float maxScroll = std::max(0.0f, h - viewH);
  if (scroll_ > maxScroll) scroll_ = maxScroll;
  if (scroll_ < 0) scroll_ = 0;
  if (maxScroll > 1.0f && scroll_ > 0) {
    // Proportional scrollbar thumb: its height follows the visible fraction and it travels the
    // track. Clamp the thumb so it never spills outside the view on tiny overflows.
    const float trackH = viewH;
    float thumbH = trackH * (viewH / std::max(viewH, h));
    thumbH = std::max(32.0f, std::min(thumbH, trackH));
    const float t = maxScroll > 0.0f ? scroll_ / maxScroll : 0.0f;
    const float ty = viewTop + (trackH - thumbH) * t;
    ui_.fill({size.width - 6, ty, size.width - 2, ty + thumbH}, 2, pal_.outline, 0.6f);
  }

  ui_.end();
  HRESULT hr = rt_->EndDraw();
  if (hr == D2DERR_RECREATE_TARGET) {
    // Thumbnails belong to the target that created them; keeping them would hand stale surfaces to
    // the new one on the next paint.
    ReleaseThumbs();
    rt_.reset();
    ui_.onTargetLost();
    // 重建后重画一次；连续失败先停手（不烧 CPU），再退到 2 秒重试一次——
    // 设备一直丢（驱动更新、远程桌面切换）时窗口会永久空白，那看起来就是“卡死”。
    if (++targetRetries_ <= 5) {
      if (EnsureTarget(rc)) InvalidateRect(hwnd_, nullptr, FALSE);
    } else if (!recreateTimer_) {
      recreateTimer_ = SetTimer(hwnd_, kRecreateTimer, 2000, nullptr);
    }
  } else if (hr == S_OK) {
    targetRetries_ = 0;
  }
  lastPaintAt_ = GetTickCount64();
  EndPaint(hwnd_, &ps);

  // Toast expiry is driven by the 16 ms animation timer. InvalidateRect() from inside WM_PAINT used
  // to repaint as fast as the CPU allowed for the whole 2.6 s the snackbar was visible — one core
  // pinned and a window that stopped answering clicks between frames.
  if (!pendingToast_.empty() && GetTickCount64() > toastUntil_) pendingToast_.clear();
  const bool toastUp = !pendingToast_.empty();
  const bool idle = (GetTickCount64() - lastInput_) > 700 && !toastUp;
  if (idle && animating_) {
    animating_ = false;
    KillTimer(hwnd_, kAnimTimer);
  } else if (toastUp && !animating_) {
    animating_ = true;
    SetTimer(hwnd_, kAnimTimer, 16, nullptr);
  }

  // Frames that arrived while a dialog pumped messages inside the pass.
  DrainDeferred();
}

ID2D1Bitmap* App::Thumb(const std::wstring& path) {
  auto it = thumbs_.find(path);
  if (it != thumbs_.end()) return it->second;  // null entry = known bad, don't retry every frame
  {
    std::lock_guard<std::mutex> lk(thumbMu_);
    if (thumbQueued_.insert(path).second) {
      thumbQueue_.push_back(path);
      // A fast scroll can queue thousands of candidates; keep only the newest few hundred.
      while (thumbQueue_.size() > 512) {
        thumbQueued_.erase(thumbQueue_.front());
        thumbQueue_.pop_front();
      }
    }
  }
  StartThumbWorker();
  return nullptr;  // the page draws its placeholder until OnThumbsDecoded() delivers the bitmap
}

void App::StartThumbWorker() {
  if (thumbThread_.joinable()) return;
  thumbStop_ = false;
  thumbThread_ = std::thread([this] {
    // Own apartment + own WIC factory: the UI factory is STA-bound and must not be touched here.
    const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ComPtr<IWICImagingFactory> wic;
    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(wic.put()));
    for (;;) {
      std::wstring path;
      {
        std::lock_guard<std::mutex> lk(thumbMu_);
        if (thumbStop_) break;
        if (!thumbQueue_.empty()) {
          path = std::move(thumbQueue_.front());
          thumbQueue_.pop_front();
        }
      }
      if (path.empty()) {
        Sleep(25);
        continue;
      }
      std::vector<BYTE> pixels;
      UINT w = 0, h = 0;
      if (DecodeThumbPixels(wic.get(), path, pixels, w, h)) {
        std::lock_guard<std::mutex> lk(thumbMu_);
        thumbPixels_[path] = std::move(pixels);
        thumbPixelSize_[path] = D2D1::SizeU(w, h);
      } else {
        std::lock_guard<std::mutex> lk(thumbMu_);
        thumbFailed_.push_back(path);
      }
      if (hwnd_) PostMessageW(hwnd_, WM_APP_THUMB, 0, 0);
    }
    if (SUCCEEDED(hr)) CoUninitialize();
  });
}

void App::StopThumbWorker() {
  thumbStop_ = true;
  {
    std::lock_guard<std::mutex> lk(thumbMu_);
    thumbQueue_.clear();
    thumbQueued_.clear();
  }
  if (thumbThread_.joinable()) thumbThread_.join();
}

void App::OnThumbsDecoded() {
  std::map<std::wstring, std::vector<BYTE>> pixels;
  std::map<std::wstring, D2D1_SIZE_U> sizes;
  std::vector<std::wstring> failed;
  {
    std::lock_guard<std::mutex> lk(thumbMu_);
    pixels.swap(thumbPixels_);
    sizes.swap(thumbPixelSize_);
    failed.swap(thumbFailed_);
    for (const auto& f : failed) thumbQueued_.erase(f);
    for (const auto& kv : pixels) thumbQueued_.erase(kv.first);
  }
  for (const auto& f : failed) thumbs_[f] = nullptr;
  if (!rt_ || pixels.empty()) return;
  for (auto& kv : pixels) {
    auto sz = sizes.find(kv.first);
    if (sz == sizes.end() || sz->second.width == 0 || sz->second.height == 0) continue;
    const D2D1_BITMAP_PROPERTIES props = D2D1::BitmapProperties(
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
    ID2D1Bitmap* bmp = nullptr;
    if (FAILED(rt_->CreateBitmap(sz->second, kv.second.data(), sz->second.width * 4, props, &bmp)))
      continue;
    while (thumbOrder_.size() >= kMaxThumbs) {
      auto old = thumbs_.find(thumbOrder_.front());
      if (old != thumbs_.end()) {
        if (old->second) old->second->Release();
        thumbs_.erase(old);
      }
      thumbOrder_.erase(thumbOrder_.begin());
    }
    thumbs_[kv.first] = bmp;
    thumbOrder_.push_back(kv.first);
  }
  // A scan delivers one batch of pixels per decoded thumbnail; coalescing keeps a whole scan from
  // turning into a continuous repaint of the page.
  RequestRepaint();
}

std::wstring App::PickFolder() {
  ComPtr<IFileOpenDialog> dlg;
  if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                              IID_PPV_ARGS(dlg.put()))))
    return {};
  DWORD opts = 0;
  dlg->GetOptions(&opts);
  dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
  if (FAILED(dlg->Show(hwnd_))) return {};
  ComPtr<IShellItem> item;
  if (FAILED(dlg->GetResult(item.put()))) return {};
  PWSTR path = nullptr;
  if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) return {};
  std::wstring out = path;
  CoTaskMemFree(path);
  return out;
}

std::vector<std::wstring> App::PickFiles() {
  std::vector<std::wstring> out;
  ComPtr<IFileOpenDialog> dlg;
  if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                              IID_PPV_ARGS(dlg.put()))))
    return out;
  DWORD opts = 0;
  dlg->GetOptions(&opts);
  dlg->SetOptions(opts | FOS_ALLOWMULTISELECT | FOS_FILEMUSTEXIST | FOS_FORCEFILESYSTEM);
  COMDLG_FILTERSPEC filters[] = {{L"媒体文件", L"*.jpg;*.jpeg;*.png;*.webp;*.bmp;*.gif;*.mp4;*.mkv;*.webm;*.mov;*.avi"},
                                 {L"所有文件", L"*.*"}};
  dlg->SetFileTypes(2, filters);
  if (FAILED(dlg->Show(hwnd_))) return out;
  ComPtr<IShellItemArray> items;
  if (FAILED(dlg->GetResults(items.put()))) return out;
  DWORD count = 0;
  items->GetCount(&count);
  for (DWORD i = 0; i < count; ++i) {
    ComPtr<IShellItem> item;
    if (FAILED(items->GetItemAt(i, item.put()))) continue;
    PWSTR path = nullptr;
    if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
      out.emplace_back(path);
      CoTaskMemFree(path);
    }
  }
  return out;
}

void App::OnDrop(HDROP drop) {
  UINT n = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
  std::vector<std::wstring> dirs, files;
  for (UINT i = 0; i < n; ++i) {
    wchar_t buf[MAX_PATH * 2];
    if (!DragQueryFileW(drop, i, buf, _countof(buf))) continue;
    // A dropped folder is a new library root; a dropped file is an import into the selected root.
    // Treating both as imports made dragging two folders in silently fail.
    (DirExists(buf) ? dirs : files).emplace_back(buf);
  }
  DragFinish(drop);
  if (dirs.empty() && files.empty()) return;

  for (const auto& dir : dirs) {
    Json a = Json::MakeObject();
    a.Set("path", Narrow(dir));
    Command("add_folder", a);
  }
  // A dropped folder is added exactly like a picked one, so it switches the page the same way: the
  // folder the user just dropped is the one they want to look at. The id is assigned by the Host, so
  // the switch happens in OnSnapshot once the config that contains the path arrives.
  if (!dirs.empty()) {
    pendingFolderPath_ = Narrow(dirs.front());
    pendingFolderAt_ = GetTickCount64();
  }
  if (!files.empty()) {
    if (state_.selectedFolder.empty()) {
      Toast(L"请先在「媒体库」选择一个目标文件夹");
      return;
    }
    Json a = Json::MakeObject();
    a.Set("folderId", state_.selectedFolder);
    a.Set("mode", state_.cfg.importDefaultMode);
    a.Set("conflict", state_.cfg.importConflictPolicy);
    Json arr = Json::MakeArray();
    for (auto& f : files) arr.Push(Json(Narrow(f)));
    a.Set("files", arr);
    Command("import", a);
    Toast(FormatW(L"开始导入 %zu 个文件", files.size()));
  } else if (!dirs.empty()) {
    Toast(FormatW(L"已添加 %zu 个文件夹", dirs.size()));
  }
}

void App::RequestClose() {
  FlushPatches();  // never lose the last edit (e.g. a slider released during close)
  // Deferred: the close button is hit inside the paint pass, and destroying the window while the
  // outer frame still holds the render target and the PAINTSTRUCT leaves the process in a bad state.
  if (closeRequested_) return;
  closeRequested_ = true;
  PostMessage(hwnd_, WM_APP_CLOSE, 0, 0);
}

void App::PerformClose() {
  if (state_.cfg.closeUiBehavior == "exit_all") Command("quit_host", Json::MakeObject());
  DestroyWindow(hwnd_);
}

void App::ApplyIpcText(const std::string& text) {
  Json jmsg;
  if (!IpcParse(text, jmsg)) return;
  const std::string type = jmsg["type"].AsString();
  if (type == "snapshot") {
    OnSnapshot(jmsg);
    KickAnimation();
  } else if (type == "config") {
    OnConfigOnly(jmsg["payload"]);
  } else if (type == "welcome") {
    state_.welcome = jmsg["payload"];
  } else if (type == "event") {
    OnEvent(jmsg);
  } else if (type == "perf") {
    state_.snapshot["perf"] = jmsg["payload"];
    if (page_ == kPagePerformance || page_ == kPagePlayback) RequestRepaint();
  } else if (type == "ack") {
    if (!jmsg["payload"]["ok"].AsBool(true)) Toast(L"操作失败");
  }
}

// Runs after the paint pass has closed its D2D batch: frames held back by a modal dialog are safe
// to apply here, when no page code is walking the state they replace.
void App::DrainDeferred() {
  if (deferredIpc_.empty() && !deferredThumbs_) return;
  std::vector<std::string> frames;
  frames.swap(deferredIpc_);
  const bool thumbs = deferredThumbs_;
  deferredThumbs_ = false;
  for (const auto& f : frames) ApplyIpcText(f);
  if (thumbs) OnThumbsDecoded();
  RequestRepaint();
}

LRESULT CALLBACK App::WndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
  auto* self = reinterpret_cast<App*>(GetWindowLongPtrW(h, GWLP_USERDATA));
  if (msg == WM_NCCREATE) {
    auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
    self = static_cast<App*>(cs->lpCreateParams);
    SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    self->hwnd_ = h;
  }
  return self ? self->Handle(h, msg, wp, lp) : DefWindowProcW(h, msg, wp, lp);
}

LRESULT App::Handle(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
  const ULONGLONG msgStart = GetTickCount64();
  SlowMsg slow{msgStart, msg};
  uiTick_.store(msgStart, std::memory_order_relaxed);
  uiLastMsg_.store(msg, std::memory_order_relaxed);
  switch (msg) {
    case WM_APP_IPC: {
      if (wp == 1) {
        auto* text = reinterpret_cast<std::string*>(lp);
        if (painting_ && text) {
          // A dialog opened from inside the paint pass is running a nested message loop. Rebuilding
          // the snapshot here would swap state_.cfg out from under the page that is still iterating
          // it (iterator invalidation, wild reads). Hold the frame until the pass is finished.
          if (deferredIpc_.size() >= 16) deferredIpc_.erase(deferredIpc_.begin());
          deferredIpc_.push_back(std::move(*text));
          delete text;
          return 0;
        }
        if (text) ApplyIpcText(*text);
        delete text;
        RequestRepaint();
      } else if (wp == 2) {
        state_.connected = true;
        KillTimer(h, kReconnectTimer);
        Toast(L"已连接 Host");
        InvalidateRect(h, nullptr, FALSE);
      } else if (wp == 3) {
        state_.connected = false;
        // Keep trying: the Host may have been restarted from the tray menu.
        SetTimer(h, kReconnectTimer, 2000, nullptr);
        InvalidateRect(h, nullptr, FALSE);
      }
      return 0;
    }
    case WM_APP_THUMB:
      if (painting_) {
        deferredThumbs_ = true;  // dialog message loop; upload after the pass
        return 0;
      }
      OnThumbsDecoded();
      return 0;
    case WM_APP_CLOSE:
      closeRequested_ = false;
      PerformClose();
      return 0;
    case kMsgPickFolder: {
      // Runs from the message loop, not from the paint pass: the modal picker never runs with a
      // half-drawn page behind it, and everything that follows (add_folder, snapshot, page switch)
      // is applied to a finished frame instead of mutating state mid-pass.
      std::wstring dir = PickFolder();
      if (!dir.empty()) {
        Json a = Json::MakeObject();
        const std::string path = Narrow(dir);
        a.Set("path", path);
        Command("add_folder", std::move(a));
        // The folder id is assigned by the Host, so the page switch happens in OnSnapshot once the
        // config that contains it arrives. Without this the user picked a folder and stayed on the
        // library list, which looked like the picker had done nothing at all.
        pendingFolderPath_ = path;
        pendingFolderAt_ = GetTickCount64();
        Toast(L"已添加文件夹，正在读取…");
      }
      RequestRepaint();
      return 0;
    }
    case kMsgPickFiles: {
      // Same reason as kMsgPickFolder: the modal dialog must not open inside the paint pass. The
      // folder id arrives as a heap string the page allocated (see LibraryPage): passing a pointer
      // into state_.cfg.folders was wrong because a snapshot queued behind this message rebuilds that
      // vector before the message is dispatched, so the string would already be freed.
      std::unique_ptr<std::string> fid(reinterpret_cast<std::string*>(lp));
      const std::string folderId = fid ? *fid : std::string();
      if (folderId.empty()) return 0;
      auto files = PickFiles();
      if (!files.empty()) {
        Json a = Json::MakeObject();
        a.Set("folderId", folderId);
        a.Set("mode", state_.cfg.importDefaultMode);
        a.Set("conflict", state_.cfg.importConflictPolicy);
        Json arr = Json::MakeArray();
        for (auto& file : files) arr.Push(Json(Narrow(file)));
        a.Set("files", arr);
        Command("import", std::move(a));
        Toast(FormatW(L"开始导入 %zu 个文件", files.size()));
      }
      RequestRepaint();
      return 0;
    }
    case kMsgRelocateFolder: {
      std::unique_ptr<std::string> fid(reinterpret_cast<std::string*>(lp));
      const std::string folderId = fid ? *fid : std::string();
      if (folderId.empty()) return 0;
      std::wstring dir = PickFolder();
      if (!dir.empty()) {
        Json a = Json::MakeObject();
        a.Set("folderId", folderId);
        a.Set("path", Narrow(dir));
        Command("relocate_folder", std::move(a));
      }
      RequestRepaint();
      return 0;
    }
    case kMsgShowSettings:
      BringToFront();
      return 0;
    case WM_ERASEBKGND:
      return 1;
    case WM_PAINT:
      Paint();
      return 0;
    case WM_NCACTIVATE:
      // Keep the frameless window from looking "inactive" (DefWindowProc would draw a grey frame).
      return TRUE;
    case WM_SIZE: {
      if (rt_ && FAILED(rt_->Resize(D2D1::SizeU(LOWORD(lp), HIWORD(lp))))) {
        // The bitmaps belong to the target being thrown away. Releasing only the target left the
        // thumbnails tied to a dead device, so every later DrawBitmap returned
        // D2DERR_WRONG_RESOURCE_DOMAIN and the grid stayed blank instead of re-decoding.
        ReleaseThumbs();
        rt_.reset();
        ui_.onTargetLost();
      }
      KickAnimation();
      return 0;
    }
    case WM_GETMINMAXINFO: {
      // Below ~720x520 the rail and the content column cannot both fit; nothing is reachable in a
      // window squeezed smaller than that.
      auto* mmi = reinterpret_cast<MINMAXINFO*>(lp);
      mmi->ptMinTrackSize.x = (LONG)(760 * scale_);
      mmi->ptMinTrackSize.y = (LONG)(520 * scale_);
      return 0;
    }
    case WM_DPICHANGED: {
      dpi_ = HIWORD(wp);
      scale_ = dpi_ / 96.0f;
      RECT* r = reinterpret_cast<RECT*>(lp);
      SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top,
                   SWP_NOZORDER | SWP_NOACTIVATE);
      ReleaseThumbs();
      ui_.resetFormatCache();
      // 只丢渲染目标（尺寸/DPI 都变了），工厂与文字格式按需重建，避免整条
      // D2D/DWrite 栈重建时旧的设备相关资源还挂在老目标上。
      rt_.reset();
      ui_.onTargetLost();
      targetRetries_ = 0;
      InvalidateRect(h, nullptr, FALSE);
      return 0;
    }
    case WM_MOUSEMOVE: {
      input_.x = (float)GET_X_LPARAM(lp) / scale_;
      input_.y = (float)GET_Y_LPARAM(lp) / scale_;
      lastInput_ = GetTickCount64();
      // Ask for the leave notification once per hover, otherwise the highlight of the last hovered
      // control survives after the pointer left the window.
      TRACKMOUSEEVENT tme{};
      tme.cbSize = sizeof(tme);
      tme.dwFlags = TME_LEAVE;
      tme.hwndTrack = h;
      TrackMouseEvent(&tme);
      RequestRepaint();
      return 0;
    }
    case WM_MOUSELEAVE:
      // Park the pointer far outside every rect so nothing stays hovered/armed.
      input_.x = input_.y = -1.0e6f;
      InvalidateRect(h, nullptr, FALSE);
      return 0;
    case WM_LBUTTONDOWN:
      SetFocus(h);  // keyboard (Tab/arrows) only works for the focused window
      SetCapture(h);
      input_.down = true;
      input_.pressed = true;
      input_.x = (float)GET_X_LPARAM(lp) / scale_;
      input_.y = (float)GET_Y_LPARAM(lp) / scale_;
      KickAnimation();
      return 0;
    case WM_LBUTTONUP:
      // Flags first: ReleaseCapture() delivers WM_CAPTURECHANGED synchronously, and a handler that
      // treated it as a lost capture would cancel the click we are about to report.
      input_.down = false;
      input_.released = true;
      input_.x = (float)GET_X_LPARAM(lp) / scale_;
      input_.y = (float)GET_Y_LPARAM(lp) / scale_;
      ReleaseCapture();
      FlushPatches();  // commit the final slider value immediately
      KickAnimation();
      return 0;
    case WM_CAPTURECHANGED:
      // Alt-tab, a UAC prompt or a shell menu stole the capture: without this the UI keeps
      // believing the button is held and every slider follows the stale cursor.
      if (input_.down) {
        input_.down = false;
        input_.pressed = false;
        input_.released = false;
        ui_.cancelInteraction();
        InvalidateRect(h, nullptr, FALSE);
      }
      return 0;
    case WM_MOUSEWHEEL: {
      POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
      ScreenToClient(h, &pt);
      RECT crc{};
      GetClientRect(h, &crc);
      // Only scroll when the pointer is over the content column: over the rail the wheel used to
      // move the page invisibly, which felt like the wrong thing reacting.
      if (pt.x < (LONG)((kRailW + kPad * 0.5f) * scale_) || pt.y < (LONG)((kTopH + 8) * scale_))
        return 0;
      int delta = GET_WHEEL_DELTA_WPARAM(wp);
      // One notch scrolls ~10% of the view (a comfortable page), so long pages move without
      // needing a dozen wheel events; clamp so a single fling cannot jump past the end.
      const float view = (crc.bottom - crc.top) / scale_ - (kTopH + 16);
      const float step = std::max(40.0f, view * 0.1f);
      scroll_ -= (delta > 0 ? step : -step);
      KickAnimation();
      return 0;
    }
    case WM_KEYDOWN:
      // Esc always closes the panel. The window has no caption (it is drawn by the UI), so the only
      // other way out is the ✕ button or Alt+F4 — and a user who cannot find either reported the
      // window as "无法关闭".
      if (wp == VK_ESCAPE) {
        RequestClose();
        return 0;
      }
      input_.key = (int)wp;
      input_.shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
      KickAnimation();
      return 0;
    case WM_TIMER:
      if (wp == kAnimTimer) {
        InvalidateRect(h, nullptr, FALSE);
        return 0;
      }
      if (wp == kPatchTimer) {
        FlushPatches();
        return 0;
      }
      if (wp == kRepaintTimer) {
        KillTimer(h, kRepaintTimer);
        repaintTimer_ = 0;
        InvalidateRect(h, nullptr, FALSE);
        return 0;
      }
      if (wp == kThumbSweepTimer) {
        KillTimer(h, kThumbSweepTimer);
        thumbSweepTimer_ = 0;
        for (auto it = thumbs_.begin(); it != thumbs_.end();) {
          if (!it->second && FileExists(it->first))
            it = thumbs_.erase(it);
          else
            ++it;
        }
        InvalidateRect(h, nullptr, FALSE);
        return 0;
      }
      if (wp == kRecreateTimer) {
        KillTimer(h, kRecreateTimer);
        recreateTimer_ = 0;
        RECT rc{};
        GetClientRect(h, &rc);
        targetRetries_ = 0;
        if (!EnsureTarget(rc) && !recreateTimer_)
          recreateTimer_ = SetTimer(h, kRecreateTimer, 2000, nullptr);  // still lost: keep trying slowly
        InvalidateRect(h, nullptr, FALSE);
        return 0;
      }
      if (wp == kReconnectTimer) {
        if (state_.connected) {
          KillTimer(h, kReconnectTimer);
        } else {
          ConnectToHost();
        }
        return 0;
      }
      break;
    case WM_DROPFILES:
      OnDrop(reinterpret_cast<HDROP>(wp));
      return 0;
    case WM_NCHITTEST: {
      LRESULT hit = DefWindowProcW(h, msg, wp, lp);
      // Only intercept a plain client click; leave the resize borders (DefWindowProc already
      // returns HTLEFT/HTTOP/...) and the system buttons alone so the frame keeps working.
      if (hit == HTCLIENT) {
        POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        ScreenToClient(h, &pt);
        RECT rc{};
        GetClientRect(h, &rc);
        // pt is in physical pixels; the band is described in logical units.
        const float lx = (float)pt.x / scale_, ly = (float)pt.y / scale_;
        const float widthLogical = (float)rc.right / scale_;
        const float buttonLeft = widthLogical - 110.0f;
        // Drag from anywhere in the top band (stop short of the window buttons).
        if (ly < kTopH && lx < buttonLeft) return HTCAPTION;
      }
      return hit;
    }
    case WM_CLOSE:
      RequestClose();
      return 0;
    case WM_DESTROY:
      PostQuitMessage(0);
      return 0;
    default:
      break;
  }
  return DefWindowProcW(h, msg, wp, lp);
}

}  // namespace tw
