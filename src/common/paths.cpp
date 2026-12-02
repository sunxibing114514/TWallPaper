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

// Known folders never change while the process lives, but resolving one costs a COM call into the
// shell plus a registry lookup. ThumbPathFor() is called once per item while the snapshot is built
// on the Host's UI thread, so resolving the same folder thousands of times per snapshot was enough
// to make the tray, the timers and the settings panel stall on a large library.
std::wstring AppDataDir() {
  static const std::wstring dir = [] {
    std::wstring base = KnownFolder(FOLDERID_RoamingAppData);
    if (base.empty()) return std::wstring(L".\\data");
    return JoinPath(base, L"TWallPaper");
  }();
  return dir;
}

std::wstring LocalAppDataDir() {
  static const std::wstring dir = [] {
    std::wstring base = KnownFolder(FOLDERID_LocalAppData);
    if (base.empty()) return std::wstring(L".\\local");
    return JoinPath(base, L"TWallPaper");
  }();
  return dir;
}

std::wstring LogsDir() {
  static const std::wstring dir = JoinPath(LocalAppDataDir(), L"logs");
  return dir;
}
std::wstring ThumbsDir() {
  static const std::wstring dir = JoinPath(LocalAppDataDir(), L"thumbs");
  return dir;
}
std::wstring ConfigPath() {
  static const std::wstring path = JoinPath(AppDataDir(), L"config.json");
  return path;
}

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
