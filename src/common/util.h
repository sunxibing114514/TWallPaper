// TWallPaper - common utilities (no UI, no D3D)
#pragma once
#include <windows.h>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace tw {

std::wstring Widen(std::string_view s);
std::string Narrow(std::wstring_view s);
std::string ToLowerAscii(std::string s);
bool EndsWithNoCase(std::wstring_view s, std::wstring_view suffix);
bool EndsWithNoCase(std::string_view s, std::string_view suffix);
std::wstring JoinPath(std::wstring_view dir, std::wstring_view name);
std::wstring FileNameOf(std::wstring_view path);
std::wstring ExtOf(std::wstring_view path);  // ".mp4", lower-case, "" if none
std::wstring DirOf(std::wstring_view path);
uint64_t Fnv1a64(std::string_view s);
std::string Hex64(uint64_t v);
std::string Format(const char* fmt, ...);
std::wstring FormatW(const wchar_t* fmt, ...);
int64_t NowUnixMs();
int64_t FileTimeToUnixMs(FILETIME ft);
bool FileExists(const std::wstring& path);
bool DirExists(const std::wstring& path);
bool IsImageExt(std::wstring_view ext);
bool IsVideoExt(std::wstring_view ext);
uint64_t FileSizeOf(const std::wstring& path);
std::wstring ToLowerW(std::wstring s);
// UTF-8 <-> UTF-16 helpers used by JSON/config/log.
std::string WideToUtf8(const std::wstring& w);
std::wstring Utf8ToWide(const std::string& s);

}  // namespace tw
