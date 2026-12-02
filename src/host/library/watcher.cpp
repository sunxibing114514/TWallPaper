#include "watcher.h"

#include <algorithm>
#include <vector>

#include "common/log.h"
#include "common/util.h"

namespace tw {
namespace {
constexpr DWORD kBufSize = 64 * 1024;
constexpr DWORD kProbeTimeoutMs = 3000;  // then confirm accessibility once

// FILE_NOTIFY_INFORMATION is variable length; walk it safely.
void CollectNames(BYTE* base, DWORD bytes, std::vector<std::wstring>& out) {
  DWORD off = 0;
  while (off + sizeof(FILE_NOTIFY_INFORMATION) <= bytes) {
    auto* fni = reinterpret_cast<FILE_NOTIFY_INFORMATION*>(base + off);
    if (fni->FileNameLength == 0 || fni->FileNameLength > 32768) break;
    out.emplace_back(fni->FileName, fni->FileNameLength / sizeof(wchar_t));
    if (fni->NextEntryOffset == 0) break;
    off += fni->NextEntryOffset;
    if (off >= bytes) break;
  }
}
}  // namespace

bool FolderWatcher::Start(std::string folderId, std::wstring path, int debounceMs, Callback cb) {
  if (!Stop()) {
    // The previous reader thread is wedged; reusing this object would hand it a second thread.
    LOGE("watcher restart refused, previous thread is stuck: %s", Narrow(path).c_str());
    return false;
  }
  folderId_ = std::move(folderId);
  path_ = std::move(path);
  debounceMs_ = std::clamp(debounceMs, 200, 5000);
  cb_ = std::move(cb);

  dir_ = CreateFileW(path_.c_str(), FILE_LIST_DIRECTORY,
                     FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                     FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr);
  if (dir_ == INVALID_HANDLE_VALUE) {
    dir_ = nullptr;
    LOGE("watch open failed: %s", Narrow(path_).c_str());
    return false;
  }
  ioEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  stopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  running_ = true;
  thread_ = CreateThread(nullptr, 256 * 1024, &FolderWatcher::Thunk, this, 0, nullptr);
  if (!thread_) {
    Stop();
    return false;
  }
  return true;
}

bool FolderWatcher::Stop() {
  running_ = false;
  if (stopEvent_) SetEvent(stopEvent_);
  if (dir_ && dir_ != INVALID_HANDLE_VALUE) CancelIoEx(dir_, nullptr);
  // Always reap the thread handle, even when the worker already exited on its own (unreachable
  // folder): otherwise every such folder leaked one handle.
  bool exited = true;
  if (thread_) {
    exited = WaitForSingleObject(thread_, 400) == WAIT_OBJECT_0;
    CloseHandle(thread_);  // closing a thread handle never disturbs the running thread
    thread_ = nullptr;
  }
  if (!exited) {
    // Still inside ReadDirectoryChangesW or a DirExists() on a dead share. Closing dir_/ioEvent_
    // under it is a use-after-close (the handle number is recycled and the thread signals a foreign
    // object), so the handles are left to the process and the watcher itself is abandoned.
    LOGW("watcher thread did not stop; abandoning %s", Narrow(path_).c_str());
    dir_ = nullptr;
    ioEvent_ = nullptr;
    stopEvent_ = nullptr;
    return false;
  }
  if (dir_) {
    CloseHandle(dir_);
    dir_ = nullptr;
  }
  if (ioEvent_) {
    CloseHandle(ioEvent_);
    ioEvent_ = nullptr;
  }
  if (stopEvent_) {
    CloseHandle(stopEvent_);
    stopEvent_ = nullptr;
  }
  return true;
}

DWORD WINAPI FolderWatcher::Thunk(LPVOID p) {
  static_cast<FolderWatcher*>(p)->Run();
  return 0;
}

void FolderWatcher::Run() {
  std::vector<BYTE> buf(kBufSize);
  OVERLAPPED ov{};
  ov.hEvent = ioEvent_;
  std::vector<std::wstring> pending;
  ULONGLONG due = 0;

  auto emit = [&](bool unreachable) {
    if (cb_ && (!pending.empty() || unreachable)) {
      std::vector<std::wstring> full;
      full.reserve(pending.size());
      for (auto& n : pending) full.push_back(JoinPath(path_, n));
      cb_(folderId_, std::move(full), unreachable);
    }
    pending.clear();
    due = 0;
  };

  while (running_) {
    ResetEvent(ioEvent_);
    ov.Offset = 0;
    ov.OffsetHigh = 0;
    ov.Internal = 0;
    if (!ReadDirectoryChangesW(dir_, buf.data(), kBufSize, TRUE,
                               FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME |
                                   FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE |
                                   FILE_NOTIFY_CHANGE_CREATION,
                               nullptr, &ov, nullptr)) {
      LOGW("ReadDirectoryChangesW failed %lu for %s", GetLastError(),
           Narrow(path_).c_str());
      emit(true);
      break;
    }

    DWORD waitMs = due ? (DWORD)std::max<LONGLONG>(0, (LONGLONG)(due - GetTickCount64())) : kProbeTimeoutMs;
    HANDLE waits[2] = {stopEvent_, ioEvent_};
    DWORD w = WaitForMultipleObjects(2, waits, FALSE, waitMs);

    if (w == WAIT_OBJECT_0) break;  // stop
    if (w == WAIT_OBJECT_0 + 1) {
      DWORD bytes = 0;
      if (!GetOverlappedResult(dir_, &ov, &bytes, FALSE)) {
        DWORD e = GetLastError();
        if (e == ERROR_OPERATION_ABORTED) break;
        LOGW("watch io error %lu on %s", e, Narrow(path_).c_str());
        emit(true);
        break;
      }
      CollectNames(buf.data(), bytes, pending);
      due = GetTickCount64() + debounceMs_;
      continue;
    }
    // Timeout: either debounce expired, or the 3s accessibility probe is due.
    if (due && GetTickCount64() >= due) {
      emit(false);
      continue;
    }
    if (!due) {
      if (!DirExists(path_)) {
        LOGW("watch target gone: %s", Narrow(path_).c_str());
        emit(true);
        break;
      }
      // Directory still there but silent: just keep waiting (no rescan, no retry storm).
    }
  }
  emit(false);
  running_ = false;
}

}  // namespace tw
