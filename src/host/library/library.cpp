#include "library.h"

#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wincodec.h>
#include <propvarutil.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <unordered_map>

#include "common/log.h"
#include "common/raii.h"
#include "common/paths.h"
#include "common/util.h"
#include "common/json.h"
#include "media/video.h"

#pragma comment(lib, "windowscodecs.lib")

namespace tw {
namespace {

constexpr size_t kThumbRequestsPerScan = 40;  // bounds the background thumbnail backlog per scan

bool IsSceneWallpaperDir(const std::wstring& dir) {
  std::wstring pj = dir + L"\\project.json";
  FILE* f = nullptr;
  if (_wfopen_s(&f, pj.c_str(), L"rb") != 0 || !f) return false;
  fseek(f, 0, SEEK_END);
  long n = ftell(f);
  fseek(f, 0, SEEK_SET);
  if (n <= 0 || n > 4 * 1024 * 1024) {
    fclose(f);
    return false;
  }
  std::string buf((size_t)n, '\0');
  size_t rd = fread(buf.data(), 1, (size_t)n, f);
  fclose(f);
  buf.resize(rd);
  Json j;
  if (!Json::Parse(buf, j)) return false;
  if (j["type"].AsString() != "scene") return false;
  if (FileExists(dir + L"\\scene.json")) return true;
  WIN32_FIND_DATAW fd{};
  HANDLE h = FindFirstFileW((dir + L"\\*.pkg").c_str(), &fd);
  if (h == INVALID_HANDLE_VALUE) return false;
  FindClose(h);
  return true;
}

// Case-insensitive key for MediaItem paths: NTFS is case-insensitive, so "C:\Pics\A.JPG" and
// "C:\pics\a.jpg" are the same file and must map to the same item.
struct PathHash {
  size_t operator()(const std::wstring& s) const {
    size_t h = 1469598103934665603ull;
    for (wchar_t c : s) {
      wchar_t l = c;
      if (l >= L'A' && l <= L'Z') l = (wchar_t)(l - L'A' + L'a');
      if (l == L'/') l = L'\\';
      h = (h ^ (size_t)l) * 1099511628211ull;
    }
    return h;
  }
};
struct PathEq {
  bool operator()(const std::wstring& a, const std::wstring& b) const {
    return a.size() == b.size() && _wcsicmp(a.c_str(), b.c_str()) == 0;
  }
};

std::wstring RelPathOf(const std::wstring& folder, const std::wstring& file) {
  if (file.size() > folder.size()) {
    std::wstring rel = file.substr(folder.size());
    while (!rel.empty() && (rel.front() == L'\\' || rel.front() == L'/')) rel.erase(rel.begin());
    return rel;
  }
  return FileNameOf(file);
}

bool WriteJpeg(IWICImagingFactory* wic, IWICBitmapSource* srcIn, const std::wstring& outPath,
               UINT maxDim) {
  UINT w = 0, h = 0;
  srcIn->GetSize(&w, &h);
  if (!w || !h) return false;
  // Borrow the caller's source with our own reference (attach alone would steal it and release it
  // twice: once here, once in the caller's ComPtr -> refcount underflow on the WIC object).
  ComPtr<IWICBitmapSource> src;
  src.attach(srcIn);
  src->AddRef();
  ComPtr<IWICBitmapSource> scaled;
  scaled.attach(srcIn);
  scaled->AddRef();
  if (w > maxDim || h > maxDim) {
    float k = std::min((float)maxDim / w, (float)maxDim / h);
    UINT nw = std::max(1u, (UINT)(w * k)), nh = std::max(1u, (UINT)(h * k));
    ComPtr<IWICBitmapScaler> scaler;
    if (SUCCEEDED(wic->CreateBitmapScaler(scaler.put())) &&
        SUCCEEDED(scaler->Initialize(src.get(), nw, nh, WICBitmapInterpolationModeFant))) {
      scaled.reset();
      scaled.attach(scaler.detach());
      w = nw;
      h = nh;
    }
  }
  ComPtr<IWICStream> stream;
  if (FAILED(wic->CreateStream(stream.put()))) return false;
  if (FAILED(stream->InitializeFromFilename(outPath.c_str(), GENERIC_WRITE))) return false;
  ComPtr<IWICBitmapEncoder> enc;
  if (FAILED(wic->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, enc.put()))) return false;
  if (FAILED(enc->Initialize(stream.get(), WICBitmapEncoderNoCache))) return false;
  ComPtr<IWICBitmapFrameEncode> frame;
  ComPtr<IPropertyBag2> props;
  if (FAILED(enc->CreateNewFrame(frame.put(), props.put()))) return false;
  if (FAILED(frame->Initialize(props.get()))) return false;
  if (FAILED(frame->SetSize(w, h))) return false;
  WICPixelFormatGUID fmt = GUID_WICPixelFormat24bppBGR;
  frame->SetPixelFormat(&fmt);
  if (FAILED(frame->WriteSource(scaled.get(), nullptr))) return false;
  if (FAILED(frame->Commit())) return false;
  return SUCCEEDED(enc->Commit());
}

bool VideoFirstFrame(const std::wstring& path, std::vector<BYTE>& pixels, UINT& w, UINT& h) {
  if (!EnsureMfStartup()) return false;
  ComPtr<IMFAttributes> attrs;
  MFCreateAttributes(attrs.put(), 1);
  attrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
  ComPtr<IMFSourceReader> reader;
  if (FAILED(MFCreateSourceReaderFromURL(path.c_str(), attrs.get(), reader.put()))) return false;
  reader->SetStreamSelection((DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
  reader->SetStreamSelection((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);
  ComPtr<IMFMediaType> mt;
  MFCreateMediaType(mt.put());
  mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
  mt->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
  if (FAILED(reader->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, mt.get())))
    return false;

  // Skip into the clip a bit so we do not get a black lead-in frame.
  PROPVARIANT v;
  PropVariantInit(&v);
  v.vt = VT_I8;
  v.hVal.QuadPart = 2000000;  // 200ms, in 100ns units
  reader->SetCurrentPosition(GUID_NULL, v);
  PropVariantClear(&v);

  for (int i = 0; i < 8; ++i) {
    DWORD idx = 0, flags = 0;
    LONGLONG ts = 0;
    ComPtr<IMFSample> sample;
    if (FAILED(reader->ReadSample((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &idx, &flags, &ts,
                                  sample.put())))
      return false;
    if (flags & MF_SOURCE_READERF_ENDOFSTREAM) return false;
    if (!sample) continue;
    ComPtr<IMFMediaBuffer> buf;
    if (FAILED(sample->ConvertToContiguousBuffer(buf.put()))) return false;
    ComPtr<IMF2DBuffer> b2d;
    BYTE* data = nullptr;
    LONG pitch = 0;
    if (FAILED(buf->QueryInterface(IID_PPV_ARGS(b2d.put()))) || FAILED(b2d->Lock2D(&data, &pitch)))
      return false;
    ComPtr<IMFMediaType> cur;
    reader->GetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, cur.put());
    UINT32 fw = 0, fh = 0;
    MFGetAttributeSize(cur.get(), MF_MT_FRAME_SIZE, &fw, &fh);
    if (!fw || !fh) {
      b2d->Unlock2D();
      return false;
    }
    w = fw;
    h = fh;
    // A thumbnail must never allocate from a frame size the container merely claims: a broken or
    // hostile file reporting 60000x60000 would ask for ~14 GB here, on the library worker.
    if (!PixelsWithinLimit(w, h)) {
      b2d->Unlock2D();
      LOGW("thumb: refusing oversized video frame %ls (%ux%u)", path.c_str(), w, h);
      return false;
    }
    const size_t stride = (size_t)w * 4;
    pixels.resize(stride * h);
    // MF RGB32 is bottom-up: flip rows while copying.
    for (UINT y = 0; y < h; ++y) {
      const BYTE* row = pitch >= 0 ? data + (size_t)(h - 1 - y) * (size_t)pitch
                                   : data + (size_t)y * (size_t)(-pitch);
      memcpy(pixels.data() + (size_t)y * stride, row, stride);
    }
    b2d->Unlock2D();
    return true;
  }
  return false;
}

}  // namespace

const char* FolderStateName(FolderState s) {
  switch (s) {
    case FolderState::Missing: return "missing";
    case FolderState::Unreachable: return "unreachable";
    default: return "ok";
  }
}

Library::Library(ConfigStore& cfg, Notify notify) : cfg_(cfg), notify_(std::move(notify)) {}

Library::~Library() { Stop(); }

void Library::Start() {
  if (running_) return;
  wake_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  stop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (!wake_ || !stop_) {
    // Without both handles the worker would wait on NULL and spin at 100% CPU forever.
    LOGE("library event creation failed %lu", GetLastError());
    if (wake_) CloseHandle(wake_);
    if (stop_) CloseHandle(stop_);
    wake_ = stop_ = nullptr;
    return;
  }
  running_ = true;
  worker_ = std::thread([this] { WorkerLoop(); });
  EnsureDir(ThumbsDir());
  PruneThumbCache();
  RescanAsync();
}

bool Library::Stop() {
  // A worker that was already abandoned is still running and still owns every member below; there is
  // nothing safe left to do here, and reporting success would let the caller free memory in use.
  if (abandoned_) return false;
  if (!running_.exchange(false)) return true;
  {
    // Under the lock: PushTask() re-reads wake_ there, and it must never see a handle that this
    // function has already closed (the number is recycled and SetEvent would hit a foreign object).
    std::lock_guard<std::mutex> lk(mu_);
    if (stop_) SetEvent(stop_);
    if (wake_) SetEvent(wake_);
  }
  if (worker_.joinable()) {
    // Bounded: a thumbnail/video-probe job can sit in a codec for a while, and "exit" must not wait
    // for it. On timeout the worker (and this object) is leaked by the caller.
    constexpr DWORD kStopWaitMs = 3000;
    if (WaitForSingleObject(worker_.native_handle(), kStopWaitMs) == WAIT_OBJECT_0) {
      worker_.join();
    } else {
      LOGW("library worker still busy after %lu ms; abandoning it", (unsigned long)kStopWaitMs);
      worker_.detach();
      abandoned_ = true;
      return false;
    }
  }
  // Null the handles before closing them, still under the lock: PushTask() may run on another thread
  // and would otherwise SetEvent() a recycled handle.
  {
    std::lock_guard<std::mutex> lk(mu_);
    HANDLE w = wake_, s = stop_;
    wake_ = stop_ = nullptr;
    if (w) CloseHandle(w);
    if (s) CloseHandle(s);
  }
  return true;
}

void Library::PushTask(std::function<void()> task) {
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (!running_ || !wake_) return;
    tasks_.push_back(std::move(task));
    SetEvent(wake_);  // signalled under the lock, so Stop() cannot close it first
  }
}

void Library::WorkerLoop() {
  // This thread is where every CoCreateInstance(CLSID_WICImagingFactory) happens (GenerateThumb,
  // WriteJpeg), but COM has to be initialised per thread and nothing did it here: on this thread those
  // calls returned CO_E_NOTINITIALIZED, so the cached thumbnail for every image silently failed to be
  // produced and each rescan re-queued the same 40 items. The settings window runs an identical WIC
  // worker and does initialise an apartment, which is why its own grid looked fine.
  const HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  for (;;) {
    std::function<void()> task;
    {
      std::lock_guard<std::mutex> lk(mu_);
      if (!tasks_.empty()) {
        task = std::move(tasks_.front());
        tasks_.erase(tasks_.begin());
      }
      // The stop handle is read under the same lock Stop() closes it under.
      if (!task && !running_) break;
      if (!task && stop_ && WaitForSingleObject(stop_, 0) == WAIT_OBJECT_0) break;
    }
    if (task) {
      task();
      continue;
    }
    HANDLE waits[2];
    {
      std::lock_guard<std::mutex> lk(mu_);
      if (!stop_ || !wake_) break;  // Stop() is tearing the handles down
      waits[0] = stop_;
      waits[1] = wake_;
    }
    const DWORD w = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
    if (w == WAIT_FAILED || w == WAIT_OBJECT_0) break;
  }
  if (SUCCEEDED(comHr)) CoUninitialize();
}

void Library::RescanAsync() {
  PushTask([this] {
    Config snap = cfg_.Snapshot();
    std::vector<MediaItem> all;
    std::vector<FolderStatus> st;
    for (const auto& f : snap.folders) {
      FolderStatus fs;
      fs.id = f.id;
      if (!f.enabled) {
        fs.state = FolderState::Ok;
        st.push_back(fs);
        continue;
      }
      std::wstring dir = Utf8ToWide(f.path);
      if (!DirExists(dir)) {
        fs.state = FolderState::Missing;
        st.push_back(fs);
        continue;
      }
      fs.state = FolderState::Ok;
      WIN32_FIND_DATAW fd;
      HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
      if (h == INVALID_HANDLE_VALUE) {
        fs.state = FolderState::Unreachable;
        st.push_back(fs);
        continue;
      }
      do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
          std::wstring sub = dir + L"\\" + fd.cFileName;
          if (fd.cFileName[0] == L'.') continue;
          if (!IsSceneWallpaperDir(sub)) continue;
          MediaItem it;
          it.folderId = f.id;
          it.name = fd.cFileName;
          it.path = sub;
          it.isScene = true;
          it.id = MakeItemId(f.id, std::string("scene:") + Narrow(fd.cFileName));
          all.push_back(std::move(it));
          ++fs.items;
          continue;
        }
        std::wstring ext = ExtOf(fd.cFileName);
        const bool img = IsImageExt(ext), vid = IsVideoExt(ext);
        if (!img && !vid) continue;
        MediaItem it;
        it.folderId = f.id;
        it.name = fd.cFileName;
        it.path = dir + L"\\" + fd.cFileName;
        it.isVideo = vid;
        it.size = ((uint64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
        it.mtime = fd.ftLastWriteTime;
        it.id = MakeItemId(f.id, Narrow(fd.cFileName));
        all.push_back(std::move(it));
        ++fs.items;
      } while (FindNextFileW(h, &fd));
      FindClose(h);
      st.push_back(fs);
    }
    {
      std::lock_guard<std::mutex> lk(mu_);
      items_.swap(all);
      statuses_.swap(st);
    }
    ApplyConfigItems();
    // Fill in cached thumbnails for the images the settings grid otherwise shows as grey boxes.
    // Bounded per scan: a huge library must not queue thousands of decode jobs, and videos keep
    // their "play" placeholder because decoding video frames here would compete with playback.
    // The list is copied so nothing touches items_ while another thread may be appending to it.
    const std::vector<MediaItem> scanned = Snapshot();
    size_t queued = 0;
    for (const auto& it : scanned) {
      if (queued >= kThumbRequestsPerScan) break;
      if (it.isScene || it.isVideo || HasThumb(it)) continue;
      RequestThumb(it);
      ++queued;
    }
    if (queued) LOGI("requested %zu thumbnail(s)", queued);
    LOGI("library scanned: %zu items", Count());
    if (notify_) notify_("library");
  });
}

void Library::RescanFolderAsync(const std::string& id) {
  PushTask([this, id] {
    // Cheap targeted rescan: reuse the full path but only notify at the end.
    RescanAsync();
    (void)id;
  });
}

void Library::RefreshConfig() { ApplyConfigItems(); }

void Library::ApplyConfigItems() {
  Config snap = cfg_.Snapshot();
  // One lookup table instead of scanning every override for every item: the panel calls this on each
  // structural edit, and 5000 items x 5000 overrides on the UI thread is a multi-second stall.
  std::unordered_map<std::string, bool> overridden;
  overridden.reserve(snap.items.size() * 2 + 8);
  for (const auto& ci : snap.items) overridden.emplace(ci.id, ci.enabled);  // first entry wins
  std::lock_guard<std::mutex> lk(mu_);
  for (auto& it : items_) {
    auto o = overridden.find(it.id);
    it.enabled = o == overridden.end() ? true : o->second;
  }
}

void Library::OnFileChanged(const std::string& folderId, const std::vector<std::wstring>& paths) {
  const Config snap = cfg_.Snapshot();
  const FolderCfg* fc = nullptr;
  for (const auto& f : snap.folders)
    if (f.id == folderId) fc = &f;
  if (!fc) return;
  const std::wstring dir = Utf8ToWide(fc->path);

  // Stat outside the lock. FileExists/FileSizeOf on a disconnected share block for seconds, and this
  // runs on the UI thread while the render thread may be waiting for mu_ to pick the next item.
  struct Entry {
    std::wstring path;
    bool exists = false;
    uint64_t size = 0;
  };
  std::vector<Entry> entries;
  entries.reserve(paths.size());
  for (const auto& p : paths) {
    Entry e;
    e.path = p;
    e.exists = FileExists(p) || DirExists(p);
    if (e.exists) e.size = FileSizeOf(p);
    entries.push_back(std::move(e));
  }

  std::lock_guard<std::mutex> lk(mu_);
  // A bulk change (dropping a folder of files, an archive extraction) used to cost paths x items
  // string compares. Map the library first when that product is large.
  std::unordered_map<std::wstring, size_t, PathHash, PathEq> byPath;
  const bool useMap = entries.size() > 4 && items_.size() > 64;
  if (useMap) {
    byPath.reserve(items_.size() * 2 + 8);
    for (size_t i = 0; i < items_.size(); ++i) byPath.emplace(items_[i].path, i);
  }
  for (const auto& e : entries) {
    size_t found = SIZE_MAX;
    if (useMap) {
      auto m = byPath.find(e.path);
      if (m != byPath.end()) found = m->second;
    } else {
      for (size_t i = 0; i < items_.size(); ++i) {
        if (_wcsicmp(items_[i].path.c_str(), e.path.c_str()) == 0) {
          found = i;
          break;
        }
      }
    }
    if (found != SIZE_MAX && found < items_.size()) {
      MediaItem& it = items_[found];
      if (!e.exists) {
        it.missing = true;
      } else {
        it.missing = false;
        it.size = e.size;
      }
      continue;
    }
    std::wstring ext = ExtOf(e.path);
    const bool img = IsImageExt(ext), vid = IsVideoExt(ext);
    if (!img && !vid) {
      if (!DirExists(e.path) || !IsSceneWallpaperDir(e.path)) continue;
      MediaItem ni;
      ni.folderId = folderId;
      ni.path = e.path;
      ni.name = FileNameOf(e.path);
      ni.isScene = true;
      ni.id = MakeItemId(folderId, std::string("scene:") + Narrow(ni.name));
      if (useMap) byPath.emplace(ni.path, items_.size());
      items_.push_back(std::move(ni));
      continue;
    }
    if (!e.exists) continue;
    MediaItem ni;
    ni.folderId = folderId;
    ni.path = e.path;
    ni.name = FileNameOf(e.path);
    ni.isVideo = vid;
    ni.size = e.size;
    ni.id = MakeItemId(folderId, Narrow(RelPathOf(dir, e.path)));
    if (useMap) byPath.emplace(ni.path, items_.size());
    items_.push_back(std::move(ni));
  }
  for (auto& st : statuses_) {
    if (st.id != folderId) continue;
    // Per-folder count, not the size of the whole library.
    size_t n = 0;
    for (const auto& it : items_)
      if (it.folderId == folderId) ++n;
    st.items = n;
  }
  if (notify_) notify_("library_incremental");
}

void Library::MarkFolderState(const std::string& folderId, FolderState st) {
  {
    std::lock_guard<std::mutex> lk(mu_);
    for (auto& s : statuses_)
      if (s.id == folderId) s.state = st;
  }
  if (notify_) notify_("folder_state");
}

void Library::ScanFolder(const FolderCfg&) {}

std::vector<MediaItem> Library::Snapshot() const {
  std::lock_guard<std::mutex> lk(mu_);
  return items_;
}

std::vector<FolderStatus> Library::FolderStatuses() const {
  std::lock_guard<std::mutex> lk(mu_);
  std::vector<FolderStatus> out = statuses_;
  for (auto& s : out) {
    size_t n = 0;
    for (const auto& it : items_)
      if (it.folderId == s.id) ++n;
    s.items = n;
  }
  return out;
}

bool Library::Find(const std::string& id, MediaItem* out) const {
  std::lock_guard<std::mutex> lk(mu_);
  for (const auto& it : items_) {
    if (it.id == id) {
      if (out) *out = it;
      return true;
    }
  }
  return false;
}

size_t Library::Count() const {
  std::lock_guard<std::mutex> lk(mu_);
  return items_.size();
}

std::wstring Library::ThumbPathFor(const MediaItem& it) const {
  return ThumbsDir() + L"\\" + Utf8ToWide(it.id) + L"_" +
         FormatW(L"%llx", (unsigned long long)it.size) + L".jpg";
}

bool Library::HasThumb(const MediaItem& it) const { return FileExists(ThumbPathFor(it)); }

void Library::RequestThumb(const MediaItem& it) {
  if (HasThumb(it)) return;
  MediaItem copy = it;
  PushTask([this, copy] { GenerateThumb(copy); });
}

void Library::GenerateThumb(const MediaItem& it) {
  std::wstring out = ThumbPathFor(it);
  if (FileExists(out)) return;
  EnsureDir(ThumbsDir());
  ComPtr<IWICImagingFactory> wic;
  if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                              IID_PPV_ARGS(wic.put()))))
    return;
  bool ok = false;
  if (!it.isVideo) {
    ComPtr<IWICBitmapDecoder> dec;
    if (SUCCEEDED(wic->CreateDecoderFromFilename(it.path.c_str(), nullptr, GENERIC_READ,
                                                 WICDecodeMetadataCacheOnDemand, dec.put()))) {
      ComPtr<IWICBitmapFrameDecode> frame;
      if (SUCCEEDED(dec->GetFrame(0, frame.put()))) {
        UINT sw = 0, sh = 0;
        frame->GetSize(&sw, &sh);
        if (!PixelsWithinLimit(sw, sh)) {
          LOGW("thumb: refusing oversized image %ls (%ux%u)", it.path.c_str(), sw, sh);
          return;
        }
        ComPtr<IWICFormatConverter> conv;
        if (SUCCEEDED(wic->CreateFormatConverter(conv.put())) &&
            SUCCEEDED(conv->Initialize(frame.get(), GUID_WICPixelFormat24bppBGR,
                                       WICBitmapDitherTypeNone, nullptr, 0.0,
                                       WICBitmapPaletteTypeCustom))) {
          ok = WriteJpeg(wic.get(), conv.get(), out, 512);
        }
      }
    }
  } else {
    std::vector<BYTE> pixels;
    UINT w = 0, h = 0;
    if (VideoFirstFrame(it.path, pixels, w, h)) {
      // Decimate while converting: the cached thumbnail is 512 px, so packing the full frame into a
      // second BGR buffer doubled the peak (an 8K clip meant ~230 MB held at once on the library
      // worker). Sampling every step-th pixel brings the buffer down to a few megabytes.
      constexpr UINT kMaxSourceDim = 1024;
      const UINT step = std::max<UINT>(1, (std::max(w, h) + kMaxSourceDim - 1) / kMaxSourceDim);
      const UINT ow = std::max<UINT>(1, (w + step - 1) / step);
      const UINT oh = std::max<UINT>(1, (h + step - 1) / step);
      std::vector<BYTE> bgr((size_t)ow * 3 * oh);
      for (UINT y = 0; y < oh; ++y) {
        const BYTE* srow = pixels.data() + (size_t)(y * step) * w * 4;
        BYTE* drow = bgr.data() + (size_t)y * ow * 3;
        for (UINT x = 0; x < ow; ++x) {
          const BYTE* s = srow + (size_t)(x * step) * 4;
          drow[x * 3 + 0] = s[0];
          drow[x * 3 + 1] = s[1];
          drow[x * 3 + 2] = s[2];
        }
      }
      // Release the full frame before the WIC bitmap is built, so the two never coexist.
      pixels.clear();
      pixels.shrink_to_fit();
      ComPtr<IWICBitmap> bmp;
      if (SUCCEEDED(wic->CreateBitmapFromMemory(ow, oh, GUID_WICPixelFormat24bppBGR, ow * 3,
                                                (UINT)bgr.size(), bgr.data(), bmp.put()))) {
        ok = WriteJpeg(wic.get(), bmp.get(), out, 512);
      }
    }
  }
  if (ok) {
    LOGI("thumb ok: %s", Narrow(it.name).c_str());
    if (notify_) notify_("thumb");
  } else {
    LOGW("thumb failed: %s", Narrow(it.name).c_str());
  }
}

void Library::PruneThumbCache() {
  const Config snap = cfg_.Snapshot();
  const uint64_t limit = (uint64_t)snap.thumbCacheLimitMB * 1024ull * 1024ull;
  struct Entry {
    std::wstring path;
    uint64_t size;
    FILETIME at;
  };
  std::vector<Entry> entries;
  uint64_t total = 0;
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW((ThumbsDir() + L"\\*.jpg").c_str(), &fd);
  if (h == INVALID_HANDLE_VALUE) return;
  do {
    uint64_t sz = ((uint64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
    // ftLastWriteTime, not ftLastAccessTime: Windows disables last-access updates by default
    // (NtfsDisableLastAccessUpdate), so every file reported the same ancient time and the eviction
    // order was effectively arbitrary — the most recently generated thumbnails could be the first ones
    // deleted. Write time moves when a thumbnail is (re)generated, which is what "recently used" means
    // for a cache.
    entries.push_back({ThumbsDir() + L"\\" + fd.cFileName, sz, fd.ftLastWriteTime});
    total += sz;
  } while (FindNextFileW(h, &fd));
  FindClose(h);
  if (total <= limit) return;
  std::sort(entries.begin(), entries.end(),
            [](const Entry& a, const Entry& b) { return CompareFileTime(&a.at, &b.at) < 0; });
  for (const auto& e : entries) {
    if (total <= limit) break;
    // Only credit the bytes once the file is actually gone: counting a failed delete as freed space
    // stopped the loop short of the limit and left the cache over budget.
    if (DeleteFileW(e.path.c_str())) total -= e.size;
  }
  LOGI("thumb cache pruned to %llu bytes", (unsigned long long)total);
}

std::string Library::DominantColor(const std::wstring& imagePath) {
  ComPtr<IWICImagingFactory> wic;
  if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                              IID_PPV_ARGS(wic.put()))))
    return "#6750A4";
  ComPtr<IWICBitmapDecoder> dec;
  if (FAILED(wic->CreateDecoderFromFilename(imagePath.c_str(), nullptr, GENERIC_READ,
                                            WICDecodeMetadataCacheOnDemand, dec.put())))
    return "#6750A4";
  ComPtr<IWICBitmapFrameDecode> frame;
  if (FAILED(dec->GetFrame(0, frame.put()))) return "#6750A4";
  UINT dw = 0, dh = 0;
  frame->GetSize(&dw, &dh);
  if (!PixelsWithinLimit(dw, dh)) return "#6750A4";  // 解码炸弹：直接放弃取色
  ComPtr<IWICFormatConverter> conv;
  if (FAILED(wic->CreateFormatConverter(conv.put())) ||
      FAILED(conv->Initialize(frame.get(), GUID_WICPixelFormat24bppBGR, WICBitmapDitherTypeNone,
                              nullptr, 0.0, WICBitmapPaletteTypeCustom)))
    return "#6750A4";
  ComPtr<IWICBitmapScaler> scaler;
  const UINT k = 32;
  if (FAILED(wic->CreateBitmapScaler(scaler.put())) ||
      FAILED(scaler->Initialize(conv.get(), k, k, WICBitmapInterpolationModeFant)))
    return "#6750A4";
  std::vector<BYTE> px(k * k * 3);
  if (FAILED(scaler->CopyPixels(nullptr, k * 3, (UINT)px.size(), px.data()))) return "#6750A4";
  double r = 0, g = 0, b = 0, wsum = 0;
  for (size_t i = 0; i < px.size(); i += 3) {
    int bb = px[i], gg = px[i + 1], rr = px[i + 2];
    int mx = std::max({rr, gg, bb}), mn = std::min({rr, gg, bb});
    double sat = mx == 0 ? 0.0 : (double)(mx - mn) / mx;
    double lum = (0.2126 * rr + 0.7152 * gg + 0.0722 * bb) / 255.0;
    double wgt = sat * sat * (1.0 - std::fabs(lum - 0.5));
    r += rr * wgt;
    g += gg * wgt;
    b += bb * wgt;
    wsum += wgt;
  }
  if (wsum < 1e-6) return "#6750A4";
  char buf[8];
  snprintf(buf, sizeof(buf), "#%02X%02X%02X", (int)(r / wsum), (int)(g / wsum), (int)(b / wsum));
  return buf;
}

}  // namespace tw
