#include "ipc_client.h"

#include "common/ipc.h"
#include "common/version.h"
#include "common/log.h"

namespace tw {
namespace {
// Keep the newest frames when the writer falls behind; a stale snapshot is worthless.
constexpr size_t kMaxQueuedFrames = 64;
}  // namespace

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
  {
    std::lock_guard<std::mutex> lk(mu_);
    pipe_ = pipe;
    closing_ = false;
    ++gen_;
    queue_.clear();
    if (!writeEvent_) writeEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!stopEvent_) stopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  }
  DWORD mode = PIPE_READMODE_BYTE;
  SetNamedPipeHandleState(pipe, &mode, nullptr, nullptr);
  reader_ = std::thread([this] { ReaderLoop(); });
  writer_ = std::thread([this, gen = gen_] { WriterLoop(gen); });
  if (onConnection_) onConnection_(true);
  Hello();
  return true;
}

void IpcClient::Close() {
  HANDLE h = nullptr;
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (!pipe_ && !reader_.joinable() && !writer_.joinable()) return;
    closing_ = true;
    queue_.clear();
    if (stopEvent_) SetEvent(stopEvent_);
    h = pipe_;
  }
  // Cancel the pending ReadFile/WriteFile before touching the handle: the threads must be out of the
  // pipe before it is closed, otherwise a late read lands on a recycled handle.
  if (h) CancelIoEx(h, nullptr);
  bool readerExited = true;
  if (reader_.joinable()) {
    // Bounded, like the writer below — and here the race is worse. CancelIoEx only cancels I/O that is
    // already pending: if the reader thread had passed its closing_ check but had not issued ReadFile
    // yet, the cancel hits nothing, and an unbounded join() would then wait on a read that never
    // returns while the Host sits idle. That froze the whole settings window on every disconnect.
    if (WaitForSingleObject(reader_.native_handle(), 1500) == WAIT_OBJECT_0) {
      reader_.join();
    } else {
      LOGW("ipc reader still blocked; abandoning the pipe");
      CancelIoEx(h, nullptr);  // the read may have been issued just after the first cancel
      reader_.detach();
      readerExited = false;
    }
  }
  bool writerExited = true;
  if (writer_.joinable()) {
    // Bounded: a write that raced the cancel can still be sitting in a wedged Host. Never block the
    // UI thread on it at exit; the pipe and its events are leaked instead of closed under the thread.
    if (WaitForSingleObject(writer_.native_handle(), 1500) == WAIT_OBJECT_0) {
      writer_.join();
    } else {
      LOGW("ipc writer still blocked; abandoning the pipe");
      writer_.detach();
      writerExited = false;
    }
  }
  std::lock_guard<std::mutex> lk(mu_);
  if (!writerExited || !readerExited) {
    // Leaked on purpose: a thread may still be inside ReadFile/WriteFile on this handle. closing_
    // stays true so it exits at the first opportunity instead of touching a dead Host.
    pipe_ = nullptr;
    return;
  }
  if (pipe_) {
    CloseHandle(pipe_);
    pipe_ = nullptr;
  }
  if (writeEvent_) {
    CloseHandle(writeEvent_);
    writeEvent_ = nullptr;
  }
  if (stopEvent_) {
    CloseHandle(stopEvent_);
    stopEvent_ = nullptr;
  }
  closing_ = false;
}

void IpcClient::ReaderLoop() {
  std::string frame;
  for (;;) {
    HANDLE h = nullptr;
    {
      std::lock_guard<std::mutex> lk(mu_);
      if (closing_) break;
      h = pipe_;
    }
    if (!h) break;
    if (!IpcReadFrame(h, frame)) break;
    Json msg;
    if (!IpcParse(frame, msg)) continue;
    if (onMessage_) onMessage_(msg);
  }
  if (onConnection_) onConnection_(false);
}

void IpcClient::WriterLoop(int gen) {
  for (;;) {
    HANDLE waits[2] = {stopEvent_, writeEvent_};
    DWORD w = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
    if (w != WAIT_OBJECT_0 + 1) return;  // stop, or a broken wait
    for (;;) {
      std::string frame;
      HANDLE h = nullptr;
      {
        std::lock_guard<std::mutex> lk(mu_);
        if (closing_ || gen != gen_) return;
        if (queue_.empty()) break;
        frame = std::move(queue_.front());
        queue_.pop_front();
        h = pipe_;
      }
      if (!h) return;
      // The only blocking call left on this thread: the UI thread has already moved on.
      if (!IpcWriteFrame(h, frame)) {
        LOGW("ipc write failed, dropping the connection");
        std::lock_guard<std::mutex> lk(mu_);
        if (pipe_) CancelIoEx(pipe_, nullptr);  // wake the reader so it reports the disconnect
        return;
      }
    }
  }
}

void IpcClient::Send(const std::string& frame) {
  std::lock_guard<std::mutex> lk(mu_);
  if (!pipe_ || closing_) return;
  if (queue_.size() >= kMaxQueuedFrames) queue_.pop_front();
  queue_.push_back(frame);
  if (writeEvent_) SetEvent(writeEvent_);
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
  p.Set("clientVersion", TW_VERSION);
  Send(IpcMake("hello", p));
}

}  // namespace tw
