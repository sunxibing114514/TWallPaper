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
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (listening_) {
      // Unblocks ConnectNamedPipe in the accept thread.
      DisconnectNamedPipe(listening_);
      CloseHandle(listening_);
      listening_ = nullptr;
    }
  }
  if (accept_.joinable()) accept_.join();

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
    if (s.reader.joinable()) s.reader.join();
    if (s.writer.joinable()) s.writer.join();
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
    {
      std::lock_guard<std::mutex> lk(mu_);
      listening_ = pipe;
    }
    BOOL ok = ConnectNamedPipe(pipe, nullptr);
    DWORD err = ok ? 0 : GetLastError();
    {
      std::lock_guard<std::mutex> lk(mu_);
      listening_ = nullptr;
    }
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
    int id = 0;
    {
      std::lock_guard<std::mutex> lk(mu_);
      id = nextId_++;
      sessions_[id] = session;
    }
    LOGI("ipc session %d connected", id);
    if (onConnect_) onConnect_(id, true);
    session->writer = std::thread([this, id, session] { WriterLoop(id, session); });
    session->reader = std::thread([this, id, session] { ReaderLoop(id, session); });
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
  if (s->dead || !s->writeEvent) return;
  {
    std::lock_guard<std::mutex> lk(s->qMu);
    if (s->queue.size() >= kMaxQueuedFrames) s->queue.pop_front();  // keep the newest state
    s->queue.push_back(frame);
  }
  SetEvent(s->writeEvent);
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
