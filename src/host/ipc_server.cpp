#include "ipc_server.h"

#include <sddl.h>

#include "common/ipc.h"
#include "common/log.h"
#include "common/util.h"

namespace tw {
namespace {

// Full control for the current user + SYSTEM only. "IU" (any interactive user) would let a second
// logged-in account drive our Host.
std::wstring PipeSddl() {
  std::wstring sid = L"IU";
  HANDLE token = nullptr;
  if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
    DWORD len = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &len);
    if (len) {
      std::string buf(len, '\0');
      if (GetTokenInformation(token, TokenUser, buf.data(), len, &len)) {
        auto* user = reinterpret_cast<TOKEN_USER*>(buf.data());
        LPWSTR s = nullptr;
        if (ConvertSidToStringSidW(user->User.Sid, &s) && s) {
          sid = s;
          LocalFree(s);
        }
      }
    }
    CloseHandle(token);
  }
  return L"D:(A;;GA;;;" + sid + L")(A;;GA;;;SY)";
}

constexpr size_t kMaxQueuedFrames = 512;
// Two threads per session: an unbounded number of local connections is a trivial way to exhaust the
// Host's handles and threads. The settings process uses exactly one, plus one while reconnecting.
constexpr int kMaxSessions = 8;

// Join a worker for a bounded time, then detach it. Used only on the shutdown path, where blocking the
// UI thread indefinitely is worse than letting the OS reclaim a thread that is stuck inside a blocking
// pipe call: this is what kept "退出" from ever finishing.
void JoinOrDetach(std::thread& t, const char* what) {
  if (!t.joinable()) return;
  if (WaitForSingleObject(t.native_handle(), 1500) == WAIT_OBJECT_0) {
    t.join();
    return;
  }
  LOGW("%s thread still running after 1.5 s; detaching it for process exit", what);
  t.detach();
}

}  // namespace

// Closing a handle that another thread is blocked in a synchronous ReadFile/WriteFile on is the only
// thing that reliably wakes that thread: CancelIoEx does not cancel non-overlapped I/O, and waiting
// for the client to go away is not an option when the client is our own settings window, which is
// sitting there waiting for the answer we are about to send. Returns the handle that was closed, or
// nullptr when the session had already been torn down.
HANDLE IpcServer::ClosePipeIfOwned(std::shared_ptr<Session>& s) {
  if (!s) return nullptr;
  HANDLE h = s->pipe.exchange(nullptr);
  if (h) CloseHandle(h);
  return h;
}

bool IpcServer::Start(MessageHandler onMessage, ConnectHandler onConnect) {
  Stop();
  onMessage_ = std::move(onMessage);
  onConnect_ = std::move(onConnect);
  running_ = true;
  accept_ = std::thread([this] { AcceptLoop(); });
  return true;
}

void IpcServer::Stop() {
  // Every step is logged. A shutdown that never finishes is far worse than one that is slow, and
  // "the log stops at such-and-such line" is the only diagnostic a wedged process can give us: this
  // trace is what located the hang inside this function in the first place.
  LOGI("ipc stop: begin");
  running_ = false;
  // The accept thread owns every listen instance it creates: it blocks in ConnectNamedPipe on one and
  // closes it. Stop() must not close or disconnect that handle. Closing a pipe instance that has a
  // pending blocking ConnectNamedPipe deadlocks inside CloseHandle (measured: the log stops at
  // "ipc stop: begin" and the process is still alive half a minute later), and DisconnectNamedPipe()
  // blocks the same way. The only thing that works is interrupting the wait and letting the thread
  // close its own handle.
  if (accept_.joinable()) {
    for (int i = 0; i < 100; ++i) {
      CancelSynchronousIo(accept_.native_handle());
      if (WaitForSingleObject(accept_.native_handle(), 20) == WAIT_OBJECT_0) break;
    }
    // Bounded as the last resort: even so, the UI thread must never be blocked here on the way out,
    // which is the same rule the importer and the render thread already follow.
    JoinOrDetach(accept_, "ipc accept");
  }
  LOGI("ipc stop: accept thread joined");
  std::map<int, std::shared_ptr<Session>> copy;
  {
    std::lock_guard<std::mutex> lk(mu_);
    copy.swap(sessions_);
  }
  LOGI("ipc stop: tearing down %zu session(s)", copy.size());
  for (auto& kv : copy) {
    auto& s = *kv.second;
    LOGI("ipc stop: session %d (reader=%d writer=%d)", kv.first, (int)s.reader.joinable(),
         (int)s.writer.joinable());
    s.dead = true;
    if (s.stopEvent) SetEvent(s.stopEvent);
    // Close the pipe first: a thread blocked in a synchronous ReadFile/WriteFile on it only wakes when
    // the handle goes away, and CancelIoEx cannot cancel non-overlapped I/O. The reader then unwinds
    // through DropSession(), which finds pipe already null and closes nothing twice.
    ClosePipeIfOwned(kv.second);
    JoinOrDetach(s.reader, "ipc reader");
    JoinOrDetach(s.writer, "ipc writer");
    if (s.writeEvent) {
      CloseHandle(s.writeEvent);
      s.writeEvent = nullptr;
    }
    if (s.stopEvent) {
      CloseHandle(s.stopEvent);
      s.stopEvent = nullptr;
    }
    if (s.startEvent) {
      CloseHandle(s.startEvent);
      s.startEvent = nullptr;
    }
  }
  LOGI("ipc stop: done");
}

void IpcServer::AcceptLoop() {
  const std::wstring name = IpcPipeName();
  SECURITY_ATTRIBUTES sa{};
  sa.nLength = sizeof(sa);
  PSECURITY_DESCRIPTOR sd = nullptr;
  std::wstring sddl = PipeSddl();
  if (ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &sd,
                                                           nullptr)) {
    sa.lpSecurityDescriptor = sd;
  }
  bool refusedLogged = false;
  while (running_) {
    if (sessionCount() >= kMaxSessions) {
      // Back off instead of creating a pipe nobody may use: clients get ERROR_PIPE_BUSY and the
      // settings panel retries, while a flood of connections cannot multiply our threads.
      if (!refusedLogged) {
        LOGW("ipc session limit reached (%d), refusing new connections", kMaxSessions);
        refusedLogged = true;
      }
      Sleep(200);
      continue;
    }
    refusedLogged = false;
    HANDLE pipe = CreateNamedPipeW(
        name.c_str(), PIPE_ACCESS_DUPLEX,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
        PIPE_UNLIMITED_INSTANCES, 64 * 1024, 64 * 1024, 0, sd ? &sa : nullptr);
    if (pipe == INVALID_HANDLE_VALUE) {
      LOGE("CreateNamedPipe failed %lu", GetLastError());
      Sleep(500);  // only on hard failure; not a polling loop for state
      continue;
    }
    // This instance belongs to this thread from CreateNamedPipeW to its CloseHandle; Stop() never
    // touches it (see Stop()). The session is registered before its threads start, and running_ is
    // re-checked under the lock so that a Stop() which swapped the session map in between cannot
    // leave a session behind that nobody will ever tear down.
    BOOL ok = ConnectNamedPipe(pipe, nullptr);
    DWORD err = ok ? 0 : GetLastError();
    if (!running_) {
      CloseHandle(pipe);
      break;
    }
    if (!ok && err != ERROR_PIPE_CONNECTED) {
      CloseHandle(pipe);
      continue;
    }
    auto session = std::make_shared<Session>();
    session->pipe = pipe;
    session->writeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    session->stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    session->startEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    int id = 0;
    {
      std::lock_guard<std::mutex> lk(mu_);
      if (!running_) {
        CloseHandle(pipe);
        break;
      }
      id = nextId_++;
      sessions_[id] = session;
    }
    LOGI("ipc session %d connected", id);
    if (onConnect_) onConnect_(id, true);
    session->writer = std::thread([this, id, session] { WriterLoop(id, session); });
    session->reader = std::thread([this, id, session] { ReaderLoop(id, session); });
    // Both members now hold their threads; only now may the reader reach DropSession(), which reads
    // session->reader.joinable(). Signalling after the assignments closes that window.
    if (session->startEvent) SetEvent(session->startEvent);
  }
  if (sd) LocalFree(sd);
}

void IpcServer::WriterLoop(int id, std::shared_ptr<Session> session) {
  for (;;) {
    HANDLE waits[2] = {session->stopEvent, session->writeEvent};
    DWORD w = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
    if (w == WAIT_OBJECT_0) return;  // stop
    if (w != WAIT_OBJECT_0 + 1) return;

    std::string frame;
    bool have = false;
    {
      std::lock_guard<std::mutex> lk(session->qMu);
      if (!session->queue.empty()) {
        frame = std::move(session->queue.front());
        session->queue.pop_front();
        have = true;
      }
    }
    if (!have) continue;
    if (session->dead || !session->pipe) return;
    if (frame.size() > kIpcMaxFrame) {
      // 超大帧（例如几万条媒体的 snapshot）只丢这一帧，不要连带断开整个会话，
      // 否则设置界面会陷入“连接-失败-重连”的死循环。
      LOGW("ipc frame too large (%zu bytes), skipped", frame.size());
      continue;
    }
    if (!IpcWriteFrame(session->pipe, frame)) {
      LOGW("ipc session %d: write failed, dropping", id);
      session->dead = true;
      // Close the pipe to wake the reader: it is blocked in ReadFile on this same handle, and
      // CancelIoEx cannot cancel non-overlapped I/O, so it would have waited for the client forever.
      HANDLE h = session->pipe.exchange(nullptr);
      if (h) CloseHandle(h);
      return;
    }
  }
}

void IpcServer::ReaderLoop(int id, std::shared_ptr<Session> session) {
  // Wait until the accept thread has stored this thread into session->reader (see its SetEvent), or
  // until the session is being torn down: DropSession() inspects that member, and touching it while it
  // is still being assigned is a data race that can end in std::terminate.
  {
    HANDLE waits[2] = {session->startEvent, session->stopEvent};
    if (waits[0] && waits[1]) WaitForMultipleObjects(2, waits, FALSE, INFINITE);
  }
  std::string frame;
  while (running_ && !session->dead && session->pipe && IpcReadFrame(session->pipe, frame)) {
    Json msg;
    if (!IpcParse(frame, msg)) {
      LOGW("ipc session %d: bad frame (%zu bytes)", id, frame.size());
      continue;
    }
    if (msg["type"].AsString() == "ping") {
      Send(id, IpcMake("pong", Json::MakeObject()));
      continue;
    }
    if (onMessage_) onMessage_(id, msg);
  }
  DropSession(id);
}

void IpcServer::DropSession(int id) {
  std::shared_ptr<Session> s;
  {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = sessions_.find(id);
    if (it == sessions_.end()) return;
    s = it->second;
    sessions_.erase(it);
  }
s->dead = true;
  if (s->stopEvent) SetEvent(s->stopEvent);
  // Take the pipe before joining: a reader or writer blocked in a synchronous ReadFile/WriteFile on it
  // only wakes when the handle is closed, and CancelIoEx cannot cancel non-overlapped I/O. If Stop()
  // already took it, the interrupted threads are joined here instead.
  const bool pipeTakenByStop = !ClosePipeIfOwned(s);
  {
    std::lock_guard<std::mutex> lk(s->qMu);
    if (s->writeEvent) {
      CloseHandle(s->writeEvent);
      s->writeEvent = nullptr;
    }
    if (s->stopEvent) {
      CloseHandle(s->stopEvent);
      s->stopEvent = nullptr;
    }
    if (s->startEvent) {
      CloseHandle(s->startEvent);
      s->startEvent = nullptr;
    }
  }
  const bool inReader = s->reader.joinable() && s->reader.get_id() == std::this_thread::get_id();
  if (s->reader.joinable()) {
    if (inReader)
      s->reader.detach();
    else
      s->reader.join();
  }
  if (s->writer.joinable()) {
    if (s->writer.get_id() == std::this_thread::get_id())
      s->writer.detach();
    else
      s->writer.join();
  }
  if (!pipeTakenByStop) LOGI("ipc session %d closed", id);
  else LOGI("ipc session %d closed by Stop", id);
}

void IpcServer::Send(int sessionId, const std::string& frame) {
  std::shared_ptr<Session> s;
  {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = sessions_.find(sessionId);
    if (it == sessions_.end()) return;
    s = it->second;
  }
  // Signal under qMu, the same lock DropSession closes the handle under: otherwise a send that had
  // just looked the session up could SetEvent a handle that was closed (and possibly recycled) in
  // between, i.e. signal some unrelated object in this or another process.
  {
    std::lock_guard<std::mutex> lk(s->qMu);
    if (s->dead || !s->writeEvent) return;
    if (s->queue.size() >= kMaxQueuedFrames) s->queue.pop_front();  // keep the newest state
    s->queue.push_back(frame);
    SetEvent(s->writeEvent);
  }
}

void IpcServer::Broadcast(const std::string& frame) { BroadcastExcept(-1, frame); }

void IpcServer::BroadcastExcept(int skipSessionId, const std::string& frame) {
  std::map<int, std::shared_ptr<Session>> copy;
  {
    std::lock_guard<std::mutex> lk(mu_);
    copy = sessions_;
  }
  for (auto& kv : copy) {
    if (kv.first == skipSessionId) continue;
    Send(kv.first, frame);
  }
}

int IpcServer::sessionCount() const {
  std::lock_guard<std::mutex> lk(mu_);
  return (int)sessions_.size();
}

}  // namespace tw
