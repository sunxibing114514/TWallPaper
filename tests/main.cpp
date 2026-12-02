// Unit tests: pure logic only (no window / GPU / MF). Run: build\bin\tw_tests.exe
#include <cstdio>
#include <string>

#include "common/config.h"
#include "common/json.h"
#include "desktop/topology.h"

static int g_failures = 0;

#define CHECK(cond)                                                          \
  do {                                                                       \
    if (!(cond)) {                                                           \
      printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);                 \
      ++g_failures;                                                          \
    }                                                                        \
  } while (0)

static void TestJson() {
  const char* text =
      R"({"schemaVersion":1,"name":"中文","n":-3.5,"arr":[1,2,{"k":true}],"nul":null})";
  tw::Json j;
  std::string err;
  CHECK(tw::Json::Parse(text, j, &err));
  CHECK(j["schemaVersion"].AsInt() == 1);
  CHECK(j["name"].AsString() == "中文");
  CHECK(j["n"].AsDouble() == -3.5);
  CHECK(j["arr"].Size() == 3);
  CHECK(j["arr"][(size_t)2]["k"].AsBool());
  CHECK(j["nul"].IsNull());
  CHECK(!j.Has("missing"));

  std::string dumped = j.Dump(0);
  tw::Json round;
  CHECK(tw::Json::Parse(dumped, round, &err));
  CHECK(round.Dump(0) == dumped);

  tw::Json bad;
  CHECK(!tw::Json::Parse("{\"a\": }", bad, &err));
  CHECK(!tw::Json::Parse("[1,2", bad, &err));
  CHECK(!tw::Json::Parse("{} trailing", bad, &err));
  // JSON has no Infinity: accepting 1e999 let Dump() write "inf", which no parser can read back.
  CHECK(!tw::Json::Parse("{\"a\":1e999}", bad, &err));
  CHECK(tw::Json::Parse("{\"a\":1e308}", bad, &err));
  CHECK(bad["a"].AsDouble() > 1e307);

  tw::Json esc;
  esc = tw::Json::MakeObject();
  esc.Set("s", "a\"b\\c\n");
  tw::Json back;
  CHECK(tw::Json::Parse(esc.Dump(0), back, &err));
  CHECK(back["s"].AsString() == "a\"b\\c\n");
}

static void TestConfig() {
  tw::Config c;
  c.folders.push_back({"f_1", "D:\\Wallpapers", true, true, {}});
  c.Normalize();
  tw::Json j = c.ToJson();
  tw::Config c2 = tw::Config::FromJson(j);
  CHECK(c2.folders.size() == 1);
  CHECK(c2.folders[0].path == "D:\\Wallpapers");
  CHECK(c2.closeUiBehavior == "hide_to_tray");
  CHECK(c2.watchDebounceMs == 800);

  // Clamping.
  c2.watchDebounceMs = 10;
  c2.rotation.intervalSec = 1;
  c2.playback.volume = 3.0;
  c2.Normalize();
  CHECK(c2.watchDebounceMs == 200);
  CHECK(c2.rotation.intervalSec == 5);
  CHECK(c2.playback.volume == 1.0);

  // Patch application (nested by id).
  tw::ConfigStore store;
  store.Mutate([](tw::Config& cfg, void*) {
    cfg.folders.push_back({"f_1", "D:\\A", true, true, {}});
  }, nullptr);
  tw::Json patches = tw::Json::MakeArray();
  tw::Json p = tw::Json::MakeObject();
  tw::Json path = tw::Json::MakeArray();
  path.Push(tw::Json("folders"));
  path.Push(tw::Json("f_1"));
  path.Push(tw::Json("enabled"));
  p.Set("path", path);
  p.Set("value", tw::Json(false));
  patches.Push(p);
  std::string err;
  CHECK(store.ApplyPatch(patches, &err));
  CHECK(store.Snapshot().folders[0].enabled == false);

  // An element that has no overrides yet must be created by the patch, not rejected. This is what
  // makes the per-item switches work for media nobody has disabled before.
  tw::Json p2 = tw::Json::MakeObject();
  tw::Json path2 = tw::Json::MakeArray();
  path2.Push(tw::Json("items"));
  path2.Push(tw::Json("m_new"));
  path2.Push(tw::Json("enabled"));
  p2.Set("path", path2);
  p2.Set("value", tw::Json(false));
  tw::Json patches2 = tw::Json::MakeArray();
  patches2.Push(p2);
  CHECK(store.ApplyPatch(patches2, &err));
  CHECK(store.Snapshot().items.size() == 1);
  if (!store.Snapshot().items.empty()) {
    CHECK(store.Snapshot().items[0].id == "m_new");
    CHECK(store.Snapshot().items[0].enabled == false);
  }

  // Three-level override resolution.
  tw::Config cfg2;
  cfg2.playback.mute = true;
  cfg2.playback.fitMode = "fill";
  cfg2.folders.push_back({"f_1", "D:\\A", true, true, {}});
  cfg2.folders[0].ov.fitMode = "fit";
  cfg2.items.push_back({"m_1", "f_1", true, {}});
  cfg2.items[0].ov.mute = false;
  tw::ConfigStore s2;
  s2.Mutate([](tw::Config& dst, void* src) { dst = *static_cast<tw::Config*>(src); }, &cfg2);
  tw::Effective e = s2.Resolve("f_1", "m_1");
  CHECK(e.fitMode == "fit");   // folder overrides global
  CHECK(e.mute == false);      // item overrides global
}

static void TestTopology() {
  using tw::Topology;
  // Win10: style bit never set.
  CHECK(tw::ClassifyTopology(false, false, false, false) == Topology::Classic);
  CHECK(tw::ClassifyTopology(false, true, true, true) == Topology::Classic);
  // Win11 23H2: classic bits.
  CHECK(tw::ClassifyTopology(false, true, false, false) == Topology::Classic);
  // Win11 24H2: style bit + layered DefView under Progman.
  CHECK(tw::ClassifyTopology(true, true, true, false) == Topology::Raised);
  // Style bit alone must not be trusted.
  CHECK(tw::ClassifyTopology(true, false, false, false) == Topology::Classic);
  CHECK(tw::ClassifyTopology(true, true, false, true) == Topology::Raised);
}

static void TestIds() {
  CHECK(tw::MakeFolderId("D:\\A") == tw::MakeFolderId("d:\\a"));  // case-insensitive
  CHECK(tw::MakeFolderId("D:\\A") != tw::MakeFolderId("D:\\B"));
  CHECK(tw::QualityCapHeight("native") == 0);
  CHECK(tw::QualityCapHeight("1080") == 1080);
  CHECK(tw::NormalizeFitMode("bogus") == "fill");
}

int main() {
  TestJson();
  TestConfig();
  TestTopology();
  TestIds();
  if (g_failures == 0) {
    printf("all tests passed\n");
    return 0;
  }
  printf("%d failure(s)\n", g_failures);
  return 1;
}
