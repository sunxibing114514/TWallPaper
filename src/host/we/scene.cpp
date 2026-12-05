#include "scene.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>

#include "common/util.h"

namespace tw {

Color4 ParseColor(const Json& j, const char* key, Color4 def) {
  if (!j.Has(key)) return def;
  const Json& c = j[key];
  if (c.IsArray() && c.Size() >= 3) {
    Color4 o;
    o.r = (float)c[0].AsDouble(def.r);
    o.g = (float)c[1].AsDouble(def.g);
    o.b = (float)c[2].AsDouble(def.b);
    o.a = c.Size() >= 4 ? (float)c[3].AsDouble(def.a) : def.a;
    return o;
  }
  if (c.IsString()) {
    std::string s = c.AsString();
    if (s.size() >= 7 && s[0] == '#') {
      auto hex = [&](int pos) -> float {
        long v = strtol(s.substr((size_t)pos, 2).c_str(), nullptr, 16);
        return (float)v / 255.0f;
      };
      Color4 o;
      o.r = hex(1);
      o.g = hex(3);
      o.b = hex(5);
      o.a = s.size() >= 9 ? hex(7) : 1.0f;
      return o;
    }
  }
  return def;
}

Vec3 ParseVec3(const Json& j, const char* key, Vec3 def) {
  if (!j.Has(key)) return def;
  const Json& v = j[key];
  if (v.IsArray() && v.Size() >= 3) {
    Vec3 o;
    o.x = (float)v[0].AsDouble(def.x);
    o.y = (float)v[1].AsDouble(def.y);
    o.z = (float)v[2].AsDouble(def.z);
    return o;
  }
  if (v.IsObject()) {
    Vec3 o;
    o.x = (float)v["x"].AsDouble(def.x);
    o.y = (float)v["y"].AsDouble(def.y);
    o.z = (float)v["z"].AsDouble(def.z);
    return o;
  }
  return def;
}

Vec2 ParseVec2(const Json& j, const char* key, Vec2 def) {
  if (!j.Has(key)) return def;
  const Json& v = j[key];
  if (v.IsArray() && v.Size() >= 2) {
    Vec2 o;
    o.x = (float)v[0].AsDouble(def.x);
    o.y = (float)v[1].AsDouble(def.y);
    return o;
  }
  if (v.IsObject()) {
    Vec2 o;
    o.x = (float)v["x"].AsDouble(def.x);
    o.y = (float)v["y"].AsDouble(def.y);
    return o;
  }
  return def;
}

float ParseNum(const Json& j, const char* key, float def) {
  if (!j.Has(key)) return def;
  return (float)j[key].AsDouble(def);
}

InitType InitTypeFromName(const std::string& n) {
  if (n == "life" || n == "lifetimerandom") return InitType::Life;
  if (n == "size" || n == "sizerandom") return InitType::Size;
  if (n == "color" || n == "colorrandom") return InitType::Color;
  if (n == "alpha" || n == "alpharandom") return InitType::Alpha;
  if (n == "velocity" || n == "velocityrandom") return InitType::Velocity;
  if (n == "boxrandom" || n == "spawnshape") return InitType::SpawnBox;
  if (n == "sphererandom") return InitType::SpawnSphere;
  if (n == "rotation" || n == "rotationrandom") return InitType::Rotation;
  if (n == "angularvelocity" || n == "angularvelocityrandom") return InitType::AngularVelocity;
  if (n == "turbulentvelocity" || n == "turbulentvelocityrandom") return InitType::TurbulentVelocity;
  return InitType::Unknown;
}

OperatorType OperatorTypeFromName(const std::string& n) {
  if (n == "movement") return OperatorType::Movement;
  if (n == "angularmovement") return OperatorType::AngularMovement;
  if (n == "sizechange") return OperatorType::SizeChange;
  if (n == "alphafade") return OperatorType::AlphaFade;
  if (n == "alphachange") return OperatorType::AlphaChange;
  if (n == "colorchange") return OperatorType::ColorChange;
  if (n == "turbulence") return OperatorType::Turbulence;
  if (n == "oscillatesize") return OperatorType::OscillateSize;
  if (n == "oscillatealpha") return OperatorType::OscillateAlpha;
  if (n == "oscillateposition") return OperatorType::OscillatePosition;
  if (n == "vortex") return OperatorType::Vortex;
  return OperatorType::Unknown;
}

namespace {

const std::vector<Json>& Arr(const Json& j) {
  static const std::vector<Json> kEmpty;
  const auto* p = j.arrayPtr();
  return p ? *p : kEmpty;
}

std::string Normalize(const std::string& p) {
  std::string s = p;
  for (auto& c : s)
    if (c == '\\') c = '/';
  while (!s.empty() && s.front() == '/') s.erase(s.begin());
  return s;
}

bool ReadN(const std::function<bool(const std::string&, std::string&)>& readFile, const std::string& path,
           std::string& out) {
  return readFile(Normalize(path), out);
}

void ParseInitializer(const Json& j, Initializer& out) {
  out.type = InitTypeFromName(j["name"].AsString());
  out.min[0] = (float)j["min"][0].AsDouble(0.0);
  out.min[1] = (float)j["min"][1].AsDouble(0.0);
  out.min[2] = (float)j["min"][2].AsDouble(0.0);
  out.max[0] = (float)j["max"][0].AsDouble(out.min[0]);
  out.max[1] = (float)j["max"][1].AsDouble(out.min[1]);
  out.max[2] = (float)j["max"][2].AsDouble(out.min[2]);
}

void ParseOperator(const Json& j, Operator& out) {
  out.type = OperatorTypeFromName(j["name"].AsString());
  if (out.type == OperatorType::Movement) {
    out.gravity[0] = (float)j["gravity"][0].AsDouble(0.0);
    out.gravity[1] = (float)j["gravity"][1].AsDouble(0.0);
    out.gravity[2] = (float)j["gravity"][2].AsDouble(0.0);
    out.drag = (float)j["drag"].AsDouble(0.0);
  } else if (out.type == OperatorType::SizeChange) {
    out.a = (float)j["a"].AsDouble(0.0);
    out.b = (float)j["b"].AsDouble(0.0);
  } else if (out.type == OperatorType::AlphaFade) {
    out.a = (float)j["a"].AsDouble(0.0);
    out.b = (float)j["b"].AsDouble(1.0);
  }
}

void ParseEmitter(const Json& j, Emitter& out) {
  out.origin = ParseVec3(j, "origin", Vec3{});
  out.directions = ParseVec3(j, "directions", Vec3{1.0f, 1.0f, 0.0f});
  out.distanceMin[0] = (float)j["distancemin"][0].AsDouble(0.0);
  out.distanceMin[1] = (float)j["distancemin"][1].AsDouble(0.0);
  out.distanceMin[2] = (float)j["distancemin"][2].AsDouble(0.0);
  out.distanceMax[0] = (float)j["distancemax"][0].AsDouble(256.0);
  out.distanceMax[1] = (float)j["distancemax"][1].AsDouble(256.0);
  out.distanceMax[2] = (float)j["distancemax"][2].AsDouble(256.0);
  out.speedMin = (float)j["speedmin"].AsDouble(0.0);
  out.speedMax = (float)j["speedmax"].AsDouble(0.0);
  out.rate = (float)j["rate"].AsDouble(5.0);
  if (j["flags"].IsNumber()) out.onePerFrame = ((unsigned)j["flags"].AsInt(0) & 1u) != 0;
  for (const Json& init : Arr(j["initializers"])) {
    if (!init.IsObject()) continue;
    Initializer io;
    ParseInitializer(init, io);
    out.initializers.push_back(io);
  }
  for (const Json& op : Arr(j["operators"])) {
    if (!op.IsObject()) continue;
    Operator oo;
    ParseOperator(op, oo);
    out.operators.push_back(oo);
  }
}

std::string ResolveTextureDepth(const std::function<bool(const std::string&, std::string&)>& readFile,
                                const std::string& path, int depth) {
  if (depth > 4) return Normalize(path);
  std::string content;
  if (!ReadN(readFile, path, content)) return Normalize(path);
  Json j;
  if (!Json::Parse(content, j)) return Normalize(path);
  if (j.Has("material")) {
    std::string mat = j["material"].AsString();
    if (!mat.empty() && Normalize(mat) != Normalize(path)) {
      std::string r = ResolveTextureDepth(readFile, mat, depth + 1);
      if (!r.empty()) return r;
    }
  }
  const Json& tex = j["textures"];
  if (tex.IsArray()) {
    for (const Json& t : Arr(tex)) {
      std::string s;
      if (t.IsString()) s = Normalize(t.AsString());
      else if (t.IsObject()) s = Normalize(t["name"].AsString());
      if (s.empty()) continue;
      if (s.rfind("_rt_", 0) == 0 || s.rfind("_alias_", 0) == 0) continue;
      return s;
    }
  }
  return Normalize(path);
}

std::string ResolveTexture(const std::function<bool(const std::string&, std::string&)>& readFile,
                           const std::string& path) {
  return ResolveTextureDepth(readFile, path, 0);
}

BlendMode ParseBlendName(const std::string& s) {
  return ToLowerAscii(s) == "additive" ? BlendMode::Additive : BlendMode::Translucent;
}

BlendMode ResolveBlendDepth(const std::function<bool(const std::string&, std::string&)>& readFile,
                            const std::string& path, int depth) {
  if (depth > 4) return BlendMode::Translucent;
  std::string content;
  if (!ReadN(readFile, path, content)) return BlendMode::Translucent;
  Json j;
  if (!Json::Parse(content, j)) return BlendMode::Translucent;
  if (j.Has("material")) {
    std::string m = j["material"].AsString();
    if (!m.empty()) return ResolveBlendDepth(readFile, m, depth + 1);
  }
  const Json& passes = j["passes"];
  if (passes.IsArray() && passes.Size() > 0) {
    const Json& last = passes[passes.Size() - 1];
    if (last.Has("blending")) return ParseBlendName(last["blending"].AsString());
  }
  return BlendMode::Translucent;
}

BlendMode ResolveBlend(const std::function<bool(const std::string&, std::string&)>& readFile,
                       const std::string& path) {
  return ResolveBlendDepth(readFile, path, 0);
}

}  // namespace

bool Scene::Parse(const std::string& jsonText,
                  const std::function<bool(const std::string&, std::string&)>& readFile, std::string* err) {
  Json root;
  if (!Json::Parse(jsonText, root, err)) return false;
  bool autoProjection = false;
  if (root.Has("general") && root["general"].IsObject()) {
    const Json& g = root["general"];
    clearColor = ParseColor(g, "clearcolor", clearColor);
    if (g.Has("orthogonalprojection") && g["orthogonalprojection"].IsObject()) {
      const Json& op = g["orthogonalprojection"];
      autoProjection = op["auto"].AsBool(false) || !op.Has("width") || !op.Has("height");
      designSize.x = (float)op["width"].AsDouble(designSize.x);
      designSize.y = (float)op["height"].AsDouble(designSize.y);
    } else {
      autoProjection = true;
    }
    zoom = ParseNum(g, "zoom", zoom);
  }
  const Json& objs = root["objects"];
  if (!objs.IsArray()) return true;
  for (const Json& o : Arr(objs)) {
    if (objects.size() >= 4096) break;
    if (!o.IsObject()) continue;
    SceneObject so;
    so.id = o["id"].AsInt(so.id);
    so.name = o["name"].AsString();
    so.type = o["image"].IsString() ? SceneObjectType::Image : SceneObjectType::Particle;
    if (so.type == SceneObjectType::Image) {
      ImageObject& im = so.image;
      im.visible = o["visible"].AsBool(true);
      im.fullscreen = o["fullscreen"].AsBool(false);
      im.origin = ParseVec3(o, "origin", Vec3{});
      im.angles = ParseVec3(o, "angles", Vec3{});
      im.scale = ParseVec3(o, "scale", Vec3{1, 1, 1});
      im.alpha = ParseNum(o, "alpha", 1.0f);
      im.brightness = ParseNum(o, "brightness", 1.0f);
      Color4 c = ParseColor(o, "color", Color4{1, 1, 1, 1});
      im.tint = Color4{c.r * im.brightness, c.g * im.brightness, c.b * im.brightness, 1.0f};
      std::string imgJsonPath = o["image"].AsString();
      std::string imgJson;
      if (ReadN(readFile, imgJsonPath, imgJson)) {
        Json ij;
        if (Json::Parse(imgJson, ij)) {
          im.size.x = (float)ij["width"].AsDouble(0.0);
          im.size.y = (float)ij["height"].AsDouble(0.0);
          if (im.size.x <= 0 || im.size.y <= 0) {
            if (o.Has("size")) im.size = ParseVec2(o, "size", im.size);
            if (im.size.x <= 0 || im.size.y <= 0) {
              im.size = {im.origin.x * 2.0f, im.origin.y * 2.0f};
            }
          }
          std::string matPath = ij["material"].AsString();
          if (!matPath.empty()) {
            im.texturePath = ResolveTexture(readFile, matPath);
            im.blend = ResolveBlend(readFile, matPath);
          }
        }
      }
      if (im.texturePath.empty()) im.texturePath = ResolveTexture(readFile, imgJsonPath);
    } else {
      ParticleObject& p = so.particle;
      p.visible = o["visible"].AsBool(true);
      p.origin = ParseVec3(o, "origin", Vec3{});
      p.angles = ParseVec3(o, "angles", Vec3{});
      p.scale = ParseVec3(o, "scale", Vec3{1, 1, 1});
      std::string partJsonPath = o["particle"].AsString();
      std::string pj;
      if (ReadN(readFile, partJsonPath, pj)) {
        Json pjson;
        if (Json::Parse(pj, pjson)) {
          p.maxCount = (float)pjson["maxcount"].AsInt(1000);
          std::string matPath = pjson["material"].AsString();
          if (!matPath.empty()) {
            p.texturePath = ResolveTexture(readFile, matPath);
            p.blend = ResolveBlend(readFile, matPath);
          }
          const Json& ems = pjson["emitters"];
          if (ems.IsArray()) {
            for (const Json& e : Arr(ems)) {
              Emitter em;
              ParseEmitter(e, em);
              p.emitters.push_back(em);
            }
          }
        }
      }
    }
    objects.push_back(std::move(so));
  }
  if (autoProjection) {
    float maxX = 0.0f, maxY = 0.0f;
    for (const auto& so : objects) {
      if (so.type != SceneObjectType::Image) continue;
      const ImageObject& im = so.image;
      if (!im.visible) continue;
      maxX = std::max(maxX, std::fabs(im.origin.x) + im.size.x * 0.5f);
      maxY = std::max(maxY, std::fabs(im.origin.y) + im.size.y * 0.5f);
    }
    if (maxX > 1.0f) designSize.x = maxX * 2.0f;
    if (maxY > 1.0f) designSize.y = maxY * 2.0f;
  }
  return true;
}

}  // namespace tw
