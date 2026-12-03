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

// A named-pipe instance in flight: the accept thread blocks in ConnectNamedPipe on it, and Stop()
// has to be able to abort that from the outside. Closing the handle is what aborts it, so ownership
// has to be explicit — both sides closing it would be a double close, and neither closing it leaves
// Stop() blocked forever.
struct Instance {
  HANDLE pipe = nullptr;
  std::atomic<bool> owner{true};  // true while the accept thread is still responsible for the handle
};

// Claim responsibility for closing the instance handle. Returns true when the caller is now the owner
// and must CloseHandle(inst->pipe). Only one side can win the exchange, which is what keeps a
// listen instance from being closed twice — or not at all — when Stop() races a connect.
bool ClaimInstance(std::shared_ptr<Instance>& inst) {
  return inst && inst->owner.exchange(false);
}

}  // namespace

bool IpcServer::Start(MessageHandler onMessage, ConnectHandler onConnect) {
  Stop();
  onMessage_ = std::move(onMessage);
  onConnect_ = std::move(onConnect);
  running_ = true;
  accept_ = std::thread([this] { AcceptLoop(); });
  return true;
}

void IpcServer::Stop() {
  running_ = false;
  // Deliberately NOT DisconnectNamedPipe() here. With an accept thread parked in ConnectNamedPipe and no
  // client coming, DisconnectNamedPipe blocks until that pending connect completes — which never
  // happens — and the previous version called it while holding mu_, so the accept thread could not even
  // reach its own "running_ is false" check. That is the whole reason 退出 hung: the shutdown trace
  // (host_app.cpp Shutdown) stops at "shutdown 5: power monitor stopped" on every run, i.e. inside
  // this function, and it reproduced on v1.0.4 too, so the flaw predates the 1.0.5 work.
  // Instead of cancelling: take the parked instance and close it. Closing a pipe aborts its pending
  // ConnectNamedPipe deterministically, which the CancelSynchronousIo loop below does not reliably do,
  // so the accept thread wakes, sees running_ == false and returns. No thread is ever detached and
  // nothing is closed twice: Instance::owner is the single arbiter of who closes the handle.
  {
    std::shared_ptr<Instance> inst;
    {
      std::lock_guard<std::mutex> lk(mu_);
      inst = listening_;
      listening_.reset();
    }
    if (inst) {
      if (ClaimInstance(inst)) {
        CloseHandle(inst->pipe);   // Stop() took it: the pending connect is aborted, nothing to accept
        inst->pipe = nullptr;
      }
    }
  }
  if (accept_.joinable()) {
    for (int i = 0; i < 100; ++i) {
      CancelSynchronousIo(accept_.native_handle());
      if (WaitForSingleObject(accept_.native_handle(), 20) == WAIT_OBJECT_0) break;
    }
    // Bounded as the last resort: even so, the UI thread must never be blocked here on the way out,
    // which is the same rule the importer and the render thread already follow.
    JoinOrDetach(accept_, "ipc accept");
  }

  std::map<int, std::shared_ptr<Session>> copy;
  {
    std::lock_guard<std::mutex> lk(mu_);
    copy.swap(sessions_);
  }
  for (auto& kv : copy) {
    auto& s = *kv.second;
    s.dead = true;
    if (s.stopEvent) SetEvent(s.stopEvent);
    if (s.pipe) CancelIoEx(s.pipe, nullptr);
    JoinOrDetach(s.reader, "ipc reader");
    JoinOrDetach(s.writer, "ipc writer");
    if (s.pipe) {
      CloseHandle(s.pipe);
      s.pipe = nullptr;
    }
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
    auto inst = std::make_shared<Instance>();
    inst->pipe = pipe;
    // Publish the instance so Stop() can abort this pending connect by claiming the handle. The
    // instance is published with owner=true, i.e. "the accept thread will close it"; whoever flips
    // that flag first closes it, so exactly one CloseHandle happens per instance.
    {
      std::lock_guard<std::mutex> lk(mu_);
      if (!running_) {
        inst->owner = false;
        CloseHandle(pipe);
        break;
      }
      listening_ = inst;
    }
    BOOL ok = ConnectNamedPipe(pipe, nullptr);
    DWORD err = ok ? 0 : GetLastError();
    // Losing the claim means Stop() closed the handle while we were parked in ConnectNamedPipe: the
    // wait was aborted, so there is nothing to accept.
    if (!ClaimInstance(inst)) break;
    if (!running_) {
      CloseHandle(pipe);
      break;
    }
    if (!ok && err != ERROR_PIPE_CONNECTED) {
      CloseHandle(pipe);
      continue;
    }
    // A client is attached. Hand the instance over to the session — DropSession closes it — and clear
    // the published slot in the same critical section, so Stop() can never see an instance that now
    // belongs to a live session and close it out from under the reader/writer threads.
    auto session = std::make_shared<Session>();
    session->pipe = pipe;
    session->writeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    session->stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    session->startEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    int id = 0;
    {
      std::lock_guard<std::mutex> lk(mu_);
      if (listening_ == inst) listening_.reset();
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
      if (session->pipe) CancelIoEx(session->pipe, nullptr);  // wake the reader so it cleans up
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
  if (s->pipe) CancelIoEx(s->pipe, nullptr);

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
  // Both threads are joined at this point, so nothing else can be using the handles. They are closed
  // under qMu because Send() signals writeEvent while holding that same lock.
  {
    std::lock_guard<std::mutex> lk(s->qMu);
    if (s->pipe) {
      CloseHandle(s->pipe);
      s->pipe = nullptr;
    }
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
  if (onConnect_) onConnect_(id, false);
  LOGI("ipc session %d closed", id);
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
