#pragma once
#include <array>
#include <functional>
#include <string>
#include <vector>

#include "common/json.h"

namespace tw {

struct Color4 {
  float r = 1.0f;
  float g = 1.0f;
  float b = 1.0f;
  float a = 1.0f;
};

struct Vec2 {
  float x = 0.0f;
  float y = 0.0f;
};

struct Vec3 {
  float x = 0.0f;
  float y = 0.0f;
  float z = 0.0f;
};

enum class BlendMode { Translucent, Additive };

struct ImageObject {
  bool visible = true;
  bool fullscreen = false;
  Vec3 origin;
  Vec3 angles;
  Vec3 scale{1.0f, 1.0f, 1.0f};
  Vec2 size{2.0f, 2.0f};
  Color4 tint{1.0f, 1.0f, 1.0f, 1.0f};
  float brightness = 1.0f;
  float alpha = 1.0f;
  std::string texturePath;
  BlendMode blend = BlendMode::Translucent;
};

enum class InitType {
  Life,
  Size,
  Color,
  Alpha,
  Velocity,
  SpawnBox,
  SpawnSphere,
  Rotation,
  AngularVelocity,
  TurbulentVelocity,
  Unknown
};

enum class OperatorType {
  Movement,
  AngularMovement,
  SizeChange,
  AlphaFade,
  AlphaChange,
  ColorChange,
  Turbulence,
  OscillateSize,
  OscillateAlpha,
  OscillatePosition,
  Vortex,
  Unknown
};

struct Initializer {
  InitType type = InitType::Unknown;
  float min[3] = {0, 0, 0};
  float max[3] = {0, 0, 0};
};

struct Operator {
  OperatorType type = OperatorType::Unknown;
  float gravity[3] = {0, 0, 0};
  float drag = 0.0f;
  float a = 0.0f;
  float b = 0.0f;
};

struct Emitter {
  Vec3 origin;
  Vec3 directions{1.0f, 1.0f, 0.0f};
  float distanceMin[3] = {0, 0, 0};
  float distanceMax[3] = {256.0f, 256.0f, 256.0f};
  float speedMin = 0.0f;
  float speedMax = 0.0f;
  float rate = 5.0f;
  bool onePerFrame = false;
  std::vector<Initializer> initializers;
  std::vector<Operator> operators;
};

struct ParticleObject {
  bool visible = true;
  Vec3 origin;
  Vec3 angles;
  Vec3 scale{1.0f, 1.0f, 1.0f};
  std::string texturePath;
  BlendMode blend = BlendMode::Translucent;
  float maxCount = 1000.0f;
  std::vector<Emitter> emitters;
};

enum class SceneObjectType { Image, Particle };

struct SceneObject {
  int id = 0;
  std::string name;
  SceneObjectType type = SceneObjectType::Image;
  ImageObject image;
  ParticleObject particle;
};

struct Scene {
  Color4 clearColor{0.0f, 0.0f, 0.0f, 1.0f};
  Vec2 designSize{1920.0f, 1080.0f};
  float zoom = 1.0f;
  std::vector<SceneObject> objects;

  bool Parse(const std::string& jsonText, const std::function<bool(const std::string&, std::string&)>& readFile,
             std::string* err);
};

Color4 ParseColor(const Json& j, const char* key, Color4 def);
Vec3 ParseVec3(const Json& j, const char* key, Vec3 def);
Vec2 ParseVec2(const Json& j, const char* key, Vec2 def);
float ParseNum(const Json& j, const char* key, float def);
InitType InitTypeFromName(const std::string& name);
OperatorType OperatorTypeFromName(const std::string& name);

}  // namespace tw
