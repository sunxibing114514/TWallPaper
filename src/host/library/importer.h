#pragma once
#include <windows.h>

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace tw {

struct ImportRequest {
  std::string jobId;
  std::wstring targetDir;
  std::vector<std::wstring> files;
  std::string mode = "copy";       // copy|move|reference
  std::string conflict = "rename"; // skip|overwrite|rename
};

class Importer {
 public:
  using Progress = std::function<void(const std::string& jobId, int done, int total,
                                      const std::wstring& file, bool ok, const std::string& err)>;
  using Done = std::function<void(const std::string& jobId, int ok, int failed)>;
  ~Importer();

  bool busy() const { return busy_; }
  // Returns false when a job is already running; the caller must report that to the UI.
  bool Start(ImportRequest req, Progress progress, Done done);
  void Cancel(const std::string& jobId);
  // Cancels the running job and waits up to `waitMs` for the worker. False means the copy is stuck
  // inside a driver or a dead network path: the caller must leak this object instead of destroying
  // memory that the worker thread is still executing in.
  bool Stop(int waitMs);

 private:
  void Run(ImportRequest req, Progress progress, Done done,
           std::shared_ptr<std::atomic<bool>> cancel);

  std::thread th_;
  // One token per job, shared with the worker. A single member flag could not work: Stop() may
  // abandon a stuck job (the thread keeps running) and the next Start() would clear the very flag
  // that abandoned job is polling, so a "canceled" import would quietly resume copying.
  std::shared_ptr<std::atomic<bool>> cancel_ = std::make_shared<std::atomic<bool>>(false);
  std::atomic<bool> busy_{false};
  std::mutex mu_;
  std::string jobId_;
};

}  // namespace tw
