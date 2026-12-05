#include "tex.h"

#include <cstring>
#include <vector>

namespace tw {
namespace {

class Reader {
 public:
  Reader(const char* d, size_t n) : d_(d), n_(n) {}
  bool u32(uint32_t& v) {
    if (i_ + 4 > n_) return false;
    v = (uint32_t)(uint8_t)d_[i_] | ((uint32_t)(uint8_t)d_[i_ + 1] << 8) |
        ((uint32_t)(uint8_t)d_[i_ + 2] << 16) | ((uint32_t)(uint8_t)d_[i_ + 3] << 24);
    i_ += 4;
    return true;
  }
  bool i32(int32_t& v) {
    uint32_t u = 0;
    if (!u32(u)) return false;
    v = (int32_t)u;
    return true;
  }
  bool raw(void* dst, size_t n) {
    if (n > n_ - i_) return false;
    memcpy(dst, d_ + i_, n);
    i_ += n;
    return true;
  }
  bool consume(size_t n, const uint8_t*& out) {
    if (n > n_ - i_) return false;
    out = (const uint8_t*)d_ + i_;
    i_ += n;
    return true;
  }
  bool cstr() {
    while (i_ < n_ && d_[i_] != 0) ++i_;
    if (i_ >= n_) return false;
    ++i_;
    return true;
  }
  size_t pos() const { return i_; }

 private:
  const char* d_;
  size_t n_;
  size_t i_ = 0;
};

bool Lz4(const uint8_t* src, size_t srcLen, uint8_t* dst, size_t dstCap, size_t& outLen) {
  size_t ip = 0, op = 0;
  while (ip < srcLen) {
    const uint8_t token = src[ip++];
    size_t litLen = token >> 4;
    if (litLen == 15) {
      uint8_t b = 0;
      do {
        if (ip >= srcLen) return false;
        b = src[ip++];
        litLen += b;
      } while (b == 255);
    }
    if (op + litLen > dstCap) return false;
    if (ip + litLen > srcLen) return false;
    memcpy(dst + op, src + ip, litLen);
    ip += litLen;
    op += litLen;
    if (ip >= srcLen) break;
    if (ip + 2 > srcLen) return false;
    const size_t offset = (size_t)src[ip] | ((size_t)src[ip + 1] << 8);
    ip += 2;
    if (offset == 0 || offset > op) return false;
    size_t matchLen = token & 0x0F;
    if (matchLen == 15) {
      uint8_t b = 0;
      do {
        if (ip >= srcLen) return false;
        b = src[ip++];
        matchLen += b;
      } while (b == 255);
    }
    matchLen += 4;
    if (op + matchLen > dstCap || op + matchLen < op) return false;
    for (size_t i = 0; i < matchLen; ++i) {
      dst[op] = dst[op - offset];
      ++op;
    }
  }
  outLen = op;
  return true;
}

}  // namespace

bool DecodeTex(const std::string& bytes, D3dDevice& d3d, Texture2DRes& out, std::string* err) {
  auto fail = [&](const char* why) {
    if (err) *err = why;
    return false;
  };
  Reader r(bytes.data(), bytes.size());
  char magic[9] = {0};
  if (!r.raw(magic, 9) || memcmp(magic, "TEXV0005", 9) != 0) return fail("not a TEXV0005 texture");
  if (!r.raw(magic, 9) || memcmp(magic, "TEXI0001", 9) != 0) return fail("bad TEXI header");
  uint32_t format = 0, flags = 0, texW = 0, texH = 0, w = 0, h = 0, unk = 0;
  if (!r.u32(format) || !r.u32(flags) || !r.u32(texW) || !r.u32(texH) || !r.u32(w) || !r.u32(h) ||
      !r.u32(unk))
    return fail("truncated texture header");
  if (texW == 0 || texH == 0 || texW > 16384 || texH > 16384 || w == 0 || h == 0) {
    return fail("bad texture dimensions");
  }
  if (!r.raw(magic, 9)) return fail("truncated container header");
  int version = 0;
  if (memcmp(magic, "TEXB0001", 9) == 0) {
    version = 1;
  } else if (memcmp(magic, "TEXB0002", 9) == 0) {
    version = 2;
  } else if (memcmp(magic, "TEXB0003", 9) == 0) {
    version = 3;
  } else if (memcmp(magic, "TEXB0004", 9) == 0) {
    version = 4;
  } else {
    return fail("unknown texture container");
  }
  uint32_t imageCount = 0;
  if (!r.u32(imageCount) || imageCount == 0 || imageCount > 64) return fail("bad image count");
  if (version == 4) {
    uint32_t fif = 0, isMp4 = 0;
    if (!r.u32(fif) || !r.u32(isMp4)) return fail("bad container header");
    if (!(fif == 0 && isMp4 == 1)) version = 3;
  } else if (version == 3) {
    uint32_t fif = 0;
    if (!r.u32(fif)) return fail("bad container header");
  }
  uint32_t mipCount = 0;
  if (!r.u32(mipCount) || mipCount == 0 || mipCount > 16) return fail("bad mipmap count");
  if (version == 4) {
    uint32_t ign = 0;
    if (!r.u32(ign) || !r.u32(ign)) return fail("bad mipmap header");
    if (!r.cstr()) return fail("bad mipmap json");
    if (!r.u32(ign)) return fail("bad mipmap header");
  }
  uint32_t mw = 0, mh = 0;
  if (!r.u32(mw) || !r.u32(mh)) return fail("truncated mipmap");
  uint32_t compression = 0;
  int32_t uncompressedSize = 0, compressedSize = 0;
  if (version >= 2) {
    if (!r.u32(compression) || !r.i32(uncompressedSize)) return fail("truncated mipmap");
  }
  if (!r.i32(compressedSize)) return fail("truncated mipmap");
  if (compressedSize < 0) return fail("bad compressed size");
  if (compression > 1) return fail("unsupported compression");
  if (compression == 0) uncompressedSize = compressedSize;
  if (uncompressedSize <= 0 || uncompressedSize > 256 * 1024 * 1024) return fail("bad mipmap size");

  DXGI_FORMAT dxgi = DXGI_FORMAT_UNKNOWN;
  UINT blockBytes = 0;
  switch (format) {
    case 0:
      dxgi = DXGI_FORMAT_R8G8B8A8_UNORM;
      break;
    case 7:
      dxgi = DXGI_FORMAT_BC1_UNORM;
      blockBytes = 8;
      break;
    case 6:
      dxgi = DXGI_FORMAT_BC2_UNORM;
      blockBytes = 16;
      break;
    case 4:
      dxgi = DXGI_FORMAT_BC3_UNORM;
      blockBytes = 16;
      break;
    default:
      return fail("unsupported texture format");
  }
  const size_t rowBytes = blockBytes ? (size_t)((texW + 3) / 4) * blockBytes : (size_t)texW * 4;
  const size_t rowCount = blockBytes ? (size_t)((texH + 3) / 4) : (size_t)texH;
  const size_t expected = rowBytes * rowCount;
  if ((size_t)uncompressedSize < expected) return fail("texture data too small");

  std::vector<uint8_t> data((size_t)uncompressedSize);
  if (compression == 1) {
    const uint8_t* csrc = nullptr;
    if (!r.consume((size_t)compressedSize, csrc)) return fail("truncated LZ4 block");
    size_t got = 0;
    if (!Lz4(csrc, (size_t)compressedSize, data.data(), data.size(), got)) return fail("LZ4 decode failed");
    if (got < expected) return fail("LZ4 output too small");
  } else {
    if (!r.raw(data.data(), data.size())) return fail("truncated texture data");
  }

  D3D11_TEXTURE2D_DESC td{};
  td.Width = texW;
  td.Height = texH;
  td.MipLevels = 1;
  td.ArraySize = 1;
  td.Format = dxgi;
  td.SampleDesc.Count = 1;
  td.Usage = D3D11_USAGE_IMMUTABLE;
  td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  D3D11_SUBRESOURCE_DATA sd{};
  sd.pSysMem = data.data();
  sd.SysMemPitch = (UINT)rowBytes;
  ComPtr<ID3D11Texture2D> tex;
  if (FAILED(d3d.dev()->CreateTexture2D(&td, &sd, tex.put()))) return fail("CreateTexture2D failed");
  D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
  sv.Format = dxgi;
  sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
  sv.Texture2D.MipLevels = 1;
  if (FAILED(d3d.dev()->CreateShaderResourceView(tex.get(), &sv, out.srv.put())))
    return fail("CreateShaderResourceView failed");
  out.tex = tex;
  out.width = w;
  out.height = h;
  out.uvMaxX = w <= texW ? (float)w / (float)texW : 1.0f;
  out.uvMaxY = h <= texH ? (float)h / (float)texH : 1.0f;
  return true;
}

}  // namespace tw