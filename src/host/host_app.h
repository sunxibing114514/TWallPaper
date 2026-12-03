#pragma once
#include <windows.h>

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "common/config.h"
#include "common/json.h"
#include "desktop/monitors.h"
#include "desktop/mounter.h"
#include "engine.h"
#include "ipc_server.h"
#include "library/importer.h"
#include "library/library.h"
#include "library/watcher.h"
#include "media/video.h"
#include "playlist.h"
#include "power.h"
#include "render/d3d.h"
#include "ui/tray.h"

namespace tw {

class HostApp {
 public:
  HostApp() = default;
  ~HostApp();
  int Run(HINSTANCE inst);

 private:
  static LRESULT CALLBACK WndProc(HWND, UINT, WPARAM, LPARAM);
  LRESULT Handle(HWND, UINT, WPARAM, LPARAM);

  bool Init();
  void Shutdown();
  bool MountDesktop();
  void EnsureMountedIfNeeded();
  void RemountDesktop();
  void StartWatching();
  void StopWatching();
  void ReloadWatchers();
  void ShowNext(bool userInitiated);
  void ShowItemById(const std::string& id, bool fade);
  // Moves on when the item on screen is no longer part of the playlist (folder switched off,
  // removed, or its file deleted).
  void EnsureCurrentPlayable();
  void OpenSettings();
  void SetAutostartReg(bool on);
  void UpdateRotationTimer();
  void UpdateTrayState();
  // Adds the tray icon, and retries on a timer when the shell is not ready yet: without the icon
  // there is no way to stop the wallpaper or to quit.
  void EnsureTrayIcon(HWND owner);
  void RetryTrayIcon();
  void UpdatePowerState();
  void ApplyEnabled(bool on);
  void RebuildPlaylist();
  void BroadcastSnapshot();
  // Sends the coalesced snapshot now (timer path) — one build per burst instead of one per event.
  void FlushSnapshot();
  // Arms a single merged "a thumbnail was written" notification (a scan writes one per file).
  void BroadcastThumb();
  void BroadcastEvent(const char* kind, const Json& data);
  Json BuildSnapshot();
  Json BuildPerf();
  Json BuildWelcome();
  void HandleIpc(int sessionId, const Json& msg);
  void HandleCommand(int sessionId, const std::string& name, const Json& args);
  void SaveConfig();
  // Coalesces the burst of writes a slider drag produces (one fsync + rename per 90 ms otherwise).
  void ScheduleSave();
  void PostEvent(std::function<void()> fn);
  void ImportFiles(const std::string& folderId, const std::vector<std::string>& utf8Files,
                   const std::string& mode, const std::string& conflict);
  void SaveUserWallpaperOnce();
  void RecoverWallpaperFromCrash();
  void RestoreUserWallpaper();
  void StartUiWatchdog();
  void StopUiWatchdog();

  HINSTANCE inst_ = nullptr;
  HWND hwnd_ = nullptr;
  UINT taskbarCreatedMsg_ = 0;
  bool shuttingDown_ = false;
  // Updated by every dispatched message; the watchdog thread reports when it stops changing.
  std::atomic<unsigned long long> uiTick_{0};
  std::atomic<unsigned> uiLastMsg_{0};
  std::thread uiWatchdog_;
  std::atomic<bool> uiWatchdogStop_{false};

  ConfigStore cfg_;
  D3dDevice d3d_;
  MonitorSet monitors_;
  WallMounter mounter_;
  std::unique_ptr<Library> library_;
  std::unique_ptr<Engine> engine_;
  std::unique_ptr<IpcServer> ipc_;
  std::unique_ptr<PowerMonitor> power_;
  // Declared after ipc_ on purpose: it is destroyed first, so an import still finishing during
  // teardown can never call BroadcastEvent() on an already destroyed IpcServer.
  std::unique_ptr<Importer> importer_;
  Playlist playlist_;
  Tray tray_;
  std::vector<std::unique_ptr<FolderWatcher>> watchers_;
  MediaCaps caps_;
  bool rotationPaused_ = false;
  std::string currentId_;
  UINT_PTR rotationTimer_ = 0;
  UINT_PTR perfTimer_ = 0;
  UINT_PTR saveTimer_ = 0;
  UINT_PTR snapshotTimer_ = 0;
  bool snapshotDirty_ = false;
  UINT_PTR thumbTimer_ = 0;
  int healthRetries_ = 0;  // 连续「父窗口丢失」次数，超限就停手，避免每 3 秒重建一次窗口
  bool appliedEnabled_ = false;      // last value pushed to the engine
  bool haveSavedWallpaper_ = false;  // we touched HKCU/desktop wallpaper -> must restore on exit
  std::wstring savedWallpaper_;
  ULONGLONG mountFailedAt_ = 0;  // GetTickCount64 of the last failed MountDesktop(); 0 = never
  int trayRetries_ = 0;          // failed NIM_ADD attempts since the last success
  UINT_PTR trayRetryTimer_ = 0;
};

}  // namespace tw
