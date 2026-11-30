#include "ipc.h"

#include <sddl.h>

#include <cstdint>
#include <cstring>

#include "util.h"

namespace tw {

std::wstring IpcPipeName() {
  std::wstring sid = L"nosid";
  HANDLE token = nullptr;
  if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
    DWORD len = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &len);
    if (len) {
      std::string buf(len, '\0');
      if (GetTokenInformation(token, TokenUser, buf.data(), len, &len)) {
        auto* user = reinterpret_cast<TOKEN_USER*>(buf.data());
        LPWSTR s = nullptr;
        if (ConvertSidToStringSidW(user->User.Sid, &s) && s) {
          sid = s;
          LocalFree(s);
        }
      }
    }
    CloseHandle(token);
  }
  return L"\\\\.\\pipe\\TWallPaper.v1." + sid;
}

bool IpcWriteFrame(HANDLE pipe, std::string_view payload) {
  if (payload.size() > kIpcMaxFrame) return false;
  uint32_t len = (uint32_t)payload.size();
  uint8_t hdr[4] = {(uint8_t)(len & 0xFF), (uint8_t)((len >> 8) & 0xFF),
                    (uint8_t)((len >> 16) & 0xFF), (uint8_t)((len >> 24) & 0xFF)};
  DWORD written = 0;
  if (!WriteFile(pipe, hdr, 4, &written, nullptr) || written != 4) return false;
  if (len == 0) return true;
  return WriteFile(pipe, payload.data(), len, &written, nullptr) && written == len;
}

static bool ReadExact(HANDLE h, void* dst, DWORD bytes) {
  auto* p = static_cast<uint8_t*>(dst);
  DWORD total = 0;
  while (total < bytes) {
    DWORD got = 0;
    if (!ReadFile(h, p + total, bytes - total, &got, nullptr) || got == 0) return false;
    total += got;
  }
  return true;
}

bool IpcReadFrame(HANDLE pipe, std::string& out) {
  uint8_t hdr[4];
  if (!ReadExact(pipe, hdr, 4)) return false;
  uint32_t len = (uint32_t)hdr[0] | ((uint32_t)hdr[1] << 8) | ((uint32_t)hdr[2] << 16) |
                 ((uint32_t)hdr[3] << 24);
  if (len > kIpcMaxFrame) return false;
  out.resize(len);
  if (len && !ReadExact(pipe, out.data(), len)) return false;
  return true;
}

std::string IpcMake(const char* type, const Json& payload, int id) {
  Json j = Json::MakeObject();
  j.Set("id", id);
  j.Set("type", type);
  j.Set("payload", payload);
  return j.Dump(0);
}

bool IpcParse(const std::string& frame, Json& out) {
  return Json::Parse(frame, out, nullptr) && out.IsObject();
}

std::string IpcCopyData(const char* command) {
  Json p = Json::MakeObject();
  p.Set("name", command);
  return IpcMake("command", p);
}

}  // namespace tw
