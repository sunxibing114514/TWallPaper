#include "video.h"

#include <d3d11.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <propvarutil.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cmath>
#include <cstring>
#include <thread>

#include "common/log.h"
#include "common/util.h"

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "mf.lib")

namespace tw {
namespace {

bool g_mfStarted = false;
// Audio sinks are torn down on throwaway threads (see AudioFeeder::Stop). MFShutdown waits briefly
// for them so a reaper cannot walk into a shut-down Media Foundation while the process exits.
std::atomic<int> g_reapers{0};

bool HasDll(const wchar_t* name) {
  HMODULE h = LoadLibraryW(name);
  if (!h) return false;
  FreeLibrary(h);
  return true;
}

int CountDecoders(const GUID& subtype, bool hwOnly) {
  MFT_REGISTER_TYPE_INFO in{MFMediaType_Video, subtype};
  IMFActivate** acts = nullptr;
  UINT32 n = 0;
  UINT32 flags = MFT_ENUM_FLAG_SORTANDFILTER;
  if (hwOnly) flags |= MFT_ENUM_FLAG_HARDWARE;
  HRESULT hr = MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER, flags, &in, nullptr, &acts, &n);
  if (FAILED(hr)) return 0;
  int count = 0;
  for (UINT32 i = 0; i < n; ++i) {
    if (hwOnly) {
      UINT32 hw = 0;
      if (SUCCEEDED(acts[i]->GetUINT32(MF_TRANSFORM_FLAGS_Attribute, &hw)) && hw == 0) {
        acts[i]->Release();
        continue;
      }
    }
    ++count;
    acts[i]->Release();
  }
  CoTaskMemFree(acts);
  return count;
}

// Copies a locked system-memory frame into a dynamic BGRA texture (handles bottom-up RGB32).
bool UploadFrame(ID3D11DeviceContext* ctx, ID3D11Texture2D* tex, const BYTE* data, LONG pitch, UINT w,
                 UINT h) {
  D3D11_MAPPED_SUBRESOURCE map{};
  if (FAILED(ctx->Map(tex, 0, D3D11_MAP_WRITE_DISCARD, 0, &map))) return false;
  auto* dst = static_cast<BYTE*>(map.pData);
  const size_t srcStride = (size_t)(pitch < 0 ? -pitch : pitch);
  for (UINT y = 0; y < h; ++y) {
    const BYTE* srcRow = pitch < 0 ? data + (size_t)(h - 1 - y) * srcStride : data + (size_t)y * srcStride;
    memcpy(dst + (size_t)y * map.RowPitch, srcRow, std::min<size_t>((size_t)w * 4, srcStride));
  }
  ctx->Unmap(tex, 0);
  return true;
}

}  // namespace

DXGI_FORMAT SubtypeToDxgi(const GUID& sub) {
  if (sub == MFVideoFormat_NV12) return DXGI_FORMAT_NV12;
  if (sub == MFVideoFormat_P010) return DXGI_FORMAT_P010;
  if (sub == MFVideoFormat_YUY2) return DXGI_FORMAT_YUY2;
  if (sub == MFVideoFormat_RGB32) return DXGI_FORMAT_B8G8R8A8_UNORM;
  if (sub == MFVideoFormat_ARGB32) return DXGI_FORMAT_B8G8R8A8_UNORM;
  if (sub == MFVideoFormat_RGB24) return DXGI_FORMAT_B8G8R8X8_UNORM;
  return DXGI_FORMAT_UNKNOWN;
}

bool EnsureMfStartup() {
  if (g_mfStarted) return true;
  // MFSTARTUP_NOSOCKET: no network stack, no license acquisition path.
  HRESULT hr = MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET | MFSTARTUP_LITE);
  if (FAILED(hr)) {
    LOGE("MFStartup failed 0x%08lx", (unsigned long)hr);
    return false;
  }
  g_mfStarted = true;
  return true;
}

void ShutdownMf() {
  if (!g_mfStarted) return;
  // Give the audio reaper threads a moment: MFShutdown under a live sink call can fault.
  for (int i = 0; i < 20 && g_reapers.load() > 0; ++i) Sleep(50);
  MFShutdown();
  g_mfStarted = false;
}

MediaCaps ProbeMediaCaps(D3dDevice* d3d) {
  MediaCaps c;
  if (d3d) c.d3dFeatureLevel = d3d->featureLevel();
  bool mfplat = HasDll(L"mfplat.dll");
  bool mfreadwrite = HasDll(L"mfreadwrite.dll");
  c.mfAvailable = mfplat && mfreadwrite && EnsureMfStartup();
  if (!c.mfAvailable) {
    c.note = "Media Foundation 不可用（Windows N 版需安装“媒体功能包”）";
    return c;
  }
  c.hardwareDecode = CountDecoders(MFVideoFormat_H264, true) > 0;
  c.hevcAvailable = CountDecoders(MFVideoFormat_HEVC, false) > 0;
  if (d3d && d3d->dev()) {
    ComPtr<ID3D11VideoDevice> vd;
    c.videoProcessor = SUCCEEDED(d3d->dev()->QueryInterface(__uuidof(ID3D11VideoDevice), vd.put_void()));
  }
  if (!c.hardwareDecode) c.note = "未检测到硬件解码器，视频将使用软件解码（CPU）";
  return c;
}

// ───────────────────────────── AudioFeeder ─────────────────────────────

namespace {
// The audio objects whose final release must never happen on the render thread: IMFMediaSink::
// Shutdown() talks to the device driver and can block for seconds on a removed or wedged endpoint.
struct DeadSink {
  ComPtr<IMFStreamSink> streamSink;
  ComPtr<IMFMediaSink> sink;
  ComPtr<IMFActivate> activate;
  ComPtr<IMFSourceReader> reader;
};
}  // namespace

class AudioFeeder {
 public:
  ~AudioFeeder() { Stop(); }

  bool Start(const std::wstring& path, IMFPresentationClock* clock, bool muted, double volume,
             LONGLONG startHns, std::string* err) {
    if (!EnsureMfStartup()) {
      if (err) *err = "MF unavailable";
      return false;
    }
    clock_ = clock;
    muted_ = muted;
    volume_ = volume;
    startHns_ = startHns;
    ComPtr<IMFAttributes> attrs;
    MFCreateAttributes(attrs.put(), 1);
    if (FAILED(MFCreateSourceReaderFromURL(path.c_str(), attrs.get(), reader_.put()))) {
      if (err) *err = "audio reader open failed";
      return false;
    }
    reader_->SetStreamSelection((DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
    if (FAILED(reader_->SetStreamSelection((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, TRUE))) {
      if (err) *err = "no audio stream";
      return false;
    }
    ComPtr<IMFMediaType> mt;
    MFCreateMediaType(mt.put());
    mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    mt->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
    if (FAILED(reader_->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, nullptr, mt.get()))) {
      if (err) *err = "audio format unsupported";
      return false;
    }
    // Activating the rendering sink, attaching the presentation clock and setting the volume used to
    // happen right here, i.e. on the render thread, once per item. A single slow or stuck audio
    // endpoint (a driver that never returns, a Bluetooth headset tearing down) then blocked every
    // following item while a folder was being opened. That work moved to the feeder thread: the
    // picture starts immediately and a broken endpoint only costs the sound of one file.
    if (clock_) clock_->AddRef();  // paired with Stop(); keeps the clock alive if the feeder is wedged
    stop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    thread_ = CreateThread(nullptr, 0, &AudioFeeder::ThreadThunk, this, 0, nullptr);
    return thread_ != nullptr;
  }

  // Device-facing half of Start(), run on the feeder thread.
  bool InitSink() {
    if (FAILED(MFCreateAudioRendererActivate(activate_.put()))) return false;
    if (FAILED(activate_->ActivateObject(IID_PPV_ARGS(sink_.put())))) return false;
    if (FAILED(sink_->GetStreamSinkByIndex(0, streamSink_.put()))) return false;

    ComPtr<IMFMediaType> actual;
    if (FAILED(reader_->GetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, actual.put())))
      return false;
    UINT32 bits = 16;
    if (SUCCEEDED(actual->GetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, &bits)) && bits == 0) bits = 16;
    bitsPerSample_ = bits;
    GUID sub{};
    if (SUCCEEDED(actual->GetGUID(MF_MT_SUBTYPE, &sub))) floatFormat_ = (sub == MFAudioFormat_Float);
    ComPtr<IMFMediaTypeHandler> handler;
    if (FAILED(streamSink_->GetMediaTypeHandler(handler.put()))) return false;
    if (FAILED(handler->SetCurrentMediaType(actual.get()))) return false;

    // Started after the video has been playing (the user un-muted): line the audio reader up with
    // the presentation clock, otherwise it replays the file from 0 under a picture that is at 3:12.
    if (startHns_ > 0) {
      PROPVARIANT v;
      PropVariantInit(&v);
      v.vt = VT_I8;
      v.hVal.QuadPart = startHns_;
      reader_->SetCurrentPosition(GUID_NULL, v);
      PropVariantClear(&v);
    }

    if (FAILED(sink_->SetPresentationClock(clock_))) return false;
    SetVolume(muted_, volume_);
    return true;
  }

  // Volume/mute are applied in software on the PCM samples we feed the sink: no dependency on
  // IMFSimpleAudioVolume (whose signature has shifted between SDK revisions) and no extra COM object.
  void SetVolume(bool muted, double volume) {
    gain_.store(muted ? 0.0f : (float)std::clamp(volume, 0.0, 1.0));
  }

  // Handles the formats a source reader actually hands out: 16-bit PCM, 32-bit float and 32-bit
  // integer. Only scaling 16-bit meant the slider did nothing on files the decoder output as float.
  void ApplyGain(IMFSample* s, float g) const {
    if (!s || g >= 0.999f) return;
    ComPtr<IMFMediaBuffer> buf;
    if (FAILED(s->ConvertToContiguousBuffer(buf.put())) || !buf) return;
    BYTE* p = nullptr;
    DWORD len = 0;
    if (FAILED(buf->Lock(&p, nullptr, &len)) || !p) return;
    if (bitsPerSample_ == 16) {
      auto* v = reinterpret_cast<int16_t*>(p);
      const DWORD n = len / 2;
      for (DWORD i = 0; i < n; ++i) v[i] = (int16_t)(v[i] * g);
    } else if (bitsPerSample_ == 32 && floatFormat_) {
      auto* v = reinterpret_cast<float*>(p);
      const DWORD n = len / 4;
      for (DWORD i = 0; i < n; ++i) v[i] *= g;
    } else if (bitsPerSample_ == 32) {
      auto* v = reinterpret_cast<int32_t*>(p);
      const DWORD n = len / 4;
      for (DWORD i = 0; i < n; ++i) v[i] = (int32_t)(v[i] * g);
    }
    buf->Unlock();
  }

  bool Stop() {
    if (!stop_ && !thread_) return true;  // never started, or already stopped
    if (stop_) SetEvent(stop_);
    bool exited = true;
    if (thread_) {
      // 400 ms: a healthy device stops immediately. A wedged one is abandoned instead of stalling
      // the render thread for seconds on every item switch (the old 3 s wait was visible as a
      // frozen picture each time a video changed).
      exited = WaitForSingleObject(thread_, 400) == WAIT_OBJECT_0;
      CloseHandle(thread_);  // legal even if the thread is still running; the thread keeps its own
      thread_ = nullptr;
    }
    if (!exited) {
      // The feeder is wedged inside the audio endpoint and will not return. Freeing the objects it
      // is still using (or closing the event it is waiting on) would crash or hang the process, so
      // hand everything to the process: the caller leaks this feeder object as a whole and the
      // reference we took on the clock keeps that alive too. A few leaked bytes are much cheaper
      // than a frozen wallpaper.
      return false;
    }
    if (clock_) {
      clock_->Release();
      clock_ = nullptr;
    }
    if (stop_) {
      CloseHandle(stop_);
      stop_ = nullptr;
    }
    // Device-facing teardown runs on its own thread: IMFMediaSink::Shutdown() can block in a driver
    // (Bluetooth teardown, removed USB DAC, remote audio) and this is the render thread.
    auto* dead = new DeadSink{std::move(streamSink_), std::move(sink_), std::move(activate_),
                              std::move(reader_)};
    ++g_reapers;
    std::thread([dead] {
      if (dead->sink) dead->sink->Shutdown();
      delete dead;
      --g_reapers;
    }).detach();
    return true;
  }

 private:
  static DWORD WINAPI ThreadThunk(LPVOID p) {
    static_cast<AudioFeeder*>(p)->Run();
    return 0;
  }

  void Run() {
    if (!InitSink()) {
      LOGW("audio feeder: sink init failed or audio device unavailable");
      return;
    }
    while (WaitForSingleObject(stop_, 0) != WAIT_OBJECT_0) {
      DWORD idx = 0, flags = 0;
      LONGLONG ts = 0;
      ComPtr<IMFSample> sample;
      HRESULT hr = reader_->ReadSample((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, &idx, &flags, &ts,
                                       sample.put());
      if (FAILED(hr)) break;
      if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
        PROPVARIANT v;
        PropVariantInit(&v);
        v.vt = VT_I8;
        v.hVal.QuadPart = 0;
        reader_->SetCurrentPosition(GUID_NULL, v);
        PropVariantClear(&v);
        // Let the sink drain instead of hammering it with a fresh pass.
        WaitForSingleObject(stop_, 10);
        continue;
      }
      if (!sample) {
        WaitForSingleObject(stop_, 2);
        continue;
      }
      if (bitsPerSample_ == 16 || bitsPerSample_ == 32) ApplyGain(sample.get(), gain_.load());
      // The audio sink accepts one sample at a time; when its queue is full it returns
      // MF_E_NOTACCEPTING. Retrying with a short wait keeps us paced by the device instead of
      // decoding the whole track into memory (and burning a core) at start-up.
      for (;;) {
        hr = streamSink_->ProcessSample(sample.get());
        if (hr != MF_E_NOTACCEPTING) break;
        if (WaitForSingleObject(stop_, 5) == WAIT_OBJECT_0) return;
      }
      if (FAILED(hr)) break;
    }
  }

  ComPtr<IMFActivate> activate_;
  ComPtr<IMFMediaSink> sink_;
  ComPtr<IMFStreamSink> streamSink_;
  std::atomic<float> gain_{1.0f};
  UINT32 bitsPerSample_ = 16;
  bool floatFormat_ = false;
  ComPtr<IMFSourceReader> reader_;
  IMFPresentationClock* clock_ = nullptr;
  bool muted_ = false;
  double volume_ = 1.0;
  LONGLONG startHns_ = 0;
  HANDLE stop_ = nullptr;
  HANDLE thread_ = nullptr;
};

// ───────────────────────────── VideoPlayer ─────────────────────────────

VideoPlayer::VideoPlayer() {
  timer_ = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                  TIMER_ALL_ACCESS);
  if (!timer_) timer_ = CreateWaitableTimerW(nullptr, FALSE, nullptr);
}

VideoPlayer::~VideoPlayer() {
  Close();
  if (timer_) {
    CloseHandle(timer_);
    timer_ = nullptr;
  }
}

bool VideoPlayer::Open(D3dDevice& d3d, const std::wstring& path, int targetHeight, bool hwAllowed,
                       bool wantAudio, bool muted, double volume, double rate, std::string* err) {
  Close();
  d3d_ = &d3d;
  path_ = path;
  wantAudio_ = wantAudio;
  muted_ = muted;
  volume_ = volume;
  rate_ = rate > 0.0 ? rate : 1.0;
  audioFailed_ = false;
  targetHeightCap_ = targetHeight;
  if (!EnsureMfStartup()) {
    if (err) *err = "Media Foundation 不可用";
    return false;
  }

  // Whether the hardware path can even be attempted is known before the reader exists, and it
  // decides how the output type is negotiated below.
  const bool wantHw = hwAllowed && d3d.mfManager() != nullptr;

  ComPtr<IMFAttributes> attrs;
  MFCreateAttributes(attrs.put(), 6);
  attrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, hwAllowed ? TRUE : FALSE);
  attrs->SetUINT32(MF_SOURCE_READER_DISABLE_DXVA, FALSE);
  if (d3d.mfManager()) {
    attrs->SetUnknown(MF_SOURCE_READER_D3D_MANAGER, d3d.mfManager());
  }
  // Software decode of a 4K file copies the whole frame through the CPU once per frame, which is by
  // far the most expensive thing this program can do and the usual reason a machine without a
  // hardware decoder reports the wallpaper as "很卡". Advanced video processing lets the source
  // reader scale while it converts, so the same file is decoded to the capped size instead of the
  // native one. It is only enabled when the hardware path will not be used: our own video processor
  // does the NV12 conversion and scaling on the GPU path, and letting the reader insert a second
  // processor there would fight it over the frame size.
  if (!wantHw && targetHeightCap_ > 0)
    attrs->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE);
  HRESULT hr = MFCreateSourceReaderFromURL(path.c_str(), attrs.get(), reader_.put());
  if (FAILED(hr)) {
    if (err) *err = "无法打开媒体（容器或编解码器不受支持）";
    Close();
    return false;
  }
  reader_->SetStreamSelection((DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
  if (FAILED(reader_->SetStreamSelection((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE))) {
    if (err) *err = "没有视频流";
    Close();
    return false;
  }

  // The software path can ask for a smaller frame than the file carries, so ask for the capped size.
  // The native size has to be read before the output type is set; when it is unavailable the request
  // is skipped and the reader keeps the native size (the fallback that always works).
  UINT nativeW = 0, nativeH = 0;
  {
    ComPtr<IMFMediaType> native;
    if (SUCCEEDED(reader_->GetNativeMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0,
                                              native.put())) &&
        native)
      MFGetAttributeSize(native.get(), MF_MT_FRAME_SIZE, &nativeW, &nativeH);
  }
  UINT scaledW = 0, scaledH = 0;
  if (!wantHw && targetHeightCap_ > 0 && nativeW && nativeH &&
      nativeH > (UINT)targetHeightCap_) {
    const float k = (float)targetHeightCap_ / (float)nativeH;
    scaledW = std::max(2u, (UINT)((float)nativeW * k) & ~1u);
    scaledH = std::max(2u, (UINT)targetHeightCap_ & ~1u);
  }

  // Output type: NV12 for hardware (VideoProcessor converts), RGB32 for software.
  DXGI_FORMAT wantFmt = wantHw ? DXGI_FORMAT_NV12 : DXGI_FORMAT_B8G8R8A8_UNORM;
  ComPtr<IMFMediaType> outType;
  MFCreateMediaType(outType.put());
  outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
  outType->SetGUID(MF_MT_SUBTYPE, wantHw ? MFVideoFormat_NV12 : MFVideoFormat_RGB32);
  // A no-op for NV12 (the decoder's size must match the DXVA surface); only set for the software
  // path, where the reader's own processor can scale.
  const bool sizeRequested = scaledW && scaledH;
  if (sizeRequested) MFSetAttributeSize(outType.get(), MF_MT_FRAME_SIZE, scaledW, scaledH);
  hr = reader_->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, outType.get());
  if (FAILED(hr) && sizeRequested) {
    // Some decoders refuse a size change: keep the native frame rather than failing to play.
    LOGW("scaled RGB32 output refused (0x%08lx), using the native frame size", (unsigned long)hr);
    outType->DeleteItem(MF_MT_FRAME_SIZE);
    hr = reader_->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, outType.get());
  }
  if (FAILED(hr) && wantFmt == DXGI_FORMAT_NV12) {
    LOGW("NV12 output unavailable, falling back to RGB32");
    outType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
    hr = reader_->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, outType.get());
  }
  if (FAILED(hr)) {
    if (err) *err = "视频格式不支持";
    Close();
    return false;
  }

  // Protected-content rejection (layer 1: type level).
  ComPtr<IMFMediaType> cur;
  if (SUCCEEDED(reader_->GetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, cur.put())) && cur) {
    GUID major{};
    cur->GetGUID(MF_MT_MAJOR_TYPE, &major);
    if (major == MFMediaType_Protected) {
      protectedSeen_ = true;
      if (err) *err = "不支持的视频（受保护内容）";
      Close();
      return false;
    }
    GUID sub{};
    if (SUCCEEDED(cur->GetGUID(MF_MT_SUBTYPE, &sub))) inFmt_ = SubtypeToDxgi(sub);
    UINT32 w = 0, h = 0;
    MFGetAttributeSize(cur.get(), MF_MT_FRAME_SIZE, &w, &h);
    if (!w || !h) MFGetAttributeSize(outType.get(), MF_MT_FRAME_SIZE, &w, &h);
    inW_ = w ? w : 1920;
    inH_ = h ? h : 1080;
    if (sizeRequested && (w != scaledW || h != scaledH))
      LOGW("reader kept %ux%u (asked for %ux%u)", w, h, scaledW, scaledH);
  }
  if (!inW_ || !inH_) {
    inW_ = 1920;
    inH_ = 1080;
  }
  // Hardware path is live only when NV12 negotiation succeeded and the decoder really hands back
  // a D3D-backed surface; anything else goes down the software (RGB32) path.
  hw_ = (inFmt_ == DXGI_FORMAT_NV12) && d3d.mfManager() != nullptr;

  int cap = targetHeightCap_ > 0 ? targetHeightCap_ : (int)inH_;
  float k = std::min(1.0f, (float)cap / (float)inH_);
  outW_ = std::max(2u, (UINT)((float)inW_ * k) & ~1u);
  outH_ = std::max(2u, (UINT)((float)inH_ * k) & ~1u);

  // Presentation clock (also drives audio scheduling).
  MFCreateSystemTimeSource(timeSource_.put());
  MFCreatePresentationClock(clock_.put());
  if (clock_ && timeSource_) {
    clock_->SetTimeSource(timeSource_.get());
    clock_->Start(0);
  }

  if (hw_) {
    if (FAILED(d3d.dev()->QueryInterface(__uuidof(ID3D11VideoDevice), videoDevice_.put_void())) ||
        FAILED(d3d.ctx()->QueryInterface(__uuidof(ID3D11VideoContext), videoContext_.put_void()))) {
      LOGW("ID3D11VideoDevice/Context unavailable; disabling hardware path");
      hw_ = false;
    } else if (FAILED(EnsureProcessor(inW_, inH_, DXGI_FORMAT_NV12))) {
      LOGW("video processor setup failed; falling back to software");
      hw_ = false;
    }
  }
  if (hw_) {
    if (!d3d.CreateBgraTarget(outW_, outH_, target_)) {
      hw_ = false;
    }
  }
  if (!hw_) {
    // If the decoder had already agreed on NV12 and we then lost the video processor, the buffer in
    // memory is still NV12. Uploading that as if it were BGRA painted garbage, so renegotiate.
    if (inFmt_ != DXGI_FORMAT_B8G8R8A8_UNORM) {
      ComPtr<IMFMediaType> sw;
      MFCreateMediaType(sw.put());
      sw->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
      sw->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
      if (FAILED(reader_->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr,
                                              sw.get()))) {
        if (err) *err = "视频格式不支持（无法回退到软件解码）";
        Close();
        return false;
      }
      inFmt_ = DXGI_FORMAT_B8G8R8A8_UNORM;
      ComPtr<IMFMediaType> cur2;
      if (SUCCEEDED(reader_->GetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM,
                                                 cur2.put())) &&
          cur2) {
        UINT32 w2 = 0, h2 = 0;
        MFGetAttributeSize(cur2.get(), MF_MT_FRAME_SIZE, &w2, &h2);
        if (w2 && h2) {
          inW_ = w2;
          inH_ = h2;
        }
      }
      outW_ = inW_;
      outH_ = inH_;
      videoDevice_.reset();
      videoContext_.reset();
      vp_.reset();
      vpEnum_.reset();
      target_ = Texture2DRes{};
      LOGI("software fallback negotiated RGB32 %ux%u", inW_, inH_);
    }
    // Software path: dynamic RGB32 texture, GPU-side scaling in the shader.
    D3D11_TEXTURE2D_DESC d{};
    d.Width = inW_;
    d.Height = inH_;
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DYNAMIC;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(d3d.dev()->CreateTexture2D(&d, nullptr, dynamicTex_.put()))) {
      if (err) *err = "创建软件解码纹理失败";
      Close();
      return false;
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MipLevels = 1;
    d3d.dev()->CreateShaderResourceView(dynamicTex_.get(), &sd, dynamicSrv_.put());
    outW_ = inW_;
    outH_ = inH_;
  }

  if (wantAudio && std::fabs(rate_ - 1.0) < 0.001) {
    audio_ = std::make_unique<AudioFeeder>();
    std::string aerr;
    audioOn_ = audio_->Start(path_, clock_.get(), muted, volume, 0, &aerr);
    if (!audioOn_) {
      LOGW("audio disabled: %s", aerr.c_str());
      audio_.reset();
      audioFailed_ = true;
    }
  }
  LOGI("video open: %s hw=%d in=%ux%u out=%ux%u audio=%d", Narrow(FileNameOf(path)).c_str(),
       hw_ ? 1 : 0, inW_, inH_, outW_, outH_, audioOn_ ? 1 : 0);
  return true;
}

HRESULT VideoPlayer::EnsureProcessor(UINT inW, UINT inH, DXGI_FORMAT inFmt) {
  if (!videoDevice_ || !videoContext_) return E_FAIL;
  D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd{};
  cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
  cd.InputWidth = inW;
  cd.InputHeight = inH;
  cd.OutputWidth = outW_;
  cd.OutputHeight = outH_;
  cd.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
  HRESULT hr = videoDevice_->CreateVideoProcessorEnumerator(&cd, vpEnum_.put());
  if (FAILED(hr)) return hr;
  hr = videoDevice_->CreateVideoProcessor(vpEnum_.get(), 0, vp_.put());
  if (FAILED(hr)) return hr;
  videoContext_->VideoProcessorSetStreamFrameFormat(vp_.get(), 0,
                                                   D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
  videoContext_->VideoProcessorSetStreamAutoProcessingMode(vp_.get(), 0, FALSE);
  (void)inFmt;
  return S_OK;
}

HRESULT VideoPlayer::BlitToTarget(ID3D11Texture2D* src) {
  if (!src || !vp_ || !target_.rtv) return E_FAIL;
  D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{};
  ivd.FourCC = 0;
  ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
  ivd.Texture2D.ArraySlice = 0;
  ComPtr<ID3D11VideoProcessorInputView> inView;
  HRESULT hr = videoDevice_->CreateVideoProcessorInputView(src, vpEnum_.get(), &ivd, inView.put());
  if (FAILED(hr)) return hr;

  D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{};
  ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
  ovd.Texture2D.MipSlice = 0;
  ComPtr<ID3D11VideoProcessorOutputView> outView;
  hr = videoDevice_->CreateVideoProcessorOutputView(target_.tex.get(), vpEnum_.get(), &ovd,
                                                    outView.put());
  if (FAILED(hr)) return hr;

  D3D11_VIDEO_PROCESSOR_STREAM stream{};
  stream.Enable = TRUE;
  stream.pInputSurface = inView.get();
  return videoContext_->VideoProcessorBlt(vp_.get(), outView.get(), 0, 1, &stream);
}

HRESULT VideoPlayer::NextFrame(ID3D11Texture2D** tex, ID3D11ShaderResourceView** srv,
                               LONGLONG* tsHns) {
  if (!reader_) return E_FAIL;
  *tex = nullptr;
  *srv = nullptr;
  *tsHns = 0;

  for (int guard = 0; guard < 64; ++guard) {
    DWORD idx = 0, flags = 0;
    LONGLONG ts = 0;
    ComPtr<IMFSample> sample;
    HRESULT hr = reader_->ReadSample(videoStream_, 0, &idx, &flags, &ts, sample.put());
#ifdef MF_E_PROTECTED_MEDIA_UNAVAILABLE
    if (hr == MF_E_PROTECTED_MEDIA_UNAVAILABLE) {
      protectedSeen_ = true;
      return hr;
    }
#endif
    if (FAILED(hr)) return hr;
    if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
      SeekToStart();
      continue;
    }
    if (!sample) continue;  // stream tick / not ready

    // Layer 2 (sample level): no DRM headers are linked into this binary on purpose, so we do not
    // probe MFSampleExtension_Content_Protection. Instead we rely on the reader's own protected
    // media error, which is what PMP returns when a protected sample shows up mid-stream.
    *tsHns = ts ? ts : 0;
    if (hw_) {
      ComPtr<IMFMediaBuffer> buf;
      if (FAILED(sample->GetBufferByIndex(0, buf.put())) || !buf) return E_FAIL;
      // IMFDXGIBuffer::GetResource is the documented way to reach the decoder's D3D11 surface.
      // (MR_BUFFER_SERVICE is not exported by any SDK import library, so it cannot be linked.)
      ComPtr<IMFDXGIBuffer> dxgiBuf;
      ComPtr<ID3D11Texture2D> srcTex;
      if (SUCCEEDED(buf->QueryInterface(IID_PPV_ARGS(dxgiBuf.put()))) && dxgiBuf)
        dxgiBuf->GetResource(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(srcTex.put()));
      if (!srcTex) {
        LOGW("decoder buffer is not a D3D11 texture; dropping hardware path");
        return E_FAIL;
      }
      hr = BlitToTarget(srcTex.get());
      if (FAILED(hr)) return hr;
      *tex = target_.tex.get();
      *srv = target_.srv.get();
      return S_OK;
    }

    // Software path: copy decoded RGB32 into the dynamic texture.
    ComPtr<IMFMediaBuffer> buf;
    if (FAILED(sample->ConvertToContiguousBuffer(buf.put()))) return E_FAIL;
    ComPtr<IMF2DBuffer> buf2d;
    BYTE* data = nullptr;
    LONG pitch = 0;
    if (SUCCEEDED(buf->QueryInterface(IID_PPV_ARGS(buf2d.put()))) &&
        SUCCEEDED(buf2d->Lock2D(&data, &pitch))) {
      bool ok = UploadFrame(d3d_->ctx(), dynamicTex_.get(), data, pitch, inW_, inH_);
      buf2d->Unlock2D();
      if (!ok) return E_FAIL;
    } else {
      BYTE* p = nullptr;
      DWORD len = 0;
      if (FAILED(buf->Lock(&p, nullptr, &len))) return E_FAIL;
      bool ok = UploadFrame(d3d_->ctx(), dynamicTex_.get(), p, (LONG)(inW_ * 4), inW_, inH_);
      buf->Unlock();
      if (!ok) return E_FAIL;
    }
    *tex = dynamicTex_.get();
    *srv = dynamicSrv_.get();
    return S_OK;
  }
  return E_FAIL;
}

void VideoPlayer::SeekToStart() {
  if (!reader_) return;
  PROPVARIANT v;
  PropVariantInit(&v);
  v.vt = VT_I8;
  v.hVal.QuadPart = 0;
  reader_->SetCurrentPosition(GUID_NULL, v);
  PropVariantClear(&v);
  if (clock_) {
    // The clock paces the frames and the audio sink. Starting a clock that is already running fails
    // with MF_E_CLOCK_STATE_E_RUNNING and leaves the old (end-of-file) time in place, which made the
    // whole second pass play as fast as the decoder could produce frames. Stop it first so the new
    // pass really starts from 0.
    clock_->Stop();
    clock_->Start(0);
  }
}

LONGLONG VideoPlayer::ClockNow() const {
  if (!clock_) return 0;
  MFTIME t = 0;
  clock_->GetTime(&t);
  return t;
}

void VideoPlayer::WaitFrame(LONGLONG tsHns, double rate) const {
  if (rate <= 0.0) rate = 1.0;
  LONGLONG target = (LONGLONG)((double)tsHns / rate);
  WaitUntilHns(target, ClockNow(), timer_);
}

void VideoPlayer::SetAudio(bool muted, double volume) {
  muted_ = muted;
  volume_ = std::clamp(volume, 0.0, 1.0);
  if (!audio_) {
    // Opened muted: the audio pipeline was skipped on purpose. Turning mute off has to build it
    // now, at the position the picture is at (unmuting is itself the request for audio).
    if (!muted_) {
      wantAudio_ = true;
      if (std::fabs(rate_ - 1.0) < 0.001) EnsureAudio();
    }
    return;
  }
  audio_->SetVolume(muted_ || std::fabs(rate_ - 1.0) > 0.001, volume_);
}

void VideoPlayer::SetRate(double rate) {
  if (rate <= 0.0) rate = 1.0;
  if (std::fabs(rate - rate_) < 0.001) return;
  rate_ = rate;
  const bool neutral = std::fabs(rate_ - 1.0) < 0.001;
  if (!neutral) {
    // The audio sink plays at 1x only; leaving it running under a 2x picture drifts into noise.
    CloseAudio();
    audioOn_ = false;
  } else if (wantAudio_ && !muted_ && !audio_) {
    EnsureAudio();
  }
}

// Pause/resume the whole pipeline. The engine's pause flag on its own only stops presenting — the
// render thread stops calling NextFrame — but the presentation clock keeps running and the audio
// feeder keeps feeding the sink, so a wallpaper paused for a fullscreen game or a locked session
// kept playing sound under a frozen picture, and resuming fast-forwarded the video to catch up with
// the clock that had advanced during the pause. Freezing the clock at the current position fixes
// both: the picture stops in place and the sound stops with it; resuming restarts the clock (and a
// fresh audio feeder at that position) exactly where it stopped. Idempotent, and safe to call while
// an Open() is still on the stack — the engine only ever reaches it on the render thread, after Open
// has returned.
void VideoPlayer::SetPaused(bool paused) {
  if (paused_ == paused) return;
  paused_ = paused;
  if (paused) {
    pausedPos_ = ClockNow();
    if (clock_) clock_->Stop();
    CloseAudio();
    audioOn_ = false;
  } else {
    // Restart the clock where it stopped so the picture resumes in sync, then rebuild the audio
    // feeder at that position. The feeder was torn down on pause, so this also discards any sample
    // the sink queued while the clock was frozen — no burst of stale audio on resume.
    if (clock_) clock_->Start(pausedPos_ > 0 ? pausedPos_ : 0);
    EnsureAudio();
  }
}

// A feeder whose thread is wedged in the audio device reports failure; leaking it keeps its thread
// (and the objects it is still using) alive, which is far better than a crash or a frozen picture.
void VideoPlayer::CloseAudio() {
  if (!audio_) return;
  if (audio_->Stop()) {
    audio_.reset();
  } else {
    LOGW("audio feeder wedged in the device; abandoning it");
    audio_.release();
  }
}

void VideoPlayer::EnsureAudio() {
  // paused_: a volume/rate tick or an unmute while paused must not start the feeder — SetPaused()
  // restarts it in sync on resume instead. audioFailed_: remember the failure, SetAudio() runs on
  // every config patch (11 Hz during a slider drag) and retrying a dead device that often stalls the
  // render thread.
  if (audio_ || !wantAudio_ || !clock_ || audioFailed_ || paused_) return;
  if (std::fabs(rate_ - 1.0) >= 0.001) return;  // audio cannot follow a non-1x picture
  audio_ = std::make_unique<AudioFeeder>();
  LONGLONG pos = 0;
  clock_->GetTime(&pos);
  std::string aerr;
  audioOn_ = audio_->Start(path_, clock_.get(), muted_, volume_, pos > 0 ? pos : 0, &aerr);
  if (!audioOn_) {
    // Remember the failure: SetAudio() runs on every config patch (11 Hz during a slider drag) and
    // retrying a failed device open that often would stall the render thread.
    LOGW("audio enable failed: %s", aerr.c_str());
    audio_.reset();
    audioFailed_ = true;
  }
}

void VideoPlayer::Close() {
  CloseAudio();
  audioOn_ = false;
  if (clock_) clock_->Stop();
  vp_.reset();
  vpEnum_.reset();
  videoContext_.reset();
  videoDevice_.reset();
  target_ = Texture2DRes{};
  dynamicSrv_.reset();
  dynamicTex_.reset();
  timeSource_.reset();
  clock_.reset();
  reader_.reset();
  inW_ = inH_ = outW_ = outH_ = 0;
  inFmt_ = DXGI_FORMAT_UNKNOWN;
  hw_ = false;
  d3d_ = nullptr;
}

}  // namespace tw
