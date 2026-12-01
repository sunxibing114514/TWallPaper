#pragma once
#include <d2d1.h>

#include <functional>
#include <string>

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
};

struct Actions {
  std::function<void(const Json&)> patch;
  std::function<void(const char*, Json)> command;
  std::function<void(const std::wstring&)> toast;
  std::function<void(int)> goPage;
};

// Draws one page at (x,y) with width w; returns the content height.
float DrawPage(Ui& ui, const Palette& pal, SettingsState& st, Actions& act, int page, float x,
               float y, float w);

Json MakePatch(const std::vector<std::string>& path, Json value);

}  // namespace tw
