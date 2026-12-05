#pragma once
#include <d3d11.h>

#include <map>
#include <string>
#include <vector>

#include "render/d3d.h"
#include "render/sprite.h"
#include "we/scene.h"

namespace tw {

class ScenePlayer {
 public:
  ScenePlayer();
  ~ScenePlayer();
  ScenePlayer(const ScenePlayer&) = delete;
  ScenePlayer& operator=(const ScenePlayer&) = delete;

  bool Open(D3dDevice& d3d, const std::wstring& folder, std::string* err);
  void Close();
  bool valid() const { return d3d_ != nullptr && !scene_.objects.empty(); }
  void Update(float dtSeconds);
  void DrawWindow(ID3D11RenderTargetView* rtv, UINT outW, UINT outH);
  const Scene& scene() const { return scene_; }

 private:
  struct Particle {
    float x = 0.0f, y = 0.0f;
    float vx = 0.0f, vy = 0.0f;
    float life = 0.0f;
    float maxLife = 1.0f;
    float size0 = 1.0f, size1 = 1.0f;
    float r0 = 1, g0 = 1, b0 = 1, a0 = 1;
    float r1 = 1, g1 = 1, b1 = 1, a1 = 0;
    float rot = 0.0f;
  };
  struct EmitterState {
    float acc = 0.0f;
    std::vector<Particle> particles;
  };
  struct ParticleState {
    std::vector<EmitterState> emitters;
  };

  Texture2DRes* Texture(const std::string& relPath);
  bool CreateWhiteTexture();
  void UpdateParticles(ParticleState& st, const ParticleObject& obj, float dt);
  void DrawParticles(const ParticleObject& obj, ParticleState& st, float scaleX, float scaleY);

  D3dDevice* d3d_ = nullptr;
  Scene scene_;
  std::string assetRoot_;
  SpriteBatch* batch_ = nullptr;
  std::map<std::string, Texture2DRes> textures_;
  Texture2DRes white_;
  std::vector<ParticleState> particleState_;
  float time_ = 0.0f;
  bool warnedMissingTex_ = false;
};

}  // namespace tw