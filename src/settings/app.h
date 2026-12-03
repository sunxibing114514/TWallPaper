#pragma once
#include <windows.h>
#include <shellapi.h>

#include <d2d1.h>
#include <dwrite.h>
#include <wincodec.h>

#include <atomic>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include "common/json.h"
#include "common/raii.h"
#include "ipc_client.h"
#include "pages.h"
#include "theme.h"
#include "ui.h"

namespace tw {

class App {
 public:
  int Run(HINSTANCE inst, int attachPid);
  ~App();

 private:
  static LRESULT CALLBACK WndProc(HWND, UINT, WPARAM, LPARAM);
  LRESULT Handle(HWND, UINT, WPARAM, LPARAM);

  bool InitGraphics();
  bool EnsureTarget(const RECT& rc);  // (re)create the D2D target after device loss / DPI change
  void Paint();
  void DrawRail(Ui& ui, float w, float h);
  float DrawContent(Ui& ui, float x, float y, float w);
  void RebuildPalette();
  void OnSnapshot(Json& msg);  // non-const: the payload is moved into state_.snapshot
  void OnConfigOnly(const Json& cfgJson);  // light update for scalar edits (no item list)
  void OnEvent(const Json& msg);
  void SendPatch(const Json& patches);
  void FlushPatches();
  void ApplyLocalPatch(const Json& patches);  // optimistic update so sliders never snap back
  void ReleaseThumbs();
  void ConnectToHost();
  void Command(const char* name, Json args);
  void Toast(const std::wstring& text);
  ID2D1Bitmap* Thumb(const std::wstring& path);
  void StartThumbWorker();
  void StopThumbWorker();
  void OnThumbsDecoded();  // uploads freshly decoded pixels to the D2D target
  std::wstring PickFolder();
  std::vector<std::wstring> PickFiles();
  void OnDrop(HDROP drop);
  void RequestClose();
  void PerformClose();  // runs from the message loop, never from inside the paint pass
  void KickAnimation();
  void BringToFront();  // an existing window is re-activated instead of spawning a duplicate
  void ConsumeInput();  // one-shot mouse flags are cleared exactly once per paint
  // Coalesces repaint requests. A mouse move used to invalidate unconditionally, so a fast move
  // queued paints back to back and the whole page was re-laid-out for each one; the window then spent
  // its time painting instead of handling the next click.
  void RequestRepaint();
  void StartWatchdog();
  void StopWatchdog();

  HWND hwnd_ = nullptr;
  HINSTANCE inst_ = nullptr;
  ComPtr<ID2D1Factory> d2d_;
  ComPtr<ID2D1HwndRenderTarget> rt_;
  ComPtr<IDWriteFactory> dw_;
  ComPtr<IWICImagingFactory> wic_;
  Ui ui_;
  Palette pal_{};
  SettingsState state_;
  Actions actions_;
  IpcClient ipc_;
  int page_ = kPageLibrary;
  float scroll_ = 0;
  float contentH_ = 0;
  float scale_ = 1.0f;
  UINT dpi_ = 96;
  int targetRetries_ = 0;  // consecutive D2DERR_RECREATE_TARGET hits (stop repaint storms)
  Input input_{};
  ULONGLONG lastInput_ = 0;
  bool animating_ = false;
  // A paint pass is in progress. Modal dialogs (folder picker, confirm) and the close button are
  // reached from inside the pass, and their message loops dispatch WM_PAINT again: without this a
  // nested pass would call BeginDraw twice on the same target and empty the clip stack under the
  // outer frame, which left the window blank until the next resize.
  bool painting_ = false;
  bool closeRequested_ = false;
  // Host frames that arrived while a modal dialog (opened from inside the paint pass) was pumping
  // messages. Applying a snapshot there would rebuild state_.cfg while a page is iterating it.
  std::vector<std::string> deferredIpc_;
  bool deferredThumbs_ = false;
  void DrainDeferred();
  void ApplyIpcText(const std::string& text);
  bool dragging_ = false;
  POINT dragStart_{};
  RECT dragRect_{};
  std::map<std::wstring, ID2D1Bitmap*> thumbs_;
  std::vector<std::wstring> thumbOrder_;  // FIFO eviction order (bounded cache)
  // Decoding runs on a worker thread: WIC decode of a 4K photo takes tens of milliseconds and was
  // previously done inside Paint(), which froze the window on every scroll and every first click.
  std::thread thumbThread_;
  std::mutex thumbMu_;
  std::deque<std::wstring> thumbQueue_;
  std::unordered_set<std::wstring> thumbQueued_;
  std::map<std::wstring, std::vector<BYTE>> thumbPixels_;  // path -> BGRA, guarded by thumbMu_
  std::map<std::wstring, D2D1_SIZE_U> thumbPixelSize_;
  std::vector<std::wstring> thumbFailed_;
  std::atomic<bool> thumbStop_{false};
  Json pendingPatches_;
  UINT_PTR patchTimer_ = 0;
  UINT_PTR repaintTimer_ = 0;
  UINT_PTR thumbSweepTimer_ = 0;
  UINT_PTR recreateTimer_ = 0;
  ULONGLONG lastPaintAt_ = 0;
  ULONGLONG lastPatchSent_ = 0;
  std::wstring pendingToast_;
  ULONGLONG toastUntil_ = 0;
  bool closeAfterQuit_ = false;
  int attachPid_ = 0;
  // Set by the deferred folder picker, consumed by the next snapshot: the Host assigns the folder
  // id, so the page cannot be switched until the config that carries it has landed.
  std::string pendingFolderPath_;
  ULONGLONG pendingFolderAt_ = 0;  // when the pick happened; the wait is abandoned after a few s
  // A timer cannot report a stuck UI thread; this watchdog runs outside it and logs which message
  // never came back, so a "卡死" report points at a specific handler instead of a guess.
  std::atomic<unsigned long long> uiTick_{0};
  std::atomic<unsigned> uiLastMsg_{0};
  std::thread watchdog_;
  std::atomic<bool> watchdogStop_{false};
};

}  // namespace tw
