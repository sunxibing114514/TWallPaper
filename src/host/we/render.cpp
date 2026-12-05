#include "render.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "common/log.h"
#include "common/util.h"
#include "we/pkg.h"
#include "we/tex.h"

namespace tw {
namespace {

constexpr float kMaxDt = 0.1f;

float RandF(float a, float b) {
  float t = (float)rand() / (float)RAND_MAX;
  return a + (b - a) * t;
}

bool ReadWholeFile(const std::wstring& path, std::string& out) {
  FILE* f = nullptr;
  if (_wfopen_s(&f, path.c_str(), L"rb") != 0 || !f) return false;
  fseek(f, 0, SEEK_END);
  long n = ftell(f);
  fseek(f, 0, SEEK_SET);
  if (n < 0 || n > 512 * 1024 * 1024) {
    fclose(f);
    return false;
  }
  out.assign((size_t)n, '\0');
  size_t rd = n > 0 ? fread(out.data(), 1, (size_t)n, f) : 0;
  fclose(f);
  return rd == (size_t)n;
}

}  // namespace

ScenePlayer::ScenePlayer() = default;

ScenePlayer::~ScenePlayer() {
  delete batch_;
  batch_ = nullptr;
  textures_.clear();
  white_.tex.reset();
  white_.srv.reset();
}

bool ScenePlayer::CreateWhiteTexture() {
  if (white_.valid()) return true;
  if (!d3d_ || !d3d_->valid()) return false;
  D3D11_TEXTURE2D_DESC td{};
  td.Width = 1;
  td.Height = 1;
  td.MipLevels = 1;
  td.ArraySize = 1;
  td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  td.SampleDesc.Count = 1;
  td.Usage = D3D11_USAGE_IMMUTABLE;
  td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  uint32_t px = 0xFFFFFFFFu;
  D3D11_SUBRESOURCE_DATA sd{};
  sd.pSysMem = &px;
  sd.SysMemPitch = 4;
  ComPtr<ID3D11Texture2D> tex;
  if (FAILED(d3d_->dev()->CreateTexture2D(&td, &sd, tex.put()))) return false;
  D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
  sv.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
  sv.Texture2D.MipLevels = 1;
  if (FAILED(d3d_->dev()->CreateShaderResourceView(tex.get(), &sv, white_.srv.put()))) return false;
  white_.tex = tex;
  white_.width = 1;
  white_.height = 1;
  return true;
}

Texture2DRes* ScenePlayer::Texture(const std::string& relPath) {
  if (relPath.empty()) return nullptr;
  auto it = textures_.find(relPath);
  if (it != textures_.end()) return it->second.valid() ? &it->second : nullptr;
  if (textures_.size() >= 2048) return nullptr;
  std::string safe;
  if (!SafeRelPath(relPath, safe)) return nullptr;
  std::wstring root = Utf8ToWide(assetRoot_);
  std::string norm = safe;
  std::vector<std::string> forms = {norm, "materials/" + norm, norm + ".tex", "materials/" + norm + ".tex"};
  std::vector<std::wstring> candidates;
  for (auto& f : forms) {
    std::wstring w = Utf8ToWide(f);
    for (char sep : {'/', '\\'}) {
      for (auto& ch : w)
        if (ch == '/') ch = sep;
      candidates.push_back(root + L"\\" + w);
    }
  }
  Texture2DRes res;
  std::string err;
  for (const auto& p : candidates) {
    if (!FileExists(p)) continue;
    res = Texture2DRes{};
    bool ok = false;
    if (ExtOf(p) == L".tex") {
      std::string bytes;
      if (ReadWholeFile(p, bytes)) ok = DecodeTex(bytes, *d3d_, res, &err);
    } else {
      ok = d3d_->LoadImage(p, res, &err);
    }
    if (ok && res.valid()) {
      auto ins = textures_.emplace(relPath, std::move(res));
      return ins.first->second.valid() ? &ins.first->second : nullptr;
    }
  }
  if (!warnedMissingTex_) {
    LOGW("scene texture missing: %s (%s)", relPath.c_str(), err.c_str());
    warnedMissingTex_ = true;
  }
  textures_.emplace(relPath, Texture2DRes{});
  return nullptr;
}

bool ScenePlayer::Open(D3dDevice& d3d, const std::wstring& folder, std::string* err) {
  Close();
  d3d_ = &d3d;
  SceneSource src = OpenSceneWallpaper(folder);
  if (!src.ok()) {
    if (err) *err = src.error.empty() ? "scene load failed" : src.error;
    d3d_ = nullptr;
    return false;
  }
  assetRoot_ = src.assetRoot;
  std::string json;
  FILE* f = nullptr;
  if (_wfopen_s(&f, Utf8ToWide(src.sceneJsonPath).c_str(), L"rb") != 0 || !f) {
    if (err) *err = "cannot read scene json";
    d3d_ = nullptr;
    return false;
  }
  fseek(f, 0, SEEK_END);
  long n = ftell(f);
  fseek(f, 0, SEEK_SET);
  if (n > 0 && n < 32 * 1024 * 1024) {
    json.assign((size_t)n, '\0');
    size_t rd = fread(json.data(), 1, (size_t)n, f);
    json.resize(rd);
  }
  fclose(f);
  std::string perr;
  std::string root = assetRoot_;
  if (!scene_.Parse(json, [root](const std::string& rel, std::string& out) {
        return ReadAssetFile(root, rel, out);
      },
                    &perr)) {
    if (err) *err = "scene parse: " + perr;
    d3d_ = nullptr;
    return false;
  }
  if (!CreateWhiteTexture()) {
    if (err) *err = "scene texture creation failed";
    d3d_ = nullptr;
    return false;
  }
  batch_ = new SpriteBatch(&d3d);
  particleState_.resize(scene_.objects.size());
  time_ = 0.0f;
  LOGI("scene loaded: %zu objects, design %dx%d, %zu image objects", scene_.objects.size(),
       (int)scene_.designSize.x, (int)scene_.designSize.y, scene_.objects.size());
  return true;
}

void ScenePlayer::Close() {
  textures_.clear();
  white_.tex.reset();
  white_.srv.reset();
  if (batch_) {
    delete batch_;
    batch_ = nullptr;
  }
  particleState_.clear();
  scene_ = Scene{};
  d3d_ = nullptr;
}

void ScenePlayer::UpdateParticles(ParticleState& st, const ParticleObject& obj, float dt) {
  st.emitters.resize(obj.emitters.size());
  for (size_t ei = 0; ei < obj.emitters.size(); ++ei) {
    const Emitter& em = obj.emitters[ei];
    EmitterState& es = st.emitters[ei];
    float lifeMin = 1.0f, lifeMax = 1.0f;
    float sizeMin = 8.0f, sizeMax = 8.0f;
    Color4 c0{1, 1, 1, 1}, c1{1, 1, 1, 0};
    float a0 = 1.0f, a1 = 0.0f;
    for (const auto& init : em.initializers) {
      switch (init.type) {
        case InitType::Life:
          lifeMin = init.min[0];
          lifeMax = init.max[0];
          break;
        case InitType::Size:
          sizeMin = init.min[0];
          sizeMax = init.max[0];
          break;
        case InitType::Color:
          c0 = Color4{init.min[0], init.min[1], init.min[2], 1.0f};
          c1 = Color4{init.max[0], init.max[1], init.max[2], 1.0f};
          break;
        case InitType::Alpha:
          a0 = init.min[0];
          a1 = init.max[0];
          break;
        default:
          break;
      }
    }
    if (lifeMax < lifeMin) lifeMax = lifeMin;
    if (lifeMax < 0.01f) lifeMax = 1.0f;

    es.acc += em.rate * dt;
    int toSpawn = (int)es.acc;
    if (em.onePerFrame && toSpawn == 0 && em.rate > 0.0f) toSpawn = 1;
    es.acc -= (float)toSpawn;
    if (toSpawn > 200) toSpawn = 200;
    for (int i = 0; i < toSpawn; ++i) {
      if ((int)es.particles.size() >= (int)obj.maxCount) break;
      Particle p;
      float life = RandF(lifeMin, lifeMax);
      p.maxLife = life;
      p.life = life;
      p.x = em.origin.x;
      p.y = em.origin.y;
      for (const auto& init : em.initializers) {
        if (init.type == InitType::SpawnBox || init.type == InitType::SpawnSphere) {
          p.x += RandF(init.min[0], init.max[0]);
          p.y += RandF(init.min[1], init.max[1]);
        }
      }
      float speed = RandF(em.speedMin, em.speedMax);
      float ang = 0.0f;
      float dx = em.directions.x, dy = em.directions.y;
      float len = std::sqrt(dx * dx + dy * dy);
      if (len < 1e-6f) {
        dx = 0.0f;
        dy = -1.0f;
        len = 1.0f;
      }
      ang = std::atan2(dy, dx);
      for (const auto& init : em.initializers) {
        if (init.type == InitType::Velocity) {
          speed = RandF(init.min[0], init.max[0]);
        }
      }
      p.vx = std::cos(ang) * speed;
      p.vy = std::sin(ang) * speed;
      p.size0 = RandF(sizeMin, sizeMax);
      p.size1 = p.size0;
      p.r0 = c0.r;
      p.g0 = c0.g;
      p.b0 = c0.b;
      p.a0 = a0;
      p.r1 = c1.r;
      p.g1 = c1.g;
      p.b1 = c1.b;
      p.a1 = a1;
      es.particles.push_back(p);
    }
    for (auto& p : es.particles) {
      p.x += p.vx * dt;
      p.y += p.vy * dt;
      for (const auto& op : em.operators) {
        if (op.type == OperatorType::Movement) {
          p.vx += op.gravity[0] * dt;
          p.vy += op.gravity[1] * dt;
          if (op.drag > 0.0f) {
            float k = 1.0f / (1.0f + op.drag * dt);
            p.vx *= k;
            p.vy *= k;
          }
        }
      }
      p.life -= dt;
    }
    es.particles.erase(std::remove_if(es.particles.begin(), es.particles.end(),
                                      [](const Particle& p) { return p.life <= 0.0f; }),
                       es.particles.end());
  }
}

void ScenePlayer::DrawParticles(const ParticleObject& obj, ParticleState& st, float scaleX,
                                float scaleY) {
  Texture2DRes* tex = Texture(obj.texturePath);
  ID3D11ShaderResourceView* srv = tex ? tex->srv.get() : white_.srv.get();
  if (!srv) return;
  const float designH = scene_.designSize.y > 1.0f ? scene_.designSize.y : 1080.0f;
  const float objX = obj.origin.x * scaleX;
  const float objY = (designH - obj.origin.y) * scaleY;
  for (size_t ei = 0; ei < st.emitters.size(); ++ei) {
    for (const auto& p : st.emitters[ei].particles) {
      const float t = p.maxLife > 0.0f ? std::clamp(1.0f - p.life / p.maxLife, 0.0f, 1.0f) : 0.0f;
      const float sz = p.size0 + (p.size1 - p.size0) * t;
      if (sz <= 0.0f) continue;
      SpriteParams sp;
      sp.x = objX + p.x * scaleX;
      sp.y = objY - p.y * scaleY;
      sp.scaleX = scaleX;
      sp.scaleY = scaleY;
      sp.rotation = p.rot;
      sp.alpha = p.a0 + (p.a1 - p.a0) * t;
      sp.tintR = p.r0 + (p.r1 - p.r0) * t;
      sp.tintG = p.g0 + (p.g1 - p.g0) * t;
      sp.tintB = p.b0 + (p.b1 - p.b0) * t;
      sp.additive = obj.blend == BlendMode::Additive;
      batch_->Draw(srv, sz, sz, sp);
    }
  }
}

void ScenePlayer::Update(float dtSeconds) {
  float dt = std::clamp(dtSeconds, 0.0f, kMaxDt);
  time_ += dt;
  for (size_t i = 0; i < scene_.objects.size(); ++i) {
    if (scene_.objects[i].type != SceneObjectType::Particle) continue;
    if (!scene_.objects[i].particle.visible) continue;
    UpdateParticles(particleState_[i], scene_.objects[i].particle, dt);
  }
}

void ScenePlayer::DrawWindow(ID3D11RenderTargetView* rtv, UINT outW, UINT outH) {
  if (!batch_ || !d3d_ || !rtv || !outW || !outH) return;
  const float sx = (float)outW / (scene_.designSize.x > 1.0f ? scene_.designSize.x : 1920.0f);
  const float sy = (float)outH / (scene_.designSize.y > 1.0f ? scene_.designSize.y : 1080.0f);
  if (!batch_->Begin(rtv, outW, outH, scene_.clearColor.r, scene_.clearColor.g, scene_.clearColor.b,
                     scene_.clearColor.a))
    return;
  for (size_t i = 0; i < scene_.objects.size(); ++i) {
    const SceneObject& obj = scene_.objects[i];
    if (obj.type == SceneObjectType::Image) {
      const ImageObject& im = obj.image;
      if (!im.visible) continue;
      Texture2DRes* tex = Texture(im.texturePath);
      if (!tex) continue;
      SpriteParams sp;
      float w = im.size.x > 0.0f ? im.size.x : (float)tex->width;
      float h = im.size.y > 0.0f ? im.size.y : (float)tex->height;
      if (im.fullscreen) {
        sp.x = (float)outW * 0.5f;
        sp.y = (float)outH * 0.5f;
        sp.scaleX = (float)outW / (float)tex->width;
        sp.scaleY = (float)outH / (float)tex->height;
        w = (float)tex->width;
        h = (float)tex->height;
      } else {
        sp.x = im.origin.x * sx;
        sp.y = (scene_.designSize.y - im.origin.y) * sy;
        sp.scaleX = im.scale.x * sx;
        sp.scaleY = im.scale.y * sy;
      }
      sp.rotation = im.angles.z;
      sp.alpha = im.alpha;
      sp.tintR = im.tint.r;
      sp.tintG = im.tint.g;
      sp.tintB = im.tint.b;
      sp.tintA = im.tint.a;
      sp.uvMaxX = tex->uvMaxX;
      sp.uvMaxY = tex->uvMaxY;
      sp.additive = im.blend == BlendMode::Additive;
      batch_->Draw(tex->srv.get(), w, h, sp);
    } else if (obj.type == SceneObjectType::Particle) {
      const ParticleObject& po = obj.particle;
      if (!po.visible) continue;
      DrawParticles(po, particleState_[i], sx, sy);
    }
  }
  batch_->End();
}

}  // namespace tw