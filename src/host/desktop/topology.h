#pragma once
#include <windows.h>

namespace tw {

enum class Topology { Unknown = 0, Classic, Raised };

struct TopologyProbe {
  Topology topo = Topology::Unknown;
  HWND progman = nullptr;
  HWND defView = nullptr;
  HWND wallpaperWorker = nullptr;  // classic: the WorkerW that paints the wallpaper
  bool norbdHint = false;
  bool defUnderProgman = false;
  bool defLayered = false;
  bool workerChildOfProgman = false;
};

// Pure decision function (unit-testable): style bit alone is never trusted.
Topology ClassifyTopology(bool norbdHint, bool defUnderProgman, bool defLayered,
                          bool workerChildOfProgman);

TopologyProbe ProbeTopology();
const char* TopologyName(Topology t);
bool IsExplorerWindow(HWND hwnd);
// Sends 0x052C with the parameters that actually spawn the wallpaper WorkerW on 19041+,
// then falls back to the legacy (0,0) form. Idempotent.
void NudgeProgman(HWND progman);

}  // namespace tw
