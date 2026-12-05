#pragma once
#include <d3d11.h>
#include <dxgi1_2.h>
#include <mfapi.h>
#include <mfidl.h>

#include <string>

#include "common/raii.h"

namespace tw {

struct DrawParams {
  float uvScale[2] = {1.0f, 1.0f};
  float uvOffset[2] = {0.5f, 0.5f};
  float alpha = 1.0f;
  bool tile = false;
};

struct Texture2DRes {
  ComPtr<ID3D11Texture2D> tex;
  ComPtr<ID3D11ShaderResourceView> srv;
  ComPtr<ID3D11RenderTargetView> rtv;
  UINT width = 0;
  UINT height = 0;
  float uvMaxX = 1.0f;
  float uvMaxY = 1.0f;
  bool valid() const { return tex && srv; }
};

class D3dDevice {
 public:
  bool Create(std::string* err);
  void Destroy();
  bool valid() const { return dev_ != nullptr; }
  bool HandleDeviceLost();

  ID3D11Device* dev() const { return dev_.get(); }
  ID3D11DeviceContext* ctx() const { return ctx_.get(); }
  IDXGIDevice* dxgi() const { return dxgi_.get(); }
  IMFDXGIDeviceManager* mfManager() const { return mf_.get(); }
  const std::string& featureLevel() const { return flName_; }
  D3D_FEATURE_LEVEL fl() const { return fl_; }

  // WIC -> BGRA texture (premultiplied).
  bool LoadImage(const std::wstring& path, Texture2DRes& out, std::string* err);
  bool CreateTexture(UINT w, UINT h, DXGI_FORMAT fmt, UINT bindFlags, Texture2DRes& out);
  bool CreateBgraTarget(UINT w, UINT h, Texture2DRes& out);

  bool DrawQuad(ID3D11RenderTargetView* rtv, UINT outW, UINT outH, ID3D11ShaderResourceView* srv,
                const DrawParams& p, bool clear);

  static void ComputeUv(const std::string& fitMode, UINT outW, UINT outH, UINT imgW, UINT imgH,
                        DrawParams& p);

 private:
  bool BuildPipeline(std::string* err);
  ComPtr<ID3D11Device> dev_;
  ComPtr<ID3D11DeviceContext> ctx_;
  ComPtr<IDXGIDevice> dxgi_;
  ComPtr<IMFDXGIDeviceManager> mf_;
  ComPtr<ID3D11VertexShader> vs_;
  ComPtr<ID3D11PixelShader> ps_;
  ComPtr<ID3D11Buffer> cb_;
  ComPtr<ID3D11SamplerState> sampClamp_;
  ComPtr<ID3D11SamplerState> sampWrap_;
  ComPtr<ID3D11RasterizerState> rs_;
  ComPtr<ID3D11BlendState> blend_;
  D3D_FEATURE_LEVEL fl_ = D3D_FEATURE_LEVEL_11_0;
  std::string flName_ = "unknown";
  UINT resetToken_ = 0;
};

// Sleeps until `targetHns` on the media clock, waiting on the caller's waitable timer. Bounded: a
// target further than half a second out is treated as bogus and not waited for at all. Returns true
// only when the target was reached, i.e. when the whole wait elapsed.
bool WaitUntilHns(LONGLONG targetHns, LONGLONG nowHns, HANDLE timer);

}  // namespace tw
