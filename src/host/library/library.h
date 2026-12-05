#pragma once
#include <windows.h>

#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "common/config.h"

namespace tw {

struct MediaItem {
  std::string id;
  std::string folderId;
  std::wstring path;
  std::wstring name;
  bool isVideo = false;
  bool isScene = false;
  bool enabled = true;
  bool missing = false;
  bool unsupported = false;
  uint64_t size = 0;
  FILETIME mtime{};
};

enum class FolderState { Ok = 0, Missing, Unreachable };
const char* FolderStateName(FolderState s);

struct FolderStatus {
  std::string id;
  FolderState state = FolderState::Ok;
  size_t items = 0;
};

class Library {
 public:
  using Notify = std::function<void(const std::string& kind)>;

  Library(ConfigStore& cfg, Notify notify);
  ~Library();

  void Start();
  bool Stop();  // false when the worker could not be stopped; the caller must leak this object
  void RescanAsync();                            // full rescan (all enabled folders)
  void RescanFolderAsync(const std::string& id);  // one folder
  void OnFileChanged(const std::string& folderId, const std::vector<std::wstring>& paths);
  void MarkFolderState(const std::string& folderId, FolderState st);
  // Re-applies per-item enable/disable from the config. Item state used to be refreshed only on a
  // rescan, so flipping a switch in the grid had no effect until the library was scanned again.
  void RefreshConfig();

  std::vector<MediaItem> Snapshot() const;
  std::vector<FolderStatus> FolderStatuses() const;
  bool Find(const std::string& id, MediaItem* out) const;
  size_t Count() const;

  std::wstring ThumbPathFor(const MediaItem&) const;
  bool HasThumb(const MediaItem&) const;
  void RequestThumb(const MediaItem& it);
  void PruneThumbCache();

  static std::string DominantColor(const std::wstring& imagePath);

 private:
  void WorkerLoop();
  void ScanFolder(const FolderCfg& f);
  void GenerateThumb(const MediaItem& it);
  void ApplyConfigItems();
  void PushTask(std::function<void()> task);

  ConfigStore& cfg_;
  Notify notify_;
  mutable std::mutex mu_;
  std::vector<MediaItem> items_;
  std::vector<FolderStatus> statuses_;
  std::vector<std::function<void()>> tasks_;
  std::thread worker_;
  HANDLE wake_ = nullptr;
  HANDLE stop_ = nullptr;
  // Both are touched by the UI thread (Start/Stop/PushTask) and by the worker (WorkerLoop's wait and
  // exit paths). Plain bools here raced: Stop() wrote running_ while PushTask read it under the lock,
  // and the worker's "stop signalled" check could miss the update entirely.
  std::atomic<bool> running_{false};
  // Set once the bounded stop gave up and detached the worker. The worker is still alive and still
  // owns this object's members, so the caller must never free it — and a second Stop() must keep
  // reporting failure instead of "stopped".
  std::atomic<bool> abandoned_{false};
};

}  // namespace tw
