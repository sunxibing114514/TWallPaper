#pragma once
#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>

#include <string>
#include <unordered_map>
#include <vector>

#include "common/raii.h"
#include "theme.h"

namespace tw {

struct Rect {
  float l = 0, t = 0, r = 0, b = 0;
  float w() const { return r - l; }
  float h() const { return b - t; }
  bool contains(float x, float y) const { return x >= l && x <= r && y >= t && y <= b; }
  Rect inset(float d) const { return {l + d, t + d, r - d, b - d}; }
};

struct Input {
  float x = 0, y = 0;
  bool down = false;
  bool pressed = false;
  bool released = false;
  int wheel = 0;
  int key = 0;
  bool shift = false;
};

enum class BtnStyle { Filled, Tonal, Text, Outlined };

// Immediate-mode MD3 widget kit: draw + hit-test in one pass, no retained tree.
class Ui {
 public:
  bool init(ID2D1Factory* d2d, IDWriteFactory* dw, const std::wstring& fontFamily);
  void begin(ID2D1HwndRenderTarget* rt, const Palette& pal, Input in, float dt, float scale);
  // Releases the cached IDWriteTextFormats (they bake the DPI scale at creation time).
  void resetFormatCache();
  // Call right after the render target is thrown away, so the next begin() rebuilds its brush even if
  // the new target lands on the same address as the freed one.
  void onTargetLost() { ++targetGen_; }
  void end();

  void pushClip(Rect r);
  void popClip();

  void fill(Rect r, float radius, D2D1_COLOR_F color, float alpha = 1.0f);
  void stroke(Rect r, float radius, D2D1_COLOR_F color, float width = 1.0f);
  void text(Rect r, const std::wstring& s, float size, D2D1_COLOR_F color, int align = 0,
            bool wrap = false);
  void textAt(float x, float y, const std::wstring& s, float size, D2D1_COLOR_F color);
  float textW(const std::wstring& s, float size);
  // Height the text needs when wrapped to `width` logical units. Lets pages size their boxes from
  // the real text instead of a guess, so nothing gets cut off.
  float textHeight(const std::wstring& s, float size, float width, bool wrap = true);
  // Shortens `s` with a trailing ellipsis so it fits in `width` logical units. File names and
  // folder paths are user data: drawing them into a fixed box used to cut them mid-glyph.
  std::wstring ellipsize(const std::wstring& s, float size, float width);
  void circle(float cx, float cy, float radius, D2D1_COLOR_F color);
  void drawBitmap(ID2D1Bitmap* bmp, Rect r, float opacity = 1.0f);

  bool button(int id, Rect r, const std::wstring& label, BtnStyle style);
  bool toggle(int id, Rect r, bool& value);
  bool slider(int id, Rect r, float& value, float minV, float maxV, const std::wstring& suffix);
  int segmented(int id, Rect r, const std::vector<std::wstring>& labels, int sel);
  bool chip(int id, Rect r, const std::wstring& label, bool& selected);
  bool listItem(int id, Rect r, const std::wstring& title, const std::wstring& sub, bool enabled);
  bool rowButton(int id, Rect r);

  void card(Rect r, bool high = false);
  void progress(Rect r, float t);
  void snackbar(const std::wstring& msg, int ms = 2600);
  void tooltip(const std::wstring& msg);

  int focusId = 0;
  void focusNext(bool backwards);
  bool keyActivate(int id);
  // Input capture was stolen (alt-tab, a modal dialog, a UAC prompt): drop the pressed widget so a
  // slider does not keep chasing a mouse that is no longer ours.
  void cancelInteraction();

  IDWriteFactory* dwrite() const { return dw_; }

 private:
  bool clicked(int id, Rect r);
  bool hovered(int id, Rect r);
  // True when (x,y) is inside every clip currently pushed. Widgets scrolled under the header keep
  // their rects; without this they stay clickable while invisible, which reads as "taps land on the
  // wrong control".
  bool reachable(float x, float y) const;
  float state(int id, Rect r);
  void ripple(int id, Rect r);
  IDWriteTextFormat* format(float size, int align, bool wrap);
  // Logical -> device pixels. All layout is written in 96-DPI units; the render target runs at
  // 96 DPI too, so this is the only place the display scale is applied.
  D2D1_RECT_F Dev(Rect r) const;
  ID2D1SolidColorBrush* Br(D2D1_COLOR_F c);

  ID2D1HwndRenderTarget* rt_ = nullptr;
  ID2D1Factory* d2d_ = nullptr;
  IDWriteFactory* dw_ = nullptr;
  IDWriteTextFormat* baseFmt_ = nullptr;
  // Bumped by App whenever it throws the render target away (device loss, resize failure, DPI move).
  // A fresh target is often allocated at the same address as the freed one, so the pointer itself
  // cannot tell a new device from the old one.
  unsigned targetGen_ = 0;
  unsigned boundGen_ = 0;
  ComPtr<ID2D1SolidColorBrush> brush_;  // reused for every fill/stroke/text draw
  Palette pal_{};
  Input in_{};
  float scale_ = 1.0f;
  float dt_ = 0.016f;
  std::unordered_map<int, float> state_;
  std::unordered_map<int, ULONGLONG> rippleStart_;
  std::unordered_map<int, D2D1_POINT_2F> rippleOrigin_;
  std::unordered_map<int, IDWriteTextFormat*> fmtCache_;
  // Measured wrapped-text heights. Pages measure their notes from the real text on every frame;
  // creating a text layout for each one 60 times a second showed up as input lag on big pages.
  std::unordered_map<std::wstring, float> textHCache_;
  // Measured shortening results. Folder paths and file names are re-ellipsised on every frame, and
  // each miss costs a binary search of text layouts — the single most expensive per-frame call on a
  // folder page before it was cached.
  std::unordered_map<std::wstring, std::wstring> ellipsisCache_;
  std::vector<int> focusOrder_;
  int activeId_ = 0;
  std::vector<D2D1_RECT_F> clips_;
  std::wstring snack_;
  ULONGLONG snackUntil_ = 0;
  std::wstring font_;
};

}  // namespace tw
