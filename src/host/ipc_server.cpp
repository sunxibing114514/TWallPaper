#include "ipc_server.h"

#include <sddl.h>

#include "common/ipc.h"
#include "common/log.h"
#include "common/util.h"

namespace tw {
namespace {

std::wstring PipeSecurityDescriptor() {
  // Owner + full control for the current user only; remote clients are rejected by the flags.
  return L"D:(A;;GA;;;IU)(A;;GA;;;SY)";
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
    copy = sessions_;
    sessions_.clear();
  }
  for (auto& kv : copy) {
    if (kv.second->pipe) {
      CancelIoEx(kv.second->pipe, nullptr);
      CloseHandle(kv.second->pipe);
      kv.second->pipe = nullptr;
    }
    if (kv.second->reader.joinable()) kv.second->reader.join();
  }
}

void IpcServer::AcceptLoop() {
  const std::wstring name = IpcPipeName();
  SECURITY_ATTRIBUTES sa{};
  sa.nLength = sizeof(sa);
  PSECURITY_DESCRIPTOR sd = nullptr;
  std::wstring sddl = PipeSecurityDescriptor();
  if (ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &sd,
                                                           nullptr)) {
    sa.lpSecurityDescriptor = sd;
  }
  while (running_) {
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
    int id = 0;
    {
      std::lock_guard<std::mutex> lk(mu_);
      id = nextId_++;
      sessions_[id] = session;
    }
    LOGI("ipc session %d connected", id);
    if (onConnect_) onConnect_(id, true);
    session->reader = std::thread([this, id, session] { ReaderLoop(id, session); });
  }
  if (sd) LocalFree(sd);
}

void IpcServer::ReaderLoop(int id, std::shared_ptr<Session> session) {
  std::string frame;
  while (running_ && session->pipe && IpcReadFrame(session->pipe, frame)) {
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
  if (s->pipe) {
    CloseHandle(s->pipe);
    s->pipe = nullptr;
  }
  if (s->reader.joinable() && s->reader.get_id() != std::this_thread::get_id())
    s->reader.detach();  // we are inside the reader thread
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
  std::lock_guard<std::mutex> wl(s->writeMu);
  if (s->pipe) IpcWriteFrame(s->pipe, frame);
}

void IpcServer::Broadcast(const std::string& frame) {
  std::map<int, std::shared_ptr<Session>> copy;
  {
    std::lock_guard<std::mutex> lk(mu_);
    copy = sessions_;
  }
  for (auto& kv : copy) Send(kv.first, frame);
}

int IpcServer::sessionCount() const {
  std::lock_guard<std::mutex> lk(mu_);
  return (int)sessions_.size();
}

}  // namespace tw
