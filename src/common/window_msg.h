// TWallPaper - window messages shared by the two processes.
#pragma once
#include <windows.h>

namespace tw {

// Posted to an already-running settings window when the user asks for settings again (tray click,
// second launch of TWallPaper.exe). Without it the Host spawned a brand-new settings process on
// every click, and the user ended up with several identical windows in the taskbar.
constexpr UINT kMsgShowSettings = WM_APP + 91;

// Posted by the settings window to itself when the user clicks "添加文件夹". The folder picker is a
// modal dialog with a nested message loop; opening it from inside the paint pass meant the Host's
// snapshot for the new folder was applied halfway through a frame, and the folder page was laid out
// from a library that had not arrived yet — the page simply never appeared. Posting the picker keeps
// the modal outside the pass, so the result is handled against a finished frame.
constexpr UINT kMsgPickFolder = WM_APP + 92;

// Settings window class name; also the handle lookup key for the message above.
constexpr wchar_t kSettingsClass[] = L"TWallPaperSettings";

}  // namespace tw
