#include "util.h"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cwctype>

namespace tw {

std::wstring Widen(std::string_view s) {
  if (s.empty()) return {};
  int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
  std::wstring out((size_t)n, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), out.data(), n);
  return out;
}

std::string Narrow(std::wstring_view s) {
  if (s.empty()) return {};
  int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0, nullptr, nullptr);
  std::string out((size_t)n, '\0');
  WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), out.data(), n, nullptr, nullptr);
  return out;
}

std::string WideToUtf8(const std::wstring& w) { return Narrow(w); }
std::wstring Utf8ToWide(const std::string& s) { return Widen(s); }

std::string ToLowerAscii(std::string s) {
  for (char& c : s)
    if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
  return s;
}

std::wstring ToLowerW(std::wstring s) {
  for (wchar_t& c : s) c = (wchar_t)std::towlower(c);
  return s;
}

bool EndsWithNoCase(std::wstring_view s, std::wstring_view suffix) {
  if (suffix.size() > s.size()) return false;
  return _wcsnicmp(s.data() + (s.size() - suffix.size()), suffix.data(), suffix.size()) == 0;
}

bool EndsWithNoCase(std::string_view s, std::string_view suffix) {
  if (suffix.size() > s.size()) return false;
  return _strnicmp(s.data() + (s.size() - suffix.size()), suffix.data(), suffix.size()) == 0;
}

std::wstring JoinPath(std::wstring_view dir, std::wstring_view name) {
  std::wstring out(dir);
  if (!out.empty() && out.back() != L'\\' && out.back() != L'/') out.push_back(L'\\');
  out.append(name);
  return out;
}

std::wstring FileNameOf(std::wstring_view path) {
  size_t p = path.find_last_of(L"\\/");
  return p == std::wstring_view::npos ? std::wstring(path) : std::wstring(path.substr(p + 1));
}

std::wstring DirOf(std::wstring_view path) {
  size_t p = path.find_last_of(L"\\/");
  return p == std::wstring_view::npos ? std::wstring() : std::wstring(path.substr(0, p));
}

std::wstring ExtOf(std::wstring_view path) {
  std::wstring name = FileNameOf(path);
  size_t p = name.find_last_of(L'.');
  if (p == std::wstring::npos || p == 0) return {};
  return ToLowerW(name.substr(p));
}

uint64_t Fnv1a64(std::string_view s) {
  uint64_t h = 1469598103934665603ull;
  for (unsigned char c : s) {
    h ^= c;
    h *= 1099511628211ull;
  }
  return h;
}

std::string Hex64(uint64_t v) {
  char buf[17];
  snprintf(buf, sizeof(buf), "%016llx", (unsigned long long)v);
  return std::string(buf);
}

std::string Format(const char* fmt, ...) {
  char local[1024];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(local, sizeof(local), fmt, ap);
  va_end(ap);
  if (n < 0) n = (int)sizeof(local) - 1;
  if (n < (int)sizeof(local)) return std::string(local, (size_t)n);
  std::vector<char> big((size_t)n + 1);
  va_start(ap, fmt);
  vsnprintf(big.data(), big.size(), fmt, ap);
  va_end(ap);
  return std::string(big.data(), (size_t)n);
}

std::wstring FormatW(const wchar_t* fmt, ...) {
  wchar_t local[1024];
  va_list ap;
  va_start(ap, fmt);
  int n = _vsnwprintf_s(local, _countof(local), _TRUNCATE, fmt, ap);
  va_end(ap);
  if (n < 0) n = _countof(local) - 1;
  return std::wstring(local, (size_t)n);
}

int64_t NowUnixMs() {
  FILETIME ft;
  GetSystemTimeAsFileTime(&ft);
  return FileTimeToUnixMs(ft);
}

int64_t FileTimeToUnixMs(FILETIME ft) {
  ULARGE_INTEGER u;
  u.LowPart = ft.dwLowDateTime;
  u.HighPart = ft.dwHighDateTime;
  // 100ns since 1601 -> ms since 1970
  return (int64_t)(u.QuadPart / 10000ull) - 11644473600000ll;
}

bool FileExists(const std::wstring& path) {
  DWORD a = GetFileAttributesW(path.c_str());
  return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

bool DirExists(const std::wstring& path) {
  DWORD a = GetFileAttributesW(path.c_str());
  return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

bool IsImageExt(std::wstring_view ext) {
  return ext == L".jpg" || ext == L".jpeg" || ext == L".png" || ext == L".webp" ||
         ext == L".bmp" || ext == L".gif";
}

bool IsVideoExt(std::wstring_view ext) {
  return ext == L".mp4" || ext == L".mkv" || ext == L".webm" || ext == L".mov" ||
         ext == L".avi" || ext == L".m4v" || ext == L".wmv";
}

uint64_t FileSizeOf(const std::wstring& path) {
  WIN32_FILE_ATTRIBUTE_DATA d{};
  if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &d)) return 0;
  ULARGE_INTEGER u;
  u.LowPart = d.nFileSizeLow;
  u.HighPart = d.nFileSizeHigh;
  return u.QuadPart;
}

}  // namespace tw
