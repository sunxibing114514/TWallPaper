#pragma once
#include <windows.h>

#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "common/json.h"

namespace tw {

// Duplex named-pipe server (Host side). Frames: 4-byte LE length + UTF-8 JSON.
class IpcServer {
 public:
  using MessageHandler = std::function<void(int sessionId, const Json& msg)>;
  using ConnectHandler = std::function<void(int sessionId, bool connected)>;
  ~IpcServer() { Stop(); }

  bool Start(MessageHandler onMessage, ConnectHandler onConnect);
  void Stop();
  void Send(int sessionId, const std::string& frame);
  void Broadcast(const std::string& frame);
  int sessionCount() const;

 private:
  struct Session {
    HANDLE pipe = nullptr;
    std::thread reader;
    std::mutex writeMu;
  };

  void AcceptLoop();
  void ReaderLoop(int id, std::shared_ptr<Session> session);
  void DropSession(int id);

  mutable std::mutex mu_;
  std::map<int, std::shared_ptr<Session>> sessions_;
  int nextId_ = 1;
  HANDLE listening_ = nullptr;
  std::thread accept_;
  MessageHandler onMessage_;
  ConnectHandler onConnect_;
  bool running_ = false;
};

}  // namespace tw
