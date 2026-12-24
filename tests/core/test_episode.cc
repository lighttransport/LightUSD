// SPDX-License-Identifier: Apache-2.0
// Unit test for tydra::BuildEpisodeLayer (src/tydra/episode.cc): joint state and drive target time samples, unit
// conversion, floating-base pose samples, layer time metadata, name resolution errors, and a composed re-read.
#include <cmath>
#include <cstdio>
#include <fstream>
#include <string>

#include "load-usd.hh"
#include "stage/stage.hh"
#include "tydra/episode.hh"

namespace {
int g_failures = 0;
void Check(bool ok, const char* what, const std::string& detail = {}) {
  if (!ok) {
    ++g_failures;
    std::fprintf(stderr, "FAIL: %s %s\n", what, detail.c_str());
  }
}
bool Near(double a, double b, double tol = 1e-4) { return std::fabs(a - b) <= tol; }

const char* kRobot = R"(#usda 1.0
(
    defaultPrim = "World"
)
def Xform "World"
{
    def Xform "base" (prepend apiSchemas = ["PhysicsRigidBodyAPI"])
    {
    }
    def Xform "arm" (prepend apiSchemas = ["PhysicsRigidBodyAPI"])
    {
    }
    def PhysicsRevoluteJoint "elbow"
    {
        rel physics:body0 = </World/base>
        rel physics:body1 = </World/arm>
    }
    def PhysicsPrismaticJoint "slide"
    {
    }
}
)";
}  // namespace

int main() {
  using namespace lightusd::tydra;
  {
    std::ofstream f("test_episode_robot.usda", std::ios::binary);
    f << kRobot;
    std::ofstream r("test_episode_root.usda", std::ios::binary);
    r << "#usda 1.0\n(\n    timeCodesPerSecond = 10\n    subLayers = [@./test_episode_layer.usda@, @./test_episode_robot.usda@]\n)\n";
  }
  lightusd::Stage stage;
  std::string warn, err;
  Check(lightusd::LoadUSDComposed("test_episode_robot.usda", &stage, &warn, &err), "load", err);

  const std::string csv =
      "time,elbow,target:elbow,slide,base.tx,base.ty,base.tz,base.qw,base.qx,base.qy,base.qz\n"
      "0,0,0.5,0.0,0,0,1,1,0,0,0\n"
      "0.5,1.5707963,1.0,0.1,1,0,1,2,0,0,0\n"
      "1.0,3.1415927,1.5,0.2,2,0,1,1,0,0,0\n";
  EpisodeOptions opt;
  opt.fps = 10;
  EpisodeResult r;
  Check(BuildEpisodeLayer(stage, csv, opt, &r, &err), "build", err);
  Check(r.frames == 3 && r.channels == 10, "counts");
  Check(Near(r.start_time_code, 0) && Near(r.end_time_code, 10), "time codes are seconds * fps");

  std::ofstream("test_episode_layer.usda", std::ios::binary) << r.layer;
  lightusd::Stage comp;
  Check(lightusd::LoadUSDComposed("test_episode_root.usda", &comp, &warn, &err), "load composed", err);
  const lightusd::UsdPrim elbow = comp.GetPrimAtPath(lightusd::Path("/World/elbow"));
  const std::vector<double> t = elbow.GetTimeSampleTimes("state:angular:physics:position");
  Check(t.size() == 3 && Near(t[1], 5) && Near(t[2], 10), "three joint state samples at time codes", std::to_string(t.size()));
  const lightusd::Value* v = elbow.GetValueAtTime("state:angular:physics:position", 5);
  Check(v && v->as_float() && Near(*v->as_float(), 90.0, 1e-3), "radians written as degrees");
  const lightusd::Value* tg = elbow.GetValueAtTime("drive:angular:physics:targetPosition", 10);
  Check(tg && tg->as_float() && Near(*tg->as_float(), 1.5 * 180.0 / 3.14159265358979, 1e-3), "drive target converted");
  Check(elbow.HasAPI("PhysicsJointStateAPI:angular") && elbow.HasAPI("PhysicsDriveAPI:angular"), "schemas applied");
  const lightusd::UsdPrim slide = comp.GetPrimAtPath(lightusd::Path("/World/slide"));
  const lightusd::Value* sv = slide.GetValueAtTime("state:linear:physics:position", 10);
  Check(sv && sv->as_float() && Near(*sv->as_float(), 0.2), "prismatic stays in meters");
  const lightusd::UsdPrim base = comp.GetPrimAtPath(lightusd::Path("/World/base"));
  Check(base.GetTimeSampleTimes("xformOp:translate").size() == 3 && base.GetTimeSampleTimes("xformOp:orient").size() == 3, "pose samples");
  const lightusd::Value* q = base.GetValueAtTime("xformOp:orient", 5);
  Check(q && q->as_float4() && Near(q->as_float4()[0], 1.0), "quaternion normalized (2,0,0,0 -> 1,0,0,0)");

  // degrees option keeps values; errors
  opt.angles_in_degrees = true;
  Check(BuildEpisodeLayer(stage, "time,elbow\n0,10\n1,20\n", opt, &r, &err) && r.layer.find("10") != std::string::npos, "degrees option");
  Check(!BuildEpisodeLayer(stage, "time,nope\n0,1\n", opt, &r, &err), "unknown column rejected");
  Check(BuildEpisodeLayer(stage, "time,elbow\n1766500000.00,1\n1766500000.03,2\n1766500000.06,3\n", opt, &r, &err) &&
            r.start_time_code < r.end_time_code && r.layer.find("5.2995e+10: ") == std::string::npos, "Unix timestamps stay distinct", r.layer);
  Check(!BuildEpisodeLayer(stage, "time,base.tx,base.tx,base.tx\n0,1,2,3\n", opt, &r, &err) && err.find("repeats") != std::string::npos, "repeated column rejected", err);
  Check(!BuildEpisodeLayer(stage, "time,elbow,/World/elbow\n0,1,2\n", opt, &r, &err), "same joint under two names rejected");
  Check(!BuildEpisodeLayer(stage, "time,elbow\n1,1\n1,2\n", opt, &r, &err), "non-increasing time rejected");
  Check(!BuildEpisodeLayer(stage, "time,elbow\n0,abc\n", opt, &r, &err), "non-numeric rejected");
  Check(!BuildEpisodeLayer(stage, "time,base.tx\n0,1\n", opt, &r, &err), "partial position rejected");
  Check(!BuildEpisodeLayer(stage, "elbow\n0\n", opt, &r, &err), "missing time column rejected");

  std::remove("test_episode_robot.usda");
  std::remove("test_episode_root.usda");
  std::remove("test_episode_layer.usda");
  if (g_failures) {
    std::fprintf(stderr, "%d failure(s)\n", g_failures);
    return 1;
  }
  std::puts("episode tests passed");
  return 0;
}
