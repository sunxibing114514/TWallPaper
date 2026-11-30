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
  void Stop();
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
