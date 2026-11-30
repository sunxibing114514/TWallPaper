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
            bool wantAudio, bool muted, double volume, std::string* err);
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
  void SetAudio(bool muted, double volume);
  UINT width() const { return outW_; }
  UINT height() const { return outH_; }

 private:
  HRESULT EnsureProcessor(UINT inW, UINT inH, DXGI_FORMAT inFmt);
  HRESULT BlitToTarget(ID3D11Texture2D* src);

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
  bool eos_ = false;
  int targetHeightCap_ = 0;
  double rate_ = 1.0;
};

}  // namespace tw
