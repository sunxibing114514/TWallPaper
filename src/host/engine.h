#pragma once
#include <windows.h>

#include <atomic>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "common/config.h"
#include "desktop/monitors.h"
#include "desktop/mounter.h"
#include "library/library.h"
#include "media/video.h"
#include "render/d3d.h"
#include "we/render.h"

namespace tw {

// Owns the render thread: decodes, composes, presents, fades, idles.
class Engine {
 public:
  struct Deps {
    ConfigStore* cfg = nullptr;
    D3dDevice* d3d = nullptr;
    WallMounter* mounter = nullptr;
    MonitorSet* monitors = nullptr;
    Library* library = nullptr;
    std::function<void()> onNeedsNext;
    // Called once when the whole playlist proved unplayable; the host unmounts so the desktop
    // falls back to the user's own wallpaper instead of staying black.
    std::function<void(const std::string&)> onFatal;
  };

  struct Status {
    bool enabled = true;
    bool paused = false;
    bool hasItem = false;
    bool isVideo = false;
    bool isScene = false;
    bool hwDecode = false;
    std::string decodeMode = "none";  // none|hardware|software
    std::string topology = "Unknown";
    std::string mountLevel = "None";
    std::string itemName;
    std::string error;
    int fps = 0;
    double cpuPct = 0.0;
    size_t workingSetMb = 0;
    int handles = 0;
  };

  explicit Engine(Deps deps);
  ~Engine();

  bool Start();
  // False when the render thread could not be stopped: a Media Foundation call (source-reader probe,
  // hardware decoder, audio endpoint) cannot be interrupted, so the caller must not tear down D3D or
  // release media underneath it. The process is about to exit anyway.
  bool Stop();

  void SetEnabled(bool on);
  bool enabled() const { return enabled_; }
  void SetPaused(bool paused, const char* reason);
  bool paused() const { return paused_; }
  void SetLowPower(bool on);

  void ShowItem(const MediaItem& item, bool fade);
  // Drops the decoder, the last frame and the current item name without waiting for the render
  // thread: the wallpaper was switched off and nothing is on screen any more, so the decode work has
  // to stop too (it used to keep running, invisible, and kept a core busy).
  void CloseMedia();
  void RequestRedraw();
  void OnConfigChanged();
  void OnMonitorsChanged();
  // True once when the render thread has decided the D3D device is dead. The caller (UI thread) is
  // expected to unmount and let the normal escalation ladder take over.
  bool TakeDeviceLost();
  // True once when the current item must be replaced (decode failure / protected content).
  bool TakeNeedsNext();
  std::string TakeError();

  Status GetStatus() const;
  void PollProcessStats();

 private:
  void ThreadMain();
  // Opens media and swaps engine state. Render thread only, deliberately *not* holding stateMu_:
  // a video Open() can take seconds (Media Foundation probe, hardware decoder, audio endpoint), and
  // every other thread that needed stateMu_ used to block for that whole time.
  bool LoadItem(const MediaItem& item, bool fade);
  void CloseMediaLocked();
  void CapturePrevLocked(ID3D11Texture2D* src);
  void ReleasePrevLocked();
  void DrawFrameLocked(ID3D11ShaderResourceView* srv, UINT w, UINT h, float alpha);
  void RequestNextLocked(const char* why);
  void DrawOnceLocked();
  void TickVideoLocked();
  void TickSceneLocked();
  // Copies the media state into the status snapshot. Call with stateMu_ held; it only ever takes
  // statusMu_, so GetStatus() on the UI thread never waits on the render lock.
  void PublishStatusLocked();
  void SetError(const std::string& err);
  // Re-resolves the three-level overrides and pushes volume/mute/rate straight into the running
  // player. Without this the settings sliders only took effect on the next item: a config patch
  // merely set `dirty_`, which the video path never reads.
  void ApplyLiveConfigLocked();
  int CapHeightFor(const Effective& e, const Config& cfg) const;
  int FpsCapFor(const Config& cfg) const;

  Deps deps_;
  std::thread thread_;
  HANDLE wake_ = nullptr;
  HANDLE stop_ = nullptr;
  std::atomic<bool> running_{false};
  std::atomic<bool> enabled_{true};
  std::atomic<bool> paused_{false};
  std::atomic<bool> dirty_{true};
  std::atomic<bool> cfgDirty_{true};
  std::atomic<bool> redraw_{false};
  std::atomic<bool> lowPower_{false};
  std::atomic<bool> needsNext_{false};

  mutable std::mutex stateMu_;       // guards the few fields other threads may still read
  mutable std::mutex statusMu_;      // guards cached_, lastError_, pauseReason_
  std::optional<MediaItem> pendingItem_;
  // Set by CloseMedia() (UI thread) and consumed by the render thread, which is the only one allowed
  // to release the player and its audio feeder.
  bool closeRequested_ = false;
  std::atomic<bool> pendingFade_{true};
  MediaItem item_;
  bool hasItem_ = false;
  bool isVideo_ = false;
  bool hwMode_ = false;
  std::unique_ptr<VideoPlayer> player_;
  // Render-thread-only mirror of whether the current player_ has been paused. The player's clock and
  // audio feeder must be stopped on the render thread, so SetPaused() only flips paused_ and the loop
  // here applies the transition to the player.
  bool playerPaused_ = false;
  std::unique_ptr<ScenePlayer> scene_;
  bool isScene_ = false;
  ULONGLONG sceneLastMs_ = 0;
  Texture2DRes image_;
  Texture2DRes prevCopy_;
  bool havePrev_ = false;
  float fade_ = 1.0f;
  int64_t fadeStartMs_ = 0;
  int fadeMs_ = 0;
  std::string decodeMode_ = "none";
  std::string lastError_;
  Effective eff_;
  int fpsCap_ = 0;
  int openedCapH_ = -1;  // output height the current decoder was opened with
  bool openedHw_ = true;  // hardware-decode flag the current decoder was opened with
  std::atomic<int> presentedFrames_{0};  // ++ on the render thread, drained by PollProcessStats
  unsigned presentFails_ = 0;            // consecutive frames with no successful Present
  // Set by the render thread when Present has failed for long enough that the D3D device must be
  // considered dead; read and cleared by the UI thread (health timer), which does the unmount.
  std::atomic<bool> deviceLost_{false};
  int measuredFps_ = 0;
  int64_t fpsWindowStart_ = 0;
  LONGLONG lastPresentHns_ = 0;
  std::string pauseReason_;
  Status cached_;
  // Cache for PublishStatusLocked(): the item name is converted to UTF-8 only when the item changes,
  // not on every presented frame. Guarded by stateMu_ (PublishStatusLocked runs with it held).
  std::string statusItemId_;
  std::string statusItemName_;

  int failStreak_ = 0;
  bool handlesClosed_ = false;
  // Set when the bounded join gave up: the render thread is still alive, so every later Stop() must
  // keep reporting false instead of "stopped" (which would let the host tear D3D down under it).
  bool stopFailed_ = false;

  ULONGLONG lastCpu100ns_ = 0;
  int64_t lastCpuSampleMs_ = 0;
  double cpuPct_ = 0.0;
};

}  // namespace tw
