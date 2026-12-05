#include "host_app.h"

#include <shlobj.h>
#include <shobjidl.h>
#include <shellapi.h>
#include <wtsapi32.h>

#include <algorithm>
#include <initializer_list>

#include "common/ipc.h"
#include "common/log.h"
#include "common/paths.h"
#include "common/util.h"
#include "common/window_msg.h"
#include "common/win_version.h"
#include "common/version.h"

namespace tw {
namespace {

constexpr wchar_t kHostClass[] = L"TWallPaperHostWnd";
constexpr UINT WM_APP_RUN = WM_APP + 1;
constexpr UINT_PTR kRotationTimerId = 1;
constexpr UINT_PTR kPerfTimerId = 2;
constexpr UINT_PTR kHealthTimerId = 3;  // 3 秒一次：确认壁纸窗口还挂在真正的桌面宿主下面
constexpr UINT_PTR kSaveTimerId = 4;    // 配置写盘合并：拖动滑块时不每帧 fsync
constexpr UINT_PTR kSnapshotTimerId = 5;  // 快照合并：扫描/导入时一次事件一条消息，不是每条一条
constexpr UINT_PTR kThumbTimerId = 6;     // 缩略图事件合并：一次扫描会生成上千个，合并成每 200ms 一条
// The tray icon is the only way to stop the wallpaper or to quit: NIM_ADD fails when the shell is
// still starting up (or when explorer is restarting), and a failed add used to be permanent.
constexpr UINT_PTR kTrayRetryTimerId = 7;
// NIN_POPUP as sent under NOTIFYICON_VERSION_4. Spelled out because it is missing from some SDK
// headers — and it is WM_USER + 6, not WM_APP + 6.
constexpr UINT kNinPopup = WM_USER + 6;
constexpr int kTrayRetryMax = 15;  // 15 x 2 s: a shell that has not answered in 30 s is not coming
constexpr ULONGLONG kMountRetryCooldownMs = 20000;  // 挂载失败后的退避，见 EnsureMountedIfNeeded
// A message that occupies the UI thread this long is what makes the desktop, the tray menu and the
// settings panel look frozen; log it with the message id so it can be found in a log after a report.
constexpr ULONGLONG kSlowMsgMs = 400;
constexpr wchar_t kRunKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kRunValue[] = L"TWallPaper";

struct EventPack {
  std::function<void()> fn;
};

// True when any patched path starts with one of `keys`. Lets the host tell a scalar edit (volume,
// fps cap...) from a structural one (adding a folder, toggling an item): only the latter needs the
// library rebuilt and a full snapshot re-sent, which for a 5000-item library is megabytes.
bool PatchTouches(const Json& patches, std::initializer_list<const char*> keys) {
  const auto* arr = patches.arrayPtr();
  if (!arr) return false;
  for (const auto& p : *arr) {
    const auto* path = p["path"].arrayPtr();
    if (!path || path->empty()) continue;
    const std::string head = (*path)[0].AsString();
    for (const char* k : keys)
      if (head == k) return true;
  }
  return false;
}

void PostPack(HWND hwnd, std::function<void()> fn) {
  auto* p = new EventPack{std::move(fn)};
  if (!PostMessageW(hwnd, WM_APP_RUN, 0, reinterpret_cast<LPARAM>(p))) delete p;
}

// Times one dispatched message. Windows keeps the desktop's taskbar, the tray menu and every
// cross-thread SendMessage waiting while this thread is busy, so a slow handler here is exactly what
// the user sees as "卡死" — record which message it was while it is still fresh.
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

bool WatchConfigEqual(const Config& a, const Config& b) {
  if (a.watchEnabled != b.watchEnabled || a.watchDebounceMs != b.watchDebounceMs) return false;
  if (a.folders.size() != b.folders.size()) return false;
  for (size_t i = 0; i < a.folders.size(); ++i) {
    const auto& x = a.folders[i];
    const auto& y = b.folders[i];
    if (x.id != y.id || x.path != y.path || x.enabled != y.enabled || x.watchEnabled != y.watchEnabled)
      return false;
  }
  return true;
}

std::wstring SettingsExePath() {
  std::wstring dir = DirOf(ExePath());
  return JoinPath(dir, L"TWallPaper.Settings.exe");
}

}  // namespace

HostApp::~HostApp() { Shutdown(); }

LRESULT CALLBACK HostApp::WndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
  auto* self = reinterpret_cast<HostApp*>(GetWindowLongPtrW(h, GWLP_USERDATA));
  if (msg == WM_NCCREATE) {
    auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
    self = static_cast<HostApp*>(cs->lpCreateParams);
    SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    self->hwnd_ = h;
  }
  return self ? self->Handle(h, msg, wp, lp) : DefWindowProcW(h, msg, wp, lp);
}

int HostApp::Run(HINSTANCE inst) {
  inst_ = inst;
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

  WNDCLASSEXW wc{};
  wc.cbSize = sizeof(wc);
  wc.lpfnWndProc = &HostApp::WndProc;
  wc.hInstance = inst;
  wc.lpszClassName = kHostClass;
  if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return 1;

  // Hidden top-level window: message-only windows do not receive broadcasts (TaskbarCreated).
  HWND hwnd = CreateWindowExW(WS_EX_TOOLWINDOW, kHostClass, L"TWallPaper", WS_POPUP, 0, 0, 0, 0,
                              nullptr, nullptr, inst, this);
  if (!hwnd) return 2;

  if (!Init()) {
    DestroyWindow(hwnd);
    return 3;
  }

  MSG msg;
  while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }
  Shutdown();
  LOGI("run: shutdown complete, leaving wWinMain (remaining member destructors run next)");
  return 0;
}

bool HostApp::Init() {
  taskbarCreatedMsg_ = RegisterWindowMessageW(L"TaskbarCreated");
  std::string err;
  cfg_.Load(&err);
  if (!err.empty()) LOGW("config load: %s", err.c_str());
  // 上一轮进程若是被强杀/崩溃，静态降级时替换的壁纸还留在系统里，先还回去。
  RecoverWallpaperFromCrash();

  if (!d3d_.Create(&err)) {
    LOGE("d3d init failed: %s", err.c_str());
    MessageBoxW(nullptr, L"无法初始化 Direct3D 11 设备，程序无法渲染壁纸。", L"TWallPaper",
                MB_OK | MB_ICONERROR);
    return false;
  }
  caps_ = ProbeMediaCaps(&d3d_);
  monitors_.Refresh();

  // Library first: the engine keeps the raw pointer for its whole lifetime.
  importer_ = std::make_unique<Importer>();
  library_ = std::make_unique<Library>(cfg_, [this](const std::string& kind) {
    if (!hwnd_) return;
    PostPack(hwnd_, [this, kind] {
      if (kind == "thumb") {
        // A cached thumbnail was written. Rebuilding the playlist and streaming a full snapshot for
        // this used to run on the UI thread up to 40 times per scan. The panel only needs to forget
        // its "no thumbnail" markers and repaint — and a scan writes one thumbnail per file, so the
        // events are coalesced instead of making the panel repaint thousands of times.
        BroadcastThumb();
        return;
      }
      RebuildPlaylist();
      // Also advance when the item on screen just left the library (folder removed, file deleted,
      // switch turned off) — otherwise the wallpaper keeps showing a file nobody can reach.
      EnsureCurrentPlayable();
      BroadcastSnapshot();
      BroadcastEvent("library", Json(kind));
      UpdateTrayState();
    });
  });

  engine_ = std::make_unique<Engine>(Engine::Deps{&cfg_, &d3d_, &mounter_, &monitors_,
                                                  library_.get(),
                                                  [this] {
                                                    if (hwnd_)
                                                      PostPack(hwnd_, [this] { ShowNext(false); });
                                                  },
                                                  [this](const std::string& why) {
                                                    if (!hwnd_) return;
                                                    PostPack(hwnd_, [this, why] {
                                                      LOGW("no playable media, unmounting: %s",
                                                           why.c_str());
                                                      mounter_.Unmount();
                                                      RestoreUserWallpaper();
                                                      BroadcastEvent("error", Json(why));
                                                      UpdateTrayState();
                                                    });
                                                  }});

  engine_->Start();
  appliedEnabled_ = cfg_.GetSnapshot().wallpaperEnabled;
  engine_->SetEnabled(appliedEnabled_);

  library_->Start();

  StartWatching();

  if (cfg_.GetSnapshot().trayIconEnabled) EnsureTrayIcon(hwnd_);

  power_ = std::make_unique<PowerMonitor>();
  power_->Start(hwnd_, [this] { UpdatePowerState(); });

  ipc_ = std::make_unique<IpcServer>();
  ipc_->Start(
      [this](int sid, const Json& msg) {
        std::string text = msg.Dump(0);
        PostPack(hwnd_, [this, sid, text] {
          Json j;
          if (IpcParse(text, j)) HandleIpc(sid, j);
        });
      },
      [this](int sid, bool connected) {
        PostPack(hwnd_, [this, sid, connected] {
          if (connected) {
            if (ipc_) ipc_->Send(sid, IpcMake("welcome", BuildWelcome()));
            if (ipc_) ipc_->Send(sid, IpcMake("snapshot", BuildSnapshot()));
            if (!perfTimer_) perfTimer_ = SetTimer(hwnd_, kPerfTimerId, 1000, nullptr);
          } else {
            LOGI("settings session %d gone", sid);
          }
        });
      });

  RebuildPlaylist();
  UpdateRotationTimer();
  UpdateTrayState();
  SetTimer(hwnd_, kHealthTimerId, 3000, nullptr);
  StartUiWatchdog();

  const Config snap = cfg_.GetSnapshot();
  if (!snap.state.lastItemId.empty()) ShowItemById(snap.state.lastItemId, false);
  if (currentId_.empty() && !playlist_.items().empty()) ShowNext(false);
  return true;
}

void HostApp::Shutdown() {
  if (shuttingDown_) return;
  shuttingDown_ = true;
  // One line per step, through a helper that also logs the step that never finished. Every one of
  // these calls joins a thread or talks to the shell, and any of them can block forever in a wedged
  // environment — in which case the log used to end at whatever the last unrelated message printed,
  // with no way to tell which step hung. (Verified by running the shipped binary in a session with no
  // Explorer: the window closes, the thread count drops 12 -> 9, and nothing else is ever written.)
  int step = 0;
  auto mark = [&step](const char* what) { LOGI("shutdown %d: %s", ++step, what); };
  mark("begin");
  StopUiWatchdog();
  StopWatching();
  mark("watchers stopped");
  // A running import copies into the user's folder and reports progress through this object. Closing
  // the app during a large copy to a slow share used to block the destructor's join() for minutes —
  // the process looked hung and would not exit. Cancel first, wait briefly, then leak the worker if
  // it is wedged inside the filesystem instead of freeing memory it is still using.
  if (importer_) {
    if (importer_->Stop(1500)) {
      importer_.reset();
    } else {
      LOGW("import still running at exit; abandoning it");
      importer_.release();
    }
  }
  mark("importer stopped");
  if (saveTimer_) {
    // A drag was still being coalesced: write it out before the process goes away.
    std::string err;
    if (!cfg_.Save(&err)) LOGW("final config save failed: %s", err.c_str());
    saveTimer_ = 0;
  }
  if (hwnd_) {
    if (rotationTimer_) KillTimer(hwnd_, kRotationTimerId);
    if (perfTimer_) KillTimer(hwnd_, (UINT_PTR)kPerfTimerId);
    KillTimer(hwnd_, kHealthTimerId);
    KillTimer(hwnd_, kSaveTimerId);
    if (trayRetryTimer_) KillTimer(hwnd_, kTrayRetryTimerId);
  }
  trayRetryTimer_ = 0;
  rotationTimer_ = 0;
  perfTimer_ = 0;
  mark("timers killed");
  if (power_) power_->Stop();
  mark("power monitor stopped");
  if (ipc_) ipc_->Stop();
  // Deliberately not reset(): Stop() can leave one worker detached when it will not come back inside
  // the bound, and that thread keeps touching this object. The process is on its way out and the OS
  // reclaims the memory, so leaking the server is strictly safer than freeing it under a thread.
  ipc_.release();
  mark("ipc server stopped");
  const bool engineStopped = engine_ ? engine_->Stop() : true;
  mark(engineStopped ? "engine stopped" : "engine abandoned (render thread wedged)");
  // A library worker still inside a codec owns this object's members; leak it rather than free them.
  if (library_ && !library_->Stop()) library_.release();
  mark("library stopped");
  tray_.Remove();
  mark("tray icon removed");
  // Always give the user's wallpaper back, even if the render thread is wedged.
  RestoreUserWallpaper();
  mark("user wallpaper restored");
  if (engineStopped) {
    mounter_.Unmount();
    d3d_.Destroy();
    ShutdownMf();
    mark("desktop unmounted, D3D and Media Foundation released");
  } else {
    // The render thread is still inside a decoder/present call. Releasing D3D or the media under it
    // would crash on exit; the process is going away, so leave those objects to the OS.
    LOGW("skipping D3D/Media Foundation teardown: the render thread did not stop");
  }
  mark("done");
  // Explicit teardown, one log line per object, in the same (reverse declaration) order the compiler
  // would use anyway. Member destruction is invisible in the log, so a fault inside one of these
  // destructors - this build was aborting with 0xC0000005 right after "shutdown 12: done", with no
  // clue which object was being freed - could not be attributed to anything. Resetting the members
  // here makes the ordering explicit and traceable; the destructor that runs later then sees empty
  // pointers and does nothing.
  auto drop = [&step](const char* what, auto& holder) {
    holder.reset();
    LOGI("teardown %d: %s released", ++step, what);
  };
  watchers_.clear();
  LOGI("teardown %d: folder watchers released", ++step);
  drop("importer", importer_);
  drop("power monitor", power_);
  drop("engine", engine_);
  drop("library", library_);
  tray_.Remove();
  LOGI("teardown %d: tray gone", ++step);
  d3d_.Destroy();
  LOGI("teardown %d: d3d released", ++step);
  LOGI("teardown %d: config store released", ++step);
  LOGI("teardown %d: all objects released", ++step);
}

// A timer cannot report a stuck UI thread — it runs on that thread. This one watches from outside:
// if no message has been dispatched for several seconds the thread is inside a handler (a mount, a
// decoder, a config write), which is the state the user describes as the app freezing. The log then
// names the message that never returned instead of leaving us guessing.
void HostApp::StartUiWatchdog() {
  if (uiWatchdog_.joinable()) return;
  uiWatchdogStop_ = false;
  uiTick_.store(GetTickCount64(), std::memory_order_relaxed);
  uiWatchdog_ = std::thread([this] {
    constexpr ULONGLONG kStallMs = 6000;  // the health timer dispatches every 3 s, so this cannot idle
    ULONGLONG last = uiTick_.load(std::memory_order_relaxed);
    ULONGLONG since = last;
    ULONGLONG nextReport = 0;
    while (!uiWatchdogStop_.load()) {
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
        nextReport = now + kStallMs;  // one line per stall window, not once per second
      }
    }
  });
}

void HostApp::StopUiWatchdog() {
  uiWatchdogStop_ = true;
  if (uiWatchdog_.joinable()) uiWatchdog_.join();
}

bool HostApp::MountDesktop() {
  if (!cfg_.GetSnapshot().wallpaperEnabled) return false;
  if (currentId_.empty()) return false;  // nothing to render yet: leave the system wallpaper alone
  const ULONGLONG mountStart = GetTickCount64();
  std::string err;
  if (mounter_.Mount(d3d_, monitors_.all(), &err)) {
    const ULONGLONG mountMs = GetTickCount64() - mountStart;
    if (mountMs > 1000) LOGW("slow mount (%llu ms)", (unsigned long long)mountMs);
    UpdateTrayState();
    return true;
  }
  const ULONGLONG failMs = GetTickCount64() - mountStart;
  LOGE("desktop mount failed after %llu ms: %s", (unsigned long long)failMs, err.c_str());
  if (err == kRendererBusy) {
    // The renderer is stuck in Present (driver reset/TDR): retry after the cooldown rather than
    // replacing the user's wallpaper with a still frame because of one slow frame.
    mountFailedAt_ = GetTickCount64();
    return false;
  }
  // We are about to overwrite the user's wallpaper: remember it so quitting puts it back.
  SaveUserWallpaperOnce();
  // Degrade: static wallpaper using the cached thumbnail of the current item (never a media copy).
  bool ok = false;
  if (!currentId_.empty()) {
    MediaItem it;
    if (library_ && library_->Find(currentId_, &it)) {
      std::wstring thumb = library_->ThumbPathFor(it);
      std::string serr;
      if (!it.isScene && !it.isVideo && FileExists(it.path)) {
        ok = mounter_.ApplyStaticFallback(it.path, &serr);
      } else if (FileExists(thumb)) {
        ok = mounter_.ApplyStaticFallback(thumb, &serr);
      }
    }
  }
  if (!ok) {
    // Deliberately no "solid black" fallback: repainting the user's desktop black is
    // indistinguishable from a broken machine. Keep their wallpaper and report it instead.
    LOGW("all mount levels failed; leaving the current desktop wallpaper untouched");
    tray_.SetTip(L"TWallPaper - 当前系统无法注入动态壁纸（桌面壁纸未改动）");
    BroadcastEvent("error", Json("当前系统不支持动态壁纸注入，桌面壁纸保持不变"));
    return false;
  }
  if (engine_) engine_->RequestRedraw();
  tray_.SetTip(L"TWallPaper - 已降级为静态壁纸（不支持动态注入）");
  return false;
}

// Mount only when there is media to show; called right before the first frame is pushed.
void HostApp::EnsureMountedIfNeeded() {
  if (!engine_ || currentId_.empty()) return;
  if (mounter_.mounted()) return;
  const ULONGLONG now = GetTickCount64();
  if (mountFailedAt_ != 0 && now - mountFailedAt_ < kMountRetryCooldownMs) {
    // The last mount failed; retrying it for every item the engine fails to open would turn a
    // folder of unplayable videos into a wall of Progman nudges (up to 1 s each) on the UI thread.
    return;
  }
  if (MountDesktop()) {
    mountFailedAt_ = 0;
    engine_->RequestRedraw();
  } else {
    mountFailedAt_ = now;
  }
}

void HostApp::SaveUserWallpaperOnce() {
  if (haveSavedWallpaper_) return;
  ComPtr<IDesktopWallpaper> dw;
  if (FAILED(CoCreateInstance(CLSID_DesktopWallpaper, nullptr, CLSCTX_ALL, IID_PPV_ARGS(dw.put()))))
    return;
  LPWSTR current = nullptr;
  if (SUCCEEDED(dw->GetWallpaper(nullptr, &current)) && current) {
    savedWallpaper_ = current;
    CoTaskMemFree(current);
    haveSavedWallpaper_ = true;
    // 先落盘，再改系统壁纸：这样即使随后被强杀，下次启动也能还回去。
    const std::string utf8 = WideToUtf8(savedWallpaper_);
    cfg_.Mutate(
        [](Config& c, void* p) { c.state.savedWallpaper = *static_cast<std::string*>(p); },
        (void*)&utf8);
    std::string serr;
    if (!cfg_.Save(&serr)) LOGW("persist saved wallpaper failed: %s", serr.c_str());
    LOGI("saved the desktop wallpaper for restore on exit");
  }
}

// 只在“上次异常退出”这一情形下调用：config 里还留着原壁纸路径。
void HostApp::RecoverWallpaperFromCrash() {
  const Config snap = cfg_.GetSnapshot();
  if (snap.state.savedWallpaper.empty()) return;
  ComPtr<IDesktopWallpaper> dw;
  if (SUCCEEDED(CoCreateInstance(CLSID_DesktopWallpaper, nullptr, CLSCTX_ALL,
                                 IID_PPV_ARGS(dw.put())))) {
    const std::wstring path = Utf8ToWide(snap.state.savedWallpaper);
    if (SUCCEEDED(dw->SetWallpaper(nullptr, path.c_str())))
      LOGI("restored the wallpaper left over by an unclean shutdown");
  }
  cfg_.Mutate([](Config& c, void*) { c.state.savedWallpaper.clear(); }, nullptr);
  std::string serr;
  cfg_.Save(&serr);
}

void HostApp::RestoreUserWallpaper() {
  if (!haveSavedWallpaper_) return;
  ComPtr<IDesktopWallpaper> dw;
  if (SUCCEEDED(CoCreateInstance(CLSID_DesktopWallpaper, nullptr, CLSCTX_ALL,
                                 IID_PPV_ARGS(dw.put())))) {
    if (savedWallpaper_.empty())
      dw->SetWallpaper(nullptr, L"");
    else
      dw->SetWallpaper(nullptr, savedWallpaper_.c_str());
    LOGI("restored the user's wallpaper");
  }
  haveSavedWallpaper_ = false;
  cfg_.Mutate([](Config& c, void*) { c.state.savedWallpaper.clear(); }, nullptr);
  std::string serr;
  cfg_.Save(&serr);
}

void HostApp::RemountDesktop() {
  if (!cfg_.GetSnapshot().wallpaperEnabled) return;
  // The desktop host is gone (explorer restart, resolution change): force a fresh attempt, so the
  // cooldown that guards against mount storms is cleared here.
  mountFailedAt_ = 0;
  mounter_.Unmount();
  MountDesktop();
  if (engine_) engine_->RequestRedraw();
}

void HostApp::StartWatching() {
  StopWatching();
  const Config snap = cfg_.GetSnapshot();
  if (!snap.watchEnabled) return;
  for (const auto& f : snap.folders) {
    if (!f.enabled || !f.watchEnabled) continue;
    auto w = std::make_unique<FolderWatcher>();
    std::wstring dir = Utf8ToWide(f.path);
    std::string fid = f.id;
    if (!w->Start(fid, dir, snap.watchDebounceMs,
                  [this](const std::string& folderId, std::vector<std::wstring> paths,
                         bool unreachable) {
                    if (!hwnd_) return;
                    PostPack(hwnd_, [this, folderId, paths, unreachable] {
                      if (!library_) return;
                      if (unreachable) {
                        library_->MarkFolderState(folderId, FolderState::Unreachable);
                        BroadcastEvent("folder_state", Json(folderId));
                        return;
                      }
                      library_->OnFileChanged(folderId, paths);
                      RebuildPlaylist();
                      BroadcastSnapshot();
                    });
                  })) {
      LOGW("watch start failed for %s", f.path.c_str());
    } else {
      watchers_.push_back(std::move(w));
    }
  }
  LOGI("watching %zu folders", watchers_.size());
}

void HostApp::StopWatching() {
  for (auto& w : watchers_) {
    if (w && !w->Stop()) {
      // Its thread is still inside ReadDirectoryChangesW: deleting the object now would free memory
      // the thread is executing in. Leak it (the process is the lifetime limit) and move on.
      w.release();
    }
  }
  watchers_.clear();
}

void HostApp::ReloadWatchers() { StartWatching(); }

void HostApp::RebuildPlaylist() {
  if (!library_) return;
  playlist_.Rebuild(cfg_.GetSnapshot(), library_->Snapshot());
}

void HostApp::EnsureCurrentPlayable() {
  if (!appliedEnabled_ || playlist_.items().empty()) return;
  bool playing = false;
  for (const auto& it : playlist_.items()) {
    if (it.id == currentId_) {
      playing = true;
      break;
    }
  }
  if (!playing) ShowNext(false);
}

void HostApp::ShowNext(bool userInitiated) {
  RebuildPlaylist();
  const auto& items = playlist_.items();
  if (items.empty()) {
    LOGW("no playable items");
    // Forget what was playing: with currentId_ still set, the 3 s health timer treated the empty
    // desktop as "the item is not mounted" and mounted it again, so the user's wallpaper came back
    // only to be replaced by the stale last frame a few seconds later.
    currentId_.clear();
    BroadcastEvent("empty_library", Json());
    // Nothing left to show: give the desktop back instead of freezing the last frame forever.
    if (mounter_.mounted() || mounter_.level() == MountLevel::Static) {
      mounter_.Unmount();
      RestoreUserWallpaper();
    }
    return;
  }
  int idx = playlist_.Next(currentId_);
  if (idx < 0 || idx >= (int)items.size()) return;
  ShowItemById(items[idx].id, cfg_.GetSnapshot().rotation.transition == "fade");
  if (userInitiated && rotationTimer_) {
    // Manual "next" restarts the interval so the user does not get an immediate auto-advance.
    UpdateRotationTimer();
  }
}

void HostApp::ShowItemById(const std::string& id, bool fade) {
  if (!library_) return;
  MediaItem it;
  if (!library_->Find(id, &it) || it.missing) {
    LOGW("item unavailable: %s", id.c_str());
    // Same reasoning as the empty playlist: a dangling id makes the health timer keep a desktop
    // mounted for a file that cannot be shown. Let the next ShowNext() pick a real one.
    if (currentId_ == id) currentId_.clear();
    return;
  }
  currentId_ = id;
  EnsureMountedIfNeeded();
  if (engine_) engine_->ShowItem(it, fade);
  std::string itemId = id;
  cfg_.Mutate(
      [](Config& c, void* user) { c.state.lastItemId = *static_cast<std::string*>(user); }, &itemId);
  // Scheduled rather than immediate: advancing through a folder of videos (rotation, or the
  // fail loop over unreadable files) must not fsync once per item on the UI thread.
  ScheduleSave();
  BroadcastEvent("now_playing",
                 [&] {
                   Json j = Json::MakeObject();
                   j.Set("itemId", id);
                   j.Set("name", Narrow(it.name));
                   j.Set("isVideo", it.isVideo);
                   j.Set("isScene", it.isScene);
                   return j;
                 }());
  UpdateTrayState();
}

void HostApp::ApplyEnabled(bool on) {
  if (!engine_) return;
  const bool wasOn = appliedEnabled_;
  appliedEnabled_ = on;
  engine_->SetEnabled(on);
  if (on) {
    // Nothing selected yet (first run with the wallpaper switched off): pick an item, otherwise
    // turning the switch on would do visibly nothing.
    if (currentId_.empty() && !playlist_.items().empty()) ShowNext(false);
    if (!currentId_.empty() && !mounter_.mounted()) MountDesktop();
    // Only reload the media on a real off->on transition. Reloading on every config patch made
    // dragging a slider restart the video a dozen times per second.
    if (!wasOn && !currentId_.empty()) {
      MediaItem it;
      if (library_ && library_->Find(currentId_, &it)) engine_->ShowItem(it, true);
    }
  } else {
    // Turning the wallpaper off must also undo a static degradation: that path replaced the user's
    // system wallpaper with our thumbnail, and leaving it there looks like the app broke the desktop.
    const bool wasStatic = mounter_.level() == MountLevel::Static;
    if (mounter_.mounted() || wasStatic) mounter_.Unmount();
    if (wasStatic) RestoreUserWallpaper();
    // Drop the decoder and the last frame as well. Mounting only decides where we draw: with the
    // engine still holding a player, the render thread kept decoding and presenting a video nobody
    // could see, so "关闭壁纸" left the process burning CPU with no visible effect.
    if (engine_) engine_->CloseMedia();
    currentId_.clear();  // the desktop is the user's again; the next enable picks a fresh item
  }
  BroadcastEvent("wallpaper_state", Json(on));
  BroadcastSnapshot();
}

void HostApp::UpdateRotationTimer() {
  if (rotationTimer_ && hwnd_) {
    KillTimer(hwnd_, kRotationTimerId);
    rotationTimer_ = 0;
  }
  const Config snap = cfg_.GetSnapshot();
  if (!snap.rotation.enabled || rotationPaused_ || !snap.wallpaperEnabled || !hwnd_) return;
  UINT ms = (UINT)std::clamp<int64_t>((int64_t)snap.rotation.intervalSec * 1000, 5000, 86400000);
  rotationTimer_ = SetTimer(hwnd_, kRotationTimerId, ms, nullptr);
}

// Honours the per-item power switches from the config instead of always pausing.
void HostApp::UpdatePowerState() {
  if (!engine_ || !power_) return;
  const Config snap = cfg_.GetSnapshot();
  bool pause = false;
  const char* reason = "power";
  if (snap.power.stopOnLock && (power_->displayOff() || power_->sessionLocked())) {
    pause = true;
    reason = power_->displayOff() ? "display-off" : "session-lock";
  }
  if (snap.power.pauseOnFullscreen && power_->fullscreenExclusive()) {
    pause = true;
    reason = "fullscreen";
  }
  engine_->SetPaused(pause, reason);
  engine_->SetLowPower(power_->onBattery());
}

void HostApp::EnsureTrayIcon(HWND owner) {
  // A WM_TIMER can still be dispatched after WM_ENDSESSION has run Shutdown() (the loop keeps
  // running until WM_QUIT). Re-adding the icon then puts one into a shell that is going away and
  // re-arms the timer after teardown already killed it.
  if (shuttingDown_) return;
  if (tray_.Add(owner, nullptr, L"TWallPaper")) {
    trayRetries_ = 0;
    if (trayRetryTimer_) {
      KillTimer(hwnd_, kTrayRetryTimerId);
      trayRetryTimer_ = 0;
    }
    UpdateTrayState();
    return;
  }
  LOGE("tray icon could not be added (shell not ready?)");
  if (!trayRetryTimer_) {
    // A fresh sequence starts from zero. The count left over from an earlier shell that never
    // answered otherwise makes the first tick give up on the spot (RetryTrayIcon compares it with
    // kTrayRetryMax), so the retry after an explorer restart could never run even once.
    trayRetries_ = 0;
    trayRetryTimer_ = SetTimer(owner, kTrayRetryTimerId, 2000, nullptr);
  }
}

void HostApp::RetryTrayIcon() {
  if (!cfg_.GetSnapshot().trayIconEnabled) {
    if (trayRetryTimer_) KillTimer(hwnd_, kTrayRetryTimerId);
    trayRetryTimer_ = 0;
    return;
  }
  if (++trayRetries_ > kTrayRetryMax) {
    LOGW("tray icon still unavailable after %d retries; giving up", trayRetries_ - 1);
    if (trayRetryTimer_) KillTimer(hwnd_, kTrayRetryTimerId);
    trayRetryTimer_ = 0;
    return;
  }
  EnsureTrayIcon(hwnd_);
}

void HostApp::UpdateTrayState() {
  const Config snap = cfg_.GetSnapshot();
  std::wstring tip = L"TWallPaper";
  if (!snap.wallpaperEnabled)
    tip += L" - 壁纸已关闭";
  else if (rotationPaused_)
    tip += L" - 轮播已暂停";
  tray_.SetTip(tip);
}

void HostApp::OpenSettings() {
  // Reuse a window that is already open: spawning a second process for every tray click is what
  // produced several identical settings windows in the taskbar (and several panels stitched to the
  // same Host). The new process itself is single-instance too, but not creating it at all is
  // cheaper and cannot race with the window still being created.
  if (HWND existing = FindWindowW(kSettingsClass, nullptr)) {
    DWORD pid = 0;
    GetWindowThreadProcessId(existing, &pid);
    if (pid) AllowSetForegroundWindow(pid);
    if (PostMessageW(existing, kMsgShowSettings, 0, 0)) return;
  }
  std::wstring exe = SettingsExePath();
  if (!FileExists(exe)) {
    MessageBoxW(nullptr, L"未找到 TWallPaper.Settings.exe（应与 Host 在同一目录）。",
                L"TWallPaper", MB_OK | MB_ICONWARNING);
    return;
  }
  std::wstring cmd = L"\"" + exe + L"\" --attach " + std::to_wstring(GetCurrentProcessId());
  STARTUPINFOW si{};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi{};
  if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
  } else {
    LOGE("CreateProcess(settings) failed %lu", GetLastError());
  }
}

void HostApp::SetAutostartReg(bool on) {
  HKEY key = nullptr;
  if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_SET_VALUE, &key) != ERROR_SUCCESS) return;
  if (on) {
    std::wstring cmd = L"\"" + ExePath() + L"\" --autostart";
    RegSetValueExW(key, kRunValue, 0, REG_SZ, reinterpret_cast<const BYTE*>(cmd.c_str()),
                   (DWORD)((cmd.size() + 1) * sizeof(wchar_t)));
  } else {
    RegDeleteValueW(key, kRunValue);
  }
  RegCloseKey(key);
}

Json HostApp::BuildWelcome() {
  Json p = Json::MakeObject();
  p.Set("hostVersion", TW_VERSION);
  p.Set("topology", TopologyName(mounter_.topology()));
  p.Set("mountLevel", MountLevelName(mounter_.level()));
  Json caps = Json::MakeObject();
  caps.Set("mf", caps_.mfAvailable);
  caps.Set("hwDecode", caps_.hardwareDecode);
  caps.Set("hevc", caps_.hevcAvailable);
  caps.Set("videoProcessor", caps_.videoProcessor);
  caps.Set("d3dFL", caps_.d3dFeatureLevel);
  caps.Set("note", caps_.note);
  p.Set("caps", caps);
  Json os = Json::MakeObject();
  OsInfo info = GetOsInfo();
  os.Set("build", (int)info.build);
  os.Set("major", (int)info.major);
  p.Set("os", os);
  return p;
}

Json HostApp::BuildSnapshot() {
  Json p = Json::MakeObject();
  p.Set("config", cfg_.GetSnapshot().ToJson());

  Json folders = Json::MakeArray();
  if (library_) {
    for (const auto& fs : library_->FolderStatuses()) {
      Json f = Json::MakeObject();
      f.Set("id", fs.id);
      f.Set("state", FolderStateName(fs.state));
      f.Set("items", (int)fs.items);
      folders.Push(std::move(f));
    }
  }
  p.Set("folders", folders);

  Json items = Json::MakeArray();
  if (library_) {
    size_t n = 0;
    for (const auto& it : library_->Snapshot()) {
      if (n++ > 5000) break;
      Json o = Json::MakeObject();
      o.Set("id", it.id);
      o.Set("folderId", it.folderId);
      o.Set("name", Narrow(it.name));
      // "path" is deliberately not sent: the panel never reads it, and one absolute path per item is
      // most of a multi-megabyte snapshot for a large library.
      o.Set("isVideo", it.isVideo);
      o.Set("isScene", it.isScene);
      o.Set("enabled", it.enabled);
      o.Set("missing", it.missing);
      // Never stat the thumbnail here. This loop runs on the UI thread for every snapshot (connect,
      // structural edit, library notification) and a HasThumb() per item used to mean one
      // GetFileAttributesW per item — thousands of disk round-trips that froze the tray, the timers
      // and every pending IPC reply on a large library. The settings process reads the file directly
      // and keeps its placeholder when the thumbnail has not been generated yet.
      o.Set("thumb", Narrow(library_->ThumbPathFor(it)));
      items.Push(std::move(o));
    }
  }
  p.Set("items", items);

  if (engine_) p.Set("perf", BuildPerf());
  p.Set("rotationPaused", rotationPaused_);
  p.Set("nowPlaying", currentId_);
  return p;
}

Json HostApp::BuildPerf() {
  Json perf = Json::MakeObject();
  if (!engine_) return perf;
  engine_->PollProcessStats();
  Engine::Status st = engine_->GetStatus();
  perf.Set("cpuPct", st.cpuPct);
  perf.Set("wsMb", (int)st.workingSetMb);
  perf.Set("handles", st.handles);
  perf.Set("fps", st.fps);
  perf.Set("decodeMode", st.decodeMode);
  perf.Set("hwDecode", st.hwDecode);
  perf.Set("topology", st.topology);
  perf.Set("mountLevel", st.mountLevel);
  perf.Set("paused", st.paused);
  perf.Set("nowPlaying", st.itemName);
  perf.Set("error", st.error);
  perf.Set("watchHandles", (int)watchers_.size());
  return perf;
}

void HostApp::BroadcastSnapshot() {
  if (!ipc_ || ipc_->sessionCount() == 0) return;
  // Coalesce. A rescan, an import or a watcher burst raises one library notification per batch —
  // sometimes per file — and each one used to build and serialise the whole media list (megabytes on
  // a large library) on the UI thread, then make the panel parse all of it. That stream is what left
  // the tray menu, the desktop and the panel unresponsive during a scan; 120 ms behind the last event
  // is invisible to the user and collapses the burst into one frame.
  snapshotDirty_ = true;
  if (!snapshotTimer_ && hwnd_) snapshotTimer_ = SetTimer(hwnd_, kSnapshotTimerId, 120, nullptr);
}

void HostApp::FlushSnapshot() {
  if (snapshotTimer_ && hwnd_) {
    KillTimer(hwnd_, kSnapshotTimerId);
    snapshotTimer_ = 0;
  }
  if (!snapshotDirty_) return;
  snapshotDirty_ = false;
  if (!ipc_ || ipc_->sessionCount() == 0) return;
  if (ipc_) ipc_->Broadcast(IpcMake("snapshot", BuildSnapshot()));
}

// One thumbnail is written per file while a folder is scanned for the first time. Sending an event per
// file made the panel invalidate and repaint its whole page thousands of times in a row — the window
// was busy painting from the first scan until long after it finished, which is what "卡死" looked like.
void HostApp::BroadcastThumb() {
  if (!ipc_ || ipc_->sessionCount() == 0) return;
  if (thumbTimer_ || !hwnd_) return;  // already one pending: it will cover this event too
  thumbTimer_ = SetTimer(hwnd_, kThumbTimerId, 200, nullptr);
}

void HostApp::BroadcastEvent(const char* kind, const Json& data) {
  if (!ipc_ || ipc_->sessionCount() == 0) return;
  Json p = Json::MakeObject();
  p.Set("kind", kind);
  p.Set("data", data);
  if (ipc_) ipc_->Broadcast(IpcMake("event", p));
}

void HostApp::SaveConfig() {
  if (saveTimer_) {
    KillTimer(hwnd_, kSaveTimerId);
    saveTimer_ = 0;
  }
  std::string err;
  if (!cfg_.Save(&err)) LOGE("config save failed: %s", err.c_str());
}

void HostApp::ScheduleSave() {
  if (saveTimer_ || !hwnd_) return;
  saveTimer_ = SetTimer(hwnd_, kSaveTimerId, 600, nullptr);
}

void HostApp::PostEvent(std::function<void()> fn) {
  if (hwnd_) PostPack(hwnd_, std::move(fn));
}

void HostApp::HandleCommand(int sid, const std::string& name, const Json& args) {
  LOGI("ipc command: %s", name.c_str());
  if (name == "open_settings") {
    OpenSettings();
  } else if (name == "next") {
    ShowNext(true);
  } else if (name == "prev") {
    RebuildPlaylist();
    const auto& items = playlist_.items();
    if (!items.empty()) {
      int cur = -1;
      for (size_t i = 0; i < items.size(); ++i)
        if (items[i].id == currentId_) cur = (int)i;
      int prev = cur <= 0 ? (int)items.size() - 1 : cur - 1;
      ShowItemById(items[prev].id, true);
    }
  } else if (name == "pause_rotation") {
    rotationPaused_ = true;
    UpdateRotationTimer();
    UpdateTrayState();
    BroadcastSnapshot();
  } else if (name == "resume_rotation") {
    rotationPaused_ = false;
    UpdateRotationTimer();
    UpdateTrayState();
    BroadcastSnapshot();
  } else if (name == "set_wallpaper_enabled") {
    bool on = args["value"].AsBool(true);
    cfg_.Mutate([](Config& c, void* u) { c.wallpaperEnabled = *static_cast<bool*>(u); }, &on);
    SaveConfig();
    ApplyEnabled(on);
    UpdateRotationTimer();
  } else if (name == "add_folder") {
    std::string path = args["path"].AsString();
    if (path.empty() || !DirExists(Utf8ToWide(path))) {
      BroadcastEvent("error", Json("文件夹不存在或不可访问"));
      if (ipc_) ipc_->Send(sid, IpcMake("ack", Json(false)));
      return;
    }
    std::string perr;
    if (!cfg_.AddFolder(path, &perr)) {
      BroadcastEvent("error", Json(perr));
      if (ipc_) ipc_->Send(sid, IpcMake("ack", Json(false)));
      return;
    }
    SaveConfig();
    if (library_) library_->RescanAsync();
    ReloadWatchers();
    BroadcastSnapshot();
  } else if (name == "remove_folder") {
    // Only the reference is dropped: the files on disk are never touched. Items of that folder go
    // with it, so the rescan that follows also clears them from the playlist.
    const std::string fid = args["folderId"].AsString();
    if (fid.empty()) {
      if (ipc_) ipc_->Send(sid, IpcMake("ack", Json(false)));
      return;
    }
    cfg_.RemoveFolder(fid);
    SaveConfig();
    if (library_) library_->RescanAsync();
    ReloadWatchers();
    RebuildPlaylist();
    if (engine_) engine_->OnConfigChanged();
    UpdateRotationTimer();
    BroadcastSnapshot();
  } else if (name == "prune_thumbs") {
    if (library_) library_->PruneThumbCache();
    BroadcastEvent("thumb_cache_pruned", Json());
  } else if (name == "rescan") {
    if (library_) library_->RescanAsync();
  } else if (name == "rescan_folder") {
    if (library_) library_->RescanFolderAsync(args["folderId"].AsString());
  } else if (name == "relocate_folder") {
    std::string fid = args["folderId"].AsString();
    std::string path = args["path"].AsString();
    // Same rule as add_folder: a path that is not an existing directory must not be stored. Without
    // the check a typo (or a hostile pipe client) would park a folder reference at an arbitrary
    // path, which the next rescan then walks and reports as missing on every snapshot.
    if (fid.empty() || path.empty() || !DirExists(Utf8ToWide(path))) {
      if (ipc_) ipc_->Send(sid, IpcMake("ack", Json(false)));
      return;
    }
    std::pair<std::string, std::string> reloc{fid, path};
    cfg_.Mutate(
        [](Config& c, void* u) {
          auto* pair = static_cast<std::pair<std::string, std::string>*>(u);
          for (auto& f : c.folders)
            if (f.id == pair->first) f.path = pair->second;
        },
        &reloc);
    SaveConfig();
    if (library_) library_->RescanAsync();
    ReloadWatchers();
  } else if (name == "import") {
    std::vector<std::string> files;
    if (const auto* arr = args["files"].arrayPtr())
      for (const auto& f : *arr) files.push_back(f.AsString());
    ImportFiles(args["folderId"].AsString(), files, args["mode"].AsString("copy"),
                args["conflict"].AsString("rename"));
  } else if (name == "cancel_import") {
    if (importer_) importer_->Cancel(args["jobId"].AsString());
  } else if (name == "export_config") {
    BroadcastEvent("config_export", Json(cfg_.GetSnapshot().ToJson().Dump(2)));
  } else if (name == "import_config") {
    Json j;
    std::string err;
    if (Json::Parse(args["text"].AsString(), j, &err)) {
      Config next = Config::FromJson(j);
      next.Normalize();
      cfg_.Mutate(
          [](Config& c, void* u) { c = *static_cast<Config*>(u); }, &next);
      SaveConfig();
      engine_->OnConfigChanged();
      ReloadWatchers();
      UpdateRotationTimer();
      BroadcastSnapshot();
    } else {
      BroadcastEvent("error", Json("配置解析失败: " + err));
    }
  } else if (name == "reset_defaults") {
    // "Restore defaults" means preferences. Replacing the whole config also dropped every folder
    // and item the user had added — a single click wiped the library (the files survived, the
    // configuration did not).
    cfg_.Mutate(
        [](Config& c, void*) {
          const std::vector<FolderCfg> folders = c.folders;
          const std::vector<ItemCfg> items = c.items;
          const StateCfg state = c.state;
          c = Config{};
          c.folders = folders;
          c.items = items;
          c.state = state;
          c.Normalize();
        },
        nullptr);
    const Config snap = cfg_.GetSnapshot();
    SaveConfig();
    if (engine_) engine_->OnConfigChanged();
    if (snap.wallpaperEnabled != appliedEnabled_) ApplyEnabled(snap.wallpaperEnabled);
    ReloadWatchers();
    UpdateRotationTimer();
    UpdateTrayState();
    BroadcastSnapshot();
  } else if (name == "quit_host") {
    // DestroyWindow runs the WM_DESTROY handler, which shuts the whole app down - including
    // ipc_.release() - before it returns. Anything that touches ipc_ after this line is a null
    // dereference: that was the access violation (IpcServer::Send called from here, 0xC0000005) that
    // every exit produced. There is no client left to answer either, the pipe is gone.
    DestroyWindow(hwnd_);
    return;
  } else {
    if (ipc_) ipc_->Send(sid, IpcMake("ack", Json(false)));
    return;
  }
  if (ipc_) ipc_->Send(sid, IpcMake("ack", Json(true)));
}

void HostApp::ImportFiles(const std::string& folderId, const std::vector<std::string>& utf8Files,
                          const std::string& mode, const std::string& conflict) {
  Config snap = cfg_.GetSnapshot();
  std::wstring dir;
  for (const auto& f : snap.folders)
    if (f.id == folderId) dir = Utf8ToWide(f.path);
  if (dir.empty() || utf8Files.empty()) return;
  EnsureDir(dir);
  ImportRequest req;
  req.jobId = "job_" + Hex64(Fnv1a64(std::to_string(NowUnixMs())));
  req.targetDir = dir;
  req.mode = mode.empty() ? snap.importDefaultMode : mode;
  req.conflict = conflict.empty() ? snap.importConflictPolicy : conflict;
  for (const auto& f : utf8Files) req.files.push_back(Utf8ToWide(f));
  if (!importer_) return;
  const std::string jobId = req.jobId;
  if (!importer_->Start(
          std::move(req),
      [this](const std::string& job, int done, int total, const std::wstring& file, bool ok,
             const std::string& err) {
        if (!hwnd_) return;
        // This runs on the importer thread. Touching the IPC server or the library from here raced the
        // UI thread, which owns both; hop onto it like the folder watcher does.
        PostPack(hwnd_, [this, job, done, total, name = Narrow(FileNameOf(file)), ok, err] {
          Json p = Json::MakeObject();
          p.Set("jobId", job);
          p.Set("done", done);
          p.Set("total", total);
          p.Set("file", name);
          p.Set("ok", ok);
          p.Set("error", err);
          BroadcastEvent("import_progress", p);
        });
      },
      [this, folderId](const std::string& job, int okCount, int failed) {
        if (!hwnd_) return;
        PostPack(hwnd_, [this, folderId, job, okCount, failed] {
          Json p = Json::MakeObject();
          p.Set("jobId", job);
          p.Set("ok", okCount);
          p.Set("failed", failed);
          BroadcastEvent("import_done", p);
          if (library_) {
            library_->RescanAsync();  // fallback sweep; the watcher is the primary path
            library_->OnFileChanged(folderId, {});
          }
        });
      })) {
    BroadcastEvent("error", Json("已有导入任务在进行中，请等待完成"));
    return;
  }
  BroadcastEvent("import_started", Json(jobId));
}

void HostApp::HandleIpc(int sid, const Json& msg) {
  const std::string type = msg["type"].AsString();
  if (type == "hello") {
    if (ipc_) ipc_->Send(sid, IpcMake("welcome", BuildWelcome()));
    if (ipc_) ipc_->Send(sid, IpcMake("snapshot", BuildSnapshot()));
    return;
  }
  if (type == "ping") {
    if (ipc_) ipc_->Send(sid, IpcMake("pong", Json::MakeObject()));
    return;
  }
  if (type == "patch_config") {
    const Config before = cfg_.GetSnapshot();
    std::string err;
    if (!cfg_.ApplyPatch(msg["payload"]["patches"], &err)) {
      Json p = Json::MakeObject();
      p.Set("ok", false);
      p.Set("error", err);
      if (ipc_) ipc_->Send(sid, IpcMake("ack", p));
      return;
    }
    const Config snap = cfg_.GetSnapshot();
    ScheduleSave();
    // Only redo the expensive work for the fields that actually changed. A slider drag sends a
    // patch per mouse move; rebuilding watchers and restarting the decoder for each one is what
    // made the panel feel like it was fighting the Host.
    if (snap.autostart != before.autostart) SetAutostartReg(snap.autostart);
    if (snap.trayIconEnabled != before.trayIconEnabled) {
      if (snap.trayIconEnabled)
        EnsureTrayIcon(hwnd_);
      else {
        if (trayRetryTimer_) KillTimer(hwnd_, kTrayRetryTimerId);
        trayRetryTimer_ = 0;
        tray_.Remove();
      }
    }
    if (snap.wallpaperEnabled != before.wallpaperEnabled) {
      ApplyEnabled(snap.wallpaperEnabled);
      UpdateRotationTimer();
    }
    if (!WatchConfigEqual(before, snap)) ReloadWatchers();
    if (engine_) engine_->OnConfigChanged();
    // The interval lives in the same "rotation" object as the order, but only the latter changes
    // which items are in the playlist. Dragging the interval slider used to rebuild a 5000-item
    // playlist 11 times a second — and, worse, never restarted the timer, so the new interval only
    // took effect after a restart.
    const bool rotationTiming = snap.rotation.intervalSec != before.rotation.intervalSec ||
                                snap.rotation.enabled != before.rotation.enabled;
    if (rotationTiming) UpdateRotationTimer();
    const Json& patched = msg["payload"]["patches"];
    const bool structural = PatchTouches(patched, {"folders", "items"});
    const bool playlistChanged = snap.rotation.order != before.rotation.order ||
                                 snap.rotation.crossFolder != before.rotation.crossFolder ||
                                 snap.rotation.enabled != before.rotation.enabled;
    if (structural) {
      // Fold the new per-item switches into the library before the playlist and the snapshot are
      // built from it — otherwise the grid showed the old state until the next rescan.
      if (library_) library_->RefreshConfig();
    }
    if (structural || playlistChanged) {
      RebuildPlaylist();
      EnsureCurrentPlayable();
    }
    UpdateTrayState();
    // A slider drag must not stream the whole media list to the panel at 11 Hz; send just the
    // config for scalar edits and reserve full snapshots for changes that alter the item list.
    if (structural) {
      BroadcastSnapshot();
    } else if (ipc_ && ipc_->sessionCount() > 1) {
      // Skip the sender: it applied the patch locally already, and re-parsing the whole config on
      // every mouse move is what made dragging a slider feel heavy.
      if (ipc_) ipc_->BroadcastExcept(sid, IpcMake("config", snap.ToJson()));
    }
    if (ipc_) ipc_->Send(sid, IpcMake("ack", Json(true)));
    return;
  }
  if (type == "command") {
    HandleCommand(sid, msg["payload"]["name"].AsString(), msg["payload"]["args"]);
    return;
  }
}

LRESULT HostApp::Handle(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
  const ULONGLONG msgStart = GetTickCount64();
  SlowMsg slow{msgStart, msg};
  uiTick_.store(msgStart, std::memory_order_relaxed);
  uiLastMsg_.store(msg, std::memory_order_relaxed);
  if (msg == taskbarCreatedMsg_ && taskbarCreatedMsg_) {
    LOGI("TaskbarCreated: explorer restarted, remounting");
    if (cfg_.GetSnapshot().trayIconEnabled) EnsureTrayIcon(h);
    PostPack(h, [this] {
      healthRetries_ = 0;
      RemountDesktop();
      ReloadWatchers();
    });
    return 0;
  }
  switch (msg) {
    case WM_APP_RUN: {
      auto* p = reinterpret_cast<EventPack*>(lp);
      if (p) {
        p->fn();
        delete p;
      }
      return 0;
    }
    case WM_TIMER:
      if (wp == kRotationTimerId) {
        ShowNext(false);
        return 0;
      }
      if (wp == kHealthTimerId) {
        // 渲染设备丢失（TDR、驱动更新、显示模式切换）时 Present 会一直失败：画面停在最后一帧，
        // 渲染线程却还在按视频帧率空转。渲染线程只置标志，由这里在 UI 线程上卸载并降级。
        if (engine_ && engine_->TakeDeviceLost()) {
          // Consume the flag even when nothing was mounted, so a dead device does not rewrite the log
          // every three seconds while the retry ladder is backing off. Only a dynamic mount needs the
          // escalation: once the mounter is on the static level nothing is being presented any more.
          if (IsDynamicLevel(mounter_.level())) {
            LOGW("render device lost; remounting (this escalates to the static level if it fails)");
            RemountDesktop();
          }
        }
        // Explorer 重启、父窗口被销毁、窗口被别的程序 reparent 时 TaskbarCreated 不一定送达，
        // 没有这道检查桌面就会一直停在“没有壁纸”的状态。只动态等级才复挂，避免静态降级后反复重试。
        const MountLevel lvl = mounter_.level();
        if (IsDynamicLevel(lvl) && !mounter_.ParentAlive()) {
          if (healthRetries_ < 5) {
            ++healthRetries_;
            LOGW("wallpaper host window lost (explorer restart?), remounting #%d", healthRetries_);
            RemountDesktop();
          }
        } else if (lvl == MountLevel::None && !currentId_.empty() &&
                   cfg_.GetSnapshot().wallpaperEnabled) {
          // Nothing is mounted at all. A mount attempt skipped because the renderer was busy (or a
          // shell transition) must not leave the desktop without a wallpaper until the next rotation
          // tick: retry here, through the normal 20 s cooldown.
          EnsureMountedIfNeeded();
        } else {
          healthRetries_ = 0;  // 正常挂载时清零，下次真的丢了还能救
        }
        return 0;
      }
      if (wp == kPerfTimerId) {
        // Light 1 Hz telemetry for the performance page; stops as soon as the UI disconnects.
        if (ipc_ && ipc_->sessionCount() > 0) {
          if (ipc_) ipc_->Broadcast(IpcMake("perf", BuildPerf()));
        } else if (perfTimer_) {
          KillTimer(h, (UINT_PTR)kPerfTimerId);
          perfTimer_ = 0;
        }
        return 0;
      }
      if (wp == kSaveTimerId) {
        saveTimer_ = 0;
        std::string err;
        if (!cfg_.Save(&err)) LOGE("config save failed: %s", err.c_str());
        return 0;
      }
      if (wp == kSnapshotTimerId) {
        FlushSnapshot();
        return 0;
      }
      if (wp == kThumbTimerId) {
        if (thumbTimer_) KillTimer(h, kThumbTimerId);
        thumbTimer_ = 0;
        BroadcastEvent("thumb", Json());
        return 0;
      }
      if (wp == kTrayRetryTimerId) {
        RetryTrayIcon();
        return 0;
      }
      // An unknown timer id (a stale WM_TIMER after a KillTimer) used to `break` out of the switch
      // and fall off the end of a function that returns LRESULT — an undefined return value.
      return DefWindowProcW(h, msg, wp, lp);
    case Tray::kCallbackMsg: {
      const UINT ev = LOWORD(lp);
      // NOTIFYICON_VERSION_4 (set in Tray::Add) changes the event codes the shell sends:
      //   left click / Enter   -> NIN_SELECT  (0x0400)
      //   right click          -> WM_CONTEXTMENU (0x007B)
      //   Shift+F10 / Menu key -> NIN_POPUP   (0x0406)
      // Some shells still send the legacy WM_LBUTTONUP / WM_RBUTTONUP; accept both so the menu and
      // the settings window open no matter which notification the shell chooses.
      if (ev == NIN_SELECT || ev == NIN_KEYSELECT || ev == WM_LBUTTONUP) {
        // Some shells deliver NIN_SELECT *and* the legacy WM_LBUTTONUP: debounce so we never spawn
        // two settings processes for one click.
        static ULONGLONG lastClick = 0;
        const ULONGLONG now = GetTickCount64();
        if (now - lastClick > 500) {
          lastClick = now;
          OpenSettings();
        }
      } else if (ev == WM_CONTEXTMENU || ev == WM_RBUTTONUP || ev == kNinPopup) {
        // Under NOTIFYICON_VERSION_4 the shell reports Shift+F10 / the Menu key as NIN_POPUP, which is
        // WM_USER + 6. This compared against WM_APP + 6, so that path never matched and the keyboard
        // menu never opened.
        POINT pt;
        GetCursorPos(&pt);
        tray_.ShowMenu(pt, cfg_.GetSnapshot().wallpaperEnabled, rotationPaused_,
                       cfg_.GetSnapshot().autostart);
      }
      return 0;
    }
    case WM_COMMAND: {
      const UINT id = LOWORD(wp);
      // Tray commands are posted as kMenuBase + Command, and Command starts at 100. The bound used to
      // be "id < kMenuBase + 100", which is exactly where the generated range begins, so every item
      // was rejected and the whole tray menu (关闭壁纸 / 下一张 / 开机自启 / 退出) did nothing.
      if (id > Tray::kMenuBase && id <= Tray::kMenuBase + Tray::kCmdExit) {
        switch (id - Tray::kMenuBase) {
          case Tray::kCmdOpenSettings: OpenSettings(); break;
          case Tray::kCmdToggleWallpaper: {
            bool on = !cfg_.GetSnapshot().wallpaperEnabled;
            cfg_.Mutate([](Config& c, void* u) { c.wallpaperEnabled = *static_cast<bool*>(u); },
                        &on);
            SaveConfig();
            ApplyEnabled(on);
            UpdateRotationTimer();
            break;
          }
          case Tray::kCmdNext: ShowNext(true); break;
          case Tray::kCmdPauseResume:
            rotationPaused_ = !rotationPaused_;
            UpdateRotationTimer();
            UpdateTrayState();
            BroadcastEvent("rotation_state", Json(!rotationPaused_));
            break;
          case Tray::kCmdAutostart: {
            bool on = !cfg_.GetSnapshot().autostart;
            cfg_.Mutate([](Config& c, void* u) { c.autostart = *static_cast<bool*>(u); }, &on);
            SetAutostartReg(on);
            SaveConfig();
            BroadcastSnapshot();
            break;
          }
          case Tray::kCmdExit: DestroyWindow(h); break;
          default: break;
        }
        return 0;
      }
      return 0;
    }
    case WM_SETTINGCHANGE: {
      // lParam is a string for most settings, but a few legacy broadcasts pass a small integer
      // resource id. Dereferencing that with _wcsicmp faults inside the message handler, i.e. it
      // takes the whole Host down (and with it the desktop wallpaper).
      const bool shellState =
          lp && !IS_INTRESOURCE((ULONG_PTR)lp) &&
          (_wcsicmp(reinterpret_cast<LPCWSTR>(lp), L"ShellState") == 0 ||
           _wcsicmp(reinterpret_cast<LPCWSTR>(lp), L"TraySettings") == 0);
      if (wp == SPI_SETWORKAREA || shellState) {
        PostPack(h, [this] {
          monitors_.Refresh();
          RemountDesktop();
        });
      }
      return 0;
    }
    case WM_DISPLAYCHANGE:
      PostPack(h, [this] {
        monitors_.Refresh();
        RemountDesktop();
        if (engine_) engine_->OnMonitorsChanged();
      });
      return 0;
    case WM_POWERBROADCAST:
      if (power_) {
        power_->HandlePowerBroadcast(wp, lp);
        UpdatePowerState();
      }
      return TRUE;
    case WM_WTSSESSION_CHANGE:
      if (power_) {
        power_->HandleSessionChange(wp);
        UpdatePowerState();
      }
      return 0;
    case WM_ENDSESSION:
      if (wp) Shutdown();
      return 0;
    case WM_CLOSE:
      DestroyWindow(h);
      return 0;
    case WM_DESTROY:
      Shutdown();
      PostQuitMessage(0);
      return 0;
    default:
      return DefWindowProcW(h, msg, wp, lp);
  }
}

}  // namespace tw
