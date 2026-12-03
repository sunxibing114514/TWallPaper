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

// Same trick for the two other pickers on the library page. "导入媒体" opens a multi-file dialog and
// "重新定位" opens a folder dialog; both ran inside the paint pass, which is the bug that made the
// add-folder button look dead. The button click is inside a row that belongs to one folder card, so
// the folder id travels in LPARAM: the handler reads it after the dialog returns.
constexpr UINT kMsgPickFiles = WM_APP + 93;     // LPARAM = const std::string* of the folder id
constexpr UINT kMsgRelocateFolder = WM_APP + 94;  // LPARAM = const std::string* of the folder id

// Settings window class name; also the handle lookup key for the message above.
constexpr wchar_t kSettingsClass[] = L"TWallPaperSettings";

}  // namespace tw
