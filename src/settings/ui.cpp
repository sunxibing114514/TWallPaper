#include "ui.h"

#include <algorithm>
#include <cmath>

namespace tw {
namespace {
D2D1_ROUNDED_RECT RR(D2D1_RECT_F r, float radius) {
  float m = std::min(radius, std::min(r.right - r.left, r.bottom - r.top) * 0.5f);
  return D2D1::RoundedRect(r, m, m);
}
}  // namespace

bool Ui::init(ID2D1Factory* d2d, IDWriteFactory* dw, const std::wstring& fontFamily) {
  d2d_ = d2d;
  dw_ = dw;
  font_ = fontFamily;
  // resetFormatCache() now also (re)creates baseFmt_; drop that one before overwriting the pointer.
  resetFormatCache();
  if (baseFmt_) {
    baseFmt_->Release();
    baseFmt_ = nullptr;
  }
  if (FAILED(dw_->CreateTextFormat(font_.c_str(), nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                   DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 14.0f,
                                   L"zh-CN", &baseFmt_)))
    return false;
  return true;
}

void Ui::begin(ID2D1HwndRenderTarget* rt, const Palette& pal, Input in, float dt, float scale) {
  // Brushes belong to the target they were created on; a recreated target (driver reset, DPI move)
  // would otherwise be handed a brush from the old one and every draw would fail. Comparing the
  // pointer alone is not enough: the old target is released first, so a fresh one is routinely
  // allocated at the same address (ABA), the comparison matches, and the stale brush survives.
  if (rt != rt_ || targetGen_ != boundGen_) brush_.reset();
  rt_ = rt;
  boundGen_ = targetGen_;
  pal_ = pal;
  in_ = in;
  dt_ = dt > 0 ? std::min(dt, 0.05f) : 0.016f;
  scale_ = scale > 0 ? scale : 1.0f;
  focusOrder_.clear();
  clips_.clear();
}

D2D1_RECT_F Ui::Dev(Rect r) const {
  return D2D1::RectF(r.l * scale_, r.t * scale_, r.r * scale_, r.b * scale_);
}

ID2D1SolidColorBrush* Ui::Br(D2D1_COLOR_F c) {
  if (!rt_) return nullptr;
  if (!brush_) {
    if (FAILED(rt_->CreateSolidColorBrush(c, brush_.put()))) return nullptr;
    return brush_.get();
  }
  brush_->SetColor(c);
  return brush_.get();
}

void Ui::resetFormatCache() {
  for (auto& kv : fmtCache_)
    if (kv.second) kv.second->Release();
  fmtCache_.clear();
  textHCache_.clear();
  ellipsisCache_.clear();
  if (baseFmt_) {
    baseFmt_->Release();
    baseFmt_ = nullptr;
  }
  // baseFmt_ is the fallback format() hands out when CreateTextFormat fails, and textW() bails out
  // entirely without it. Only init() used to create it, so the WM_DPICHANGED path — which calls this
  // to rebuild device-independent formats at the new scale — left it null for the rest of the
  // session: every label stopped being ellipsized and tooltips collapsed to their minimum width.
  if (dw_) {
    dw_->CreateTextFormat(font_.c_str(), nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                          DWRITE_FONT_STRETCH_NORMAL, 14.0f, L"zh-CN", &baseFmt_);
  }
}

IDWriteTextFormat* Ui::format(float size, int align, bool wrap) {
  int key = (int)(size * 10) * 100 + align * 10 + (wrap ? 1 : 0);
  auto it = fmtCache_.find(key);
  if (it != fmtCache_.end()) return it->second;
  IDWriteTextFormat* f = nullptr;
  if (FAILED(dw_->CreateTextFormat(font_.c_str(), nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                   DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                   size * scale_, L"zh-CN", &f)))
    return baseFmt_;
  f->SetTextAlignment(align == 0 ? DWRITE_TEXT_ALIGNMENT_LEADING
                                 : (align == 1 ? DWRITE_TEXT_ALIGNMENT_CENTER
                                               : DWRITE_TEXT_ALIGNMENT_TRAILING));
  f->SetParagraphAlignment(wrap ? DWRITE_PARAGRAPH_ALIGNMENT_NEAR
                               : DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
  f->SetWordWrapping(wrap ? DWRITE_WORD_WRAPPING_WRAP : DWRITE_WORD_WRAPPING_NO_WRAP);
  fmtCache_[key] = f;
  return f;
}

void Ui::fill(Rect r, float radius, D2D1_COLOR_F color, float alpha) {
  if (!rt_ || r.w() <= 0 || r.h() <= 0) return;
  ID2D1SolidColorBrush* b = Br(WithAlpha(color, color.a * alpha));
  if (!b) return;
  if (radius <= 0.1f)
    rt_->FillRectangle(Dev(r), b);
  else
    rt_->FillRoundedRectangle(RR(Dev(r), radius * scale_), b);
}

void Ui::stroke(Rect r, float radius, D2D1_COLOR_F color, float width) {
  if (!rt_) return;
  ID2D1SolidColorBrush* b = Br(color);
  if (!b) return;
  if (radius <= 0.1f)
    rt_->DrawRectangle(Dev(r), b, width * scale_);
  else
    rt_->DrawRoundedRectangle(RR(Dev(r), radius * scale_), b, width * scale_);
}

void Ui::text(Rect r, const std::wstring& s, float size, D2D1_COLOR_F color, int align, bool wrap) {
  if (!rt_ || s.empty()) return;
  IDWriteTextFormat* fmt = format(size, align, wrap);
  if (!fmt) return;
  ID2D1SolidColorBrush* b = Br(color);
  if (!b) return;
  // D2D clips the glyph run to the rect it is given, and a line box is taller than its font size
  // (~1.3x), so a label drawn in a rect exactly `size` tall loses the top of Chinese glyphs and the
  // descenders of Latin text. Give single-line text a little vertical slack; wrapped paragraphs keep
  // their rect and start at the top instead of being centred into a half-visible line.
  D2D1_RECT_F rc = Dev(r);
  if (!wrap) {
    const float pad = size * 0.28f * scale_;
    rc.top -= pad;
    rc.bottom += pad;
  }
  rt_->DrawText(s.c_str(), (UINT32)s.size(), fmt, rc, b, D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

void Ui::textAt(float x, float y, const std::wstring& s, float size, D2D1_COLOR_F color) {
  text({x, y, x + 2000, y + size * 2.2f}, s, size, color, 0, false);
}

float Ui::textW(const std::wstring& s, float size) {
  if (!baseFmt_) return 0;
  ComPtr<IDWriteTextLayout> layout;
  if (FAILED(dw_->CreateTextLayout(s.c_str(), (UINT32)s.size(), format(size, 0, false), 4000,
                                   200, layout.put())))
    return 0;
  DWRITE_TEXT_METRICS m{};
  layout->GetMetrics(&m);
  return m.widthIncludingTrailingWhitespace;
}

float Ui::textHeight(const std::wstring& s, float size, float width, bool wrap) {
  if (!dw_ || s.empty()) return size * 1.4f;
  std::wstring key = s;
  key += L'\x1f';
  key += std::to_wstring((int)(size * 10));
  key += L'/';
  key += std::to_wstring((int)(width * 2));
  key += wrap ? L'w' : L'n';
  auto cached = textHCache_.find(key);
  if (cached != textHCache_.end()) return cached->second;
  ComPtr<IDWriteTextLayout> layout;
  float h = size * 1.4f;
  if (SUCCEEDED(dw_->CreateTextLayout(s.c_str(), (UINT32)s.size(), format(size, 0, wrap),
                                      std::max(1.0f, width * scale_), 4000, layout.put()))) {
    DWRITE_TEXT_METRICS m{};
    if (SUCCEEDED(layout->GetMetrics(&m)) && m.height > 0) h = m.height / scale_ + 2.0f;
  }
  if (textHCache_.size() > 512) textHCache_.clear();
  textHCache_[std::move(key)] = h;
  return h;
}

std::wstring Ui::ellipsize(const std::wstring& s, float size, float width) {
  if (s.empty() || width <= 0.0f) return s;
  // Cheap pre-check first: laying out every visible label each frame just to learn that it fits
  // was measurably expensive on a 200-item grid. CJK glyphs are ~1em wide, Latin ~0.55em — but the
  // estimate must never understate a string, or this returns text that does not fit and text() clips
  // its tail mid-glyph (exactly the symptom the function exists to prevent). Wide Latin (W, M) is
  // ~0.97em, so everything that is not CJK is charged a full em: the memoised path below absorbs the
  // few extra layouts that costs.
  float est = 0.0f;
  for (wchar_t c : s) est += (c >= 0x2E80 ? 1.0f : 1.0f) * size;
  if (est <= width * 0.98f) return s;
  // Everything past this point costs several text layouts. The same path/name is asked for on every
  // frame (and every mouse move repaints), so the result is memoised per (text, size, width).
  std::wstring cacheKey = s;
  cacheKey += L'\x1f';
  cacheKey += std::to_wstring((int)(size * 10));
  cacheKey += L'/';
  cacheKey += std::to_wstring((int)(width * 2));
  auto hit = ellipsisCache_.find(cacheKey);
  if (hit != ellipsisCache_.end()) return hit->second;
  const float avail = width * scale_;
  if (textW(s, size) <= avail) return s;
  static const std::wstring kEll = L"…";
  const float ellW = textW(kEll, size);
  if (ellW >= avail) return kEll;
  auto fits = [&](size_t n) {
    std::wstring cand = s.substr(0, n);
    cand += kEll;
    return textW(cand, size) <= avail;
  };
  size_t lo = 0, hi = s.size();
  while (lo < hi) {
    size_t mid = (lo + hi + 1) / 2;
    if (mid < s.size() && (s[mid] & 0xFC00) == 0xDC00) --mid;  // never split a surrogate pair
    if (mid <= lo) break;                                      // no progress left: keep `lo`
    if (fits(mid))
      lo = mid;
    else
      hi = mid - 1;
  }
  std::wstring out = s.substr(0, lo);
  while (!out.empty() && (out.back() & 0xFC00) == 0xD800) out.pop_back();
  out += kEll;
  if (ellipsisCache_.size() > 512) ellipsisCache_.clear();
  ellipsisCache_[std::move(cacheKey)] = out;
  return out;
}

void Ui::circle(float cx, float cy, float radius, D2D1_COLOR_F color) {
  if (!rt_) return;
  ID2D1SolidColorBrush* b = Br(color);
  if (!b) return;
  const float rr = radius * scale_;
  rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx * scale_, cy * scale_), rr, rr), b);
}

void Ui::drawBitmap(ID2D1Bitmap* bmp, Rect r, float opacity) {
  if (!rt_ || !bmp) return;
  float w = (float)bmp->GetSize().width, h = (float)bmp->GetSize().height;
  if (w <= 0 || h <= 0) return;
  // Cover-fit inside the cell, clipped to the rounded rect.
  float k = std::max(r.w() / w, r.h() / h);
  float dw = w * k, dh = h * k;
  Rect dst{(r.l + r.r - dw) * 0.5f, (r.t + r.b - dh) * 0.5f, (r.l + r.r + dw) * 0.5f,
           (r.t + r.b + dh) * 0.5f};
  pushClip(r);
  rt_->DrawBitmap(bmp, Dev(dst), opacity, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR,
                  D2D1::RectF(0, 0, w, h));
  popClip();
}

void Ui::pushClip(Rect r) {
  if (!rt_) return;
  D2D1_RECT_F rc = Dev(r);
  rt_->PushAxisAlignedClip(rc, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
  clips_.push_back(rc);
}

void Ui::popClip() {
  if (!rt_ || clips_.empty()) return;
  rt_->PopAxisAlignedClip();
  clips_.pop_back();
}

float Ui::state(int id, Rect r) {
  float target = hovered(id, r) || focusId == id ? 1.0f : 0.0f;
  float& v = state_[id];
  v += (target - v) * std::min(1.0f, dt_ * 16.0f);
  return v;
}

bool Ui::reachable(float x, float y) const {
  // clips_ holds device-space rects (Dev() already applied), so compare in that space.
  const float px = x * scale_, py = y * scale_;
  for (const auto& c : clips_)
    if (px < c.left || px > c.right || py < c.top || py > c.bottom) return false;
  return true;
}

bool Ui::hovered(int, Rect r) { return r.contains(in_.x, in_.y) && reachable(in_.x, in_.y); }

bool Ui::clicked(int id, Rect r) {
  bool result = false;
  const bool hit = r.contains(in_.x, in_.y) && reachable(in_.x, in_.y);
  if (in_.pressed && hit) {
    activeId_ = id;
    focusId = id;
    rippleStart_[id] = GetTickCount64();
    rippleOrigin_[id] = D2D1::Point2F(in_.x, in_.y);
  }
  if (in_.released && activeId_ == id) {
    if (hit) result = true;
    activeId_ = 0;
  }
  return result;
}

void Ui::cancelInteraction() {
  activeId_ = 0;
  in_.down = false;
  in_.pressed = false;
  in_.released = false;
}

void Ui::ripple(int id, Rect r) {
  auto it = rippleStart_.find(id);
  if (it == rippleStart_.end()) return;
  float t = (float)(GetTickCount64() - it->second) / 450.0f;
  if (t >= 1.0f) {
    rippleStart_.erase(it);
    return;
  }
  auto org = rippleOrigin_[id];
  float maxR = std::max(r.w(), r.h()) * 1.2f;
  float radius = maxR * t;
  pushClip(r);
  circle(org.x, org.y, radius, WithAlpha(pal_.onSurface, 0.12f * (1.0f - t)));
  popClip();
}

void Ui::card(Rect r, bool high) { fill(r, 12, high ? pal_.surfaceContainerHigh : pal_.surfaceContainer); }

bool Ui::button(int id, Rect r, const std::wstring& label, BtnStyle style) {
  focusOrder_.push_back(id);
  float st = state(id, r);
  bool pressedNow = in_.down && r.contains(in_.x, in_.y) && activeId_ == id;
  bool activated = clicked(id, r) || keyActivate(id);
  float radius = r.h() * 0.5f;

  switch (style) {
    case BtnStyle::Filled:
      fill(r, radius, pal_.primary);
      if (st > 0.01f) fill(r, radius, pal_.onPrimary, 0.08f * st);
      if (pressedNow) fill(r, radius, pal_.onPrimary, 0.10f);
      text(r, label, 14, pal_.onPrimary, 1);
      break;
    case BtnStyle::Tonal:
      fill(r, radius, pal_.secondaryContainer);
      if (st > 0.01f) fill(r, radius, pal_.onSecondaryContainer, 0.08f * st);
      if (pressedNow) fill(r, radius, pal_.onSecondaryContainer, 0.10f);
      text(r, label, 14, pal_.onSecondaryContainer, 1);
      break;
    case BtnStyle::Outlined:
      fill(r, radius, pal_.surface, st * 0.04f);
      stroke(r, radius, pal_.outline);
      if (pressedNow) fill(r, radius, pal_.primary, 0.10f);
      text(r, label, 14, pal_.primary, 1);
      break;
    default:
      if (st > 0.01f) fill(r, radius, pal_.primary, 0.08f * st);
      if (pressedNow) fill(r, radius, pal_.primary, 0.10f);
      text(r, label, 14, pal_.primary, 1);
      break;
  }
  ripple(id, r);
  if (focusId == id) stroke(r.inset(-2), radius + 2, pal_.primary, 2);
  return activated;
}

bool Ui::toggle(int id, Rect r, bool& value) {
  focusOrder_.push_back(id);
  // Logical units: circle()/fill() apply scale_ themselves. Multiplying by scale_ here made the
  // painted switch ~1.5x larger than the rect that is hit-tested, so at 125%/150% DPI a tap on the
  // visible knob landed outside the control.
  const float h = 32.0f, w = 52.0f;
  Rect track{r.r - w, (r.t + r.b) * 0.5f - h * 0.5f, r.r, (r.t + r.b) * 0.5f + h * 0.5f};
  if (track.l < r.l) {  // very narrow row: keep the switch inside it
    track.r = r.r;
    track.l = std::max(r.l, track.r - w);
  }
  float st = state(id, track);
  // The whole row is the touch target: a 32px switch is below the ~7mm comfort size on a tablet.
  bool activated = clicked(id, r) || keyActivate(id);
  if (activated) value = !value;

  float t = value ? 1.0f : 0.0f;
  // Unsigned arithmetic: a stable widget id derived from an item hash can exceed INT_MAX/7919 and
  // a signed overflow here is undefined behaviour.
  float& anim = state_[(int)((unsigned)id * 7919u + 13u)];
  anim += (t - anim) * std::min(1.0f, dt_ * 18.0f);
  D2D1_COLOR_F trackColor = value ? pal_.primary : pal_.surfaceContainerHigh;
  if (!value) {
    trackColor = pal_.outline;
    trackColor.a = 0.55f;
  }
  fill(track, h * 0.5f, trackColor);
  if (st > 0.01f && !value) fill(track, h * 0.5f, pal_.onSurface, 0.08f * st);

  float knobR = h * 0.34f;
  float x0 = track.l + h * 0.5f, x1 = track.r - h * 0.5f;
  float cx = x0 + (x1 - x0) * anim;
  circle(cx, (track.t + track.b) * 0.5f, value ? knobR * 1.15f : knobR,
         value ? pal_.onPrimary : pal_.surfaceContainerHigh);
  if (value) {
    // Small checkmark keeps the state readable for colour-blind users.
    if (ID2D1SolidColorBrush* b = Br(pal_.primary)) {
      const float cy = (track.t + track.b) * 0.5f;
      rt_->DrawLine(D2D1::Point2F((cx - 4) * scale_, cy * scale_),
                    D2D1::Point2F((cx - 1) * scale_, (cy + 3) * scale_), b, 1.6f * scale_);
      rt_->DrawLine(D2D1::Point2F((cx - 1) * scale_, (cy + 3) * scale_),
                    D2D1::Point2F((cx + 4) * scale_, (cy - 3) * scale_), b, 1.6f * scale_);
    }
  }
  if (focusId == id) stroke(track.inset(-3), h * 0.5f + 3, pal_.primary, 2);
  return activated;
}

bool Ui::slider(int id, Rect r, float& value, float minV, float maxV, const std::wstring& suffix) {
  (void)suffix;  // reserved for unit labels; numbers are drawn by the page
  focusOrder_.push_back(id);
  Rect track{r.l, (r.t + r.b) * 0.5f - 2, r.r, (r.t + r.b) * 0.5f + 2};
  bool changed = false;
  const bool hit = r.contains(in_.x, in_.y) && reachable(in_.x, in_.y);
  // The grab has to start on a press that landed on this slider. `hit && activeId_ == 0` alone is true
  // on every frame the button is held after a press that missed every widget, so dragging across the
  // page from the background used to rewrite the value (and patch the config) without ever pressing
  // the slider.
  if (in_.down && (activeId_ == id || (in_.pressed && hit && activeId_ == 0))) {
    if (in_.pressed && hit) {
      activeId_ = id;
      focusId = id;
      rippleStart_[id] = GetTickCount64();
      rippleOrigin_[id] = D2D1::Point2F(in_.x, in_.y);
    }
    float t = std::clamp((in_.x - track.l) / std::max(1.0f, track.w()), 0.0f, 1.0f);
    float nv = minV + (maxV - minV) * t;
    if (std::fabs(nv - value) > (maxV - minV) * 0.0005f) {
      value = nv;
      changed = true;
    }
  }
  if (in_.released && activeId_ == id) activeId_ = 0;
  if (in_.key == VK_LEFT && focusId == id) {
    value = std::clamp(value - (maxV - minV) * 0.02f, minV, maxV);
    changed = true;
  }
  if (in_.key == VK_RIGHT && focusId == id) {
    value = std::clamp(value + (maxV - minV) * 0.02f, minV, maxV);
    changed = true;
  }

  float t = (maxV > minV) ? std::clamp((value - minV) / (maxV - minV), 0.0f, 1.0f) : 0.0f;
  fill(track, 2, pal_.surfaceContainerHigh);
  Rect act{track.l, track.t, track.l + track.w() * t, track.b};
  fill(act, 2, pal_.primary);
  float cx = track.l + track.w() * t;
  float hover = hit ? 1.0f : 0.0f;
  // Radii are logical: circle() already scales them (this used to double-apply the DPI factor).
  circle(cx, (track.t + track.b) * 0.5f, 10 + 4 * hover, pal_.primary);
  if (focusId == id)
    circle(cx, (track.t + track.b) * 0.5f, 16, WithAlpha(pal_.primary, 0.18f));
  return changed;
}

int Ui::segmented(int id, Rect r, const std::vector<std::wstring>& labels, int sel) {
  focusOrder_.push_back(id);
  fill(r, r.h() * 0.5f, pal_.surfaceContainerHigh);
  const int n = (int)labels.size();
  if (n == 0) return sel;
  const float segW = r.w() / n;
  int result = sel;
  for (int i = 0; i < n; ++i) {
    Rect seg{r.l + segW * i, r.t, r.l + segW * (i + 1), r.b};
    bool on = (i == sel);
    if (on) {
      fill(seg.inset(3), (seg.h() - 6) * 0.5f, pal_.secondaryContainer);
    }
    if (in_.pressed && seg.contains(in_.x, in_.y) && reachable(in_.x, in_.y)) {
      result = i;
      focusId = id;
    }
    if (on && seg.contains(in_.x, in_.y)) fill(seg.inset(3), (seg.h() - 6) * 0.5f, pal_.onSecondaryContainer, 0.06f);
    text(seg, labels[i], 13, on ? pal_.onSecondaryContainer : pal_.onSurfaceVariant, 1);
  }
  if (focusId == id) stroke(r, r.h() * 0.5f, pal_.primary, 2);
  return result;
}

bool Ui::chip(int id, Rect r, const std::wstring& label, bool& selected) {
  focusOrder_.push_back(id);
  float st = state(id, r);
  bool activated = clicked(id, r) || keyActivate(id);
  if (activated) selected = !selected;
  if (selected) {
    fill(r, 8, pal_.secondaryContainer);
    text(r, L"✓ " + label, 12, pal_.onSecondaryContainer, 1);
  } else {
    fill(r, 8, pal_.surface, st * 0.04f);
    stroke(r, 8, pal_.outline);
    text(r, label, 12, pal_.onSurfaceVariant, 1);
  }
  ripple(id, r);
  return activated;
}

bool Ui::listItem(int id, Rect r, const std::wstring& title, const std::wstring& sub, bool enabled) {
  focusOrder_.push_back(id);
  float st = state(id, r);
  bool activated = clicked(id, r) || keyActivate(id);
  if (st > 0.01f) fill(r, 8, enabled ? pal_.onSurface : pal_.outline, 0.08f * st);
  text({r.l + 12, r.t, r.r - 12, sub.empty() ? r.b : r.t + r.h() * 0.55f}, title, 14,
       enabled ? pal_.onSurface : pal_.onSurfaceVariant);
  if (!sub.empty())
    text({r.l + 12, r.t + r.h() * 0.5f, r.r - 12, r.b}, sub, 12, pal_.onSurfaceVariant);
  if (focusId == id) stroke(r, 8, pal_.primary, 2);
  return activated;
}

bool Ui::rowButton(int id, Rect r) {
  focusOrder_.push_back(id);
  float st = state(id, r);
  bool activated = clicked(id, r) || keyActivate(id);
  if (st > 0.01f) fill(r, 8, pal_.onSurface, 0.06f * st);
  return activated;
}

void Ui::progress(Rect r, float t) {
  fill(r, r.h() * 0.5f, pal_.surfaceContainerHigh);
  Rect act{r.l, r.t, r.l + r.w() * std::clamp(t, 0.0f, 1.0f), r.b};
  fill(act, r.h() * 0.5f, pal_.primary);
}

void Ui::snackbar(const std::wstring& msg, int ms) {
  snack_ = msg;
  snackUntil_ = GetTickCount64() + (ULONGLONG)ms;
}

void Ui::tooltip(const std::wstring& msg) {
  if (msg.empty()) return;
  const float w = textW(msg, 12) / scale_ + 20.0f;
  Rect r{in_.x + 14, in_.y + 18, in_.x + 14 + w, in_.y + 18 + 28};
  fill(r, 6, pal_.surfaceContainerHigh);
  stroke(r, 6, pal_.outlineVariant);
  text(r, msg, 12, pal_.onSurfaceVariant, 1);
}

void Ui::focusNext(bool backwards) {
  if (focusOrder_.empty()) return;
  int idx = -1;
  for (size_t i = 0; i < focusOrder_.size(); ++i)
    if (focusOrder_[i] == focusId) idx = (int)i;
  if (idx < 0) idx = backwards ? 0 : -1;
  int n = (int)focusOrder_.size();
  focusId = focusOrder_[((idx + (backwards ? -1 : 1)) % n + n) % n];
}

bool Ui::keyActivate(int id) {
  return focusId == id && (in_.key == VK_RETURN || in_.key == VK_SPACE);
}

void Ui::end() {
  if (in_.key == VK_TAB) focusNext(in_.shift);
  if (snack_.empty() || GetTickCount64() > snackUntil_) {
    snack_.clear();
    return;
  }
  if (!rt_) return;
  // textW() returns device pixels; the box is laid out in logical units.
  const float sw = rt_->GetSize().width / scale_;
  const float sh = rt_->GetSize().height / scale_;
  const float maxW = std::min(520.0f, sw - 48.0f);
  const float w = std::min(textW(snack_, 13) / scale_ + 48.0f, maxW);
  // Long messages (paths, host errors) used to be cut at the single-line clip width. Wrap them and
  // grow the box upwards instead, keeping it on screen.
  const float th = textHeight(snack_, 13, std::max(40.0f, w - 40.0f), true);
  const float h = std::max(40.0f, th + 16.0f);
  Rect box{(sw - w) * 0.5f, sh - 24.0f - h, (sw + w) * 0.5f, sh - 24.0f};
  fill(box, 8, pal_.surfaceContainerHigh);
  stroke(box, 8, pal_.outlineVariant);
  text({box.l + 12, box.t + 8, box.r - 12, box.b - 8}, snack_, 13, pal_.onSurface, 1, true);
}

}  // namespace tw
