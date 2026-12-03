#include "d3d.h"

#include <d3dcompiler.h>
#include <wincodec.h>

#include <algorithm>
#include <cstring>
#include <vector>

#include "common/log.h"
#include "common/util.h"

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "windowscodecs.lib")

namespace tw {
namespace {

const char* kShader = R"(
cbuffer Params : register(b0) {
  float2 uvScale;
  float2 uvOffset;
  float  alpha;
  float  tile;
  float2 pad;
};
Texture2D    tex : register(t0);
SamplerState smp : register(s0);

struct VSOut { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

VSOut VSMain(uint id : SV_VertexID) {
  float2 p = float2((id << 1) & 2, id & 2);
  VSOut o;
  o.pos = float4(p * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
  o.uv  = p;
  return o;
}

float4 PSMain(VSOut i) : SV_TARGET {
  float2 uv = (i.uv - 0.5) * uvScale + uvOffset;
  float4 c = tex.Sample(smp, uv);
  return float4(c.rgb, c.a * alpha);
}
)";

struct CbLayout {
  float uvScale[2];
  float uvOffset[2];
  float alpha;
  float tile;
  float pad[2];
};

bool Compile(const char* entry, const char* target, ID3DBlob** out, std::string* err) {
  UINT flags = D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_ENABLE_STRICTNESS;
  ComPtr<ID3DBlob> errBlob;
  HRESULT hr = D3DCompile(kShader, strlen(kShader), "wall", nullptr, nullptr, entry, target, flags, 0,
                          out, errBlob.put());
  if (FAILED(hr)) {
    if (err) {
      *err = "shader compile failed: ";
      if (errBlob) *err += (const char*)errBlob->GetBufferPointer();
    }
    return false;
  }
  return true;
}

}  // namespace

bool D3dDevice::Create(std::string* err) {
  UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
  D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
                                D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
  D3D_FEATURE_LEVEL got = D3D_FEATURE_LEVEL_11_0;
  HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, levels,
                                 _countof(levels), D3D11_SDK_VERSION, dev_.put(), &got,
                                 ctx_.put());
  if (FAILED(hr)) {
    LOGW("hardware device failed 0x%08lx, trying WARP", (unsigned long)hr);
    hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags, levels, _countof(levels),
                           D3D11_SDK_VERSION, dev_.put(), &got, ctx_.put());
  }
  if (FAILED(hr)) {
    if (err) *err = "D3D11CreateDevice failed";
    return false;
  }
  fl_ = got;
  switch (got) {
    case D3D_FEATURE_LEVEL_11_1: flName_ = "11_1"; break;
    case D3D_FEATURE_LEVEL_11_0: flName_ = "11_0"; break;
    case D3D_FEATURE_LEVEL_10_1: flName_ = "10_1"; break;
    case D3D_FEATURE_LEVEL_10_0: flName_ = "10_0"; break;
    default: flName_ = "unknown"; break;
  }
  if (FAILED(dev_->QueryInterface(__uuidof(IDXGIDevice), dxgi_.put_void()))) {
    if (err) *err = "IDXGIDevice missing";
    return false;
  }
  if (FAILED(MFCreateDXGIDeviceManager(&resetToken_, mf_.put()))) {
    LOGW("MFCreateDXGIDeviceManager failed (MF unavailable?)");
  } else if (FAILED(mf_->ResetDevice(dev_.get(), resetToken_))) {
    LOGW("IMFDXGIDeviceManager::ResetDevice failed");
    mf_.reset();
  }
  return BuildPipeline(err);
}

bool D3dDevice::BuildPipeline(std::string* err) {
  ComPtr<ID3DBlob> vsBlob, psBlob;
  if (!Compile("VSMain", "vs_5_0", vsBlob.put(), err)) return false;
  if (!Compile("PSMain", "ps_5_0", psBlob.put(), err)) return false;
  if (FAILED(dev_->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr,
                                      vs_.put())))
    return false;
  if (FAILED(dev_->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr,
                                     ps_.put())))
    return false;

  D3D11_BUFFER_DESC bd{};
  bd.ByteWidth = sizeof(CbLayout);
  bd.Usage = D3D11_USAGE_DYNAMIC;
  bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
  bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
  if (FAILED(dev_->CreateBuffer(&bd, nullptr, cb_.put()))) return false;

  D3D11_SAMPLER_DESC sd{};
  sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
  sd.MaxAnisotropy = 1;
  sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_BORDER;
  sd.BorderColor[3] = 1.0f;  // opaque black bars for fit/center
  sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
  sd.MaxLOD = D3D11_FLOAT32_MAX;
  if (FAILED(dev_->CreateSamplerState(&sd, sampClamp_.put()))) return false;
  sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
  if (FAILED(dev_->CreateSamplerState(&sd, sampWrap_.put()))) return false;

  D3D11_RASTERIZER_DESC rd{};
  rd.FillMode = D3D11_FILL_SOLID;
  rd.CullMode = D3D11_CULL_NONE;
  rd.DepthClipEnable = TRUE;
  if (FAILED(dev_->CreateRasterizerState(&rd, rs_.put()))) return false;

  D3D11_BLEND_DESC bld{};
  bld.RenderTarget[0].BlendEnable = TRUE;
  bld.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
  bld.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
  bld.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
  bld.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
  bld.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
  bld.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
  bld.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
  if (FAILED(dev_->CreateBlendState(&bld, blend_.put()))) return false;
  return true;
}

void D3dDevice::Destroy() {
  mf_.reset();
  sampWrap_.reset();
  sampClamp_.reset();
  blend_.reset();
  rs_.reset();
  cb_.reset();
  ps_.reset();
  vs_.reset();
  dxgi_.reset();
  ctx_.reset();
  dev_.reset();
}

bool D3dDevice::HandleDeviceLost() {
  Destroy();
  std::string err;
  if (!Create(&err)) {
    LOGE("device recreate failed: %s", err.c_str());
    return false;
  }
  return true;
}

bool D3dDevice::CreateTexture(UINT w, UINT h, DXGI_FORMAT fmt, UINT bindFlags, Texture2DRes& out) {
  D3D11_TEXTURE2D_DESC d{};
  d.Width = w;
  d.Height = h;
  d.MipLevels = 1;
  d.ArraySize = 1;
  d.Format = fmt;
  d.SampleDesc.Count = 1;
  d.Usage = D3D11_USAGE_DEFAULT;
  d.BindFlags = bindFlags;
  if (FAILED(dev_->CreateTexture2D(&d, nullptr, out.tex.put()))) return false;
  if (bindFlags & D3D11_BIND_SHADER_RESOURCE) {
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = fmt;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MipLevels = 1;
    if (FAILED(dev_->CreateShaderResourceView(out.tex.get(), &sd, out.srv.put()))) return false;
  }
  if (bindFlags & D3D11_BIND_RENDER_TARGET) {
    if (FAILED(dev_->CreateRenderTargetView(out.tex.get(), nullptr, out.rtv.put()))) return false;
  }
  out.width = w;
  out.height = h;
  return true;
}

bool D3dDevice::CreateBgraTarget(UINT w, UINT h, Texture2DRes& out) {
  out.srv.reset();
  out.rtv.reset();
  out.tex.reset();
  return CreateTexture(w, h, DXGI_FORMAT_B8G8R8A8_UNORM,
                       D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, out);
}

bool D3dDevice::LoadImage(const std::wstring& path, Texture2DRes& out, std::string* err) {
  ComPtr<IWICImagingFactory> wic;
  if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                              IID_PPV_ARGS(wic.put())))) {
    if (err) *err = "WIC factory unavailable";
    return false;
  }
  ComPtr<IWICBitmapDecoder> dec;
  if (FAILED(wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
                                            WICDecodeMetadataCacheOnDemand, dec.put()))) {
    if (err) *err = "WIC decode open failed";
    return false;
  }
  ComPtr<IWICBitmapFrameDecode> frame;
  if (FAILED(dec->GetFrame(0, frame.put()))) {
    if (err) *err = "WIC frame failed";
    return false;
  }
  UINT w = 0, h = 0;
  frame->GetSize(&w, &h);
  if (w == 0 || h == 0) {
    if (err) *err = "zero sized image";
    return false;
  }
  if (!PixelsWithinLimit(w, h)) {
    // 解码炸弹：头部声明 10 万级边长时，WIC 会真的分配出几十 GB。直接拒绝。
    if (err) *err = Format("image too large (%ux%u)", w, h);
    LOGW("refusing oversized image %ls (%ux%u)", path.c_str(), w, h);
    return false;
  }
  ComPtr<IWICFormatConverter> conv;
  if (FAILED(wic->CreateFormatConverter(conv.put())) ||
      FAILED(conv->Initialize(frame.get(), GUID_WICPixelFormat32bppPBGRA,
                              WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
    if (err) *err = "WIC convert failed";
    return false;
  }
  // Cap absurd source sizes: 8192 is the D3D11 texture limit we can rely on everywhere.
  const UINT kMaxDim = 8192;
  ComPtr<IWICBitmapSource> src;
  src.attach(conv.detach());
  if (w > kMaxDim || h > kMaxDim) {
    float k = std::min((float)kMaxDim / w, (float)kMaxDim / h);
    UINT nw = std::max(1u, (UINT)(w * k)), nh = std::max(1u, (UINT)(h * k));
    ComPtr<IWICBitmapScaler> scaler;
    if (SUCCEEDED(wic->CreateBitmapScaler(scaler.put())) &&
        SUCCEEDED(scaler->Initialize(src.get(), nw, nh, WICBitmapInterpolationModeFant))) {
      src.reset();
      src.attach(scaler.detach());
      w = nw;
      h = nh;
    }
  }

  out.srv.reset();
  out.rtv.reset();
  out.tex.reset();
  D3D11_TEXTURE2D_DESC td{};
  td.Width = w;
  td.Height = h;
  td.MipLevels = 1;
  td.ArraySize = 1;
  td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  td.SampleDesc.Count = 1;
  td.Usage = D3D11_USAGE_IMMUTABLE;
  td.BindFlags = D3D11_BIND_SHADER_RESOURCE;

  const UINT stride = w * 4;
  std::vector<uint8_t> pixels((size_t)stride * h);
  if (FAILED(src->CopyPixels(nullptr, stride, (UINT)pixels.size(), pixels.data()))) {
    if (err) *err = "WIC copy pixels failed";
    return false;
  }
  D3D11_SUBRESOURCE_DATA init{};
  init.pSysMem = pixels.data();
  init.SysMemPitch = stride;
  if (FAILED(dev_->CreateTexture2D(&td, &init, out.tex.put()))) {
    if (err) *err = "CreateTexture2D failed";
    return false;
  }
  D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
  sd.Format = td.Format;
  sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
  sd.Texture2D.MipLevels = 1;
  if (FAILED(dev_->CreateShaderResourceView(out.tex.get(), &sd, out.srv.put()))) {
    if (err) *err = "SRV failed";
    return false;
  }
  out.width = w;
  out.height = h;
  return true;
}

void D3dDevice::ComputeUv(const std::string& fitMode, UINT outW, UINT outH, UINT imgW, UINT imgH,
                          DrawParams& p) {
  if (!outW || !outH || !imgW || !imgH) return;
  const float ow = (float)outW, oh = (float)outH, iw = (float)imgW, ih = (float)imgH;
  p.tile = false;
  p.uvOffset[0] = p.uvOffset[1] = 0.5f;
  if (fitMode == "stretch") {
    p.uvScale[0] = p.uvScale[1] = 1.0f;
  } else if (fitMode == "fill") {
    float k = std::max(ow / iw, oh / ih);  // pixels per image pixel
    p.uvScale[0] = ow / (k * iw);
    p.uvScale[1] = oh / (k * ih);
  } else if (fitMode == "center") {
    p.uvScale[0] = ow / iw;
    p.uvScale[1] = oh / ih;
  } else if (fitMode == "tile") {
    p.uvScale[0] = ow / iw;
    p.uvScale[1] = oh / ih;
    p.uvOffset[0] = p.uvOffset[1] = 0.0f;
    p.tile = true;
  } else {  // fit
    float k = std::min(ow / iw, oh / ih);
    p.uvScale[0] = ow / (k * iw);
    p.uvScale[1] = oh / (k * ih);
  }
}

bool D3dDevice::DrawQuad(ID3D11RenderTargetView* rtv, UINT outW, UINT outH,
                         ID3D11ShaderResourceView* srv, const DrawParams& p, bool clear) {
  if (!rtv || !srv || !outW || !outH) return false;
  auto* c = ctx_.get();
  if (clear) {
    const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    c->ClearRenderTargetView(rtv, black);
  }
  D3D11_VIEWPORT vp{0.0f, 0.0f, (float)outW, (float)outH, 0.0f, 1.0f};
  c->RSSetViewports(1, &vp);
  c->OMSetRenderTargets(1, &rtv, nullptr);

  D3D11_MAPPED_SUBRESOURCE map{};
  if (FAILED(c->Map(cb_.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &map))) return false;
  auto* cb = static_cast<CbLayout*>(map.pData);
  cb->uvScale[0] = p.uvScale[0];
  cb->uvScale[1] = p.uvScale[1];
  cb->uvOffset[0] = p.uvOffset[0];
  cb->uvOffset[1] = p.uvOffset[1];
  cb->alpha = p.alpha;
  cb->tile = p.tile ? 1.0f : 0.0f;
  cb->pad[0] = cb->pad[1] = 0.0f;
  c->Unmap(cb_.get(), 0);

  c->IASetInputLayout(nullptr);
  c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  c->VSSetShader(vs_.get(), nullptr, 0);
  c->PSSetShader(ps_.get(), nullptr, 0);
  ID3D11Buffer* cbArr[1] = {cb_.get()};
  c->PSSetConstantBuffers(0, 1, cbArr);
  ID3D11SamplerState* samp = p.tile ? sampWrap_.get() : sampClamp_.get();
  c->PSSetSamplers(0, 1, &samp);
  c->PSSetShaderResources(0, 1, &srv);
  c->RSSetState(rs_.get());
  float blendFactor[4] = {0, 0, 0, 0};
  c->OMSetBlendState(blend_.get(), blendFactor, 0xFFFFFFFF);
  c->OMSetDepthStencilState(nullptr, 0);
  c->Draw(3, 0);
  return true;
}

bool WaitUntilHns(LONGLONG targetHns, LONGLONG nowHns, HANDLE timer) {
  LONGLONG delta = targetHns - nowHns;
  if (delta <= 0) return false;
  if (!timer) return false;
  // One wait is a whole frame, not a poll: the old cap of 50 ms still returned `true` after a
  // truncated wait, so a frame that was due 66 ms out — anything below ~20 fps, or any video played
  // at 0.5x — was presented up to a frame early. The result ran fast and drifted away from the audio,
  // which is paced by the presentation clock. A target further out than half a second is not a frame
  // boundary but a bogus timestamp or a clock that restarted: report "not waited" so the caller
  // presents now instead of parking the render thread on a frozen wallpaper.
  constexpr LONGLONG kMaxWaitHns = 5000000ll;  // 500 ms
  if (delta > kMaxWaitHns) return false;
  LARGE_INTEGER due;
  due.QuadPart = -delta;  // negative = relative, 100ns units
  if (!SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) return false;
  WaitForSingleObject(timer, (DWORD)(delta / 10000 + 2));
  return true;
}

}  // namespace tw
