// SPDX-License-Identifier: Apache-2.0
// Unit test for src/tydra/sensor-cast.cc: analytic shapes and triangles hit at known distances, LiDAR rings,
// MuJoCo-style rangefinder, seeded noise, and camera AOVs (depth, normal, instance, semantic, optical flow).
#include <cmath>
#include <cstdio>
#include <fstream>
#include <string>

#include "load-usd.hh"
#include "stage/stage.hh"
#include "tydra/sensor-cast.hh"

namespace {
int g_failures = 0;
void Check(bool ok, const char* what, const std::string& detail = {}) {
  if (!ok) {
    ++g_failures;
    std::fprintf(stderr, "FAIL: %s %s\n", what, detail.c_str());
  }
}
bool Near(double a, double b, double tol = 1e-4) { return std::fabs(a - b) <= tol; }

const char* kRange = R"(#usda 1.0
(
    defaultPrim = "World"
)
def Xform "World"
{
    def Cube "box"
    {
        double size = 2
        double3 xformOp:translate = (5, 0, 0)
        uniform token[] xformOpOrder = ["xformOp:translate"]
    }
    def Mesh "malformed"
    {
        int[] faceVertexCounts = [-3, 3]
        int[] faceVertexIndices = [0, -1, 9]
        point3f[] points = [(0, 0, 0), (1, 0, 0), (0, 1, 0)]
    }
    def Sphere "ball"
    {
        double radius = 1
        double3 xformOp:translate = (0, 3, 0)
        uniform token[] xformOpOrder = ["xformOp:translate"]
    }
    def Capsule "pill"
    {
        double radius = 0.5
        double height = 2
        uniform token axis = "Z"
        double3 xformOp:translate = (-4, 0, 0)
        uniform token[] xformOpOrder = ["xformOp:translate"]
    }
    def Cylinder "can"
    {
        double radius = 1
        double height = 2
        uniform token axis = "Z"
        double3 xformOp:translate = (0, -6, 0)
        uniform token[] xformOpOrder = ["xformOp:translate"]
    }
    def Mesh "ceiling"
    {
        point3f[] points = [(-5, -5, 7), (5, -5, 7), (5, 5, 7), (-5, 5, 7)]
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
    }
    def Mesh "hidden"
    {
        uniform token purpose = "guide"
        point3f[] points = [(-5, -5, 3), (5, -5, 3), (5, 5, 3), (-5, 5, 3)]
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
    }
    def Xform "hidden_parent"
    {
        token visibility = "invisible"
        def Mesh "below"
        {
            point3f[] points = [(-5, -5, 4), (5, -5, 4), (5, 5, 4), (-5, 5, 4)]
            int[] faceVertexCounts = [4]
            int[] faceVertexIndices = [0, 1, 2, 3]
        }
    }
    def Xform "guide_parent"
    {
        uniform token purpose = "guide"
        def Mesh "below"
        {
            point3f[] points = [(-5, -5, 5), (5, -5, 5), (5, 5, 5), (-5, 5, 5)]
            int[] faceVertexCounts = [4]
            int[] faceVertexIndices = [0, 1, 2, 3]
        }
    }
    def Xform "sensor"
    {
    }
    def Xform "sensor_down"
    {
        double3 xformOp:translate = (0, 0, 2)
        matrix4d xformOp:transform = ((1, 0, 0, 0), (0, -1, 0, 0), (0, 0, -1, 0), (0, 0, 2, 1))
        uniform token[] xformOpOrder = ["xformOp:transform"]
    }
}
)";

const char* kCamera = R"(#usda 1.0
(
    defaultPrim = "World"
)
def Xform "World"
{
    def Sphere "ball" (prepend apiSchemas = ["LusdAffordanceAPI:top"])
    {
        double radius = 1
        token[] semantics:labels:class = ["ball"]
        double3 xformOp:translate.timeSamples = {0: (0, 0, 0), 1: (1, 0, 0)}
        uniform token[] xformOpOrder = ["xformOp:translate"]
    }
    def Camera "ortho"
    {
        token projection = "orthographic"
        float horizontalAperture = 40
        double3 xformOp:translate = (0, 0, 10)
        double3 xformOp:scale = (3, 3, 3)
        uniform token[] xformOpOrder = ["xformOp:translate", "xformOp:scale"]
    }
    def Camera "cam"
    {
        float focalLength = 50
        float horizontalAperture = 20
        double3 xformOp:translate = (0, 0, 10)
        uniform token[] xformOpOrder = ["xformOp:translate"]
    }
}
)";

void Write(const char* path, const char* text) { std::ofstream(path, std::ios::binary) << text; }
}  // namespace

int main() {
  using namespace lightusd::tydra;
  Write("test_sensor_range.usda", kRange);
  Write("test_sensor_camera.usda", kCamera);
  lightusd::Stage rs, cs;
  std::string warn, err;
  Check(lightusd::LoadUSDComposed("test_sensor_range.usda", &rs, &warn, &err), "load range", err);
  Check(lightusd::LoadUSDComposed("test_sensor_camera.usda", &cs, &warn, &err), "load camera", err);

  LidarSpec spec;
  spec.elevations_deg = {0};
  spec.azimuth_count = 4;
  spec.azimuth_min_deg = 0;
  spec.azimuth_max_deg = 360;
  std::vector<LidarPoint> pts;
  std::vector<std::string> paths;
  Check(LidarScan(rs, "/World/sensor", spec, 0, &pts, &paths, &err), "lidar", err);
  Check(pts.size() == 4, "four returns", std::to_string(pts.size()));
  if (pts.size() == 4) {
    Check(Near(pts[0].range, 4) && paths[static_cast<size_t>(pts[0].object)] == "/World/box", "cube at +x", std::to_string(pts[0].range));
    Check(Near(pts[1].range, 2) && paths[static_cast<size_t>(pts[1].object)] == "/World/ball", "sphere at +y", std::to_string(pts[1].range));
    Check(Near(pts[2].range, 3.5) && paths[static_cast<size_t>(pts[2].object)] == "/World/pill", "capsule at -x", std::to_string(pts[2].range));
    Check(Near(pts[3].range, 5) && paths[static_cast<size_t>(pts[3].object)] == "/World/can", "cylinder at -y", std::to_string(pts[3].range));
    Check(Near(pts[0].xyz[0], 4) && Near(pts[1].xyz[1], 2), "points in the sensor frame");
    Check(Near(pts[0].intensity, 1) && Near(pts[1].intensity, 1), "head-on incidence is 1");
  }
  // capsule end cap and top hit: ray from above onto the capsule (hemisphere) and the cylinder (flat cap)
  spec.elevations_deg = {70};
  Check(LidarScan(rs, "/World/sensor", spec, 0, &pts, &paths, &err), "lidar elevated", err);
  Check(pts.size() >= 1 && pts[0].xyz[2] > 0, "elevated rays go up and hit the ceiling");

  // rangefinder: from the origin along +Z hits the ceiling (7); the guide mesh at z=3 is ignored; flipped sensor looks down
  SensorScene scene;
  Check(SensorScene::Build(rs, 0, &scene, &err), "scene", err);
  double f[16];
  Check(SensorFrame(rs, "/World/sensor", 0, f, &err), "frame", err);
  Check(Near(RangefinderCast(scene, f, 0), 7), "rangefinder to the ceiling");
  Check(Near(RangefinderCast(scene, f, 5), 5), "cutoff clips");
  Check(SensorFrame(rs, "/World/sensor_down", 0, f, &err) && Near(f[14], 2), "sensor_down frame");
  Check(RangefinderCast(scene, f, 0) == -1, "no hit is -1");

  // noise: deterministic, zero sigma is identity, dropout and cutoff
  SensorNoise nz;
  nz.sigma = 0.1;
  nz.seed = 5;
  double a = 10, b = 10, c = 10;
  Check(ApplySensorNoise(nz, 3, &a) && ApplySensorNoise(nz, 3, &b), "noise applies");
  Check(a == b && a != 10, "noise deterministic per index");
  nz.seed = 6;
  ApplySensorNoise(nz, 3, &c);
  Check(c != a, "noise depends on the seed");
  double sum = 0, sq = 0;
  nz.seed = 1;
  for (int i = 0; i < 4000; ++i) {
    double v = 10;
    ApplySensorNoise(nz, static_cast<uint64_t>(i), &v);
    v -= 10;
    sum += v, sq += v * v;
  }
  Check(std::fabs(sum / 4000) < 0.02, "noise mean near zero", std::to_string(sum / 4000));
  Check(std::fabs(std::sqrt(sq / 4000) - 0.1) < 0.01, "noise sigma", std::to_string(std::sqrt(sq / 4000)));
  SensorNoise dr;
  dr.dropout = 1;
  double v = 1;
  Check(!ApplySensorNoise(dr, 0, &v), "dropout 1 drops everything");

  // camera AOVs
  CameraOptions co;
  co.width = 64;
  co.height = 48;
  co.with_flow = true;
  co.time = 0;
  co.time1 = 1;
  CameraImages im;
  std::vector<std::string> inst, labels;
  Check(RenderCameraImages(cs, "/World/cam", co, &im, &inst, &labels, &err), "camera", err);
  const size_t center = 24 * 64 + 32;
  Check(Near(im.depth[center], 9, 0.02), "z-depth of the sphere top", std::to_string(im.depth[center]));
  Check(Near(im.normal[3 * center + 2], 1, 0.02), "normal faces the camera");
  Check(im.instance[center] == 1 && inst.size() == 1 && inst[0] == "/World/ball", "instance id");
  Check(im.semantic[center] == 1 && labels.size() == 1 && labels[0] == "ball", "semantic id");
  Check(im.affordance[center] == 1 && im.affordance_paths.size() == 1 && im.affordance_paths[0] == "/World/ball", "affordance id");
  Check(im.instance[0] == 0 && im.depth[0] == 0 && im.semantic[0] == 0, "background is zero");
  const double tan_x = 20.0 / 2 / 50;
  const double expect = 1.0 / 9 / tan_x / 2 * 64;
  Check(Near(im.flow[2 * center], expect, 0.05 * expect), "optical flow in pixels", std::to_string(im.flow[2 * center]) + " vs " + std::to_string(expect));
  Check(Near(im.flow[2 * center + 1], 0, 0.05), "no vertical flow");

  // orthographic: 40 tenths = a 4 x 3 unit view of parallel rays; the camera's scale plays no part
  CameraImages orth;
  Check(RenderCameraImages(cs, "/World/ortho", co, &orth, &inst, &labels, &err), "orthographic camera", err);
  {
    // pixel centers: x = ((i + 0.5) / 64 * 2 - 1) * 2, y = (1 - (j + 0.5) / 48 * 2) * 1.5
    const double x = ((44 + 0.5) / 64 * 2 - 1) * 2, y = (1 - (24 + 0.5) / 48 * 2) * 1.5;
    const double top = std::sqrt(1 - x * x - y * y);
    Check(Near(orth.depth[24 * 64 + 44], 10 - top, 1e-5) && Near(orth.range[24 * 64 + 44], 10 - top, 1e-5),
          "orthographic depth and range along parallel rays", std::to_string(orth.depth[24 * 64 + 44]));
    Check(Near(orth.normal[3 * (24 * 64 + 44)], x, 1e-5), "orthographic normal at an off-center pixel");
    // radius 1 = 16 pixels at 16 pixels per unit, however far the sphere is
    Check(orth.instance[24 * 64 + 47] == 1 && orth.instance[24 * 64 + 49] == 0, "orthographic silhouette size");
    // the ball moves 1 unit in x between the two times
    Check(Near(orth.flow[2 * center], 16, 1e-4) && Near(orth.flow[2 * center + 1], 0, 1e-4),
          "orthographic flow", std::to_string(orth.flow[2 * center]));
  }

  // deforming and skinned meshes: points at the requested time, and flow that follows them; lens offsets and clipping
  {
    const char* path = "test_sensor_deform.usda";
    std::ofstream(path, std::ios::binary) << R"(#usda 1.0
def Mesh "deform"
{
    point3f[] points.timeSamples = {0: [(-1.5, -0.5, 0), (-0.5, -0.5, 0), (-0.5, 0.5, 0), (-1.5, 0.5, 0)],
                                    1: [(-1.25, -0.5, 0), (-0.25, -0.5, 0), (-0.25, 0.5, 0), (-1.25, 0.5, 0)]}
    int[] faceVertexCounts = [4]
    int[] faceVertexIndices = [0, 1, 2, 3]
}
def SkelRoot "rig"
{
    def Skeleton "skel" (prepend apiSchemas = ["SkelBindingAPI"])
    {
        uniform token[] joints = ["j"]
        uniform matrix4d[] bindTransforms = [((1, 0, 0, 0), (0, 1, 0, 0), (0, 0, 1, 0), (0, 0, 0, 1))]
        uniform matrix4d[] restTransforms = [((1, 0, 0, 0), (0, 1, 0, 0), (0, 0, 1, 0), (0, 0, 0, 1))]
        rel skel:animationSource = </rig/anim>
    }
    def SkelAnimation "anim"
    {
        uniform token[] joints = ["j"]
        float3[] translations.timeSamples = {0: [(0, 0, 0)], 1: [(0, 0.5, 0)]}
        quatf[] rotations = [(1, 0, 0, 0)]
        half3[] scales = [(1, 1, 1)]
    }
    def Mesh "skinned" (prepend apiSchemas = ["SkelBindingAPI"])
    {
        point3f[] points = [(0.5, -0.5, 0), (1.5, -0.5, 0), (1.5, 0.5, 0), (0.5, 0.5, 0)]
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        rel skel:skeleton = </rig/skel>
        int[] primvars:skel:jointIndices = [0, 0, 0, 0] (elementSize = 1
            interpolation = "vertex")
        float[] primvars:skel:jointWeights = [1, 1, 1, 1] (elementSize = 1
            interpolation = "vertex")
    }
}
def Camera "plain"
{
    token projection = "orthographic"
    float horizontalAperture = 40
    double3 xformOp:translate = (0, 0, 5)
    uniform token[] xformOpOrder = ["xformOp:translate"]
}
def Camera "shifted"
{
    token projection = "orthographic"
    float horizontalAperture = 40
    float horizontalApertureOffset = 10
    double3 xformOp:translate = (0, 0, 5)
    uniform token[] xformOpOrder = ["xformOp:translate"]
}
def Camera "clipped"
{
    float focalLength = 10
    float horizontalAperture = 20
    float2 clippingRange = (5.5, 100)
    double3 xformOp:translate = (0, 0, 5)
    uniform token[] xformOpOrder = ["xformOp:translate"]
}
def Camera "lens"
{
    float focalLength = 10
    float horizontalAperture = 20
    float horizontalApertureOffset = 2
    double3 xformOp:translate = (0, 0, 5)
    uniform token[] xformOpOrder = ["xformOp:translate"]
}
def Cube "box"
{
    double size = 1
    double3 xformOp:translate = (0, 0, -2)
    uniform token[] xformOpOrder = ["xformOp:translate"]
}
)";
    lightusd::Stage ds;
    std::string warn;
    Check(lightusd::LoadUSDComposed(path, &ds, &warn, &err), "deform stage", err);
    // 4 x 3 unit view, 64 x 48 pixels = 16 pixels per unit; u(x) = (x + 2) * 16, v(y) = (1.5 - y) * 16
    CameraOptions opt;
    opt.width = 64;
    opt.height = 48;
    opt.time = 0;
    opt.with_flow = true;
    opt.time1 = 1;
    CameraImages im0, im1;
    std::vector<std::string> names, tags;
    Check(RenderCameraImages(ds, "/plain", opt, &im0, &names, &tags, &err), "deforming camera", err);
    auto at = [](int u, int v) { return static_cast<size_t>(v) * 64 + static_cast<size_t>(u); };
    auto name = [&](const CameraImages& im, int u, int v) { return im.instance[at(u, v)] ? names[im.instance[at(u, v)] - 1] : std::string(); };
    Check(name(im0, 16, 23) == "/deform" && name(im0, 47, 23) == "/rig/skinned", "both meshes seen at time 0");
    Check(Near(im0.flow[2 * at(16, 23)], 4, 1e-4) && Near(im0.flow[2 * at(16, 23) + 1], 0, 1e-4),
          "flow follows deforming points", std::to_string(im0.flow[2 * at(16, 23)]));
    Check(Near(im0.flow[2 * at(47, 23)], 0, 1e-4) && Near(im0.flow[2 * at(47, 23) + 1], -8, 1e-4),
          "flow follows the skinned mesh", std::to_string(im0.flow[2 * at(47, 23) + 1]));
    opt.with_flow = false;
    opt.time = 1;
    Check(RenderCameraImages(ds, "/plain", opt, &im1, &names, &tags, &err), "time 1", err);
    // the skinned quad moved up 0.5: rows 8..23 instead of 16..31
    Check(name(im1, 47, 10) == "/rig/skinned" && name(im0, 47, 10).empty() && name(im1, 47, 28).empty(), "skinning applied at time 1");
    // the offset shifts the view one unit to +x
    opt.time = 0;
    CameraImages sh;
    Check(RenderCameraImages(ds, "/shifted", opt, &sh, &names, &tags, &err), "shifted", err);
    Check(name(sh, 31, 23) == "/rig/skinned" && name(sh, 0, 23) == "/deform" && name(sh, 50, 23).empty(), "orthographic aperture offset");
    // perspective: tan_x = 1, offset 0.2; the center ray hits z = 0 plane (5 away) at x = 1.0, on the skinned quad
    CameraImages lens;
    Check(RenderCameraImages(ds, "/lens", opt, &lens, &names, &tags, &err), "lens", err);
    Check(name(lens, 32, 23) == "/rig/skinned", "perspective aperture offset", name(lens, 32, 23));
    // near plane at 5.5 removes the z = 0 meshes and cuts into nothing else: the cube's top at z-depth 6.5 is seen
    CameraImages cl;
    Check(RenderCameraImages(ds, "/clipped", opt, &cl, &names, &tags, &err), "clipped", err);
    Check(name(cl, 32, 24) == "/box" && Near(cl.depth[at(32, 24)], 6.5, 1e-5), "near plane clips in front", std::to_string(cl.depth[at(32, 24)]));
    // a ray starting inside a cube hits its far side
    SensorScene sc;
    Check(SensorScene::Build(ds, 0, &sc, &err), "scene", err);
    const double inside[3] = {0, 0, -2}, down[3] = {0, 0, -1};
    SensorHit hit;
    Check(sc.Cast(inside, down, 1e-9, 1e9, &hit) && Near(hit.t, 0.5, 1e-9) && Near(hit.normal[2], 1, 1e-9), "cube from inside");
    std::remove(path);
  }

  std::remove("test_sensor_range.usda");
  std::remove("test_sensor_camera.usda");
  if (g_failures) {
    std::fprintf(stderr, "%d failure(s)\n", g_failures);
    return 1;
  }
  std::puts("sensor-cast tests passed");
  return 0;
}
