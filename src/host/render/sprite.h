#pragma once
#include <d3d11.h>

#include <vector>

#include "common/raii.h"

namespace tw {

class D3dDevice;

struct SpriteParams {
  float x = 0.0f;
  float y = 0.0f;
  float scaleX = 1.0f;
  float scaleY = 1.0f;
  float rotation = 0.0f;
  float originX = 0.5f;
  float originY = 0.5f;
  float alpha = 1.0f;
  float tintR = 1.0f;
  float tintG = 1.0f;
  float tintB = 1.0f;
  float tintA = 1.0f;
  bool additive = false;
  bool flipX = false;
  bool flipY = false;
  float uvMaxX = 1.0f;
  float uvMaxY = 1.0f;
};

class SpriteBatch {
 public:
  explicit SpriteBatch(D3dDevice* d3d);
  ~SpriteBatch();
  SpriteBatch(const SpriteBatch&) = delete;
  SpriteBatch& operator=(const SpriteBatch&) = delete;

  bool valid() const;
  bool Begin(ID3D11RenderTargetView* rtv, UINT outW, UINT outH,
             float clearR, float clearG, float clearB, float clearA);
  void Draw(ID3D11ShaderResourceView* srv, float imgW, float imgH, const SpriteParams& p);
  void End();
  bool active() const { return rtv_ != nullptr; }

 private:
  struct Vtx {
    float pos[2];
    float uv[2];
    float col[4];
  };
  bool Init();
  void Flush();
  void SetBlend(bool additive);

  D3dDevice* d3d_ = nullptr;
  bool initTried_ = false;
  bool initOk_ = false;
  ComPtr<ID3D11VertexShader> vs_;
  ComPtr<ID3D11PixelShader> ps_;
  ComPtr<ID3D11InputLayout> il_;
  ComPtr<ID3D11Buffer> vb_;
  ComPtr<ID3D11SamplerState> sampClamp_;
  ComPtr<ID3D11SamplerState> sampWrap_;
  ComPtr<ID3D11BlendState> blendAlpha_;
  ComPtr<ID3D11BlendState> blendAdd_;
  ComPtr<ID3D11RasterizerState> rs_;
  ComPtr<ID3D11DepthStencilState> noDepth_;
  ID3D11RenderTargetView* rtv_ = nullptr;
  UINT outW_ = 0;
  UINT outH_ = 0;
  ID3D11ShaderResourceView* curSrv_ = nullptr;
  bool curAdditive_ = false;
  bool started_ = false;
  std::vector<Vtx> buf_;
  static constexpr size_t kMaxSprites = 8192;
};

}  // namespace tw
