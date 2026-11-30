#pragma once
#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>

#include <string>

namespace tw {

struct Palette {
  bool dark = false;
  D2D1_COLOR_F primary{};
  D2D1_COLOR_F onPrimary{};
  D2D1_COLOR_F primaryContainer{};
  D2D1_COLOR_F onPrimaryContainer{};
  D2D1_COLOR_F secondaryContainer{};
  D2D1_COLOR_F onSecondaryContainer{};
  D2D1_COLOR_F surface{};
  D2D1_COLOR_F surfaceDim{};
  D2D1_COLOR_F surfaceContainer{};
  D2D1_COLOR_F surfaceContainerHigh{};
  D2D1_COLOR_F onSurface{};
  D2D1_COLOR_F onSurfaceVariant{};
  D2D1_COLOR_F outline{};
  D2D1_COLOR_F outlineVariant{};
  D2D1_COLOR_F error{};
  D2D1_COLOR_F onError{};
  D2D1_COLOR_F scrim{};
};

// MD3-ish tonal palette generated from a seed colour. Uses OKLCh numerically (fast, stable);
// it is an approximation of HCT, documented in README.
Palette MakePalette(const std::string& seedHex, bool dark);
D2D1_COLOR_F Rgb(unsigned hex, float alpha = 1.0f);
D2D1_COLOR_F WithAlpha(D2D1_COLOR_F c, float a);
std::string ToHex(D2D1_COLOR_F c);
bool IsDarkTheme(const std::string& themeMode);  // uses system setting for "system"

}  // namespace tw
