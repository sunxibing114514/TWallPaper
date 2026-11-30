#pragma once
#include <windows.h>

#include <functional>
#include <mutex>
#include <string>
#include <thread>

#include "common/json.h"

namespace tw {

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

  HANDLE pipe_ = nullptr;
  std::thread reader_;
  std::mutex writeMu_;
  OnMessage onMessage_;
  OnConnection onConnection_;
};

}  // namespace tw
