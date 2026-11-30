#include "ipc_client.h"

#include "common/ipc.h"
#include "common/log.h"

namespace tw {

bool IpcClient::Connect(int, OnMessage onMessage, OnConnection onConnection) {
  Close();
  onMessage_ = std::move(onMessage);
  onConnection_ = std::move(onConnection);
  const std::wstring name = IpcPipeName();
  HANDLE pipe = INVALID_HANDLE_VALUE;
  // 6 x 250 ms: a hung Host must not freeze our UI thread for seconds on every retry.
  for (int attempt = 0; attempt < 6; ++attempt) {
    pipe = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0,
                       nullptr);
    if (pipe != INVALID_HANDLE_VALUE) break;
    if (GetLastError() != ERROR_PIPE_BUSY) break;
    if (!WaitNamedPipeW(name.c_str(), 250)) break;
  }
  if (pipe == INVALID_HANDLE_VALUE) {
    LOGW("ipc connect failed %lu", GetLastError());
    if (onConnection_) onConnection_(false);
    return false;
  }
  pipe_ = pipe;
  DWORD mode = PIPE_READMODE_BYTE;
  SetNamedPipeHandleState(pipe_, &mode, nullptr, nullptr);
  reader_ = std::thread([this] { ReaderLoop(); });
  if (onConnection_) onConnection_(true);
  Hello();
  return true;
}

void IpcClient::Close() {
  if (pipe_) {
    CancelIoEx(pipe_, nullptr);
    CloseHandle(pipe_);
    pipe_ = nullptr;
  }
  if (reader_.joinable()) reader_.join();
}

void IpcClient::ReaderLoop() {
  std::string frame;
  while (pipe_ && IpcReadFrame(pipe_, frame)) {
    Json msg;
    if (!IpcParse(frame, msg)) continue;
    if (onMessage_) onMessage_(msg);
  }
  if (onConnection_) onConnection_(false);
}

void IpcClient::Send(const std::string& frame) {
  std::lock_guard<std::mutex> lk(writeMu_);
  if (!pipe_) return;
  if (!IpcWriteFrame(pipe_, frame)) LOGW("ipc write failed");
}

void IpcClient::Command(const char* name, const Json& args) {
  Json p = Json::MakeObject();
  p.Set("name", name);
  p.Set("args", args);
  Send(IpcMake("command", p));
}

void IpcClient::Patch(const Json& patches) {
  Json p = Json::MakeObject();
  p.Set("patches", patches);
  Send(IpcMake("patch_config", p));
}

void IpcClient::Hello() {
  Json p = Json::MakeObject();
  p.Set("proto", 1);
  p.Set("pid", (int)GetCurrentProcessId());
  p.Set("clientVersion", "1.0.0");
  Send(IpcMake("hello", p));
}

}  // namespace tw
