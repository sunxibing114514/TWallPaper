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

// Interrupt a thread that is blocked in a synchronous ConnectNamedPipe/ReadFile/WriteFile, then join
// it for a bounded time.
//
// Interrupting it this way is the only mechanism that works here. CancelIoEx only cancels overlapped
// (FILE_FLAG_OVERLAPPED) I/O and these pipes are deliberately synchronous. Closing the handle instead
// does not work either: CloseHandle blocks while an operation on that handle is still pending, which
// was measured twice - the UI thread froze inside CloseHandle for as long as the client kept its end
// open (7.5 s in one run, for ever in another). CancelSynchronousIo targets the thread that issued the
// call and aborts it. Detaching is the last resort: a thread that will not come back must not be
// allowed to block 退出.
void StopThread(std::thread& t, const char* what) {
  if (!t.joinable()) return;
  for (int i = 0; i < 25; ++i) {
    CancelSynchronousIo(t.native_handle());
    if (WaitForSingleObject(t.native_handle(), 20) == WAIT_OBJECT_0) {
      t.join();
      return;
    }
  }
  LOGW("%s still blocked on I/O after 500 ms; detaching it", what);
  t.detach();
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
  // Every step is logged. A shutdown that never finishes is far worse than one that is slow, and
  // "the log stops at such-and-such line" is the only diagnostic a wedged process can give us: this
  // trace is what located both shutdown hangs inside this function.
  LOGI("ipc stop: begin");
  running_ = false;

  // The accept thread owns every listen instance it creates: it blocks in ConnectNamedPipe on one and
  // closes it. Stop() must not close or disconnect that handle - closing a pipe instance that has a
  // pending blocking ConnectNamedPipe deadlocks inside CloseHandle, and DisconnectNamedPipe blocks the
  // same way. Interrupting the wait and letting the thread close its own handle is what works.
  StopThread(accept_, "ipc accept");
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
    // Wake both I/O threads first: a thread blocked in ReadFile/WriteFile has to be interrupted, and a
    // plain join would just wait for the client. The handles are closed by whichever thread leaves
    // last (ReleaseSessionIo), never from here, because closing a pipe with pending I/O blocks.
    StopThread(s.reader, "ipc reader");
    StopThread(s.writer, "ipc writer");
  }
  LOGI("ipc stop: done");
}

void IpcServer::ReleaseSessionIo(std::shared_ptr<Session>& s) {
  if (!s) return;
  if (s->ioUsers.fetch_sub(1) != 1) return;  // the other thread is still inside an I/O call
  // Last thread out: no I/O can still be pending on these handles, so closing them cannot block.
  std::lock_guard<std::mutex> lk(s->qMu);
  if (HANDLE h = s->pipe.exchange(nullptr)) CloseHandle(h);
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
    // Manual reset, not auto reset: BOTH session threads wait on this one event to learn that their
    // std::thread members are in place, and an auto-reset event would release exactly one of them and
    // leave the other blocked for the life of the session. (That is not hypothetical: with an
    // auto-reset event the reader never started, so the settings process could connect and receive the
    // welcome but every command it sent - including 退出 - was silently ignored.)
    session->startEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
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
    // Both members now hold their threads; only now may either thread reach DropSession(), which
    // reads session->reader. Signalling after the assignments closes that window.
    if (session->startEvent) SetEvent(session->startEvent);
  }
  if (sd) LocalFree(sd);
}

void IpcServer::WriterLoop(int id, std::shared_ptr<Session> session) {
  // Wait until both std::thread members hold their threads: on a write failure this thread interrupts
  // the reader, which means reading session->reader.
  {
    HANDLE waits[2] = {session->startEvent, session->stopEvent};
    if (waits[0] && waits[1]) WaitForMultipleObjects(2, waits, FALSE, INFINITE);
  }
  for (;;) {
    HANDLE waits[2] = {session->stopEvent, session->writeEvent};
    DWORD w = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
    if (w != WAIT_OBJECT_0 + 1) break;  // stop signalled, or a handle was closed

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
    if (session->dead || !session->pipe) break;
    if (frame.size() > kIpcMaxFrame) {
      // 超大帧（例如几万条媒体的 snapshot）只丢这一帧，不要连带断开整个会话，
      // 否则设置界面会陷入“连接-失败-重连”的死循环。
      LOGW("ipc frame too large (%zu bytes), skipped", frame.size());
      continue;
    }
    if (!IpcWriteFrame(session->pipe, frame)) {
      LOGW("ipc session %d: write failed, dropping", id);
      session->dead = true;
      // Wake the reader, which is blocked in ReadFile on the same client: closing the handle from here
      // would block inside CloseHandle, and CancelIoEx cannot cancel non-overlapped I/O.
      if (session->reader.joinable() && session->reader.get_id() != std::this_thread::get_id()) {
        CancelSynchronousIo(session->reader.native_handle());
      }
      break;
    }
  }
  ReleaseSessionIo(session);
}

void IpcServer::ReaderLoop(int id, std::shared_ptr<Session> session) {
  // Wait until the accept thread has stored this thread into session->reader (see its SetEvent), or
  // until the session is being torn down: DropSession() inspects that member, and touching it while it
  // is still being assigned is a data race that can end in std::terminate (a joinable std::thread
  // destroyed without join/detach).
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
  ReleaseSessionIo(session);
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
  // Called from one of the two session threads, so the peer is interrupted and joined here; this
  // thread must never join itself. Handles are closed by ReleaseSessionIo, from whichever thread
  // leaves last.
  const auto self = std::this_thread::get_id();
  std::thread* mine = nullptr;
  std::thread* peer = &s->reader;
  if (s->reader.joinable() && s->reader.get_id() == self) {
    mine = &s->reader;
    peer = &s->writer;
  } else if (s->writer.joinable() && s->writer.get_id() == self) {
    mine = &s->writer;
    peer = &s->reader;
  }
  if (peer->joinable()) StopThread(*peer, "ipc session peer thread");
  // The calling thread cannot join itself. Detaching it is not a nicety: this Session object is
  // destroyed as soon as the last thread releases its shared_ptr, and ~std::thread on a joinable
  // thread calls std::terminate - which aborted the Host on every normal session drop (0xC0000409,
  // FAST_FAIL_FATAL_APP_EXIT) until this detach was added back.
  if (mine) mine->detach();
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
  // Signal under qMu, the same lock ReleaseSessionIo closes the handles under: otherwise a send that
  // had just looked the session up could SetEvent a handle that was closed (and possibly recycled) in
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