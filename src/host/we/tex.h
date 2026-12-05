#pragma once
#include <string>

#include "render/d3d.h"

namespace tw {

bool DecodeTex(const std::string& bytes, D3dDevice& d3d, Texture2DRes& out, std::string* err);

}