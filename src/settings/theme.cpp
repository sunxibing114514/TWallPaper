#include "theme.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace tw {
namespace {

struct Lab {
  float L, a, b;
};

float SrgbToLinear(float c) {
  return c <= 0.04045f ? c / 12.92f : powf((c + 0.055f) / 1.055f, 2.4f);
}
float LinearToSrgb(float c) {
  if (c <= 0.0031308f) return c * 12.92f;
  return 1.055f * powf(c, 1.0f / 2.4f) - 0.055f;
}
float Clamp01(float v) { return v < 0 ? 0 : (v > 1 ? 1 : v); }

Lab LinearToOklab(float r, float g, float b) {
  float l = 0.4122214708f * r + 0.5363325363f * g + 0.0514459929f * b;
  float m = 0.2119034982f * r + 0.6806995451f * g + 0.1073969566f * b;
  float s = 0.0883024619f * r + 0.2817188376f * g + 0.6299787005f * b;
  float l_ = cbrtf(l), m_ = cbrtf(m), s_ = cbrtf(s);
  return {0.2104542553f * l_ + 0.7936177850f * m_ - 0.0040720468f * s_,
          1.9779984951f * l_ - 2.4285922050f * m_ + 0.4505937099f * s_,
          0.0259040371f * l_ + 0.7827717662f * m_ - 0.8086757660f * s_};
}

void OklabToRgb(Lab c, float& r, float& g, float& b) {
  float l_ = c.L + 0.3963377774f * c.a + 0.2158037573f * c.b;
  float m_ = c.L - 0.1055613458f * c.a - 0.0638541728f * c.b;
  float s_ = c.L - 0.0894841775f * c.a - 1.2914855480f * c.b;
  float l = l_ * l_ * l_, m = m_ * m_ * m_, s = s_ * s_ * s_;
  r = 4.0767416621f * l - 3.3077115913f * m + 0.2309699292f * s;
  g = -1.2684380046f * l + 2.6097574011f * m - 0.3413193965f * s;
  b = -0.0041960863f * l - 0.7034186147f * m + 1.7076147010f * s;
}

// L in 0..1, chroma, hue (radians).
D2D1_COLOR_F Tone(float L, float C, float h) {
  Lab lab{L, C * cosf(h), C * sinf(h)};
  float r, g, b;
  OklabToRgb(lab, r, g, b);
  // Reduce chroma until in gamut (cheap, 6 iterations is plenty for UI colours).
  for (int i = 0; i < 6 && (r < -0.001f || r > 1.001f || g < -0.001f || g > 1.001f || b < -0.001f ||
                            b > 1.001f);
       ++i) {
    C *= 0.85f;
    lab = {L, C * cosf(h), C * sinf(h)};
    OklabToRgb(lab, r, g, b);
  }
  return D2D1::ColorF(Clamp01(LinearToSrgb(Clamp01(r))), Clamp01(LinearToSrgb(Clamp01(g))),
                      Clamp01(LinearToSrgb(Clamp01(b))), 1.0f);
}

Lab SeedLab(unsigned hex) {
  float r = SrgbToLinear(((hex >> 16) & 0xFF) / 255.0f);
  float g = SrgbToLinear(((hex >> 8) & 0xFF) / 255.0f);
  float b = SrgbToLinear((hex & 0xFF) / 255.0f);
  return LinearToOklab(r, g, b);
}

}  // namespace

D2D1_COLOR_F Rgb(unsigned hex, float alpha) {
  return D2D1::ColorF(((hex >> 16) & 0xFF) / 255.0f, ((hex >> 8) & 0xFF) / 255.0f,
                      (hex & 0xFF) / 255.0f, alpha);
}

D2D1_COLOR_F WithAlpha(D2D1_COLOR_F c, float a) {
  c.a = a;
  return c;
}

std::string ToHex(D2D1_COLOR_F c) {
  char buf[8];
  snprintf(buf, sizeof(buf), "#%02X%02X%02X", (int)(Clamp01(c.r) * 255 + 0.5f),
           (int)(Clamp01(c.g) * 255 + 0.5f), (int)(Clamp01(c.b) * 255 + 0.5f));
  return buf;
}

bool IsDarkTheme(const std::string& themeMode) {
  if (themeMode == "dark") return true;
  if (themeMode == "light") return false;
  HKEY key = nullptr;
  DWORD light = 1, size = sizeof(light);
  if (RegOpenKeyExW(HKEY_CURRENT_USER,
                    L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", 0,
                    KEY_READ, &key) == ERROR_SUCCESS) {
    RegQueryValueExW(key, L"AppsUseLightTheme", nullptr, nullptr, reinterpret_cast<LPBYTE>(&light),
                     &size);
    RegCloseKey(key);
  }
  return light == 0;
}

Palette MakePalette(const std::string& seedHex, bool dark) {
  unsigned hex = 0x6750A4;
  if (seedHex.size() == 7 && seedHex[0] == '#') hex = (unsigned)strtoul(seedHex.c_str() + 1, nullptr, 16);
  Lab seed = SeedLab(hex);
  float C = sqrtf(seed.a * seed.a + seed.b * seed.b);
  float h = atan2f(seed.b, seed.a);
  const float Cs = C < 0.02f ? 0.08f : C;

  Palette p;
  p.dark = dark;
  if (!dark) {
    p.primary = Tone(0.45f, std::min(Cs, 0.15f), h);
    p.onPrimary = Tone(0.99f, 0.01f, h);
    p.primaryContainer = Tone(0.90f, Cs * 0.45f, h);
    p.onPrimaryContainer = Tone(0.22f, Cs * 0.4f, h);
    p.secondaryContainer = Tone(0.92f, Cs * 0.25f, h);
    p.onSecondaryContainer = Tone(0.24f, Cs * 0.3f, h);
    p.surface = Tone(0.985f, 0.006f, h);
    p.surfaceDim = Tone(0.90f, 0.01f, h);
    p.surfaceContainer = Tone(0.955f, 0.012f, h);
    p.surfaceContainerHigh = Tone(0.925f, 0.016f, h);
    p.onSurface = Tone(0.13f, 0.02f, h);
    p.onSurfaceVariant = Tone(0.38f, 0.03f, h);
    p.outline = Tone(0.56f, 0.02f, h);
    p.outlineVariant = Tone(0.80f, 0.015f, h);
    p.error = Tone(0.48f, 0.17f, 0.45f);
    p.onError = Tone(0.99f, 0.01f, 0.45f);
    p.scrim = D2D1::ColorF(0, 0, 0, 0.32f);
  } else {
    p.primary = Tone(0.80f, std::min(Cs * 0.9f, 0.13f), h);
    p.onPrimary = Tone(0.20f, Cs * 0.4f, h);
    p.primaryContainer = Tone(0.32f, Cs * 0.5f, h);
    p.onPrimaryContainer = Tone(0.90f, Cs * 0.3f, h);
    p.secondaryContainer = Tone(0.28f, Cs * 0.3f, h);
    p.onSecondaryContainer = Tone(0.90f, Cs * 0.2f, h);
    p.surface = Tone(0.145f, 0.008f, h);
    p.surfaceDim = Tone(0.10f, 0.006f, h);
    p.surfaceContainer = Tone(0.19f, 0.012f, h);
    p.surfaceContainerHigh = Tone(0.23f, 0.016f, h);
    p.onSurface = Tone(0.92f, 0.01f, h);
    p.onSurfaceVariant = Tone(0.78f, 0.02f, h);
    p.outline = Tone(0.56f, 0.02f, h);
    p.outlineVariant = Tone(0.32f, 0.015f, h);
    p.error = Tone(0.72f, 0.15f, 0.45f);
    p.onError = Tone(0.18f, 0.05f, 0.45f);
    p.scrim = D2D1::ColorF(0, 0, 0, 0.5f);
  }
  return p;
}

}  // namespace tw
