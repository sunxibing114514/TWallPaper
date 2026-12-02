#pragma once
#include <windows.h>

#include <functional>
#include <string>
#include <vector>

namespace tw {

// ReadDirectoryChangesW + OVERLAPPED + debounce. No polling anywhere.
class FolderWatcher {
 public:
  using Callback = std::function<void(const std::string& folderId, std::vector<std::wstring> paths,
                                      bool unreachable)>;
  ~FolderWatcher() { Stop(); }

  bool Start(std::string folderId, std::wstring path, int debounceMs, Callback cb);
  // False when the reader thread could not be stopped inside its bound (a dead network share can sit
  // in ReadDirectoryChangesW/DirExists for many seconds). The handles and the object must then be
  // left alone — the caller abandons it instead of deleting a thread's owner out from under it.
  bool Stop();
  bool alive() const { return running_; }
  const std::string& folderId() const { return folderId_; }

 private:
  static DWORD WINAPI Thunk(LPVOID);
  void Run();

  std::string folderId_;
  std::wstring path_;
  int debounceMs_ = 800;
  Callback cb_;
  HANDLE dir_ = nullptr;
  HANDLE ioEvent_ = nullptr;
  HANDLE stopEvent_ = nullptr;
  HANDLE thread_ = nullptr;
  volatile bool running_ = false;
};

}  // namespace tw
