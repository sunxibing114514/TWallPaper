#pragma once
#include <windows.h>

#include <string>
#include <string_view>

#include "json.h"

namespace tw {

constexpr uint32_t kIpcMaxFrame = 4u * 1024u * 1024u;

// \\.\pipe\TWallPaper.v1.<SID>  (per-user, remote clients rejected)
std::wstring IpcPipeName();

bool IpcWriteFrame(HANDLE pipe, std::string_view payload);
bool IpcReadFrame(HANDLE pipe, std::string& out);  // false on EOF / error

std::string IpcMake(const char* type, const Json& payload, int id = 0);
bool IpcParse(const std::string& frame, Json& out);

// WM_COPYDATA payload for the five lightweight commands.
std::string IpcCopyData(const char* command);

}  // namespace tw
