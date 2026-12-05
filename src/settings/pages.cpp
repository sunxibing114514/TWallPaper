#include "pages.h"

#include <algorithm>
#include <string>
#include <cstdio>
#include <cwchar>
#include <iterator>
#include <cmath>
#include <vector>

#include "common/util.h"
#include "common/version.h"
#include "common/window_msg.h"

namespace tw {
namespace {

const wchar_t* kFitLabels[] = {L"填充", L"适应", L"拉伸", L"居中", L"平铺"};
const char* kFitValues[] = {"fill", "fit", "stretch", "center", "tile"};
const wchar_t* kQualityLabels[] = {L"原生", L"4K", L"1440p", L"1080p", L"720p", L"480p"};
const char* kQualityValues[] = {"native", "2160", "1440", "1080", "720", "480"};

int IndexOf(const std::string& v, const char* const* values, int n) {
  for (int i = 0; i < n; ++i)
    if (v == values[i]) return i;
  return 0;
}

// Widget ids must not depend on how many cards happen to be drawn this frame. The media grid culls
// off-screen items, so a running counter gave the same switch a different id after every scroll —
// a press that spanned a scroll could then be released over a different control. Derived from the
// item id instead, in a band that cannot collide with the per-page sequence (which stays < 10000).
int StableId(const char* tag, const std::string& key) {
  const uint64_t h = Fnv1a64(key) ^ (Fnv1a64(tag) * 1099511628211ull);
  return (int)(h % 900000000ull) + 100000000;
}

struct Pager {
  Ui& ui;
  const Palette& pal;
  SettingsState& st;
  Actions& act;
  float x, y, w;
  int idc;

  int id() { return idc++; }
  float scale() const { return 1.0f; }

  void gap(float h = 14) { y += h; }

  void title(const std::wstring& t, const std::wstring& sub) {
    ui.text({x, y, x + w, y + 40}, t, 26, pal.onSurface);
    y += 42;
    if (!sub.empty()) {
      // Measure instead of guessing: a two-line subtitle used to be clipped to a 24px box.
      const float sh = ui.textHeight(sub, 13, w, true);
      ui.text({x, y, x + w, y + sh}, sub, 13, pal.onSurfaceVariant, 0, true);
      y += sh + 2;
    }
    gap(10);
  }

  void section(const std::wstring& t) {
    gap(6);
    ui.text({x, y, x + w, y + 28}, t, 13, pal.primary);
    y += 30;
  }

  void note(const std::wstring& t, bool warn = false) {
    const float h = ui.textHeight(t, 12, w, true);
    ui.text({x, y, x + w, y + h}, t, 12, warn ? pal.error : pal.onSurfaceVariant, 0, true);
    y += h + 2;
  }

  Rect row(float h = 58) {
    Rect r{x, y, x + w, y + h};
    y += h + 6;
    return r;
  }

  bool switchRow(const std::wstring& label, const std::wstring& sub, bool& value,
                 const std::vector<std::string>& path) {
    // The explanation column is ~90px narrower (the toggle sits there) and used to be drawn in a
    // single non-wrapping line, so any real sentence was cut off mid-character.
    const float colW = std::max(60.0f, w - 90.0f);
    const float sh = sub.empty() ? 0.0f : ui.textHeight(sub, 12, colW, true);
    const float h = std::max(58.0f, 26.0f + sh + 14.0f);
    Rect r{x, y, x + w, y + h};
    y += h + 6;
    ui.text({r.l, r.t + 6, r.l + colW, r.t + 26}, label, 14, pal.onSurface);
    if (!sub.empty())
      ui.text({r.l, r.t + 26, r.l + colW, r.t + 26 + sh}, sub, 12, pal.onSurfaceVariant, 0, true);
    bool v = value;
    if (ui.toggle(id(), r, v)) {
      value = v;
      act.patch(MakePatch(path, Json(v)));
      return true;
    }
    return false;
  }

  void sliderRow(const std::wstring& label, float& value, float minV, float maxV,
                 const std::wstring& suffix, const std::vector<std::string>& path,
                 float displayScale = 1.0f) {
    Rect r = row(64);
    wchar_t buf[64];
    swprintf_s(buf, L"%s  %.0f%s", label.c_str(), value * displayScale, suffix.c_str());
    ui.text({r.l, r.t, r.r, r.t + 20}, buf, 13, pal.onSurface);
    Rect s{r.l, r.t + 24, r.r, r.b};
    float v = value;
    if (ui.slider(id(), s, v, minV, maxV, suffix)) {
      value = v;
      act.patch(MakePatch(path, Json((double)v)));
    }
  }
};

std::wstring FolderLabel(const SettingsState& st, const std::string& id) {
  for (const auto& f : st.cfg.folders) {
    if (f.id != id) continue;
    const std::wstring name = FileNameOf(Utf8ToWide(f.path));
    return name.empty() ? Utf8ToWide(f.path) : name;
  }
  return L"(未选择文件夹)";
}

const Json* FolderStatusOf(const SettingsState& st, const std::string& id) {
  const auto* arr = st.snapshot["folders"].arrayPtr();
  if (!arr) return nullptr;
  for (const auto& f : *arr)
    if (f["id"].AsString() == id) return &f;
  return nullptr;
}

// ─────────────────────────── pages ───────────────────────────

float LibraryPage(Ui& ui, const Palette& pal, SettingsState& st, Actions& act, float x, float y,
                  float w, int page) {
  Pager p{ui, pal, st, act, x, y, w, page * 1000 + 1};
  // Expire the "confirm remove" arming so an old click cannot delete a folder minutes later.
  if (!st.removeConfirmId.empty() && GetTickCount64() - st.removeConfirmAt > 5000)
    st.removeConfirmId.clear();
  p.title(L"媒体库", L"只保存文件夹路径引用，不复制、不改名、不转码。");
  if (ui.button(p.id(), {x, p.y, x + 150, p.y + 40}, L"添加文件夹", BtnStyle::Filled)) {
    // The picker is a modal dialog and runs a nested message loop. Opening it from inside the paint
    // pass leaves a snapshot queued behind the dialog (applied mid-pass, half-built page) and, if
    // a scan finishes first, a folder page laid out from a library that has not landed yet. Post
    // the picker instead: the frame is finished, the modal pumps on top of it, and the result comes
    // back as a message handled after the pass is over.
    PostMessage(act.hwnd, tw::kMsgPickFolder, 0, 0);
  }
  p.y += 54;

  if (st.cfg.folders.empty()) {
    p.note(L"还没有媒体文件夹。点击「添加文件夹」选择本地图片/视频/场景壁纸目录。");
    return p.y - y;
  }

  // Iterate a copy: act.patch() applies the patch to the local config immediately (so the widgets
  // above and below this row see the new value on the very next frame), and that replaces
  // st.cfg.folders wholesale. Iterating the real vector leaves this loop's iterator dangling the
  // moment a toggle or a remove button is clicked.
  const std::vector<FolderCfg> folders = st.cfg.folders;
  for (const auto& f : folders) {
    Rect card{x, p.y, x + w, p.y + 104};
    ui.card(card);
    std::wstring path = Utf8ToWide(f.path);
    // Folder paths are user data of arbitrary length; a hard clip cut them mid-glyph.
    ui.text({card.l + 16, card.t + 12, card.r - 200, card.t + 38},
            ui.ellipsize(path, 14, card.w() - 216), 14, pal.onSurface);
    const Json* fs = FolderStatusOf(st, f.id);
    int items = fs ? (*fs)["items"].AsInt(0) : 0;
    std::string state = fs ? (*fs)["state"].AsString("ok") : "ok";
    std::wstring sub = FormatW(L"%d 个媒体", items);
    if (state == "missing") sub += L" · 文件夹缺失";
    if (state == "unreachable") sub += L" · 不可访问";
    if (!f.watchEnabled) sub += L" · 未监视";
    ui.text({card.l + 16, card.t + 40, card.r - 200, card.t + 62},
            ui.ellipsize(sub, 12, card.w() - 216), 12,
            state == "ok" ? pal.onSurfaceVariant : pal.error);

    bool en = f.enabled;
    Rect tgl{card.r - 84, card.t + 16, card.r - 16, card.t + 52};
    if (ui.toggle(StableId("folder", f.id), tgl, en))
      act.patch(MakePatch({"folders", f.id, "enabled"}, Json(en)));

    Rect btn1{card.l + 16, card.t + 68, card.l + 100, card.t + 96};
    Rect btn2{card.l + 108, card.t + 68, card.l + 200, card.t + 96};
    Rect btn3{card.l + 208, card.t + 68, card.l + 300, card.t + 96};
    Rect btn4{card.l + 308, card.t + 68, card.l + 388, card.t + 96};
    const bool armed = st.removeConfirmId == f.id;
    if (ui.button(p.id(), btn1, L"详情", BtnStyle::Text)) {
      st.selectedFolder = f.id;
      act.goPage(kPageFolder);
    }
    if (ui.button(p.id(), btn2, L"导入媒体", BtnStyle::Text)) {
      st.selectedFolder = f.id;
      // Posted, not called: a file dialog is modal and runs a nested message loop. Opening it here
      // would put that loop inside the paint pass (see kMsgPickFolder). The id travels as an owned
      // heap string — a pointer into cfg.folders would dangle by the time the message is dispatched —
      // and is freed here if the post fails (window closing), since nothing will ever receive it.
      auto* id = new std::string(f.id);
      if (!PostMessage(act.hwnd, tw::kMsgPickFiles, 0, (LPARAM)id)) delete id;
    }
    if (ui.button(p.id(), btn3, L"重新定位", BtnStyle::Text)) {
      auto* id = new std::string(f.id);
      if (!PostMessage(act.hwnd, tw::kMsgRelocateFolder, 0, (LPARAM)id)) delete id;
    }
    if (ui.button(p.id(), btn4, armed ? L"确认移除" : L"移除", BtnStyle::Text)) {
      if (armed) {
        st.removeConfirmId.clear();
        // Only the reference is dropped; the folder on disk is untouched.
        Json a = Json::MakeObject();
        a.Set("folderId", f.id);
        act.command("remove_folder", a);
        if (st.selectedFolder == f.id) st.selectedFolder.clear();
      } else {
        st.removeConfirmId = f.id;
        st.removeConfirmAt = GetTickCount64();
        act.toast(L"再点一次「确认移除」；只删除引用，磁盘上的文件会保留");
      }
    }
    p.y += 112;
  }
  p.gap(4);
  p.note(L"提示：把文件直接拖到窗口可导入到当前选中的文件夹。");
  return p.y - y;
}

float FolderPage(Ui& ui, const Palette& pal, SettingsState& st, Actions& act, float x, float y,
                 float w, int page) {
  Pager p{ui, pal, st, act, x, y, w, page * 1000 + 1};
  if (st.selectedFolder.empty() && !st.cfg.folders.empty()) st.selectedFolder = st.cfg.folders[0].id;
  if (ui.button(p.id(), {x, y, x + 90, y + 34}, L"← 返回", BtnStyle::Text)) act.goPage(kPageLibrary);
  p.y += 40;
  p.title(FolderLabel(st, st.selectedFolder), L"单项开关与覆盖设置（优先级：单项 > 文件夹 > 全局）");

  // A copy, not a pointer into st.cfg.folders: act.patch() applies the patch to the local config
  // immediately, and that rebuilds the folders vector. Everything below (the id, the overrides read
  // after the fit-mode segment closed the patch, the scanning check) would otherwise read freed
  // memory the moment the user flipped any switch on this page.
  FolderCfg fc;
  bool found = false;
  for (const auto& f : st.cfg.folders) {
    if (f.id == st.selectedFolder) {
      fc = f;
      found = true;
    }
  }
  if (!found) {
    p.note(L"未选择文件夹。");
    return p.y - y;
  }

  const float cell = 150, gap = 12;
  int cols = std::max(1, (int)((w + gap) / (cell + gap)));
  float cx = x, cy = p.y;
  int col = 0;
  int shown = 0;
  const bool cull = st.HasView();
  // Walk this folder's slice of the library only (index built once per snapshot) instead of the
  // whole library with a string compare and an allocation per item on every frame.
  const auto* allItems = st.snapshot["items"].arrayPtr();
  const std::vector<size_t>* mine = allItems ? st.ItemsFor(fc.id) : nullptr;
  if (allItems && mine) {
    for (size_t idx : *mine) {
      if (idx >= allItems->size()) continue;
      const Json& it = (*allItems)[idx];
      ++shown;
      Rect r{cx, cy, cx + cell, cy + cell + 46};
      // Skip the work for cards that are scrolled out of sight.
      const bool visible = !cull || (r.b > st.viewTop - 120 && r.t < st.viewBottom + 120);
      if (!visible) {
        ++col;
        if (col >= cols) {
          col = 0;
          cx = x;
          cy += cell + 46 + gap;
        } else {
          cx += cell + gap;
        }
        continue;
      }
      ui.card(r, false);
      std::wstring name = Utf8ToWide(it["name"].AsString());
      std::wstring thumbPath = Utf8ToWide(it["thumb"].AsString());
      ID2D1Bitmap* bmp = (st.thumb && !thumbPath.empty()) ? st.thumb(thumbPath) : nullptr;
      Rect image{r.l + 8, r.t + 8, r.r - 8, r.t + cell - 8};
      if (bmp) {
        ui.drawBitmap(bmp, image);
      } else {
        ui.fill(image, 8, pal.surfaceContainerHigh);
        const bool isScene = it["isScene"].AsBool();
        const bool isVideo = it["isVideo"].AsBool();
        ui.text(image, isScene ? L"场" : (isVideo ? L"▶" : L"图"), 26, pal.onSurfaceVariant, 1);
      }
      if (it["missing"].AsBool()) {
        ui.fill(image, 8, pal.error, 0.35f);
        ui.text(image, L"缺失", 13, pal.onError, 1);
      }
      std::wstring label = ui.ellipsize(name, 12, cell - 16);
      ui.text({r.l + 8, r.t + cell - 8, r.r - 8, r.t + cell + 12}, label, 12, pal.onSurface);
      bool en = it["enabled"].AsBool(true);
      // The switch is 32px tall by design; give it exactly that band so the label above it is never
      // overlapped by the track.
      Rect tgl{r.l + 8, r.t + cell + 14, r.r - 8, r.t + cell + 46};
      if (ui.toggle(StableId("item", it["id"].AsString()), tgl, en))
        act.patch(MakePatch({"items", it["id"].AsString(), "enabled"}, Json(en)));

      ++col;
      if (col >= cols) {
        col = 0;
        cx = x;
        cy += cell + 46 + gap;
      } else {
        cx += cell + gap;
      }
    }
  }
  if (shown == 0) {
    // A folder that was just added is empty for a moment while the Host scans it. Saying "没有可用的
    // 图片或视频" made a perfectly normal scan look like the add had failed.
    const bool scanning = st.scanningFolderId == fc.id && GetTickCount64() < st.scanningUntil;
    ui.text({x, cy, x + w, cy + 40},
            scanning ? L"正在扫描该文件夹，媒体稍后出现…" : L"该文件夹内没有可用的图片、视频或场景壁纸。", 13,
            pal.onSurfaceVariant);
    cy += 44;
  } else if (col != 0) {
    cy += cell + 46 + gap;  // finish the last partial row
  }
  p.y = cy + 8;
  // The controls below the grid must keep the same ids whether or not cards were culled, otherwise
  // hover/focus and an in-flight press jump to a different control after a scroll.
  p.idc = page * 1000 + 600;

  p.section(L"文件夹级覆盖");
  int fitSel = 0;
  std::string fitVal = fc.ov.fitMode.value_or(st.cfg.playback.fitMode);
  fitSel = IndexOf(NormalizeFitMode(fitVal), kFitValues, 5);
  std::vector<std::wstring> fits(std::begin(kFitLabels), std::end(kFitLabels));
  Rect segRow = p.row(66);
  ui.text({segRow.l, segRow.t, segRow.r, segRow.t + 22}, L"显示模式", 14, pal.onSurface);
  int nsel = ui.segmented(p.id(), {segRow.l, segRow.t + 22, segRow.r, segRow.t + 62}, fits, fitSel);
  if (nsel != fitSel)
    act.patch(MakePatch({"folders", fc.id, "overrides", "fitMode"},
                        Json(std::string(kFitValues[nsel]))));

  bool mute = fc.ov.mute.value_or(st.cfg.playback.mute);
  p.switchRow(L"静音", L"覆盖全局静音设置", mute,
              {"folders", fc.id, "overrides", "mute"});

  float weight = (float)fc.ov.weight.value_or(1.0);
  p.sliderRow(L"轮播权重", weight, 0.0f, 5.0f, L"x", {"folders", fc.id, "overrides", "weight"});
  return p.y - y;
}

float RotationPage(Ui& ui, const Palette& pal, SettingsState& st, Actions& act, float x, float y,
                   float w, int page) {
  Pager p{ui, pal, st, act, x, y, w, page * 1000 + 1};
  p.title(L"轮播", L"间隔、顺序、过渡与跨文件夹策略。");
  bool enabled = st.cfg.rotation.enabled;
  p.switchRow(L"启用轮播", L"关闭后只显示当前媒体", enabled, {"rotation", "enabled"});

  float interval = (float)st.cfg.rotation.intervalSec;
  std::wstring label = interval >= 3600
                           ? FormatW(L"间隔（%.1f 小时）", interval / 3600.0f)
                           : FormatW(L"间隔（%.0f 秒）", interval);
  ui.text({x, p.y, x + w, p.y + 20}, label, 13, pal.onSurface);
  p.y += 22;
  float t = 0.5f;
  {
    // Log scale slider 5s..86400s.
    t = (float)((log(std::max(5.0f, interval)) - log(5.0f)) / (log(86400.0f) - log(5.0f)));
    float v = t;
    if (ui.slider(p.id(), {x, p.y, x + w, p.y + 40}, v, 0.0f, 1.0f, L"")) {
      float nv = expf(log(5.0f) + v * (log(86400.0f) - log(5.0f)));
      int secs = (int)std::round(nv);
      act.patch(MakePatch({"rotation", "intervalSec"}, Json(secs)));
    }
    p.y += 46;
  }

  int order = st.cfg.rotation.order == "random" ? 1 : (st.cfg.rotation.order == "mixed" ? 2 : 0);
  static const char* orders[] = {"sequential", "random", "mixed"};
  {
    Rect r = p.row(66);
    ui.text({r.l, r.t, r.r, r.t + 22}, L"顺序", 14, pal.onSurface);
    int no = ui.segmented(p.id(), {r.l, r.t + 22, r.r, r.t + 62}, {L"列表", L"随机", L"混合"}, order);
    if (no != order)
      act.patch(MakePatch({"rotation", "order"}, Json(std::string(orders[no]))));
  }

  int cross = st.cfg.rotation.crossFolder == "round_robin"
                  ? 1
                  : (st.cfg.rotation.crossFolder == "weighted" ? 2 : 0);
  std::vector<std::wstring> crossLabels = {L"统一池", L"轮流文件夹", L"按权重"};
  Rect cr = p.row(66);
  ui.text({cr.l, cr.t, cr.r, cr.t + 22}, L"跨文件夹策略", 14, pal.onSurface);
  int ncross = ui.segmented(p.id(), {cr.l, cr.t + 22, cr.r, cr.t + 62}, crossLabels, cross);
  static const char* crosses[] = {"pool", "round_robin", "weighted"};
  if (ncross != cross)
    act.patch(MakePatch({"rotation", "crossFolder"}, Json(std::string(crosses[ncross]))));

  int tr = st.cfg.rotation.transition == "none" ? 0 : 1;
  {
    Rect r = p.row(66);
    ui.text({r.l, r.t, r.r, r.t + 22}, L"过渡", 14, pal.onSurface);
    int ntr = ui.segmented(p.id(), {r.l, r.t + 22, r.r, r.t + 62}, {L"无", L"淡入淡出"}, tr);
    if (ntr != tr)
      act.patch(MakePatch({"rotation", "transition", "type"}, Json(ntr == 0 ? "none" : "fade")));
  }

  float dur = (float)st.cfg.rotation.transitionMs;
  p.sliderRow(L"过渡时长", dur, 0.0f, 2000.0f, L" ms", {"rotation", "transition", "durationMs"});

  p.gap(10);
  if (ui.button(p.id(), {x, p.y, x + 140, p.y + 40}, L"立即下一张", BtnStyle::Tonal))
    act.command("next", Json::MakeObject());
  p.y += 50;
  return p.y - y;
}

float PlaybackPage(Ui& ui, const Palette& pal, SettingsState& st, Actions& act, float x, float y,
                   float w, int page) {
  Pager p{ui, pal, st, act, x, y, w, page * 1000 + 1};
  p.title(L"播放与画质", L"总开关、音量、分辨率/帧率上限、硬解与省电策略。");

  // One patch is enough: the Host's patch handler already applies the master switch (and does the
  // heavy mount/unmount work only when this field actually changed).
  bool wall = st.cfg.wallpaperEnabled;
  p.switchRow(L"壁纸总开关", L"关闭后立即停止解码、释放 GPU 纹理", wall, {"wallpaperEnabled"});

  bool mute = st.cfg.playback.mute;
  const bool muteToggled =
      p.switchRow(L"静音", L"默认静音；关闭后启用音频管线", mute, {"playback", "mute"});
  // Unmuting a wall that was shipped muted at 0% volume produces silence and looks like a broken
  // switch; give it an audible starting level in the same edit.
  if (muteToggled && !mute && st.cfg.playback.volume <= 0.001)
    act.patch(MakePatch({"playback", "volume"}, Json(0.6)));
  float vol = (float)(st.cfg.playback.volume * 100.0);
  ui.text({x, p.y, x + w, p.y + 20}, FormatW(L"音量 %.0f%%", vol), 13, pal.onSurface);
  p.y += 22;
  float vv = vol / 100.0f;
  if (ui.slider(p.id(), {x, p.y, x + w, p.y + 40}, vv, 0.0f, 1.0f, L"%")) {
    // Dragging the volume up while muted is an obvious request for sound, so the mute is lifted in
    // the same batch — otherwise the slider moves and nothing is audible.
    Json batch = MakePatch({"playback", "volume"}, Json((double)vv));
    if (st.cfg.playback.mute && vv > 0.001f) {
      Json unmute = MakePatch({"playback", "mute"}, Json(false));
      const auto* only = unmute.arrayPtr();
      if (only && !only->empty()) batch.Push((*only)[0]);
    }
    act.patch(batch);
  }
  p.y += 48;

  // Playback speed. Applied live to the frame clock; the audio sink cannot time-stretch, so it is
  // suspended while the picture runs at anything other than 1x (stated in the note below).
  float rate = (float)st.cfg.playback.playbackRate;
  ui.text({x, p.y, x + w, p.y + 20}, FormatW(L"播放速度 %.2f×", rate), 13, pal.onSurface);
  p.y += 22;
  float rr = rate;
  if (ui.slider(p.id(), {x, p.y, x + w, p.y + 40}, rr, 0.25f, 2.0f, L"×")) {
    rr = std::round(rr * 20.0f) / 20.0f;  // 0.05 steps
    act.patch(MakePatch({"playback", "playbackRate"}, Json((double)rr)));
  }
  p.y += 46;
  p.note(L"音量与速度即时生效；速度不等于 1× 时音频暂停（音频渲染器不支持变速不变调）。");

  int q = IndexOf(st.cfg.playback.qualityCap, kQualityValues, 6);
  std::vector<std::wstring> qLabels(std::begin(kQualityLabels), std::end(kQualityLabels));
  Rect qr = p.row(66);
  ui.text({qr.l, qr.t, qr.r, qr.t + 22}, L"输出分辨率上限（GPU 缩放）", 14, pal.onSurface);
  int nq = ui.segmented(p.id(), {qr.l, qr.t + 22, qr.r, qr.t + 62}, qLabels, q);
  if (nq != q)
    act.patch(MakePatch({"playback", "qualityCap"}, Json(std::string(kQualityValues[nq]))));

  int fpsIdx = st.cfg.playback.fpsCap == 30 ? 1 : (st.cfg.playback.fpsCap == 60 ? 2 : 0);
  Rect fr = p.row(66);
  ui.text({fr.l, fr.t, fr.r, fr.t + 22}, L"帧率上限", 14, pal.onSurface);
  int nf = ui.segmented(p.id(), {fr.l, fr.t + 22, fr.r, fr.t + 62}, {L"原生", L"30", L"60"}, fpsIdx);
  if (nf != fpsIdx) {
    int caps[3] = {0, 30, 60};
    act.patch(MakePatch({"playback", "fpsCap"}, Json(caps[nf])));
  }

  bool hw = st.cfg.playback.hardwareDecode;
  p.switchRow(L"硬件解码", L"DXVA/D3D11VA，仅用于未加密内容；失败自动回退软件解码", hw,
              {"playback", "hardwareDecode"});

  int fit = IndexOf(st.cfg.playback.fitMode, kFitValues, 5);
  std::vector<std::wstring> fits(std::begin(kFitLabels), std::end(kFitLabels));
  Rect sr = p.row(66);
  ui.text({sr.l, sr.t, sr.r, sr.t + 22}, L"显示模式", 14, pal.onSurface);
  int ns = ui.segmented(p.id(), {sr.l, sr.t + 22, sr.r, sr.t + 62}, fits, fit);
  if (ns != fit) act.patch(MakePatch({"playback", "fitMode"}, Json(std::string(kFitValues[ns]))));

  p.section(L"省电策略");
  bool fs = st.cfg.power.pauseOnFullscreen;
  p.switchRow(L"全屏独占时暂停", L"检测到 D3D 全屏/演示模式即暂停", fs,
              {"power", "pauseOnFullscreenExclusive"});
  bool lock = st.cfg.power.stopOnLock;
  p.switchRow(L"锁屏/息屏时停止", L"释放解码器与纹理", lock, {"power", "stopOnLockOrDisplayOff"});
  bool batt = st.cfg.power.batteryDowngrade;
  p.switchRow(L"电池供电降档", L"帧率≤30、分辨率≤720p", batt, {"power", "batteryDowngrade"});

  const Json& perf = st.snapshot["perf"];
  std::string mode = perf["decodeMode"].AsString("none");
  std::wstring badge = mode == "hardware" ? L"当前解码：硬件解码（GPU）"
                        : mode == "software" ? L"当前解码：软件解码（CPU）"
                        : mode == "scene"    ? L"当前解码：场景渲染（GPU）"
                                             : L"当前解码：未播放";
  p.note(badge, mode == "software");
  const Json& caps = st.welcome["caps"];
  if (!caps["mf"].AsBool(true))
    p.note(L"Media Foundation 不可用：视频功能已禁用。Windows 10 N 版请安装「媒体功能包」。", true);
  else if (!caps["hwDecode"].AsBool(true))
    p.note(L"未检测到硬件解码器；视频将以软件解码运行。", true);
  return p.y - y;
}

float WatchingPage(Ui& ui, const Palette& pal, SettingsState& st, Actions& act, float x, float y,
                   float w, int page) {
  Pager p{ui, pal, st, act, x, y, w, page * 1000 + 1};
  p.title(L"监视与导入", L"ReadDirectoryChangesW 事件驱动，无轮询。");
  bool watch = st.cfg.watchEnabled;
  p.switchRow(L"自动识别文件夹变化", L"新增/删除/重命名/修改实时入库", watch, {"watchEnabled"});
  float deb = (float)st.cfg.watchDebounceMs;
  p.sliderRow(L"防抖窗口", deb, 200.0f, 5000.0f, L" ms", {"watchDebounceMs"});

  int mode = st.cfg.importDefaultMode == "move" ? 1
             : (st.cfg.importDefaultMode == "reference" ? 2 : 0);
  Rect mr = p.row(66);
  ui.text({mr.l, mr.t, mr.r, mr.t + 22}, L"导入默认方式", 14, pal.onSurface);
  int nm = ui.segmented(p.id(), {mr.l, mr.t + 22, mr.r, mr.t + 62}, {L"复制", L"移动", L"仅引用"}, mode);
  static const char* modes[] = {"copy", "move", "reference"};
  if (nm != mode) act.patch(MakePatch({"importDefaultMode"}, Json(std::string(modes[nm]))));

  int conflict = st.cfg.importConflictPolicy == "skip" ? 1
                 : (st.cfg.importConflictPolicy == "overwrite" ? 2 : 0);
  Rect cr = p.row(66);
  ui.text({cr.l, cr.t, cr.r, cr.t + 22}, L"冲突策略", 14, pal.onSurface);
  int nc = ui.segmented(p.id(), {cr.l, cr.t + 22, cr.r, cr.t + 62}, {L"重命名", L"跳过", L"覆盖"}, conflict);
  static const char* conflicts[] = {"rename", "skip", "overwrite"};
  if (nc != conflict)
    act.patch(MakePatch({"importConflictPolicy"}, Json(std::string(conflicts[nc]))));

  float cache = (float)st.cfg.thumbCacheLimitMB;
  p.sliderRow(L"缩略图缓存上限", cache, 64.0f, 4096.0f, L" MB", {"thumbCacheLimitMB"});

  p.gap(8);
  float by = p.y;
  if (ui.button(p.id(), {x, by, x + 130, by + 40}, L"重新扫描", BtnStyle::Tonal))
    act.command("rescan", Json::MakeObject());
  if (ui.button(p.id(), {x + 142, by, x + 292, by + 40}, L"清理缩略图缓存", BtnStyle::Text))
    act.command("prune_thumbs", Json::MakeObject());
  p.y += 50;
  p.note(L"文件夹被删除或断网盘时，监视句柄会在约 5 秒内标记为不可访问并关闭，不会重试风暴。");
  return p.y - y;
}

float AppearancePage(Ui& ui, const Palette& pal, SettingsState& st, Actions& act, float x, float y,
                     float w, int page) {
  Pager p{ui, pal, st, act, x, y, w, page * 1000 + 1};
  p.title(L"外观", L"MD3 色彩体系；Win10 不使用 Mica/Acrylic，背景为自绘 surface 色。");
  int theme = st.cfg.appearance.themeMode == "light" ? 1
              : (st.cfg.appearance.themeMode == "dark" ? 2 : 0);
  Rect tr = p.row(66);
  ui.text({tr.l, tr.t, tr.r, tr.t + 22}, L"明暗模式", 14, pal.onSurface);
  int nt = ui.segmented(p.id(), {tr.l, tr.t + 22, tr.r, tr.t + 62}, {L"跟随系统", L"浅色", L"深色"}, theme);
  static const char* themes[] = {"system", "light", "dark"};
  if (nt != theme)
    act.patch(MakePatch({"appearance", "themeMode"}, Json(std::string(themes[nt]))));

  p.section(L"主题色种子");
  const wchar_t* seeds[] = {L"#6750A4", L"#00696D", L"#8B5000", L"#984061", L"#3F6212", L"#3B5BA5"};
  float sx = x;
  for (int i = 0; i < 6; ++i) {
    Rect c{sx, p.y, sx + 44, p.y + 44};
    std::string hex = Narrow(seeds[i]);
    Palette pc = MakePalette(hex, pal.dark);
    bool sel = st.cfg.appearance.seedColor == hex;
    ui.circle((c.l + c.r) * 0.5f, (c.t + c.b) * 0.5f, 20, pc.primary);
    if (sel) ui.stroke(c.inset(-2), 22, pal.onSurface, 2);
    if (ui.rowButton(p.id(), c)) act.patch(MakePatch({"appearance", "seedColor"}, Json(hex)));
    sx += 54;
  }
  p.y += 54;
  bool monet = st.cfg.appearance.monet;
  p.switchRow(L"动态取色（Monet）", L"从当前壁纸降采样提取种子色", monet, {"appearance", "monet"});
  bool rm = st.cfg.appearance.reduceMotion;
  p.switchRow(L"减少动态效果", L"关闭水波纹与过渡动画", rm, {"appearance", "reduceMotion"});
  return p.y - y;
}

float BehaviorPage(Ui& ui, const Palette& pal, SettingsState& st, Actions& act, float x, float y,
                   float w, int page) {
  Pager p{ui, pal, st, act, x, y, w, page * 1000 + 1};
  p.title(L"行为", L"关闭设置面板后的行为、开机自启与托盘。");
  int close = st.cfg.closeUiBehavior == "exit_all" ? 1 : 0;
  Rect cr = p.row(66);
  ui.text({cr.l, cr.t, cr.r, cr.t + 22}, L"关闭设置面板时", 14, pal.onSurface);
  int nc = ui.segmented(p.id(), {cr.l, cr.t + 22, cr.r, cr.t + 62}, {L"隐藏到任务栏", L"退出整个程序"},
                        close);
  static const char* closes[] = {"hide_to_tray", "exit_all"};
  if (nc != close)
    act.patch(MakePatch({"closeUiBehavior"}, Json(std::string(closes[nc]))));
  p.note(L"「隐藏到任务栏」会让设置进程完全退出（释放内存），只保留 Host 的托盘图标。");

  bool autoStart = st.cfg.autostart;
  p.switchRow(L"开机自启", L"写入 HKCU\\...\\Run", autoStart, {"autostart"});
  bool tray = st.cfg.trayIconEnabled;
  p.switchRow(L"显示托盘图标", L"关闭后只能通过快捷方式打开设置", tray, {"trayIconEnabled"});
  p.gap(8);
  if (ui.button(p.id(), {x, p.y, x + 160, p.y + 40}, L"立即打开托盘菜单", BtnStyle::Text)) {
    act.toast(L"请右键任务栏托盘中的 TWallPaper 图标");
  }
  p.y += 50;
  return p.y - y;
}

float PerformancePage(Ui& ui, const Palette& pal, SettingsState& st, Actions& act, float x, float y,
                      float w, int page) {
  Pager p{ui, pal, st, act, x, y, w, page * 1000 + 1};
  p.title(L"性能", L"Host 进程实时指标（仅当设置面板打开时采样）。");
  const Json& perf = st.snapshot["perf"];
  struct Row {
    const wchar_t* k;
    std::wstring v;
  };
  std::vector<Row> rows = {
      {L"当前桌面拓扑", Utf8ToWide(perf["topology"].AsString("Unknown"))},
      {L"挂载级别", Utf8ToWide(perf["mountLevel"].AsString("None"))},
      {L"CPU", FormatW(L"%.2f %%", perf["cpuPct"].AsDouble(0))},
      {L"工作集", FormatW(L"%d MB", perf["wsMb"].AsInt(0))},
      {L"GPU 占用率", L"未实现（见 README 已知限制）"},
      {L"句柄数", FormatW(L"%d", perf["handles"].AsInt(0))},
      {L"渲染帧率", FormatW(L"%d fps", perf["fps"].AsInt(0))},
      {L"解码方式", Utf8ToWide(perf["decodeMode"].AsString("none"))},
      {L"正在播放", Utf8ToWide(perf["nowPlaying"].AsString(""))},
      {L"监视中的文件夹", FormatW(L"%d", perf["watchHandles"].AsInt(0))},
      {L"暂停原因", perf["paused"].AsBool(false) ? L"省电策略生效" : L"—"},
  };
  for (const auto& r : rows) {
    Rect row{x, p.y, x + w, p.y + 40};
    ui.text({row.l, row.t, row.l + w * 0.45f, row.b}, r.k, 13, pal.onSurfaceVariant);
    ui.text({row.l + w * 0.45f, row.t, row.r, row.b}, ui.ellipsize(r.v, 13, w * 0.55f), 13,
            pal.onSurface, 2);
    ui.fill({row.l, row.b - 1, row.r, row.b}, 0, pal.outlineVariant, 0.6f);
    p.y += 40;
  }
  std::string err = perf["error"].AsString();
  if (!err.empty()) p.note(Utf8ToWide(err), true);
  p.note(L"日志：%LocalAppData%\\TWallPaper\\logs\\host-YYYYMMDD.log");
  return p.y - y;
}

float AboutPage(Ui& ui, const Palette& pal, SettingsState& st, Actions& act, float x, float y,
                float w, int page) {
  Pager p{ui, pal, st, act, x, y, w, page * 1000 + 1};
  p.title(L"关于 TWallPaper", L"MIT 风格自用构建 · 版本 " TW_VERSION_W);
  const Json& caps = st.welcome["caps"];
  const Json& os = st.welcome["os"];
  std::vector<std::pair<std::wstring, std::wstring>> rows = {
      {L"Host 版本", Utf8ToWide(st.welcome["hostVersion"].AsString(TW_VERSION))},
      {L"系统 build", FormatW(L"%d", os["build"].AsInt(0))},
      {L"Media Foundation", caps["mf"].AsBool(true) ? L"可用" : L"不可用"},
      {L"硬件解码", caps["hwDecode"].AsBool(true) ? L"可用" : L"仅软件"},
      {L"HEVC", caps["hevc"].AsBool(false) ? L"已安装扩展" : L"缺少扩展"},
      {L"D3D 特性级别", Utf8ToWide(caps["d3dFL"].AsString("unknown"))},
      {L"连接状态", st.connected ? L"已连接 Host" : L"未连接 Host"},
  };
  for (auto& r : rows) {
    Rect row{x, p.y, x + w, p.y + 38};
    ui.text({row.l, row.t, row.l + w * 0.4f, row.b}, r.first, 13, pal.onSurfaceVariant);
    ui.text({row.l + w * 0.4f, row.t, row.r, row.b}, ui.ellipsize(r.second, 13, w * 0.6f), 13,
            pal.onSurface, 2);
    p.y += 38;
  }
  p.gap(10);
  float by = p.y;
  if (ui.button(p.id(), {x, by, x + 130, by + 40}, L"导出配置", BtnStyle::Tonal))
    act.command("export_config", Json::MakeObject());
  if (ui.button(p.id(), {x + 142, by, x + 272, by + 40}, L"从剪贴板导入", BtnStyle::Text)) {
    std::wstring clip;
    if (OpenClipboard(nullptr)) {
      HANDLE h = GetClipboardData(CF_UNICODETEXT);
      if (h) {
        auto* txt = static_cast<wchar_t*>(GlobalLock(h));
        if (txt) {
          clip = txt;
          GlobalUnlock(h);
        }
      }
      CloseClipboard();
    }
    if (clip.empty()) {
      act.toast(L"剪贴板里没有配置文本");
    } else {
      Json a = Json::MakeObject();
      a.Set("text", Narrow(clip));
      act.command("import_config", a);
    }
  }
  if (ui.button(p.id(), {x + 284, by, x + 424, by + 40}, L"恢复默认", BtnStyle::Text))
    act.command("reset_defaults", Json::MakeObject());
  p.y += 52;

  p.section(L"已知限制");
  p.note(L"· MKV/MOV/AVI/HEVC 是否可播放取决于系统已安装的 MF 解封装器与解码器扩展，不支持时会在列表中标注。");
  p.note(L"· 受保护内容（DRM）一律拒绝播放：Win10 的软件保护路径（mfpmp）存在进程残留缺陷且不会 backport。");
  p.note(L"· GPU 占用率采集与 UI Automation（屏幕阅读器名称）尚未实现。");
  return p.y - y;
}

}  // namespace

void SettingsState::ReindexItems() {
  itemsByFolder.clear();
  const auto* arr = snapshot["items"].arrayPtr();
  if (!arr) return;
  for (size_t i = 0; i < arr->size(); ++i) itemsByFolder[(*arr)[i]["folderId"].AsString()].push_back(i);
}

const std::vector<size_t>* SettingsState::ItemsFor(const std::string& folderId) const {
  auto it = itemsByFolder.find(folderId);
  return it == itemsByFolder.end() ? nullptr : &it->second;
}

Json MakePatch(const std::vector<std::string>& path, Json value) {
  Json patches = Json::MakeArray();
  Json p = Json::MakeObject();
  Json arr = Json::MakeArray();
  for (const auto& s : path) arr.Push(Json(s));
  p.Set("path", arr);
  p.Set("value", value);
  patches.Push(p);
  return patches;
}

const wchar_t* PageName(int page) {
  switch (page) {
    case kPageLibrary: return L"媒体库";
    case kPageFolder: return L"文件夹详情";
    case kPageRotation: return L"轮播";
    case kPagePlayback: return L"播放与画质";
    case kPageWatching: return L"监视与导入";
    case kPageAppearance: return L"外观";
    case kPageBehavior: return L"行为";
    case kPagePerformance: return L"性能";
    default: return L"关于";
  }
}

float DrawPage(Ui& ui, const Palette& pal, SettingsState& st, Actions& act, int page, float x,
               float y, float w) {
  switch (page) {
    case kPageLibrary: return LibraryPage(ui, pal, st, act, x, y, w, page);
    case kPageFolder: return FolderPage(ui, pal, st, act, x, y, w, page);
    case kPageRotation: return RotationPage(ui, pal, st, act, x, y, w, page);
    case kPagePlayback: return PlaybackPage(ui, pal, st, act, x, y, w, page);
    case kPageWatching: return WatchingPage(ui, pal, st, act, x, y, w, page);
    case kPageAppearance: return AppearancePage(ui, pal, st, act, x, y, w, page);
    case kPageBehavior: return BehaviorPage(ui, pal, st, act, x, y, w, page);
    case kPagePerformance: return PerformancePage(ui, pal, st, act, x, y, w, page);
    default: return AboutPage(ui, pal, st, act, x, y, w, page);
  }
}

}  // namespace tw
