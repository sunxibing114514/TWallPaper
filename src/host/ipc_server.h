#pragma once
#include <windows.h>

#include <atomic>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "common/json.h"

namespace tw {

// Duplex named-pipe server (Host side). Frames: 4-byte LE length + UTF-8 JSON.
// Every session has its own writer thread: Broadcast() only enqueues, so a stalled or hung settings
// process can never block the Host's UI thread (which would freeze wallpaper rotation and the tray).
class IpcServer {
 public:
  using MessageHandler = std::function<void(int sessionId, const Json& msg)>;
  using ConnectHandler = std::function<void(int sessionId, bool connected)>;
  ~IpcServer() { Stop(); }

  bool Start(MessageHandler onMessage, ConnectHandler onConnect);
  void Stop();
  void Send(int sessionId, const std::string& frame);
  void Broadcast(const std::string& frame);
  // Same as Broadcast() but leaves one session out. The settings process already applied the edit
  // optimistically, so echoing its own patch back only costs a full config reparse per slider tick.
  void BroadcastExcept(int skipSessionId, const std::string& frame);
  int sessionCount() const;

 private:
  struct Session {
    // Read as a plain handle everywhere; stored/cleared through the atomic so the last thread out can
    // clear it without racing a read by the other thread.
    std::atomic<HANDLE> pipe{nullptr};
    std::thread reader;
    std::thread writer;
    HANDLE writeEvent = nullptr;
    HANDLE stopEvent = nullptr;
    // Released by the accept thread once `reader` has been assigned. The reader thread checks
    // `reader.joinable()` when it cleans up (DropSession), so it must not start before that member
    // holds it: a client that connects and immediately disconnects raced the assignment, which is UB
    // and can end in std::terminate (a joinable std::thread destroyed without join/detach).
    HANDLE startEvent = nullptr;
    std::mutex qMu;
    std::deque<std::string> queue;
    std::atomic<bool> dead{false};
    // Number of I/O threads still using this session (reader + writer). Whichever leaves last closes
    // the handles: a handle must never be closed while the other thread has an operation pending on
    // it, because CloseHandle blocks until that operation completes.
    std::atomic<int> ioUsers{2};
  };

  void AcceptLoop();
  void ReaderLoop(int id, std::shared_ptr<Session> session);
  void WriterLoop(int id, std::shared_ptr<Session> session);
  void DropSession(int id);
  // Called by each session thread as it exits; the last one closes the session's handles.
  void ReleaseSessionIo(std::shared_ptr<Session>& s);

  mutable std::mutex mu_;
  std::map<int, std::shared_ptr<Session>> sessions_;
  int nextId_ = 1;
  // No handle to the instance currently parked in ConnectNamedPipe is kept here on purpose. Stop()
  // must not close or disconnect it: closing a pipe instance that has a pending blocking
  // ConnectNamedPipe deadlocks inside CloseHandle, and DisconnectNamedPipe does the same, so a
  // shutdown would never finish. The accept thread creates, blocks in and closes every listen
  // instance itself; Stop() only interrupts the wait (CancelSynchronousIo) and then joins.
  std::thread accept_;
  MessageHandler onMessage_;
  ConnectHandler onConnect_;
  std::atomic<bool> running_{false};  // read by the accept/reader threads, written by Stop()
};

}  // namespace tw
