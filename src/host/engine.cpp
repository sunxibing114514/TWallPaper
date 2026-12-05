#include "engine.h"

#include <mferror.h>
#include <objbase.h>
#include <psapi.h>

#include <algorithm>
#include <cmath>

#include "common/log.h"
#include "common/paths.h"
#include "common/util.h"
#include "we/render.h"

#pragma comment(lib, "psapi.lib")

namespace tw {
namespace {
constexpr int kFrameWaitIdleMs = 1000;
// Consecutive frames without a successful Present before treating the D3D device as dead. Present
// reports "occluded" and "off" as success, so this only trips on real device loss, and at the usual
// frame rates it means ~2-3 s of continuous failure before the fallback kicks in.
constexpr unsigned kDeadDevicePresents = 120;
}

Engine::Engine(Deps deps) : deps_(deps) {
  wake_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  stop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
}

Engine::~Engine() { Stop(); }

bool Engine::Start() {
  if (running_) return true;
  running_ = true;
  ResetEvent(stop_);
  thread_ = std::thread([this] { ThreadMain(); });
  return true;
}

bool Engine::Stop() {
  if (stopFailed_) return false;  // the render thread is alive; never report a successful stop
  if (!running_) return true;
  running_ = false;
  HANDLE w = wake_, s = stop_;
  wake_ = stop_ = nullptr;  // published before the close so RequestRedraw() cannot signal a dead handle
  if (w) SetEvent(w);
  if (s) SetEvent(s);
  bool exited = true;
  if (thread_.joinable()) {
    // Bounded join. A single hung MF call used to keep join() waiting forever, which looked like the
    // app refusing to close (and kept the tray icon alive after "exit").
    constexpr DWORD kStopWaitMs = 4000;
    if (WaitForSingleObject(thread_.native_handle(), kStopWaitMs) == WAIT_OBJECT_0) {
      thread_.join();
    } else {
      LOGW("render thread still busy after %lu ms; abandoning it", (unsigned long)kStopWaitMs);
      thread_.detach();
      exited = false;
    }
  }
  if (!exited) {
    // The thread may still be inside the decoder or the presenter: touching the media objects, the
    // swapchains or the wake handle now would be a use-after-free. Nothing is closed here.
    handlesClosed_ = true;
    stopFailed_ = true;
    return false;
  }
  std::lock_guard<std::mutex> lk(stateMu_);
  CloseMediaLocked();
  ReleasePrevLocked();
  if (!handlesClosed_) {
    if (w) CloseHandle(w);
    if (s) CloseHandle(s);
    handlesClosed_ = true;
  }
  return true;
}

// Decode/protected-content failure: ask the Host for the next item, but never spin forever when the
// whole library is unplayable (8 consecutive failures = stop asking and show the last error).
void Engine::RequestNextLocked(const char* why) {
  ++failStreak_;
  if (failStreak_ == 1 || failStreak_ % 3 == 0)
    LOGW("item failed (%s), streak=%d", why, failStreak_);
  needsNext_ = true;
  if (failStreak_ < 8) {
    if (deps_.onNeedsNext) deps_.onNeedsNext();
  } else if (failStreak_ == 8) {
    SetError("没有可播放的媒体（已连续失败 8 次，轮播暂停）");
    // Shadowing the parameter on purpose is what C4457 warns about, and the shadow made the log line
    // read as if it printed the failure reason. Name it for what it is: the published status error.
    std::string statusError;
    {
      std::lock_guard<std::mutex> lk(statusMu_);
      statusError = lastError_;
    }
    LOGW("%s", statusError.c_str());
    if (deps_.onFatal) deps_.onFatal(statusError);
  }
}

void Engine::SetError(const std::string& err) {
  std::lock_guard<std::mutex> lk(statusMu_);
  lastError_ = err;
}

void Engine::PublishStatusLocked() {
  Status s;
  {
    std::lock_guard<std::mutex> lk(statusMu_);
    s = cached_;  // perf fields belong to PollProcessStats(); never clobber them here
  }
  s.enabled = enabled_;
  s.paused = paused_;
  s.hasItem = hasItem_;
  s.isVideo = isVideo_;
  s.isScene = isScene_;
  s.hwDecode = hwMode_;
  s.decodeMode = decodeMode_;
  // This runs on every frame of the render loop. Item name and error only change when the item does,
  // so the UTF-16 -> UTF-8 conversion (a fresh allocation, 60 times a second for a video) is cached
  // against the item id instead of being redone for every frame.
  if (!hasItem_) {
    statusItemId_.clear();
    s.itemName.clear();
  } else if (item_.id != statusItemId_) {
    statusItemId_ = item_.id;
    s.itemName = Narrow(item_.name);
    statusItemName_ = s.itemName;
  } else {
    s.itemName = statusItemName_;
  }
  {
    std::lock_guard<std::mutex> lk(statusMu_);
    s.error = lastError_;
    cached_ = s;
  }
}

void Engine::RequestRedraw() {
  redraw_ = true;
  if (wake_) SetEvent(wake_);
}

void Engine::SetEnabled(bool on) {
  enabled_ = on;
  if (wake_) SetEvent(wake_);
}

void Engine::SetPaused(bool paused, const char* reason) {
  if (paused_ == paused) return;
  paused_ = paused;
  {
    std::lock_guard<std::mutex> lk(statusMu_);
    pauseReason_ = paused ? (reason ? reason : "paused") : "";
  }
  LOGI("engine %s (%s)", paused ? "paused" : "resumed", reason ? reason : "");
  if (wake_) SetEvent(wake_);
}

void Engine::ShowItem(const MediaItem& item, bool fade) {
  {
    std::lock_guard<std::mutex> lk(stateMu_);
    pendingItem_ = item;
    pendingFade_ = fade;
  }
  if (wake_) SetEvent(wake_);
}

void Engine::OnConfigChanged() {
  cfgDirty_ = true;
  if (wake_) SetEvent(wake_);
}

void Engine::CloseMedia() {
  // The wallpaper was switched off. The Host already unmounted the windows, so nothing is on screen;
  // the render thread must nevertheless stop decoding, otherwise a video keeps running invisible and
  // keeps a core busy after "关闭壁纸". Only a request is posted here — taking stateMu_ and releasing
  // the player on the UI thread would race the render thread inside Present().
  {
    std::lock_guard<std::mutex> lk(stateMu_);
    pendingItem_.reset();
    closeRequested_ = true;
  }
  if (wake_) SetEvent(wake_);
}

int Engine::CapHeightFor(const Effective& e, const Config& cfg) const {
  int capH = QualityCapHeight(e.qualityCap);
  if (lowPower_ && cfg.power.batteryDowngrade) capH = capH > 0 ? std::min(capH, 720) : 720;
  return capH;
}

int Engine::FpsCapFor(const Config& cfg) const {
  int fps = cfg.playback.fpsCap;
  if (lowPower_ && cfg.power.batteryDowngrade) fps = fps > 0 ? std::min(fps, 30) : 30;
  return fps;
}

void Engine::ApplyLiveConfigLocked() {
  if (!hasItem_) return;
  const Config snap = deps_.cfg->Snapshot();
  eff_ = deps_.cfg->Resolve(item_.folderId, item_.id);
  fpsCap_ = FpsCapFor(snap);
  if (player_) {
    // Gain and rate are applied to the live pipeline, so dragging the volume slider or the speed
    // slider is audible/visible while the wallpaper keeps playing. Audio first: SetRate() suspends
    // the audio when the picture runs at a rate the sink cannot follow.
    player_->SetAudio(eff_.mute, eff_.volume);
    player_->SetRate(eff_.playbackRate);
  }
  const int capH = CapHeightFor(eff_, snap);
  const bool hw = snap.playback.hardwareDecode;
  if (isVideo_ && player_ && (capH != openedCapH_ || hw != openedHw_)) {
    // Output size and the decoder itself are fixed at Open(); re-open to honour a new cap or a
    // hardware/software switch. Volume, mute and rate above never need this.
    LOGI("decoder settings changed (cap %d -> %d, hw %d -> %d), reopening the current item",
         openedCapH_, capH, openedHw_ ? 1 : 0, hw ? 1 : 0);
    pendingItem_ = item_;
    pendingFade_ = false;
  }
  dirty_ = true;
}

void Engine::OnMonitorsChanged() {
  redraw_ = true;
  if (wake_) SetEvent(wake_);
}

void Engine::ReleasePrevLocked() {
  prevCopy_ = Texture2DRes{};
  havePrev_ = false;
}

bool Engine::LoadItem(const MediaItem& item, bool fade) {
  const ULONGLONG openStart = GetTickCount64();
  const Config cfgSnap = deps_.cfg->Snapshot();
  const int fadeMs = cfgSnap.rotation.transition == "fade" ? cfgSnap.rotation.transitionMs : 0;
  // Keep the last frame for a crossfade.
  if (isVideo_ && player_) {
    ID3D11Texture2D* t = nullptr;
    ID3D11ShaderResourceView* s = nullptr;
    LONGLONG ts = 0;
    if (SUCCEEDED(player_->NextFrame(&t, &s, &ts)) && t) CapturePrevLocked(t);
  } else if (image_.valid()) {
    CapturePrevLocked(image_.tex.get());
  }

  CloseMediaLocked();
  item_ = item;
  hasItem_ = true;
  isVideo_ = item.isVideo;
  isScene_ = item.isScene;
  decodeMode_ = "none";

  eff_ = deps_.cfg->Resolve(item.folderId, item.id);
  const int capH = CapHeightFor(eff_, cfgSnap);
  fpsCap_ = FpsCapFor(cfgSnap);
  openedCapH_ = item.isVideo ? capH : -1;
  openedHw_ = cfgSnap.playback.hardwareDecode;

  if (item.isScene) {
    auto s = std::make_unique<ScenePlayer>();
    std::string serr;
    if (!s->Open(*deps_.d3d, item.path, &serr)) {
      LOGE("scene open failed: %s (%s)", Narrow(item.name).c_str(), serr.c_str());
      SetError(serr.empty() ? "场景壁纸加载失败" : serr);
      hasItem_ = false;
      isScene_ = false;
      decodeMode_ = "none";
      return false;
    }
    scene_ = std::move(s);
    sceneLastMs_ = GetTickCount64();
    decodeMode_ = "scene";
    hwMode_ = false;
    fadeMs_ = 0;
    ReleasePrevLocked();
  } else if (item.isVideo) {
    auto p = std::make_unique<VideoPlayer>();
    std::string err;
    if (!p->Open(*deps_.d3d, item.path, capH, cfgSnap.playback.hardwareDecode, !eff_.mute,
                 eff_.mute, eff_.volume, eff_.playbackRate, &err)) {
      LOGE("open failed: %s (%s)", Narrow(item.name).c_str(), err.c_str());
      SetError(err);
      return false;
    }
    hwMode_ = p->hardware();
    decodeMode_ = p->hardware() ? "hardware" : "software";
    if (!p->hardware()) {
      // Software decode is the usual reason a big video stutters; say so with the numbers so the
      // log explains it instead of leaving "很卡" unattributed. The 画质上限 setting is the fix.
      LOGW("software decode %ux%u (no hardware decoder for this file); lower 画质上限 if it stutters",
           p->width(), p->height());
    }
    player_ = std::move(p);
    playerPaused_ = false;
    if (paused_) {
      // Opened while the engine is paused (fullscreen / lock / display-off): stop the fresh clock
      // and audio feeder now so the new item does not decode or play sound until the engine resumes.
      player_->SetPaused(true);
      playerPaused_ = true;
    }
  } else {
    std::string err;
    if (!deps_.d3d->LoadImage(item.path, image_, &err)) {
      LOGE("image load failed: %s (%s)", Narrow(item.name).c_str(), err.c_str());
      SetError(err);
      return false;
    }
  }
  dirty_ = true;
  fade_ = fade && havePrev_ ? 0.0f : 1.0f;
  fadeStartMs_ = NowUnixMs();
  fadeMs_ = fade ? fadeMs : 0;
  // A slow open is the one thing that can still stall the picture (Media Foundation calls cannot be
  // interrupted): log it with the file name so a single bad file can be identified from the log.
  const ULONGLONG openMs = GetTickCount64() - openStart;
  if (openMs > 1500)
    LOGW("slow open (%llu ms): %s", (unsigned long long)openMs, Narrow(item.path).c_str());
  LOGI("engine item: %s (%s)", Narrow(item.name).c_str(), decodeMode_.c_str());
  return true;
}

void Engine::CloseMediaLocked() {
  if (player_) {
    player_->Close();
    player_.reset();
  }
  if (scene_) {
    scene_->Close();
    scene_.reset();
  }
  playerPaused_ = false;
  isScene_ = false;
  image_ = Texture2DRes{};
  decodeMode_ = "none";
  lastPresentHns_ = 0;
  openedCapH_ = -1;
}

void Engine::CapturePrevLocked(ID3D11Texture2D* src) {
  if (!src || !deps_.d3d) return;
  D3D11_TEXTURE2D_DESC d{};
  src->GetDesc(&d);
  if (!prevCopy_.tex || prevCopy_.width != d.Width || prevCopy_.height != d.Height) {
    D3D11_TEXTURE2D_DESC nd = d;
    nd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    nd.Usage = D3D11_USAGE_DEFAULT;
    nd.CPUAccessFlags = 0;
    nd.MiscFlags = 0;
    prevCopy_ = Texture2DRes{};
    if (FAILED(deps_.d3d->dev()->CreateTexture2D(&nd, nullptr, prevCopy_.tex.put()))) return;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MipLevels = 1;
    if (FAILED(deps_.d3d->dev()->CreateShaderResourceView(prevCopy_.tex.get(), &sd,
                                                          prevCopy_.srv.put())))
      return;
    prevCopy_.width = d.Width;
    prevCopy_.height = d.Height;
  }
  deps_.d3d->ctx()->CopyResource(prevCopy_.tex.get(), src);
  havePrev_ = true;
}

void Engine::DrawFrameLocked(ID3D11ShaderResourceView* srv, UINT w, UINT h, float alpha) {
  if (!srv) return;
  const Effective& eff = eff_;
  // ForEachWindow keeps the mount/unmount on the UI thread from invalidating the window list while
  // the render thread is iterating it.
  unsigned windows = 0, presented = 0;
  deps_.mounter->ForEachWindow([&](WallWindow& win) {
    if (!win.rtv()) return;
    ++windows;
    DrawParams p;
    D3dDevice::ComputeUv(eff.fitMode, win.width(), win.height(), w, h, p);
    p.alpha = 1.0f;
    if (havePrev_ && prevCopy_.valid()) {
      deps_.d3d->DrawQuad(win.rtv(), win.width(), win.height(), prevCopy_.srv.get(), p, true);
    }
    p.alpha = alpha;
    deps_.d3d->DrawQuad(win.rtv(), win.width(), win.height(), srv, p, !havePrev_);
    if (win.Present(true)) ++presented;
  });
  // A TDR, a driver update or a display change can kill the D3D device. Nothing in the renderer
  // recovers it, and Present would then fail on every frame: the render thread keeps spinning at the
  // video frame rate, the picture stays frozen, and a core is pinned for the rest of the session.
  // Nothing is presented while the wallpaper is off or occluded (Present reports both as success), so
  // only a run of completely unsuccessful passes is treated as a dead device. Handing the failure to
  // the host escalates the mount level and restores the user's own wallpaper, which stays usable
  // instead of showing a dead layer above it.
  if (presented > 0) {
    presentFails_ = 0;
  } else if (windows > 0 && ++presentFails_ >= kDeadDevicePresents) {
    presentFails_ = 0;
    // Only the flag is touched here. Unmounting touches the mounter, which the UI thread may be
    // inside at the same instant, and mutating its state from the render thread would be a race;
    // the health timer (UI thread) does the unmount and escalation.
    deviceLost_ = true;
    LOGE("render device lost: %u consecutive frames without a present", kDeadDevicePresents);
    RequestRedraw();
  }
  ++presentedFrames_;
}

void Engine::DrawOnceLocked() {
  if (!hasItem_) return;
  if (isVideo_ || isScene_) return;
  if (!image_.valid()) return;
  float alpha = 1.0f;
  if (fadeMs_ > 0) {
    int64_t dt = NowUnixMs() - fadeStartMs_;
    alpha = std::clamp((float)dt / (float)fadeMs_, 0.0f, 1.0f);
    fade_ = alpha;
    if (alpha >= 1.0f) fadeMs_ = 0;
  }
  DrawFrameLocked(image_.srv.get(), image_.width, image_.height, alpha);
}

void Engine::TickVideoLocked() {
  if (!player_) return;
  ID3D11Texture2D* tex = nullptr;
  ID3D11ShaderResourceView* srv = nullptr;
  LONGLONG ts = 0;
  HRESULT hr = player_->NextFrame(&tex, &srv, &ts);
  if (hr == MF_E_UNSUPPORTED_BYTESTREAM_TYPE || (player_ && player_->protectedContent())) {
    LOGW("protected content rejected: %s", Narrow(item_.name).c_str());
    SetError("不支持的视频（受保护内容）");
    RequestNextLocked("protected");
    return;
  }
  if (FAILED(hr) || !srv) {
    LOGW("decode failed 0x%08lx for %s", (unsigned long)hr, Narrow(item_.name).c_str());
    SetError("解码失败");
    RequestNextLocked("decode");
    return;
  }
  failStreak_ = 0;
  // The reader can hand back the same sample twice (stream tick, or a decoder that is behind the
  // clock). Drawing it again costs a full-window blend plus a vblank wait for a picture that is
  // already on screen, which is what makes a video wallpaper eat a core while looking stuck.
  // lastPresentHns_ == 0 means nothing has been presented since the item was opened (the field is
  // cleared by CloseMediaLocked, and a stream may well start at timestamp 0), so the skip must not
  // fire then: otherwise the first frame after every open is thrown away, and a file whose samples
  // all carry timestamp 0 is never drawn at all while the thread spins on 4 ms waits.
  if (lastPresentHns_ > 0 && ts == lastPresentHns_ && fadeMs_ == 0 && !havePrev_) {
    WaitForSingleObject(wake_, 4);
    return;
  }
  const int fpsCap = fpsCap_;
  if (fpsCap > 0 && lastPresentHns_ > 0) {
    const LONGLONG interval = 10000000ll / fpsCap;
    // Timestamps restart at 0 when the reader loops (and after a seek), so a large negative delta
    // does not mean "this frame is early" — it means a new pass started. Treating it as a dropped
    // frame froze the picture for the entire second playthrough whenever an fps cap was set, while
    // the audio kept looping.
    const bool newPass = ts + 1000000ll < lastPresentHns_;
    if (!newPass && ts - lastPresentHns_ < interval - 1000) {
      // Frame dropped by the fps cap: yield instead of spinning on the decode loop.
      WaitForSingleObject(wake_, 4);
      return;
    }
  }
  player_->WaitFrame(ts, eff_.playbackRate > 0 ? eff_.playbackRate : 1.0);
  lastPresentHns_ = ts;

  float alpha = 1.0f;
  if (fadeMs_ > 0) {
    int64_t dt = NowUnixMs() - fadeStartMs_;
    alpha = std::clamp((float)dt / (float)fadeMs_, 0.0f, 1.0f);
    if (alpha >= 1.0f) {
      fadeMs_ = 0;
      ReleasePrevLocked();
    }
  } else if (havePrev_) {
    ReleasePrevLocked();
  }
  DrawFrameLocked(srv, player_->width(), player_->height(), alpha);
}

void Engine::TickSceneLocked() {
  if (!scene_ || !deps_.mounter) return;
  const ULONGLONG now = GetTickCount64();
  float dt = sceneLastMs_ ? (float)(now - sceneLastMs_) / 1000.0f : 0.0f;
  sceneLastMs_ = now;
  scene_->Update(dt);
  unsigned windows = 0, presented = 0;
  deps_.mounter->ForEachWindow([&](WallWindow& win) {
    if (!win.rtv()) return;
    ++windows;
    scene_->DrawWindow(win.rtv(), win.width(), win.height());
    if (win.Present(true)) ++presented;
  });
  if (presented > 0) {
    presentFails_ = 0;
  } else if (windows > 0 && ++presentFails_ >= kDeadDevicePresents) {
    presentFails_ = 0;
    deviceLost_ = true;
    LOGE("render device lost: %u consecutive frames without a present", kDeadDevicePresents);
    RequestRedraw();
  }
  if (windows == 0) {
    WaitForSingleObject(wake_, kFrameWaitIdleMs);
    return;
  }
  ++presentedFrames_;
  const int fpsCap = fpsCap_ > 0 ? fpsCap_ : 60;
  const ULONGLONG frameMs = 1000 / (ULONGLONG)fpsCap;
  const ULONGLONG elapsed = GetTickCount64() - now;
  if (elapsed < frameMs) WaitForSingleObject(wake_, (DWORD)(frameMs - elapsed));
}

void Engine::SetLowPower(bool on) {
  if (lowPower_.exchange(on) != on) OnConfigChanged();
}

bool Engine::TakeDeviceLost() { return deviceLost_.exchange(false); }

void Engine::ThreadMain() {
  SetThreadDescription(GetCurrentThread(), L"TWallPaper.Render");
  const HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  for (;;) {
    if (!running_) break;
    if (cfgDirty_.exchange(false)) {
      std::lock_guard<std::mutex> lk(stateMu_);
      ApplyLiveConfigLocked();
      PublishStatusLocked();
    }
    // Publish every iteration: GetStatus() reads only statusMu_, so a video that is slow to open
    // (or a hung MF call) can never stall the UI thread.
    {
      std::lock_guard<std::mutex> lk(stateMu_);
      PublishStatusLocked();
    }
    // The open itself runs *without* stateMu_ so nothing that does need it (ShowItem, SetPaused,
    // the settings snapshot) waits on a decoder probe.
    std::optional<MediaItem> pending;
    bool pendingFade = true;
    bool closeRequested = false;
    {
      std::lock_guard<std::mutex> lk(stateMu_);
      // Read-and-clear in one lock scope, and only *either* the close or the queued item is taken
      // per pass. Taking both dropped the item whenever "关闭壁纸" and "开启壁纸" were both clicked
      // while this thread was still inside a slow Open(): the close branch `continue`s, so the copy
      // of the item already taken above went out of scope, and the engine was left with no item
      // after the user had switched the wallpaper back on. CloseMedia() resets pendingItem_, so a
      // queued item can only be newer than the close request and must not be discarded.
      closeRequested = closeRequested_;
      if (closeRequested) {
        closeRequested_ = false;
      } else if (pendingItem_) {
        pending = *pendingItem_;
        pendingFade = pendingFade_;
        pendingItem_.reset();
      }
    }
    if (closeRequested) {
      // Requested by CloseMedia() while the wallpaper is off. Closing the player joins the audio
      // feeder, so this must stay on the render thread and out of the UI thread's way.
      std::lock_guard<std::mutex> lk(stateMu_);
      CloseMediaLocked();
      ReleasePrevLocked();
      hasItem_ = false;
      item_ = MediaItem{};
      isVideo_ = false;
      isScene_ = false;
      // A close is not a failure: forget the streak and any queued "next" so switching the wallpaper
      // back on starts from a clean pick instead of racing the fail path.
      failStreak_ = 0;
      needsNext_ = false;
      PublishStatusLocked();
      continue;
    }
    if (pending) {
      const bool ok = LoadItem(*pending, pendingFade);
      std::lock_guard<std::mutex> lk(stateMu_);
      if (ok) {
        failStreak_ = 0;
      } else {
        RequestNextLocked("open");
      }
      PublishStatusLocked();
      continue;
    }

    if (!enabled_) {
      if (deps_.mounter->mounted()) deps_.mounter->Unmount();
      std::lock_guard<std::mutex> lk(stateMu_);
      CloseMediaLocked();
      ReleasePrevLocked();
      hasItem_ = false;
      WaitForSingleObject(wake_, INFINITE);
      continue;
    }
    // Apply pause before the mount check: a paused wallpaper must stop its sound even if the mounter
    // has temporarily no windows (topology change). SetPaused() only flips paused_ on the UI thread;
    // the clock and audio feeder must be stopped here, on the render thread that owns the player.
    if (player_ && paused_ && !playerPaused_) {
      player_->SetPaused(true);
      playerPaused_ = true;
    }
    if (!deps_.mounter->mounted()) {
      WaitForSingleObject(wake_, 500);
      continue;
    }
    if (paused_) {
      WaitForSingleObject(wake_, 250);
      continue;
    }
    // Resuming: restart the clock and audio exactly where the pause left them (only once mounted, so
    // an unmounted wallpaper does not start playing sound for nothing).
    if (player_ && playerPaused_) {
      player_->SetPaused(false);
      playerPaused_ = false;
    }
    if (deviceLost_) {
      // The device is gone, so every further Present is wasted work and the picture cannot recover.
      // Stay idle until the UI thread has rebuilt the mount or fallen back to the user's wallpaper.
      WaitForSingleObject(wake_, kFrameWaitIdleMs);
      continue;
    }
    if (!hasItem_ && !needsNext_) {
      WaitForSingleObject(wake_, kFrameWaitIdleMs);
      continue;
    }
    if (isVideo_ && player_) {
      TickVideoLocked();
      continue;
    }
    if (isScene_ && scene_) {
      TickSceneLocked();
      continue;
    }
    if (!isVideo_ && hasItem_) {
      if (dirty_ || redraw_) {
        DrawOnceLocked();
        dirty_ = false;
        redraw_ = false;
      }
      const DWORD waitMs = fadeMs_ > 0 ? 8 : INFINITE;
      WaitForSingleObject(wake_, waitMs);
      continue;
    }
    WaitForSingleObject(wake_, kFrameWaitIdleMs);
  }
  if (SUCCEEDED(comHr)) CoUninitialize();
}

Engine::Status Engine::GetStatus() const {
  Status s;
  {
    // Only ever touches statusMu_; the render lock is deliberately not involved so a busy decoder
    // cannot block the tray tooltip, the settings window or the next-item click.
    std::lock_guard<std::mutex> lk(statusMu_);
    s = cached_;
  }
  s.enabled = enabled_;
  s.paused = paused_;
  s.topology = TopologyName(deps_.mounter->topology());
  s.mountLevel = MountLevelName(deps_.mounter->level());
  return s;
}

std::string Engine::TakeError() {
  std::lock_guard<std::mutex> lk(statusMu_);
  return lastError_;
}

void Engine::PollProcessStats() {
  FILETIME c, e, k, u;
  if (!GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u)) return;
  ULARGE_INTEGER kk, uu;
  kk.LowPart = k.dwLowDateTime;
  kk.HighPart = k.dwHighDateTime;
  uu.LowPart = u.dwLowDateTime;
  uu.HighPart = u.dwHighDateTime;
  ULONGLONG total = kk.QuadPart + uu.QuadPart;
  int64_t now = NowUnixMs();
  if (lastCpuSampleMs_ && now > lastCpuSampleMs_) {
    double dt = (double)(now - lastCpuSampleMs_) * 10000.0;  // ms -> 100ns
    cpuPct_ = 100.0 * (double)(total - lastCpu100ns_) / dt;
  }
  lastCpu100ns_ = total;
  lastCpuSampleMs_ = now;

  PROCESS_MEMORY_COUNTERS_EX pmc{};
  size_t ws = 0;
  if (GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pmc, sizeof(pmc)))
    ws = pmc.WorkingSetSize;
  DWORD handles = 0;
  GetProcessHandleCount(GetCurrentProcess(), &handles);

  int64_t nowMs = NowUnixMs();
  if (fpsWindowStart_ == 0) fpsWindowStart_ = nowMs;
  if (nowMs - fpsWindowStart_ >= 1000) {
    measuredFps_ = (int)presentedFrames_.exchange(0);
    fpsWindowStart_ = nowMs;
  }

  std::lock_guard<std::mutex> lk(statusMu_);
  cached_.workingSetMb = ws / (1024 * 1024);
  cached_.handles = (int)handles;
  cached_.fps = measuredFps_;
  cached_.cpuPct = cpuPct_;
}

}  // namespace tw
