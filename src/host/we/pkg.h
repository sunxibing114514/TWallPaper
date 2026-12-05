#pragma once
#include <string>

namespace tw {

struct SceneSource {
  std::string sceneJsonPath;
  std::string assetRoot;
  std::string error;
  bool ok() const { return error.empty() && !sceneJsonPath.empty(); }
};

SceneSource OpenSceneWallpaper(const std::wstring& folder);
bool ReadAssetFile(const std::string& assetRoot, const std::string& relPath, std::string& out);
bool SafeRelPath(const std::string& in, std::string& out);

}