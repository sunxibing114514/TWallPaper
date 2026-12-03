#include "tray.h"

#include <shellapi.h>
#include <strsafe.h>

#include "common/log.h"
#include "common/util.h"

namespace tw {
namespace {
constexpr UINT kMenuId = Tray::kMenuBase;
constexpr GUID kTrayGuid = {0x6f2a1b30, 0x4c1e, 0x4c8a, {0x9b, 0x3d, 0x6b, 0x2c, 0x11, 0x9e, 0x77, 0x01}};
}  // namespace

bool Tray::Add(HWND owner, HICON icon, const std::wstring& tip) {
  nid_ = {};
  nid_.cbSize = sizeof(nid_);
  nid_.hWnd = owner;
  nid_.uID = 1;
  nid_.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP | NIF_SHOWTIP | NIF_GUID;
  nid_.uCallbackMessage = kCallbackMsg;
  nid_.hIcon = icon ? icon : LoadIconW(nullptr, IDI_APPLICATION);
  StringCchCopyW(nid_.szTip, ARRAYSIZE(nid_.szTip), tip.c_str());
  nid_.guidItem = kTrayGuid;
  tip_ = tip;
  added_ = Shell_NotifyIconW(NIM_ADD, &nid_) != FALSE;
  if (!added_) {
    // A GUID icon that a previous session registered and did not remove (crash, logoff) makes
    // NIM_ADD fail until the shell drops the stale entry. Fall back to a plain, un-identified icon:
    // an icon without its remembered position beats no icon at all — without the tray icon the user
    // has no way to stop the wallpaper or to quit the Host.
    const DWORD err = GetLastError();
    nid_.uFlags &= ~NIF_GUID;
    nid_.guidItem = GUID{};
    added_ = Shell_NotifyIconW(NIM_ADD, &nid_) != FALSE;
    LOGW("tray NIM_ADD with GUID failed (%lu), fallback without GUID: %s", err,
         added_ ? "ok" : "failed");
  }
  if (added_) {
    nid_.uVersion = NOTIFYICON_VERSION_4;
    Shell_NotifyIconW(NIM_SETVERSION, &nid_);
  }
  return added_;
}

void Tray::Remove() {
  if (!added_) return;
  Shell_NotifyIconW(NIM_DELETE, &nid_);
  added_ = false;
  tip_.clear();
}

void Tray::SetTip(const std::wstring& tip) {
  if (!added_ || tip == tip_) return;
  tip_ = tip;
  StringCchCopyW(nid_.szTip, ARRAYSIZE(nid_.szTip), tip.c_str());
  Shell_NotifyIconW(NIM_MODIFY, &nid_);
}

void Tray::ShowMenu(POINT pt, bool wallpaperOn, bool rotationPaused, bool autostart) {
  HMENU menu = CreatePopupMenu();
  if (!menu) return;
  auto item = [&](UINT id, const wchar_t* text, bool checked, bool enabled = true) {
    UINT flags = MF_STRING;
    if (checked) flags |= MF_CHECKED;
    if (!enabled) flags |= MF_GRAYED;
    AppendMenuW(menu, flags, kMenuId + id, text);
  };
  item(kCmdToggleWallpaper, wallpaperOn ? L"关闭壁纸" : L"开启壁纸", wallpaperOn);
  AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  item(kCmdPauseResume, rotationPaused ? L"继续轮播" : L"暂停轮播", rotationPaused);
  item(kCmdNext, L"下一张", false, wallpaperOn);
  AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  item(kCmdOpenSettings, L"打开设置", false);
  item(kCmdAutostart, L"开机自启", autostart);
  AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  item(kCmdExit, L"退出", false);

  // TrackPopupMenuEx needs the menu to belong to a foreground window, otherwise it closes the
  // instant the user clicks anywhere else (or does not appear at all on some shells). Fall back to
  // the stored owner hwnd if the caller did not supply one.
  HWND owner = nid_.hWnd;
  if (owner) SetForegroundWindow(owner);
  // TPM_RETURNCMD would route through WM_COMMAND anyway, but returning the command lets us clear the
  // active state immediately and avoids a stale-menu redraw on the next taskbar click.
  DWORD cmd = TrackPopupMenuEx(menu, TPM_RIGHTBUTTON | TPM_RETURNCMD | TPM_NONOTIFY, pt.x, pt.y,
                               owner ? owner : nullptr, nullptr);
  if (cmd) PostMessageW(owner ? owner : nullptr, WM_COMMAND, MAKEWPARAM(cmd, 0), 0);
  if (owner) PostMessageW(owner, WM_NULL, 0, 0);
  DestroyMenu(menu);
}

}  // namespace tw
