#pragma once
#include <windows.h>

#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

#include "common/json.h"

namespace tw {

// Frames are handed to a writer thread instead of being written by the caller. WriteFile on a
// blocking pipe has no timeout: when the Host is busy (or gone but not yet detected) the 64 KB pipe
// buffer fills and the caller — the settings UI thread — blocks inside the click handler until the
// Host reads again. That is exactly the "the window is frozen" state.
class IpcClient {
 public:
  using OnMessage = std::function<void(const Json&)>;
  using OnConnection = std::function<void(bool)>;
  ~IpcClient() { Close(); }

  bool Connect(int attachPid, OnMessage onMessage, OnConnection onConnection);
  void Close();
  bool connected() const { return pipe_ != nullptr; }
  void Send(const std::string& frame);
  void Command(const char* name, const Json& args);
  void Patch(const Json& patches);
  void Hello();

 private:
  void ReaderLoop();
  void WriterLoop(int gen);

  HANDLE pipe_ = nullptr;
  std::thread reader_;
  std::thread writer_;
  // Guards the queue, pipe_ and closing_. Separate from writeMu_ so Send() never waits for a WriteFile.
  std::mutex mu_;
  std::mutex writeMu_;
  std::deque<std::string> queue_;
  HANDLE writeEvent_ = nullptr;
  HANDLE stopEvent_ = nullptr;
  bool closing_ = false;
  int gen_ = 0;  // bumped per connection: an abandoned writer thread must not serve the next pipe
  OnMessage onMessage_;
  OnConnection onConnection_;
};

}  // namespace tw
