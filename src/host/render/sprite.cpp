#include "sprite.h"

#include <d3dcompiler.h>
#include <math.h>

#include <algorithm>
#include <cstring>

#include "common/log.h"
#include "render/d3d.h"

#pragma comment(lib, "d3dcompiler.lib")

namespace tw {
namespace {

const char* kShader = R"(
struct VIn { float2 pos : POSITION; float2 uv : TEXCOORD0; float4 col : TEXCOORD1; };
struct VOut { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; float4 col : TEXCOORD1; };
VOut VSMain(VIn i) {
  VOut o;
  o.pos = float4(i.pos, 0.0, 1.0);
  o.uv = i.uv;
  o.col = i.col;
  return o;
}
Texture2D    tex : register(t0);
SamplerState smp : register(s0);
float4 PSMain(VOut i) : SV_TARGET {
  float4 c = tex.Sample(smp, i.uv);
  return float4(c.rgb * i.col.rgb, c.a * i.col.a);
}
)";

bool Compile(const char* entry, const char* target, ID3DBlob** out) {
  ComPtr<ID3DBlob> err;
  HRESULT hr = D3DCompile(kShader, strlen(kShader), "sprite", nullptr, nullptr, entry, target,
                          D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_ENABLE_STRICTNESS, 0, out, err.put());
  if (FAILED(hr)) {
    if (err) LOGW("sprite shader %s: %s", entry, (const char*)err->GetBufferPointer());
    return false;
  }
  return true;
}

}  // namespace

SpriteBatch::SpriteBatch(D3dDevice* d3d) : d3d_(d3d) {}

SpriteBatch::~SpriteBatch() { End(); }

bool SpriteBatch::valid() const {
  return initOk_ && vs_ && ps_ && il_ && vb_ && sampClamp_ && sampWrap_ && blendAlpha_ && blendAdd_ &&
         rs_ && noDepth_;
}

bool SpriteBatch::Init() {
  ComPtr<ID3DBlob> vsBlob, psBlob;
  if (!Compile("VSMain", "vs_5_0", vsBlob.put()) || !Compile("PSMain", "ps_5_0", psBlob.put()))
    return false;
  auto* dev = d3d_->dev();
  if (FAILED(dev->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr,
                                     vs_.put())))
    return false;
  if (FAILED(dev->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr,
                                    ps_.put())))
    return false;
  D3D11_INPUT_ELEMENT_DESC layout[] = {
      {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
      {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0},
      {"TEXCOORD", 1, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0},
  };
  if (FAILED(dev->CreateInputLayout(layout, 3, vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(),
                                    il_.put())))
    return false;
  D3D11_BUFFER_DESC bd{};
  bd.ByteWidth = (UINT)(kMaxSprites * 6 * sizeof(Vtx));
  bd.Usage = D3D11_USAGE_DYNAMIC;
  bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
  bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
  if (FAILED(dev->CreateBuffer(&bd, nullptr, vb_.put()))) return false;

  D3D11_SAMPLER_DESC sd{};
  sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
  sd.MaxAnisotropy = 1;
  sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
  sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
  sd.MaxLOD = D3D11_FLOAT32_MAX;
  if (FAILED(dev->CreateSamplerState(&sd, sampClamp_.put()))) return false;
  sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
  if (FAILED(dev->CreateSamplerState(&sd, sampWrap_.put()))) return false;

  D3D11_BLEND_DESC b{};
  b.RenderTarget[0].BlendEnable = TRUE;
  b.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
  b.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
  b.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
  b.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
  b.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
  b.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
  b.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
  if (FAILED(dev->CreateBlendState(&b, blendAlpha_.put()))) return false;
  b.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
  b.RenderTarget[0].DestBlend = D3D11_BLEND_ONE;
  b.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
  b.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
  if (FAILED(dev->CreateBlendState(&b, blendAdd_.put()))) return false;

  D3D11_RASTERIZER_DESC rd{};
  rd.FillMode = D3D11_FILL_SOLID;
  rd.CullMode = D3D11_CULL_NONE;
  rd.DepthClipEnable = TRUE;
  if (FAILED(dev->CreateRasterizerState(&rd, rs_.put()))) return false;

  D3D11_DEPTH_STENCIL_DESC dsd{};
  dsd.DepthEnable = FALSE;
  dsd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
  if (FAILED(dev->CreateDepthStencilState(&dsd, noDepth_.put()))) return false;
  return true;
}

bool SpriteBatch::Begin(ID3D11RenderTargetView* rtv, UINT outW, UINT outH, float clearR, float clearG,
                        float clearB, float clearA) {
  if (!rtv || !outW || !outH || !d3d_ || !d3d_->valid()) return false;
  if (!initTried_) {
    initTried_ = true;
    initOk_ = Init();
    if (!initOk_) {
      LOGW("sprite batch init failed");
      return false;
    }
  }
  if (!initOk_) return false;
  if (buf_.capacity() < kMaxSprites * 6) buf_.reserve(kMaxSprites * 6);
  auto* c = d3d_->ctx();
  const float clear[4] = {clearR, clearG, clearB, clearA};
  c->ClearRenderTargetView(rtv, clear);
  rtv_ = rtv;
  outW_ = outW;
  outH_ = outH;
  curSrv_ = nullptr;
  curAdditive_ = false;
  started_ = true;
  buf_.clear();
  return true;
}

void SpriteBatch::SetBlend(bool additive) {
  float f[4] = {0, 0, 0, 0};
  d3d_->ctx()->OMSetBlendState(additive ? blendAdd_.get() : blendAlpha_.get(), f, 0xFFFFFFFF);
}

void SpriteBatch::Draw(ID3D11ShaderResourceView* srv, float imgW, float imgH, const SpriteParams& p) {
  if (!started_ || !rtv_ || !srv || imgW <= 0 || imgH <= 0) return;
  if (p.additive != curAdditive_) {
    Flush();
    curAdditive_ = p.additive;
  }
  if (buf_.size() + 6 > kMaxSprites * 6) Flush();
  if (curSrv_ != srv) {
    Flush();
    curSrv_ = srv;
  }
  const float hw = imgW * p.scaleX * 0.5f;
  const float hh = imgH * p.scaleY * 0.5f;
  const float pivX = (p.originX - 0.5f) * imgW * p.scaleX;
  const float pivY = (p.originY - 0.5f) * imgH * p.scaleY;
  const float c = cosf(p.rotation), s = sinf(-p.rotation);
  const float a = std::clamp(p.alpha, 0.0f, 1.0f) * std::clamp(p.tintA, 0.0f, 1.0f);
  const float cr = p.tintR, cg = p.tintG, cb = p.tintB;
  static const int corner[6][2] = {{0, 0}, {1, 0}, {1, 1}, {0, 0}, {1, 1}, {0, 1}};
  const float xs[2] = {-1.0f, 1.0f};
  const float ys[2] = {-1.0f, 1.0f};
  Vtx v[6];
  for (int i = 0; i < 6; ++i) {
    const int ci = corner[i][0], cj = corner[i][1];
    const float lx = xs[ci] * hw - pivX;
    const float ly = ys[cj] * hh - pivY;
    const float rx = lx * c - ly * s;
    const float ry = lx * s + ly * c;
    Vtx& t = v[i];
    const float px = (p.x + rx) / (float)outW_;
    const float py = (p.y + ry) / (float)outH_;
    t.pos[0] = px * 2.0f - 1.0f;
    t.pos[1] = 1.0f - py * 2.0f;
    float u = xs[ci] < 0 ? 0.0f : p.uvMaxX;
    float w = ys[cj] < 0 ? 0.0f : p.uvMaxY;
    if (p.flipX) u = p.uvMaxX - u;
    if (p.flipY) w = p.uvMaxY - w;
    t.uv[0] = u;
    t.uv[1] = w;
    t.col[0] = cr;
    t.col[1] = cg;
    t.col[2] = cb;
    t.col[3] = a;
  }
  for (int i = 0; i < 6; ++i) buf_.push_back(v[i]);
}

void SpriteBatch::Flush() {
  if (!started_ || buf_.empty() || !curSrv_) {
    buf_.clear();
    return;
  }
  auto* c = d3d_->ctx();
  D3D11_MAPPED_SUBRESOURCE map{};
  if (FAILED(c->Map(vb_.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &map))) {
    LOGW("sprite vertex buffer map failed");
    buf_.clear();
    return;
  }
  {
    size_t bytes = buf_.size() * sizeof(Vtx);
    memcpy(map.pData, buf_.data(), bytes);
    c->Unmap(vb_.get(), 0);
    D3D11_VIEWPORT vp{0.0f, 0.0f, (float)outW_, (float)outH_, 0.0f, 1.0f};
    c->RSSetViewports(1, &vp);
    c->OMSetRenderTargets(1, &rtv_, nullptr);
    UINT stride = sizeof(Vtx), offset = 0;
    ID3D11Buffer* vb = vb_.get();
    c->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
    c->IASetInputLayout(il_.get());
    c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    c->VSSetShader(vs_.get(), nullptr, 0);
    c->PSSetShader(ps_.get(), nullptr, 0);
    ID3D11SamplerState* samp = sampClamp_.get();
    c->PSSetSamplers(0, 1, &samp);
    ID3D11ShaderResourceView* srv = curSrv_;
    c->PSSetShaderResources(0, 1, &srv);
    c->RSSetState(rs_.get());
    c->OMSetDepthStencilState(noDepth_.get(), 0);
    SetBlend(curAdditive_);
    c->Draw((UINT)buf_.size(), 0);
  }
  buf_.clear();
}

void SpriteBatch::End() {
  Flush();
  started_ = false;
  rtv_ = nullptr;
  curSrv_ = nullptr;
}

}  // namespace tw
