#pragma once
#include <string>

namespace tw {

std::wstring AppDataDir();       // %AppData%\TWallPaper
std::wstring LocalAppDataDir();  // %LocalAppData%\TWallPaper
std::wstring LogsDir();          // %LocalAppData%\TWallPaper\logs
std::wstring ThumbsDir();        // %LocalAppData%\TWallPaper\thumbs
std::wstring ConfigPath();       // %AppData%\TWallPaper\config.json
bool EnsureDir(const std::wstring& path);
std::wstring ExePath();

}  // namespace tw
