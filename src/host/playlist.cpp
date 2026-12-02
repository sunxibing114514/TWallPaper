#include "playlist.h"

#include <algorithm>
#include <unordered_map>
#include <unordered_set>

#include "common/log.h"

namespace tw {

void Playlist::Rebuild(const Config& cfg, const std::vector<MediaItem>& all) {
  rot_ = cfg.rotation;
  items_.clear();
  weights_.clear();
  folderOrder_.clear();
  // A folder switch only reached the library scan before, so switching a folder off kept every one
  // of its files in the rotation until the next rescan.
  std::unordered_set<std::string> off;
  for (const auto& f : cfg.folders)
    if (!f.enabled) off.insert(f.id);
  for (const auto& it : all) {
    if (!it.enabled || it.missing || it.unsupported) continue;
    if (!off.empty() && off.count(it.folderId)) continue;
    items_.push_back(it);
  }
  // Weights come from item/folder overrides. Look them up through maps: the nested loop this
  // replaced was O(items x overrides), i.e. 5000 x 5000 string compares on the UI thread for a large
  // library — a multi-second freeze on every rotation tick and every structural edit.
  std::unordered_map<std::string, double> folderWeight;
  folderWeight.reserve(cfg.folders.size() * 2 + 8);
  for (const auto& f : cfg.folders)
    if (f.ov.weight) folderWeight.emplace(f.id, *f.ov.weight);  // first entry wins, as before
  std::unordered_map<std::string, double> itemWeight;
  itemWeight.reserve(cfg.items.size() * 2 + 8);
  for (const auto& ci : cfg.items)
    if (ci.ov.weight) itemWeight.emplace(ci.id, *ci.ov.weight);
  weights_.assign(items_.size(), 1.0);
  for (size_t i = 0; i < items_.size(); ++i) {
    double w = 1.0;
    if (auto f = folderWeight.find(items_[i].folderId); f != folderWeight.end()) w = f->second;
    if (auto c = itemWeight.find(items_[i].id); c != itemWeight.end()) w = c->second;
    weights_[i] = std::max(0.0, w);
  }
  for (const auto& it : items_) {
    if (std::find(folderOrder_.begin(), folderOrder_.end(), it.folderId) == folderOrder_.end())
      folderOrder_.push_back(it.folderId);
  }
  if (cursor_ >= (int)items_.size()) cursor_ = -1;
  LOGI("playlist rebuilt: %zu items, %zu folders", items_.size(), folderOrder_.size());
}

const MediaItem* Playlist::Find(const std::string& id) const {
  for (const auto& it : items_)
    if (it.id == id) return &it;
  return nullptr;
}

int Playlist::PickSequential(int cur) const {
  if (items_.empty()) return -1;
  return (cur + 1 + (int)items_.size()) % (int)items_.size();
}

int Playlist::PickRandom(int cur) {
  if (items_.empty()) return -1;
  if (items_.size() == 1) return 0;
  std::uniform_int_distribution<int> d(0, (int)items_.size() - 1);
  int n = d(rng_);
  if (n == cur) n = (n + 1) % (int)items_.size();
  return n;
}

int Playlist::PickWeighted() {
  if (items_.empty()) return -1;
  double total = 0;
  for (double w : weights_) total += w;
  if (total <= 0) return PickRandom(cursor_);
  std::uniform_real_distribution<double> d(0.0, total);
  double r = d(rng_);
  for (size_t i = 0; i < items_.size(); ++i) {
    r -= weights_[i];
    if (r <= 0) return (int)i;
  }
  return (int)items_.size() - 1;
}

int Playlist::PickRoundRobin() {
  if (folderOrder_.empty()) return -1;
  for (size_t tries = 0; tries < folderOrder_.size(); ++tries) {
    const std::string& fid = folderOrder_[rrFolder_ % folderOrder_.size()];
    rrFolder_ = (rrFolder_ + 1) % folderOrder_.size();
    std::vector<int> idx;
    for (size_t i = 0; i < items_.size(); ++i)
      if (items_[i].folderId == fid) idx.push_back((int)i);
    if (idx.empty()) continue;
    std::uniform_int_distribution<size_t> d(0, idx.size() - 1);
    return idx[d(rng_)];
  }
  return -1;
}

int Playlist::Next(const std::string& currentId) {
  if (items_.empty()) return -1;
  int cur = -1;
  for (size_t i = 0; i < items_.size(); ++i)
    if (items_[i].id == currentId) cur = (int)i;

  int next = -1;
  if (rot_.crossFolder == "round_robin") {
    next = PickRoundRobin();
  } else if (rot_.crossFolder == "weighted") {
    next = PickWeighted();
  } else if (rot_.order == "random") {
    next = PickRandom(cur);
  } else if (rot_.order == "mixed") {
    std::uniform_int_distribution<int> coin(0, 1);
    next = coin(rng_) ? PickRandom(cur) : PickSequential(cur);
  } else {
    next = PickSequential(cur);
  }
  if (next < 0) next = 0;
  cursor_ = next;
  return next;
}

}  // namespace tw
