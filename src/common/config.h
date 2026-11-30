#pragma once
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "json.h"

namespace tw {

// Three-level override: item > folder > global.
struct Overrides {
  std::optional<std::string> fitMode;
  std::optional<std::string> qualityCap;
  std::optional<bool> mute;
  std::optional<double> volume;
  std::optional<double> playbackRate;
  std::optional<double> weight;
  bool Empty() const {
    return !fitMode && !qualityCap && !mute && !volume && !playbackRate && !weight;
  }
};

struct FolderCfg {
  std::string id;
  std::string path;  // absolute, UTF-8
  bool enabled = true;
  bool watchEnabled = true;
  Overrides ov;
};

struct ItemCfg {
  std::string id;
  std::string folderId;
  bool enabled = true;
  Overrides ov;
};

struct PlaybackCfg {
  bool mute = true;
  double volume = 0.0;
  std::string fitMode = "fill";      // fill|fit|stretch|center|tile
  std::string qualityCap = "native"; // native|2160|1440|1080|720|480
  int fpsCap = 0;                    // 0 = native
  bool hardwareDecode = true;
  double playbackRate = 1.0;
};

struct RotationCfg {
  bool enabled = true;
  int intervalSec = 300;             // 5..86400
  std::string order = "sequential";  // sequential|random|mixed
  std::string crossFolder = "pool";  // pool|round_robin|weighted
  std::string transition = "fade";   // none|fade
  int transitionMs = 400;            // 0..5000
};

struct PowerCfg {
  bool pauseOnFullscreen = true;
  bool stopOnLock = true;
  bool batteryDowngrade = true;
  bool stopWhenUnmounted = true;
};

struct AppearanceCfg {
  std::string themeMode = "system";  // system|light|dark
  std::string seedColor = "#6750A4";
  bool monet = true;
  bool reduceMotion = false;
};

struct StateCfg {
  std::string lastItemId;
  int rotationIndex = 0;
  // 我们改动过的桌面壁纸原值（UTF-8 路径）。只有真的替换过壁纸才非空：
  // 进程被强杀/崩溃后，下次启动据此把用户的壁纸还回去。
  std::string savedWallpaper;
};

struct Config {
  int schemaVersion = 1;
  std::string closeUiBehavior = "hide_to_tray";  // exit_all|hide_to_tray
  bool wallpaperEnabled = true;
  bool autostart = false;
  bool trayIconEnabled = true;
  bool watchEnabled = true;
  int watchDebounceMs = 800;
  std::string importDefaultMode = "copy";      // copy|move|reference
  std::string importConflictPolicy = "rename"; // skip|overwrite|rename
  int thumbCacheLimitMB = 500;

  PlaybackCfg playback;
  RotationCfg rotation;
  PowerCfg power;
  AppearanceCfg appearance;
  StateCfg state;

  std::vector<FolderCfg> folders;
  std::vector<ItemCfg> items;

  Json ToJson() const;
  static Config FromJson(const Json& j);
  void Normalize();  // clamp + dedupe + defaults
};

struct Effective {
  std::string fitMode;
  std::string qualityCap;
  bool mute = true;
  double volume = 0.0;
  double playbackRate = 1.0;
  double weight = 1.0;
};

// Thread-safe snapshot store. The UI thread patches it, the render thread and the library worker
// read copies of it; every accessor takes the same mutex so a patch can never be read half-applied.
class ConfigStore {
 public:
  bool Load(std::string* err);
  bool Save(std::string* err);
  Config Snapshot() const;
  Config GetSnapshot() const { return Snapshot(); }
  void Mutate(void (*fn)(Config&, void*), void* user);
  bool ApplyPatch(const Json& patches, std::string* err);  // array of {path:[...], value:...}
  Effective Resolve(const std::string& folderId, const std::string& itemId) const;
  bool AddFolder(const std::string& absPathUtf8, std::string* err);
  void RemoveFolder(const std::string& folderId);
  uint64_t Revision() const;

 private:
  mutable std::mutex mu_;
  Config cfg_;
  uint64_t rev_ = 0;
};

std::string MakeFolderId(const std::string& path);
std::string MakeItemId(const std::string& folderId, const std::string& relPath);
std::string NormalizeFitMode(const std::string& v);
int QualityCapHeight(const std::string& q);  // 0 = native

}  // namespace tw
