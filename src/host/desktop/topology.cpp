#include "topology.h"

#include <vector>

#include "common/log.h"
#include "common/util.h"

namespace tw {
namespace {

struct EnumCtx {
  HWND holder = nullptr;       // window that has SHELLDLL_DefView as a child
  std::vector<HWND> topWorkerWs;
};

BOOL CALLBACK EnumProc(HWND hwnd, LPARAM lp) {
  auto* ctx = reinterpret_cast<EnumCtx*>(lp);
  wchar_t cls[64] = {0};
  GetClassNameW(hwnd, cls, _countof(cls));
  if (_wcsicmp(cls, L"WorkerW") == 0 && IsExplorerWindow(hwnd)) ctx->topWorkerWs.push_back(hwnd);
  if (!ctx->holder) {
    HWND dv = FindWindowExW(hwnd, nullptr, L"SHELLDLL_DefView", nullptr);
    if (dv && IsExplorerWindow(hwnd)) ctx->holder = hwnd;
  }
  return TRUE;
}

}  // namespace

bool IsExplorerWindow(HWND hwnd) {
  DWORD pid = 0;
  GetWindowThreadProcessId(hwnd, &pid);
  if (!pid) return false;
  // Compare against the shell's process image name (cheap, cached by the OS).
  HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  // A failure here is not proof that this is the shell. The mount path uses this to pick the window it
  // parents a full-screen surface into, so an unverifiable "WorkerW" must be rejected rather than
  // trusted: the structural checks below only prove the window has the right shape, not that it is the
  // desktop.
  if (!h) return false;
  wchar_t path[MAX_PATH] = {0};
  DWORD n = (DWORD)_countof(path);
  bool ok = QueryFullProcessImageNameW(h, 0, path, &n) != FALSE;
  CloseHandle(h);
  if (!ok) return false;
  return EndsWithNoCase(std::wstring_view(path, n), L"explorer.exe");
}

Topology ClassifyTopology(bool norbdHint, bool defUnderProgman, bool defLayered,
                          bool workerChildOfProgman) {
  if (!norbdHint) return Topology::Classic;
  // Raised requires structural corroboration: DefView must be a child of Progman and either
  // layered itself or shadowed by a Progman-child WorkerW. Never trust the style bit alone.
  if (defUnderProgman && (defLayered || workerChildOfProgman)) return Topology::Raised;
  return Topology::Classic;
}

void NudgeProgman(HWND progman) {
  if (!progman) return;
  DWORD_PTR r = 0;
  // Abort immediately if Progman is busy rather than blocking the caller (the mount path runs on the
  // UI thread); a hung or busy shell must not stall the whole app.
  constexpr UINT kTimeout = 500;
  // 0xD/0x1 is the form that reliably spawns the wallpaper WorkerW on 19041+.
  SendMessageTimeoutW(progman, 0x052C, (WPARAM)0xD, (LPARAM)0x1, SMTO_ABORTIFHUNG, kTimeout, &r);
  if (!FindWindowExW(nullptr, nullptr, L"WorkerW", nullptr)) {
    SendMessageTimeoutW(progman, 0x052C, 0, 0, SMTO_ABORTIFHUNG, kTimeout, &r);
  }
}

TopologyProbe ProbeTopology() {
  TopologyProbe p;
  p.progman = FindWindowW(L"Progman", nullptr);
  if (!p.progman) {
    p.topo = Topology::Unknown;
    return p;
  }
  const LONG_PTR ex = GetWindowLongPtrW(p.progman, GWL_EXSTYLE);
  p.norbdHint = (ex & WS_EX_NOREDIRECTIONBITMAP) != 0;

  p.defView = FindWindowExW(p.progman, nullptr, L"SHELLDLL_DefView", nullptr);
  if (p.defView) {
    HWND parent = GetParent(p.defView);
    p.defUnderProgman = (parent == p.progman);
    p.defLayered = (GetWindowLongPtrW(p.defView, GWL_EXSTYLE) & WS_EX_LAYERED) != 0;
  }
  p.workerChildOfProgman = FindWindowExW(p.progman, nullptr, L"WorkerW", nullptr) != nullptr;

  EnumCtx ctx;
  EnumWindows(&EnumProc, (LPARAM)&ctx);
  if (ctx.holder) {
    // Classic wallpaper layer = the WorkerW that follows the DefView holder in z-order.
    HWND w = FindWindowExW(nullptr, ctx.holder, L"WorkerW", nullptr);
    while (w && !IsExplorerWindow(w)) w = FindWindowExW(nullptr, w, L"WorkerW", nullptr);
    p.wallpaperWorker = w;
  }

  p.topo = ClassifyTopology(p.norbdHint, p.defUnderProgman, p.defLayered, p.workerChildOfProgman);
  LOGI("topology: %s (norbd=%d defUnderProgman=%d layered=%d workerChild=%d holder=%p wallWorker=%p)",
       TopologyName(p.topo), p.norbdHint, p.defUnderProgman, p.defLayered, p.workerChildOfProgman,
       (void*)ctx.holder, (void*)p.wallpaperWorker);
  return p;
}

const char* TopologyName(Topology t) {
  switch (t) {
    case Topology::Classic: return "Classic";
    case Topology::Raised: return "Raised";
    default: return "Unknown";
  }
}

}  // namespace tw
