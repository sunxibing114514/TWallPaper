#pragma once
#include <d2d1.h>

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "common/config.h"
#include "common/json.h"
#include "theme.h"
#include "ui.h"

namespace tw {

enum PageId {
  kPageLibrary = 0,
  kPageFolder,
  kPageRotation,
  kPagePlayback,
  kPageWatching,
  kPageAppearance,
  kPageBehavior,
  kPagePerformance,
  kPageAbout,
  kPageCount
};

const wchar_t* PageName(int page);

struct SettingsState {
  Config cfg;
  Json snapshot;
  Json welcome;
  bool connected = false;
  std::string selectedFolder;
  std::function<void(const std::wstring&)> toast;
  // Returns a cached bitmap for a thumbnail path (may be null while loading).
  std::function<ID2D1Bitmap*(const std::wstring&)> thumb;
  // Opens the native folder picker; returns empty when cancelled.
  std::function<std::wstring()> pickFolder;
  // Opens the native multi-file picker.
  std::function<std::vector<std::wstring>()> pickFiles;
  // Visible band of the scroll view, in logical units (set by App::Paint before DrawPage). Pages use
  // it to skip widgets that are scrolled out of sight: a 5000-item folder must not draw 5000 cards
  // every frame just because the user is hovering a button.
  float viewTop = 0, viewBottom = 0, contentH = 0;
  bool HasView() const { return viewBottom > viewTop; }
  // Item indices grouped by folder id, rebuilt once per snapshot. The folder grid used to walk the
  // entire library and allocate a std::string for every entry on every frame — with a 5000-item
  // library that alone made hovering (which repaints) feel sluggish. Indices, not pointers: a
  // snapshot keeps being extended (perf frames), which moves the Json nodes themselves.
  std::map<std::string, std::vector<size_t>> itemsByFolder;
  void ReindexItems();
  const std::vector<size_t>* ItemsFor(const std::string& folderId) const;
  // Two-step confirmation for "remove folder". A modal MessageBox from inside Paint would run a
  // nested message loop while the D2D target is mid-BeginDraw, so the confirmation lives in the
  // page itself: the first click arms the button, the second (within a few seconds) commits.
  std::string removeConfirmId;
  uint64_t removeConfirmAt = 0;
  // A folder that was just added is empty until the Host finishes scanning it. Showing "没有可用的
  // 图片或视频" during that window reads as "the add failed", so the page says it is scanning instead.
  std::string scanningFolderId;
  uint64_t scanningUntil = 0;
};

struct Actions {
  std::function<void(const Json&)> patch;
  std::function<void(const char*, Json)> command;
  std::function<void(const std::wstring&)> toast;
  std::function<void(int)> goPage;
  HWND hwnd = nullptr;  // for posting work that must not run inside the paint pass
};

// Draws one page at (x,y) with width w; returns the content height.
float DrawPage(Ui& ui, const Palette& pal, SettingsState& st, Actions& act, int page, float x,
               float y, float w);

Json MakePatch(const std::vector<std::string>& path, Json value);

}  // namespace tw
