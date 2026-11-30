#include "win_version.h"

#include <windows.h>

#include "log.h"
#include "util.h"

namespace tw {
namespace {

constexpr DWORD kMinBuild = 19041;  // Windows 10 2004
constexpr int kAutoCloseSeconds = 60;  // 用户不点“确定”时，提示框自动关闭，进程自动退出

using RtlGetVersionFn = LONG(WINAPI*)(PRTL_OSVERSIONINFOW);

// 兼容路径：RtlGetVersion 拿不到时退回 GetVersionExW。本程序 manifest 声明了 Win10/11 的
// supportedOS GUID，所以 GetVersionEx 不会被兼容性填充成 6.2。
bool QueryVersionFallback(OsInfo& out) {
  RTL_OSVERSIONINFOW vi{};
  vi.dwOSVersionInfoSize = sizeof(vi);
  if (!GetVersionExW(reinterpret_cast<OSVERSIONINFOW*>(&vi))) return false;
  out.major = vi.dwMajorVersion;
  out.minor = vi.dwMinorVersion;
  out.build = vi.dwBuildNumber;
  return out.build != 0;
}

const wchar_t* ArchName() {
  SYSTEM_INFO si{};
  GetNativeSystemInfo(&si);
  switch (si.wProcessorArchitecture) {
    case PROCESSOR_ARCHITECTURE_AMD64: return L"x64";
    case PROCESSOR_ARCHITECTURE_ARM64: return L"ARM64";
    case PROCESSOR_ARCHITECTURE_INTEL: return L"x86";
    default: return L"unknown";
  }
}

struct FindDlgCtx {
  HWND out;
};

BOOL CALLBACK FindDlgProc(HWND h, LPARAM lp) {
  wchar_t cls[64] = {};
  if (GetClassNameW(h, cls, _countof(cls) - 1) == 0) return TRUE;
  if (lstrcmpiW(cls, L"#32770") != 0) return TRUE;  // 标准对话框类名
  reinterpret_cast<FindDlgCtx*>(lp)->out = h;
  return FALSE;
}

// 看门狗：等提示框出现，若用户 kAutoCloseSeconds 秒内没处理就替它按下关闭，
// 保证“检测到不支持的系统 → 提示 → 自动退出”，而不是留一个永远挂着的进程。
DWORD WINAPI AutoCloseProc(LPVOID param) {
  const DWORD tid = (DWORD)(ULONG_PTR)param;
  HWND dlg = nullptr;
  FindDlgCtx ctx{nullptr};
  for (int i = 0; i < 100 && !dlg; ++i) {
    ctx.out = nullptr;
    EnumThreadWindows(tid, FindDlgProc, reinterpret_cast<LPARAM>(&ctx));
    dlg = ctx.out;
    if (!dlg) Sleep(100);
  }
  if (!dlg) return 0;
  for (int i = 0; i < kAutoCloseSeconds * 10; ++i) {
    if (!IsWindow(dlg)) return 0;
    Sleep(100);
  }
  if (IsWindow(dlg)) PostMessageW(dlg, WM_CLOSE, 0, 0);
  return 0;
}

bool IsSessionZero() {
  DWORD sid = 0;
  if (!ProcessIdToSessionId(GetCurrentProcessId(), &sid)) return false;
  return sid == 0;
}

// 不支持的版本：提示并让调用方退出。返回时对话框已经关闭。
void ShowUnsupportedDialog(const OsInfo& os) {
  std::wstring msg;
  if (os.build == 0) {
    msg = L"TWallPaper 无法确认当前 Windows 版本。\n\n"
          L"本程序需要 Windows 10 版本 2004（内部版本 19041）或更高的 x64 系统。";
  } else if (os.major < 10) {
    msg = L"TWallPaper 不支持当前系统（Windows " + std::to_wstring(os.major) + L"." +
          std::to_wstring(os.minor) + L"，内部版本 " + std::to_wstring(os.build) +
          L"）。\n\n本程序需要 Windows 10 版本 2004（内部版本 19041）或更高的 x64 系统。\n"
          L"Windows 7 / 8.1 请先升级系统。";
  } else {
    msg = L"这个 Windows 10 版本太旧（内部版本 " + std::to_wstring(os.build) +
          L"）。\n\n本程序需要 19041（Windows 10 2004）或更高；\n"
          L"请通过「设置 → 更新和安全 → Windows 更新」升级到 2004 及以上。";
  }
  msg += L"\n\n程序将退出。";
  if (!IsSessionZero())
    msg += L"\n（本窗口 " + std::to_wstring(kAutoCloseSeconds) + L" 秒后自动关闭）";

  UINT flags = MB_OK | MB_ICONERROR | MB_SETFOREGROUND | MB_TOPMOST;
  // Session 0（服务 / 计划任务）没有交互桌面，普通对话框会永久阻塞，改用服务通知。
  if (IsSessionZero()) flags |= MB_SERVICE_NOTIFICATION;

  HANDLE watchdog = CreateThread(nullptr, 0, AutoCloseProc,
                                 (LPVOID)(ULONG_PTR)GetCurrentThreadId(), 0, nullptr);
  MessageBoxW(nullptr, msg.c_str(), L"TWallPaper - 系统版本不受支持", flags);
  if (watchdog) CloseHandle(watchdog);
}

}  // namespace

OsInfo GetOsInfo() {
  OsInfo info;
  HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
  if (ntdll) {
    auto fn = (RtlGetVersionFn)GetProcAddress(ntdll, "RtlGetVersion");
    if (fn) {
      RTL_OSVERSIONINFOW vi{};
      vi.dwOSVersionInfoSize = sizeof(vi);
      if (fn(&vi) == 0 && vi.dwBuildNumber != 0) {
        info.major = vi.dwMajorVersion;
        info.minor = vi.dwMinorVersion;
        info.build = vi.dwBuildNumber;
        return info;
      }
    }
  }
  if (QueryVersionFallback(info)) return info;
  info.major = 0;
  info.minor = 0;
  info.build = 0;
  return info;
}

bool IsSupportedOs(const OsInfo& os) {
  if (os.major < 10) return false;
  if (os.major == 10 && os.build < kMinBuild) return false;
  return true;
}

std::wstring OsDisplayName(const OsInfo& os) {
  if (os.build == 0) return L"未知系统";
  if (os.IsWindows11())
    return FormatW(L"Windows 11 (build %lu)", os.build);
  if (os.major == 10) return FormatW(L"Windows 10 (build %lu)", os.build);
  return FormatW(L"Windows %lu.%lu (build %lu)", os.major, os.minor, os.build);
}

bool EnsureOsSupported(bool fromAutostart) {
  const OsInfo os = GetOsInfo();
  if (os.build == 0 && os.major == 0) {
    // 版本探测彻底失败（极少见：被安全软件挂钩等）。这种情况放行并留下警告，
    // 而不是把正常系统误判成不支持——真正过旧的系统一定能读出 major < 10。
    LOGW("os: version undetectable (arch=%ls), continuing", ArchName());
    return true;
  }
  if (IsSupportedOs(os)) {
    LOGI("os: %s (arch=%ls)", Narrow(OsDisplayName(os)).c_str(), ArchName());
    return true;
  }

  LOGE("unsupported os: %s (arch=%ls)", Narrow(OsDisplayName(os)).c_str(), ArchName());
  if (fromAutostart) {
    // 开机自启路径：不弹模态框（否则每次开机都要人点一下），只记录后退出。
    LOGW("autostart on an unsupported system: exiting without a dialog");
    return false;
  }
  ShowUnsupportedDialog(os);
  LOGI("unsupported-os dialog dismissed, exiting");
  return false;
}

}  // namespace tw
