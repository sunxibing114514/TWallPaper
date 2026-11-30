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
  // GetModuleFileNameW 在缓冲区不足时返回 nSize（截断且不报错），所以按返回值判断并扩容，
  // 否则超长路径下会拿到半截路径，进而把日志/设置进程路径算错。
  std::wstring buf(MAX_PATH, L'\0');
  for (;;) {
    const DWORD n = GetModuleFileNameW(nullptr, buf.data(), (DWORD)buf.size());
    if (n == 0) return L"";
    if ((size_t)n < buf.size()) {
      buf.resize(n);
      return buf;
    }
    if (buf.size() >= 32768) {  // Win32 路径上限
      buf.resize(n);
      return buf;
    }
    buf.resize(buf.size() * 2);
  }
}

}  // namespace tw
