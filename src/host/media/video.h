#pragma once
#include <d3d11.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>

#include <memory>
#include <string>

#include "common/raii.h"
#include "render/d3d.h"

namespace tw {

struct MediaCaps {
  bool mfAvailable = false;
  bool hardwareDecode = false;
  bool hevcAvailable = false;
  bool videoProcessor = false;
  std::string d3dFeatureLevel;
  std::string note;  // shown in Settings > About / Playback
};

MediaCaps ProbeMediaCaps(D3dDevice* d3d);
bool EnsureMfStartup();
void ShutdownMf();

class AudioFeeder;

// One instance per playing item; not thread-safe except where noted.
class VideoPlayer {
 public:
  VideoPlayer();
  ~VideoPlayer();

  bool Open(D3dDevice& d3d, const std::wstring& path, int targetHeight, bool hwAllowed,
            bool wantAudio, bool muted, double volume, double rate, std::string* err);
  void Close();

  // Decodes the next frame (blocking). Texture/SRV are owned by the player and valid until
  // the next call. Returns S_FALSE at end-of-stream after re-seeking.
  HRESULT NextFrame(ID3D11Texture2D** tex, ID3D11ShaderResourceView** srv, LONGLONG* tsHns);
  void SeekToStart();

  LONGLONG ClockNow() const;
  void WaitFrame(LONGLONG tsHns, double rate) const;

  bool hardware() const { return hw_; }
  bool protectedContent() const { return protectedSeen_; }
  bool hasAudio() const { return audioOn_; }
  // Live audio controls. Called from the render thread whenever the config changes; the audio
  // feeder is started lazily (and seeked to the current clock) if it was skipped while muted.
  void SetAudio(bool muted, double volume);
  // Playback rate for the frame clock. The audio sink cannot time-stretch, so a rate other than
  // 1x suspends audio instead of letting it drift out of sync.
  void SetRate(double rate);
  // Pause/resume the whole pipeline: freezes the presentation clock at the current position and
  // stops/starts the audio feeder in sync. Idempotent; only ever called on the render thread.
  void SetPaused(bool paused);
  UINT width() const { return outW_; }
  UINT height() const { return outH_; }

 private:
  HRESULT EnsureProcessor(UINT inW, UINT inH, DXGI_FORMAT inFmt);
  HRESULT BlitToTarget(ID3D11Texture2D* src);
  void EnsureAudio();
  // Tears the audio feeder down. A feeder whose thread is wedged inside the audio device is leaked
  // on purpose (see AudioFeeder::Stop): freeing memory a live thread still touches would crash.
  void CloseAudio();

  D3dDevice* d3d_ = nullptr;
  ComPtr<IMFSourceReader> reader_;
  DWORD videoStream_ = (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM;
  ComPtr<IMFPresentationClock> clock_;
  ComPtr<IMFPresentationTimeSource> timeSource_;
  ComPtr<ID3D11VideoDevice> videoDevice_;
  ComPtr<ID3D11VideoContext> videoContext_;
  ComPtr<ID3D11VideoProcessorEnumerator> vpEnum_;
  ComPtr<ID3D11VideoProcessor> vp_;
  Texture2DRes target_;   // BGRA output (hardware path) or upload texture (software path)
  ComPtr<ID3D11Texture2D> dynamicTex_;
  ComPtr<ID3D11ShaderResourceView> dynamicSrv_;
  std::unique_ptr<AudioFeeder> audio_;
  HANDLE timer_ = nullptr;
  UINT inW_ = 0, inH_ = 0, outW_ = 0, outH_ = 0;
  DXGI_FORMAT inFmt_ = DXGI_FORMAT_UNKNOWN;
  bool hw_ = false;
  bool protectedSeen_ = false;
  bool audioOn_ = false;
  bool audioFailed_ = false;  // the sink refused; do not retry on every config tick
  bool eos_ = false;
  std::wstring path_;       // kept so audio can be started after the fact
  bool wantAudio_ = false;
  bool muted_ = true;
  double volume_ = 0.0;
  int targetHeightCap_ = 0;
  double rate_ = 1.0;
  bool paused_ = false;        // Set by SetPaused(); gates EnsureAudio so a slider tweak cannot
                               // start sound under a paused picture
  LONGLONG pausedPos_ = 0;     // clock position captured at pause, restored on resume
};

}  // namespace tw
