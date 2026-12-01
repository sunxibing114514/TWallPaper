#include "config.h"

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <io.h>

#include "log.h"
#include "paths.h"
#include "util.h"

namespace tw {
namespace {

constexpr int kSchema = 1;

Overrides OvFromJson(const Json& j) {
  Overrides o;
  if (j.Has("fitMode")) o.fitMode = j["fitMode"].AsString();
  if (j.Has("qualityCap")) o.qualityCap = j["qualityCap"].AsString();
  if (j.Has("mute")) o.mute = j["mute"].AsBool();
  if (j.Has("volume")) o.volume = j["volume"].AsDouble();
  if (j.Has("playbackRate")) o.playbackRate = j["playbackRate"].AsDouble();
  if (j.Has("weight")) o.weight = j["weight"].AsDouble();
  return o;
}

Json OvToJson(const Overrides& o) {
  Json j = Json::MakeObject();
  if (o.fitMode) j.Set("fitMode", *o.fitMode);
  if (o.qualityCap) j.Set("qualityCap", *o.qualityCap);
  if (o.mute) j.Set("mute", *o.mute);
  if (o.volume) j.Set("volume", *o.volume);
  if (o.playbackRate) j.Set("playbackRate", *o.playbackRate);
  if (o.weight) j.Set("weight", *o.weight);
  return j;
}

// Resolve a child of `node` by key; if node is an array and key is not an index,
// look up the element whose "id" equals key (used by patch paths like folders/<id>/enabled).
Json* ResolveChild(Json& node, const std::string& key) {
  if (node.IsArray()) {
    char* end = nullptr;
    long idx = strtol(key.c_str(), &end, 10);
    if (end && *end == 0 && idx >= 0) {
      if ((size_t)idx >= node.Size()) return nullptr;
      return &node[(size_t)idx];
    }
    for (size_t i = 0; i < node.Size(); ++i) {
      if (node[i]["id"].AsString() == key) return &node[i];
    }
    // Element-level patch for an entry that has no overrides yet (a media item nobody has switched
    // off before, for example). Without this the whole patch failed with "path not found", which is
    // why the per-item switches in the grid did nothing at all.
    Json stub = Json::MakeObject();
    stub.Set("id", key);
    node.Push(std::move(stub));
    return &node[node.Size() - 1];
  }
  if (node.IsNull()) node = Json::MakeObject();
  return &node[key];
}

std::string ReadAll(const std::wstring& path, bool* ok) {
  *ok = false;
  constexpr long kMaxBytes = 8 * 1024 * 1024;  // 配置文件正常只有几十 KB
  FILE* f = nullptr;
  if (_wfopen_s(&f, path.c_str(), L"rb") != 0 || !f) return {};
  fseek(f, 0, SEEK_END);
  long n = ftell(f);
  fseek(f, 0, SEEK_SET);
  if (n > kMaxBytes) {  // 被替换成巨型文件时不要整个读进内存
    fclose(f);
    return {};
  }
  std::string out;
  if (n > 0) {
    out.resize((size_t)n);
    size_t rd = fread(out.data(), 1, (size_t)n, f);
    out.resize(rd);
  }
  fclose(f);
  *ok = true;
  return out;
}

bool WriteAllAtomic(const std::wstring& path, const std::string& data, std::string* err) {
  std::wstring tmp = path + L".tmp";
  FILE* f = nullptr;
  if (_wfopen_s(&f, tmp.c_str(), L"wb") != 0 || !f) {
    if (err) *err = "open tmp failed";
    return false;
  }
  size_t wrote = data.empty() ? 0 : fwrite(data.data(), 1, data.size(), f);
  bool ok = wrote == data.size();
  fflush(f);
  intptr_t osf = _get_osfhandle(_fileno(f));
  if (osf != -1) FlushFileBuffers((HANDLE)osf);
  fclose(f);
  if (!ok) {
    DeleteFileW(tmp.c_str());
    if (err) *err = "write failed";
    return false;
  }
  // Keep one backup of the previous good file.
  CopyFileW(path.c_str(), (path + L".bak").c_str(), FALSE);
  if (!MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
    DeleteFileW(tmp.c_str());
    if (err) *err = "replace failed";
    return false;
  }
  return true;
}

}  // namespace

std::string MakeFolderId(const std::string& path) {
  return "f_" + Hex64(Fnv1a64(ToLowerAscii(path)));
}

std::string MakeItemId(const std::string& folderId, const std::string& relPath) {
  return "m_" + Hex64(Fnv1a64(folderId + "|" + ToLowerAscii(relPath)));
}

std::string NormalizeFitMode(const std::string& v) {
  if (v == "fill" || v == "fit" || v == "stretch" || v == "center" || v == "tile") return v;
  return "fill";
}

int QualityCapHeight(const std::string& q) {
  if (q == "2160") return 2160;
  if (q == "1440") return 1440;
  if (q == "1080") return 1080;
  if (q == "720") return 720;
  if (q == "480") return 480;
  return 0;  // native
}

Json Config::ToJson() const {
  Json j = Json::MakeObject();
  j.Set("schemaVersion", schemaVersion);
  j.Set("closeUiBehavior", closeUiBehavior);
  j.Set("wallpaperEnabled", wallpaperEnabled);
  j.Set("autostart", autostart);
  j.Set("trayIconEnabled", trayIconEnabled);
  j.Set("watchEnabled", watchEnabled);
  j.Set("watchDebounceMs", watchDebounceMs);
  j.Set("importDefaultMode", importDefaultMode);
  j.Set("importConflictPolicy", importConflictPolicy);
  j.Set("thumbCacheLimitMB", thumbCacheLimitMB);

  Json pb = Json::MakeObject();
  pb.Set("mute", playback.mute);
  pb.Set("volume", playback.volume);
  pb.Set("fitMode", playback.fitMode);
  pb.Set("qualityCap", playback.qualityCap);
  pb.Set("fpsCap", playback.fpsCap);
  pb.Set("hardwareDecode", playback.hardwareDecode);
  pb.Set("playbackRate", playback.playbackRate);
  j.Set("playback", pb);

  Json rot = Json::MakeObject();
  rot.Set("enabled", rotation.enabled);
  rot.Set("intervalSec", rotation.intervalSec);
  rot.Set("order", rotation.order);
  rot.Set("crossFolder", rotation.crossFolder);
  Json tr = Json::MakeObject();
  tr.Set("type", rotation.transition);
  tr.Set("durationMs", rotation.transitionMs);
  rot.Set("transition", tr);
  j.Set("rotation", rot);

  Json pw = Json::MakeObject();
  pw.Set("pauseOnFullscreenExclusive", power.pauseOnFullscreen);
  pw.Set("stopOnLockOrDisplayOff", power.stopOnLock);
  pw.Set("batteryDowngrade", power.batteryDowngrade);
  pw.Set("stopWhenUnmounted", power.stopWhenUnmounted);
  j.Set("power", pw);

  Json ap = Json::MakeObject();
  ap.Set("themeMode", appearance.themeMode);
  ap.Set("seedColor", appearance.seedColor);
  ap.Set("monet", appearance.monet);
  ap.Set("reduceMotion", appearance.reduceMotion);
  j.Set("appearance", ap);

  Json arrFolders = Json::MakeArray();
  for (const auto& f : folders) {
    Json o = Json::MakeObject();
    o.Set("id", f.id);
    o.Set("path", f.path);
    o.Set("enabled", f.enabled);
    o.Set("watchEnabled", f.watchEnabled);
    if (!f.ov.Empty()) o.Set("overrides", OvToJson(f.ov));
    arrFolders.Push(std::move(o));
  }
  j.Set("folders", arrFolders);

  Json arrItems = Json::MakeArray();
  for (const auto& it : items) {
    Json o = Json::MakeObject();
    o.Set("id", it.id);
    o.Set("folderId", it.folderId);
    o.Set("enabled", it.enabled);
    if (!it.ov.Empty()) o.Set("overrides", OvToJson(it.ov));
    arrItems.Push(std::move(o));
  }
  j.Set("items", arrItems);

  Json st = Json::MakeObject();
  st.Set("lastItemId", state.lastItemId);
  st.Set("rotationIndex", state.rotationIndex);
  if (!state.savedWallpaper.empty()) st.Set("savedWallpaper", state.savedWallpaper);
  j.Set("state", st);
  return j;
}

Config Config::FromJson(const Json& j) {
  Config c;
  c.schemaVersion = j["schemaVersion"].AsInt(kSchema);
  auto str = [&](const char* k, std::string& dst) {
    if (j.Has(k)) dst = j[k].AsString(dst);
  };
  auto boolean = [&](const char* k, bool& dst) {
    if (j.Has(k)) dst = j[k].AsBool(dst);
  };
  str("closeUiBehavior", c.closeUiBehavior);
  boolean("wallpaperEnabled", c.wallpaperEnabled);
  boolean("autostart", c.autostart);
  boolean("trayIconEnabled", c.trayIconEnabled);
  boolean("watchEnabled", c.watchEnabled);
  if (j.Has("watchDebounceMs")) c.watchDebounceMs = j["watchDebounceMs"].AsInt(c.watchDebounceMs);
  str("importDefaultMode", c.importDefaultMode);
  str("importConflictPolicy", c.importConflictPolicy);
  if (j.Has("thumbCacheLimitMB")) c.thumbCacheLimitMB = j["thumbCacheLimitMB"].AsInt(c.thumbCacheLimitMB);

  const Json& pb = j["playback"];
  if (pb.IsObject()) {
    if (pb.Has("mute")) c.playback.mute = pb["mute"].AsBool();
    if (pb.Has("volume")) c.playback.volume = pb["volume"].AsDouble();
    if (pb.Has("fitMode")) c.playback.fitMode = pb["fitMode"].AsString();
    if (pb.Has("qualityCap")) c.playback.qualityCap = pb["qualityCap"].AsString();
    if (pb.Has("fpsCap")) c.playback.fpsCap = pb["fpsCap"].AsInt();
    if (pb.Has("hardwareDecode")) c.playback.hardwareDecode = pb["hardwareDecode"].AsBool();
    if (pb.Has("playbackRate")) c.playback.playbackRate = pb["playbackRate"].AsDouble();
  }

  const Json& rot = j["rotation"];
  if (rot.IsObject()) {
    if (rot.Has("enabled")) c.rotation.enabled = rot["enabled"].AsBool();
    if (rot.Has("intervalSec")) c.rotation.intervalSec = rot["intervalSec"].AsInt();
    if (rot.Has("order")) c.rotation.order = rot["order"].AsString();
    if (rot.Has("crossFolder")) c.rotation.crossFolder = rot["crossFolder"].AsString();
    const Json& tr = rot["transition"];
    if (tr.IsObject()) {
      if (tr.Has("type")) c.rotation.transition = tr["type"].AsString();
      if (tr.Has("durationMs")) c.rotation.transitionMs = tr["durationMs"].AsInt();
    }
  }

  const Json& pw = j["power"];
  if (pw.IsObject()) {
    if (pw.Has("pauseOnFullscreenExclusive")) c.power.pauseOnFullscreen = pw["pauseOnFullscreenExclusive"].AsBool();
    if (pw.Has("stopOnLockOrDisplayOff")) c.power.stopOnLock = pw["stopOnLockOrDisplayOff"].AsBool();
    if (pw.Has("batteryDowngrade")) c.power.batteryDowngrade = pw["batteryDowngrade"].AsBool();
    if (pw.Has("stopWhenUnmounted")) c.power.stopWhenUnmounted = pw["stopWhenUnmounted"].AsBool();
  }

  const Json& ap = j["appearance"];
  if (ap.IsObject()) {
    if (ap.Has("themeMode")) c.appearance.themeMode = ap["themeMode"].AsString();
    if (ap.Has("seedColor")) c.appearance.seedColor = ap["seedColor"].AsString();
    if (ap.Has("monet")) c.appearance.monet = ap["monet"].AsBool();
    if (ap.Has("reduceMotion")) c.appearance.reduceMotion = ap["reduceMotion"].AsBool();
  }

  if (const auto* arr = j["folders"].arrayPtr()) {
    for (const auto& o : *arr) {
      FolderCfg f;
      f.id = o["id"].AsString();
      f.path = o["path"].AsString();
      if (f.id.empty() || f.path.empty()) continue;
      f.enabled = o["enabled"].AsBool(true);
      f.watchEnabled = o["watchEnabled"].AsBool(true);
      if (o.Has("overrides")) f.ov = OvFromJson(o["overrides"]);
      c.folders.push_back(std::move(f));
    }
  }
  if (const auto* arr = j["items"].arrayPtr()) {
    for (const auto& o : *arr) {
      ItemCfg it;
      it.id = o["id"].AsString();
      it.folderId = o["folderId"].AsString();
      if (it.id.empty()) continue;
      it.enabled = o["enabled"].AsBool(true);
      if (o.Has("overrides")) it.ov = OvFromJson(o["overrides"]);
      c.items.push_back(std::move(it));
    }
  }
  const Json& st = j["state"];
  if (st.IsObject()) {
    if (st.Has("lastItemId")) c.state.lastItemId = st["lastItemId"].AsString();
    if (st.Has("rotationIndex")) c.state.rotationIndex = st["rotationIndex"].AsInt();
    if (st.Has("savedWallpaper")) c.state.savedWallpaper = st["savedWallpaper"].AsString();
  }
  c.Normalize();
  return c;
}

void Config::Normalize() {
  if (closeUiBehavior != "exit_all" && closeUiBehavior != "hide_to_tray")
    closeUiBehavior = "hide_to_tray";
  watchDebounceMs = std::clamp(watchDebounceMs, 200, 5000);
  thumbCacheLimitMB = std::clamp(thumbCacheLimitMB, 64, 8192);
  playback.fitMode = NormalizeFitMode(playback.fitMode);
  if (playback.qualityCap != "native" && QualityCapHeight(playback.qualityCap) == 0)
    playback.qualityCap = "native";
  playback.volume = std::clamp(playback.volume, 0.0, 1.0);
  if (playback.fpsCap != 0 && playback.fpsCap != 30 && playback.fpsCap != 60) playback.fpsCap = 0;
  if (playback.playbackRate < 0.25 || playback.playbackRate > 4.0) playback.playbackRate = 1.0;
  rotation.intervalSec = std::clamp(rotation.intervalSec, 5, 86400);
  rotation.transitionMs = std::clamp(rotation.transitionMs, 0, 5000);
  if (rotation.transition != "none" && rotation.transition != "fade") rotation.transition = "fade";
  if (rotation.order != "sequential" && rotation.order != "random" && rotation.order != "mixed")
    rotation.order = "sequential";
  if (rotation.crossFolder != "pool" && rotation.crossFolder != "round_robin" &&
      rotation.crossFolder != "weighted")
    rotation.crossFolder = "pool";
  if (importDefaultMode != "copy" && importDefaultMode != "move" && importDefaultMode != "reference")
    importDefaultMode = "copy";
  if (importConflictPolicy != "skip" && importConflictPolicy != "overwrite" &&
      importConflictPolicy != "rename")
    importConflictPolicy = "rename";
  if (appearance.themeMode != "system" && appearance.themeMode != "light" &&
      appearance.themeMode != "dark")
    appearance.themeMode = "system";
  if (appearance.seedColor.size() != 7 || appearance.seedColor[0] != '#') appearance.seedColor = "#6750A4";

  // Dedupe folders by id and path.
  std::vector<FolderCfg> fs;
  for (auto& f : folders) {
    bool dup = false;
    for (auto& g : fs) {
      if (g.id == f.id || _stricmp(g.path.c_str(), f.path.c_str()) == 0) dup = true;
    }
    if (!dup) fs.push_back(f);
  }
  folders.swap(fs);
}

bool ConfigStore::Load(std::string* err) {
  bool ok = false;
  std::string text = ReadAll(ConfigPath(), &ok);
  if (!ok || text.empty()) {
    text = ReadAll(ConfigPath() + L".bak", &ok);
    if (!ok || text.empty()) {
      {
        std::lock_guard<std::mutex> lk(mu_);
        cfg_ = Config();
        cfg_.Normalize();
        ++rev_;
      }
      Save(nullptr);
      return true;
    }
  }
  Json j;
  std::string perr;
  if (!Json::Parse(text, j, &perr)) {
    // Keep the corrupt file for forensics; never silently lose user data.
    std::wstring bad = ConfigPath() + FormatW(L".corrupt-%lld", (long long)NowUnixMs());
    CopyFileW(ConfigPath().c_str(), bad.c_str(), FALSE);
    if (err) *err = "config parse error: " + perr;
    LOGE("config parse error: %s", perr.c_str());
    std::lock_guard<std::mutex> lk(mu_);
    cfg_ = Config();
    cfg_.Normalize();
    ++rev_;
    return false;
  }
  if (j["schemaVersion"].AsInt(1) > kSchema) {
    LOGW("config schema %d newer than supported %d; reading best-effort",
         j["schemaVersion"].AsInt(), kSchema);
  }
  Config next = Config::FromJson(j);
  next.schemaVersion = kSchema;
  std::lock_guard<std::mutex> lk(mu_);
  cfg_ = std::move(next);
  ++rev_;
  return true;
}

bool ConfigStore::Save(std::string* err) {
  std::string text;
  {
    std::lock_guard<std::mutex> lk(mu_);
    text = cfg_.ToJson().Dump(2);
  }
  text += "\n";
  EnsureDir(AppDataDir());
  return WriteAllAtomic(ConfigPath(), text, err);
}

Config ConfigStore::Snapshot() const {
  std::lock_guard<std::mutex> lk(mu_);
  return cfg_;
}

uint64_t ConfigStore::Revision() const {
  std::lock_guard<std::mutex> lk(mu_);
  return rev_;
}

void ConfigStore::Mutate(void (*fn)(Config&, void*), void* user) {
  std::lock_guard<std::mutex> lk(mu_);
  fn(cfg_, user);
  cfg_.Normalize();
  ++rev_;
}

bool ConfigStore::ApplyPatch(const Json& patches, std::string* err) {
  const auto* arr = patches.arrayPtr();
  if (!arr) {
    if (err) *err = "patches must be an array";
    return false;
  }
  Json root;
  {
    std::lock_guard<std::mutex> lk(mu_);
    root = cfg_.ToJson();
  }
  for (const auto& p : *arr) {
    const auto* path = p["path"].arrayPtr();
    if (!path || path->empty()) {
      if (err) *err = "patch.path must be a non-empty array";
      return false;
    }
    Json* cur = &root;
    for (size_t i = 0; i + 1 < path->size(); ++i) {
      cur = ResolveChild(*cur, (*path)[i].AsString());
      if (!cur) {
        if (err) *err = "patch path not found: " + (*path)[i].AsString();
        return false;
      }
    }
    const std::string& leaf = path->back().AsString();
    if (cur->IsArray()) {
      // Whole-array replacement only (e.g. items list); element edits use the id form.
      *cur = p["value"];
    } else {
      (*cur)[leaf] = p["value"];
    }
  }
  Config next = Config::FromJson(root);
  next.schemaVersion = kSchema;
  {
    std::lock_guard<std::mutex> lk(mu_);
    cfg_ = std::move(next);
    ++rev_;
  }
  return true;
}

Effective ConfigStore::Resolve(const std::string& folderId, const std::string& itemId) const {
  std::lock_guard<std::mutex> lk(mu_);
  Effective e;
  e.fitMode = NormalizeFitMode(cfg_.playback.fitMode);
  e.qualityCap = cfg_.playback.qualityCap;
  e.mute = cfg_.playback.mute;
  e.volume = cfg_.playback.volume;
  e.playbackRate = cfg_.playback.playbackRate;
  e.weight = 1.0;

  const Overrides* f = nullptr;
  for (const auto& fo : cfg_.folders)
    if (fo.id == folderId) f = &fo.ov;
  const Overrides* it = nullptr;
  for (const auto& io : cfg_.items)
    if (io.id == itemId) it = &io.ov;

  for (const Overrides* o : {f, it}) {
    if (!o) continue;
    if (o->fitMode) e.fitMode = NormalizeFitMode(*o->fitMode);
    if (o->qualityCap) e.qualityCap = *o->qualityCap;
    if (o->mute) e.mute = *o->mute;
    if (o->volume) e.volume = std::clamp(*o->volume, 0.0, 1.0);
    if (o->playbackRate) e.playbackRate = std::clamp(*o->playbackRate, 0.25, 4.0);
    if (o->weight) e.weight = std::max(0.0, *o->weight);
  }
  return e;
}

bool ConfigStore::AddFolder(const std::string& absPathUtf8, std::string* err) {
  std::lock_guard<std::mutex> lk(mu_);
  for (const auto& f : cfg_.folders) {
    if (_stricmp(f.path.c_str(), absPathUtf8.c_str()) == 0) {
      if (err) *err = "folder already added";
      return false;
    }
  }
  FolderCfg f;
  f.path = absPathUtf8;
  f.id = MakeFolderId(absPathUtf8);
  cfg_.folders.push_back(f);
  ++rev_;
  return true;
}

void ConfigStore::RemoveFolder(const std::string& folderId) {
  std::lock_guard<std::mutex> lk(mu_);
  auto& fs = cfg_.folders;
  fs.erase(std::remove_if(fs.begin(), fs.end(),
                          [&](const FolderCfg& f) { return f.id == folderId; }),
           fs.end());
  auto& is = cfg_.items;
  is.erase(std::remove_if(is.begin(), is.end(),
                          [&](const ItemCfg& i) { return i.folderId == folderId; }),
           is.end());
  ++rev_;
}

}  // namespace tw
