// TWallPaper - window messages shared by the two processes.
#pragma once
#include <windows.h>

namespace tw {

// Posted to an already-running settings window when the user asks for settings again (tray click,
// second launch of TWallPaper.exe). Without it the Host spawned a brand-new settings process on
// every click, and the user ended up with several identical windows in the taskbar.
constexpr UINT kMsgShowSettings = WM_APP + 91;

// Settings window class name; also the handle lookup key for the message above.
constexpr wchar_t kSettingsClass[] = L"TWallPaperSettings";

}  // namespace tw
