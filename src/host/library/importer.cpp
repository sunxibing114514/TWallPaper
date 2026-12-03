#include "importer.h"

#include <algorithm>

#include "common/log.h"
#include "common/util.h"

namespace tw {
namespace {

std::wstring UniqueDest(const std::wstring& dir, const std::wstring& name) {
  std::wstring candidate = JoinPath(dir, name);
  if (!FileExists(candidate)) return candidate;
  std::wstring stem = name, ext;
  size_t dot = name.find_last_of(L'.');
  if (dot != std::wstring::npos && dot > 0) {
    stem = name.substr(0, dot);
    ext = name.substr(dot);
  }
  for (int i = 1; i < 10000; ++i) {
    std::wstring n = stem + L" (" + std::to_wstring(i) + L")" + ext;
    candidate = JoinPath(dir, n);
    if (!FileExists(candidate)) return candidate;
  }
  return {};
}

struct CopyCtx {
  std::atomic<bool>* cancel;
};

DWORD CALLBACK CopyProgress(LARGE_INTEGER, LARGE_INTEGER, LARGE_INTEGER, LARGE_INTEGER, DWORD,
                           DWORD, HANDLE, HANDLE, LPVOID data) {
  auto* ctx = static_cast<CopyCtx*>(data);
  if (ctx && ctx->cancel->load()) return PROGRESS_CANCEL;
  return PROGRESS_CONTINUE;
}

bool IsInside(const std::wstring& dir, const std::wstring& file) {
  if (file.size() <= dir.size()) return false;
  if (_wcsnicmp(file.c_str(), dir.c_str(), dir.size()) != 0) return false;
  // "C:\\pics2\\a.jpg" must not count as inside "C:\\pics".
  const wchar_t next = file[dir.size()];
  return next == L'\\' || next == L'/';
}

bool SamePath(const std::wstring& a, const std::wstring& b) { return _wcsicmp(a.c_str(), b.c_str()) == 0; }

}  // namespace

Importer::~Importer() {
  {
    std::lock_guard<std::mutex> lk(mu_);
    cancel_->store(true);
  }
  if (th_.joinable()) th_.join();
}

bool Importer::Stop(int waitMs) {
  {
    std::lock_guard<std::mutex> lk(mu_);
    cancel_->store(true);
  }
  if (!th_.joinable()) return true;
  if (WaitForSingleObject(th_.native_handle(), (DWORD)std::max(0, waitMs)) == WAIT_OBJECT_0) {
    th_.join();
    return true;
  }
  LOGW("importer still busy after %d ms; abandoning the worker", waitMs);
  th_.detach();
  return false;
}

bool Importer::Start(ImportRequest req, Progress progress, Done done) {
  if (busy_.exchange(true)) return false;
  // Fresh token per job: the worker gets its own copy and keeps it alive, so an abandoned job can
  // neither observe nor be woken by the next job's flag.
  auto cancel = std::make_shared<std::atomic<bool>>(false);
  {
    std::lock_guard<std::mutex> lk(mu_);
    cancel_ = cancel;
    jobId_ = req.jobId;
  }
  if (th_.joinable()) th_.join();
  th_ = std::thread([this, req = std::move(req), progress = std::move(progress),
                     done = std::move(done), cancel]() mutable {
    Run(std::move(req), std::move(progress), std::move(done), cancel);
    // Retire only this job's own busy flag: Stop() can abandon a stuck worker, and that worker must not
    // clear the flag of the job that replaced it (that would let a third import start while the second
    // is still copying).
    const bool current = [&] {
      std::lock_guard<std::mutex> lk(mu_);
      return cancel_ == cancel;
    }();
    if (current) busy_ = false;
  });
  return true;
}

void Importer::Cancel(const std::string& jobId) {
  std::lock_guard<std::mutex> lk(mu_);
  if (jobId.empty() || jobId == jobId_) cancel_->store(true);
}

void Importer::Run(ImportRequest req, Progress progress, Done done,
                   std::shared_ptr<std::atomic<bool>> cancel) {
  int ok = 0, failed = 0;
  const int total = (int)req.files.size();
  CopyCtx ctx{cancel.get()};
  int doneCount = 0;

  for (const auto& src : req.files) {
    bool itemOk = false;
    std::string err;
    if (cancel->load()) {
      err = "canceled";
    } else if (!FileExists(src)) {
      err = "源文件不存在";
    } else if (req.mode == "reference") {
      if (IsInside(req.targetDir, src)) {
        itemOk = true;
      } else {
        err = "仅引用模式只接受已在目标文件夹内的文件";
      }
    } else if (SamePath(DirOf(src), req.targetDir)) {
      // Dragging a file that already lives in the target folder: nothing to copy, never rewrite it.
      itemOk = true;
    } else {
      std::wstring name = FileNameOf(src);
      std::wstring dest = JoinPath(req.targetDir, name);
      if (FileExists(dest)) {
        if (req.conflict == "skip") {
          err = "已存在，跳过";
        } else if (req.conflict == "rename") {
          dest = UniqueDest(req.targetDir, name);
        }
        // "overwrite" keeps `dest`; the replace below is atomic. The old file is never pre-deleted:
        // if the copy fails (disk full, cancel) the user's existing file must survive untouched.
      }
      if (!dest.empty() && err.empty()) {
        const std::wstring tmp = dest + L".twp-part";
        if (req.mode == "move") {
          if (MoveFileExW(src.c_str(), dest.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            itemOk = true;
          } else if (GetLastError() == ERROR_NOT_SAME_DEVICE &&
                     CopyFileExW(src.c_str(), tmp.c_str(), &CopyProgress, &ctx, nullptr, 0) &&
                     MoveFileExW(tmp.c_str(), dest.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            // Cross-volume move: copy to a temp name, rename, then drop the source. Source is only
            // deleted once the destination is complete and in place.
            DeleteFileW(src.c_str());
            itemOk = true;
          } else {
            DeleteFileW(tmp.c_str());
            err = cancel->load() ? "canceled" : "移动失败";
          }
        } else {  // copy: temp name then atomic rename, so cancel never leaves a half file
          if (CopyFileExW(src.c_str(), tmp.c_str(), &CopyProgress, &ctx, nullptr, 0)) {
            if (MoveFileExW(tmp.c_str(), dest.c_str(), MOVEFILE_REPLACE_EXISTING)) {
              itemOk = true;
            } else {
              DeleteFileW(tmp.c_str());
              err = "重命名失败";
            }
          } else {
            DeleteFileW(tmp.c_str());
            err = cancel->load() ? "canceled" : "复制失败";
          }
        }
      }
    }
    itemOk ? ++ok : ++failed;
    ++doneCount;
    if (progress) progress(req.jobId, doneCount, total, src, itemOk, err);
    if (cancel->load()) {
      // Report the remaining files as canceled so the UI total stays consistent.
      for (int i = doneCount; i < total; ++i) {
        if (progress) progress(req.jobId, i + 1, total, req.files[i], false, "canceled");
        ++failed;
      }
      break;
    }
  }
  LOGI("import done job=%s ok=%d failed=%d", req.jobId.c_str(), ok, failed);
  if (done) done(req.jobId, ok, failed);
}

}  // namespace tw
