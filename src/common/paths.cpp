#include "paths.h"

#include <shlobj.h>
#include <windows.h>

#include "util.h"

namespace tw {

namespace {
std::wstring KnownFolder(REFKNOWNFOLDERID id) {
  PWSTR p = nullptr;
  std::wstring out;
  if (SUCCEEDED(SHGetKnownFolderPath(id, KF_FLAG_CREATE, nullptr, &p)) && p) {
    out = p;
    CoTaskMemFree(p);
  }
  return out;
}
}  // namespace

std::wstring AppDataDir() {
  std::wstring base = KnownFolder(FOLDERID_RoamingAppData);
  if (base.empty()) return L".\\data";
  return JoinPath(base, L"TWallPaper");
}

std::wstring LocalAppDataDir() {
  std::wstring base = KnownFolder(FOLDERID_LocalAppData);
  if (base.empty()) return L".\\local";
  return JoinPath(base, L"TWallPaper");
}

std::wstring LogsDir() { return JoinPath(LocalAppDataDir(), L"logs"); }
std::wstring ThumbsDir() { return JoinPath(LocalAppDataDir(), L"thumbs"); }
std::wstring ConfigPath() { return JoinPath(AppDataDir(), L"config.json"); }

bool EnsureDir(const std::wstring& path) {
  if (path.empty()) return false;
  if (DirExists(path)) return true;
  int r = SHCreateDirectoryExW(nullptr, path.c_str(), nullptr);
  return r == ERROR_SUCCESS || r == ERROR_ALREADY_EXISTS || DirExists(path);
}

std::wstring ExePath() {
  wchar_t buf[MAX_PATH * 2];
  DWORD n = GetModuleFileNameW(nullptr, buf, _countof(buf));
  return std::wstring(buf, n);
}

}  // namespace tw
