#include "pkg.h"

#include <windows.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "common/json.h"
#include "common/log.h"
#include "common/paths.h"
#include "common/util.h"

namespace tw {
namespace {

struct PkgEntry {
  std::string path;
  int32_t offset = 0;
  int32_t length = 0;
};

class ByteReader {
 public:
  explicit ByteReader(const std::string& d) : d_(d) {}
  bool u32(int32_t& out) {
    if (i_ + 4 > d_.size()) return false;
    out = (int32_t)((uint8_t)d_[i_] | ((uint8_t)d_[i_ + 1] << 8) | ((uint8_t)d_[i_ + 2] << 16) |
                    ((uint32_t)(uint8_t)d_[i_ + 3] << 24));
    i_ += 4;
    return true;
  }
  bool str(std::string& out) {
    int32_t n = 0;
    if (!u32(n) || n < 0 || (size_t)n > d_.size() - i_) return false;
    out.assign(d_, i_, (size_t)n);
    i_ += (size_t)n;
    return true;
  }
  size_t pos() const { return i_; }
  size_t size() const { return d_.size(); }
  const std::string& data() const { return d_; }

 private:
  const std::string& d_;
  size_t i_ = 0;
};

bool ReadAllBytes(const std::wstring& path, std::string& out) {
  FILE* f = nullptr;
  if (_wfopen_s(&f, path.c_str(), L"rb") != 0 || !f) return false;
  fseek(f, 0, SEEK_END);
  long n = ftell(f);
  fseek(f, 0, SEEK_SET);
  if (n <= 0 || n > 512 * 1024 * 1024) {
    fclose(f);
    return false;
  }
  out.resize((size_t)n);
  size_t rd = fread(out.data(), 1, (size_t)n, f);
  fclose(f);
  return rd == (size_t)n;
}

bool WriteFileBytes(const std::wstring& path, const std::string& bytes) {
  FILE* f = nullptr;
  if (_wfopen_s(&f, path.c_str(), L"wb") != 0 || !f) return false;
  size_t wrote = bytes.empty() ? 0 : fwrite(bytes.data(), 1, bytes.size(), f);
  fclose(f);
  return wrote == bytes.size();
}

std::wstring MakeDirsFor(const std::wstring& root, const std::string& rel) {
  std::string safe;
  if (!SafeRelPath(rel, safe)) return std::wstring();
  std::wstring full = root;
  size_t start = 0;
  while (true) {
    size_t slash = safe.find('/', start);
    std::wstring part = Utf8ToWide(safe.substr(start, slash == std::string::npos ? std::string::npos : slash - start));
    if (!part.empty()) full = full + L"\\" + part;
    if (slash == std::string::npos) break;
    EnsureDir(full);
    start = slash + 1;
  }
  return full;
}

bool ParsePkg(const std::string& bytes, std::vector<PkgEntry>& entries, size_t& dataStart) {
  ByteReader r(bytes);
  std::string version;
  if (!r.str(version)) return false;
  int32_t count = 0;
  if (!r.u32(count) || count < 0 || count > 100000) return false;
  entries.clear();
  entries.reserve((size_t)count);
  for (int32_t i = 0; i < count; ++i) {
    PkgEntry e;
    if (!r.str(e.path)) return false;
    if (!r.u32(e.offset) || !r.u32(e.length)) return false;
    if (e.offset < 0 || e.length < 0) return false;
    std::string safe;
    if (!SafeRelPath(e.path, safe)) continue;
    e.path = safe;
    entries.push_back(std::move(e));
  }
  dataStart = r.pos();
  return true;
}

bool ReadEntry(const std::string& bytes, size_t dataStart, const PkgEntry& e, std::string& out) {
  if (dataStart + (size_t)e.offset + (size_t)e.length > bytes.size()) return false;
  out.assign(bytes, dataStart + (size_t)e.offset, (size_t)e.length);
  return true;
}

}  // namespace

bool SafeRelPath(const std::string& in, std::string& out) {
  std::string s = in;
  for (auto& c : s)
    if (c == '\\') c = '/';
  std::string result;
  size_t start = 0;
  while (start <= s.size()) {
    size_t slash = s.find('/', start);
    std::string comp = s.substr(start, slash == std::string::npos ? std::string::npos : slash - start);
    if (!comp.empty() && comp != ".") {
      if (comp == "..") return false;
      if (comp.find(':') != std::string::npos) return false;
      for (char ch : comp)
        if ((unsigned char)ch < 32) return false;
      if (!result.empty()) result += '/';
      result += comp;
    }
    if (slash == std::string::npos) break;
    start = slash + 1;
  }
  out = result;
  return !out.empty();
}

bool ReadAssetFile(const std::string& assetRoot, const std::string& relPath, std::string& out) {
  std::string rel;
  if (!SafeRelPath(relPath, rel)) return false;
  const char* prefixes[2] = {"", "assets/"};
  for (const char* prefix : prefixes) {
    std::wstring p = Utf8ToWide(assetRoot) + L"\\" + Utf8ToWide(prefix + rel);
    if (FileExists(p)) {
      std::string bytes;
      FILE* f = nullptr;
      if (_wfopen_s(&f, p.c_str(), L"rb") != 0 || !f) return false;
      fseek(f, 0, SEEK_END);
      long n = ftell(f);
      fseek(f, 0, SEEK_SET);
      if (n < 0 || n > 64 * 1024 * 1024) {
        fclose(f);
        return false;
      }
      out.assign((size_t)n, '\0');
      size_t rd = n > 0 ? fread(out.data(), 1, (size_t)n, f) : 0;
      fclose(f);
      return rd == (size_t)n;
    }
  }
  return false;
}

SceneSource OpenSceneWallpaper(const std::wstring& folder) {
  SceneSource src;
  std::wstring projectJson = folder + L"\\project.json";
  std::string proj;
  if (projectJson.size() && FileExists(projectJson)) {
    FILE* f = nullptr;
    if (_wfopen_s(&f, projectJson.c_str(), L"rb") == 0 && f) {
      fseek(f, 0, SEEK_END);
      long n = ftell(f);
      fseek(f, 0, SEEK_SET);
      if (n > 0 && n < 8 * 1024 * 1024) {
        proj.assign((size_t)n, '\0');
        size_t rd = fread(proj.data(), 1, (size_t)n, f);
        proj.resize(rd);
      }
      fclose(f);
    }
  }
  std::string pkgFile = "scene.pkg";
  if (!proj.empty()) {
    Json pj;
    if (Json::Parse(proj, pj)) {
      if (pj["type"].AsString() != "scene") {
        src.error = "not a scene wallpaper";
        return src;
      }
      std::string file = pj["file"].AsString();
      if (!file.empty()) pkgFile = file;
    }
  }
  std::wstring loose = folder + L"\\" + Utf8ToWide(pkgFile);
  if (ExtOf(loose) == L".json" && FileExists(loose)) {
    src.sceneJsonPath = Narrow(loose);
    src.assetRoot = Narrow(folder);
    return src;
  }
  std::wstring directScene = folder + L"\\scene.json";
  if (FileExists(directScene)) {
    src.sceneJsonPath = Narrow(directScene);
    src.assetRoot = Narrow(folder);
    return src;
  }
  std::wstring pkgPath = folder + L"\\" + Utf8ToWide(pkgFile);
  if (!FileExists(pkgPath)) {
    src.error = "no scene.pkg or scene.json";
    return src;
  }
  std::string bytes;
  if (!ReadAllBytes(pkgPath, bytes)) {
    src.error = "cannot read package";
    return src;
  }
  std::vector<PkgEntry> entries;
  size_t dataStart = 0;
  if (!ParsePkg(bytes, entries, dataStart)) {
    src.error = "package header invalid";
    return src;
  }
  std::wstring cache = LocalAppDataDir() + L"\\scene_cache\\" +
                       Utf8ToWide(Hex64(Fnv1a64(Narrow(folder) + "|" + std::to_string(FileSizeOf(pkgPath)))));
  EnsureDir(cache);
  std::vector<PkgEntry> written;
  constexpr size_t kMaxExtractBytes = 2ull * 1024 * 1024 * 1024;
  size_t extracted = 0;
  for (const auto& e : entries) {
    if (written.size() >= 20000) break;
    std::string content;
    if (!ReadEntry(bytes, dataStart, e, content)) continue;
    if (extracted + content.size() > kMaxExtractBytes) break;
    std::wstring target = MakeDirsFor(cache, e.path);
    if (target.empty()) continue;
    if (WriteFileBytes(target, content)) {
      extracted += content.size();
      written.push_back(e);
    }
  }
  for (const auto& e : written) {
    std::string base = e.path;
    size_t slash = base.find_last_of('/');
    if (slash != std::string::npos) base = base.substr(slash + 1);
    if (ToLowerAscii(base) == "scene.json") {
      src.sceneJsonPath = Narrow(cache + L"\\" + Utf8ToWide(e.path));
      src.assetRoot = Narrow(cache);
      return src;
    }
  }
  for (const auto& e : written) {
    if (ExtOf(Utf8ToWide(e.path)) != L".json") continue;
    std::string content;
    if (!ReadEntry(bytes, dataStart, e, content)) continue;
    Json j;
    if (!Json::Parse(content, j)) continue;
    if (j.Has("objects") || j.Has("general")) {
      src.sceneJsonPath = Narrow(cache + L"\\" + Utf8ToWide(e.path));
      src.assetRoot = Narrow(cache);
      return src;
    }
  }
  src.error = "no scene json inside package";
  return src;
}

}  // namespace tw