#pragma once
#include <random>
#include <string>
#include <vector>

#include "common/config.h"
#include "library/library.h"

namespace tw {

// Rotation order / cross-folder policy. Not thread-safe; used from the Host UI thread.
class Playlist {
 public:
  void Rebuild(const Config& cfg, const std::vector<MediaItem>& all);
  // Index into items(), or -1 when empty. `currentId` may be empty.
  int Next(const std::string& currentId);
  const std::vector<MediaItem>& items() const { return items_; }
  const MediaItem* Find(const std::string& id) const;

 private:
  int PickSequential(int cur) const;
  int PickRandom(int cur);
  int PickWeighted();
  int PickRoundRobin();

  std::vector<MediaItem> items_;
  std::vector<double> weights_;
  std::vector<std::string> folderOrder_;
  RotationCfg rot_;
  std::mt19937 rng_{std::random_device{}()};
  size_t rrFolder_ = 0;
  int cursor_ = -1;
};

}  // namespace tw
