/// Schema tests for the next library.
/// Tests detection functions (IsMesh, IsCamera, etc.) and data getters.

#include <map>
#include "schema/geom-mesh.hh"
#include "schema/geom-boundable.hh"
#include "schema/physics-resolve.hh"
#include "schema/usd-render.hh"
#include "schema/geom-point-instancer.hh"
#include "schema/geom-xform.hh"
#include "schema/color-space.hh"
#include "schema/usd-geom-camera.hh"
#include "schema/usd-lux.hh"
#include "schema/usd-shade.hh"
#include "layer/layer.hh"
#include "load-usd.hh"
#include "reader/usda-reader.hh"
#include "stage/stage.hh"
#include "types/interpolation.hh"
#include "types/value.hh"
#include <cstdio>
#include <cassert>
#include <string>
#include <vector>
#include <cmath>

using namespace lightusd;

static int test_count = 0;
static int pass_count = 0;

#define TEST(name) do { printf("  %s ... ", name); test_count++; } while(0)
#define PASS() do { pass_count++; printf("PASS\n"); } while(0)
#define FAIL(msg) do { printf("FAIL: %s\n", msg); } while(0)

static Stage MakeTestStage() {
  StageBuilder sb;
  sb.SetDefaultPrim("Test");
  sb.SetUpAxis("Y");

  auto& layer = sb.GetLayerBuilder();

  // Xform
  layer.begin_prim("Test", "Xform");
  layer.add_property("visibility", Value::MakeToken("inherited"));
  layer.end_prim();

  // Mesh
  layer.begin_prim("TestMesh", "Mesh");
  std::vector<float> pts = {-1,-1,-1, 1,-1,-1, 1,1,-1, -1,1,-1,
                            -1,-1, 1, 1,-1, 1, 1,1, 1, -1,1, 1};
  layer.add_property("points", Value::MakeFloat3Array(pts));
  layer.add_property("faceVertexCounts", Value::MakeIntArray({4,4,4,4,4,4}));
  layer.end_prim();

  // PointInstancer
  layer.begin_prim("Inst", "PointInstancer");
  layer.add_relationship("prototypes", Path("/TestMesh"));
  layer.add_property("protoIndices", Value::MakeIntArray({0, 0}));
  layer.add_property("positions", Value::MakeFloat3Array({0, 0, 0, 2, 0, 0}));
  layer.add_property("orientations",
                     Value::MakeFloatCompArray({1, 0, 0, 0, 1, 0, 0, 0},
                                               TypeId::Quatf, 4));
  layer.add_property("scales", Value::MakeFloat3Array({1, 1, 1, 2, 2, 2}));
  layer.add_property("velocities", Value::MakeFloat3Array({0, 0, 1, 0, 0, 2}));
  layer.add_property("angularVelocities",
                     Value::MakeFloat3Array({0, 1, 0, 0, 2, 0}));
  layer.add_property("ids", Value::MakeInt64Array({100, 101}));
  layer.add_property("invisibleIds", Value::MakeInt64Array({101}));
  layer.end_prim();

  // Camera
  layer.begin_prim("TestCam", "Camera");
  layer.add_property("focalLength", Value(50.0));
  layer.end_prim();

  // SphereLight
  layer.begin_prim("TestLight", "SphereLight");
  layer.add_property("intensity", Value(100.0f));
  layer.end_prim();

  // Material
  layer.begin_prim("TestMat", "Material");
  layer.end_prim();

  // Shader
  layer.begin_prim("TestShader", "Shader");
  layer.add_property("info:id", Value::MakeToken("UsdPreviewSurface"));
  layer.end_prim();

  layer.finalize();
  return sb.Build();
}

void test_mesh_schema() {
  TEST("IsMesh");
  auto stage = MakeTestStage();
  auto prim = stage.GetPrimAtPath("/TestMesh");
  if (!prim.IsValid()) { FAIL("prim not found"); return; }
  if (!IsMesh(prim)) { FAIL("expected Mesh"); return; }
  UsdGeomMesh mesh(prim);
  assert(mesh.IsValid());
  assert(mesh.GetFaceCount() == 6);
  assert(mesh.GetPointCount() == 8);
  PASS();
}

// Regression: schema accessors on a prim missing the queried arrays must
// return empty/safe values (the interned PropNameId lookup pass uses
// GetPropNameTable().find() for some names, which yields an invalid id when
// the property was never registered; every accessor must no-op on that).
void test_mesh_schema_missing_arrays() {
  TEST("Mesh getters on missing arrays");
  {
    StageBuilder sb;
    sb.SetDefaultPrim("Test");
    auto& layer = sb.GetLayerBuilder();

    // A Mesh with topology but no points/normals/UVs/extent/subdivisionScheme.
    layer.begin_prim("BareMesh", "Mesh");
    layer.add_property("faceVertexCounts", Value::MakeIntArray({4, 4}));
    layer.add_property("faceVertexIndices", Value::MakeIntArray({0, 1, 2, 3, 4, 5, 6, 7}));
    layer.end_prim();

    layer.finalize();
    Stage stage = sb.Build();
    auto prim = stage.GetPrimAtPath("/BareMesh");
    if (!prim.IsValid()) { FAIL("prim not found"); return; }

    UsdGeomMesh mesh(prim);
    assert(mesh.IsValid());
    assert(mesh.GetFaceCount() == 2 && "faceVertexCounts must still resolve");
    assert(mesh.GetFaceVertexIndices().size() == 8);
    assert(mesh.GetPointCount() == 0 && "missing points -> 0");
    assert(mesh.GetPoints().empty());
    std::vector<float> xv, yv, zv;
    assert(!mesh.GetPoints(xv, yv, zv) && "missing points -> false");
    assert(mesh.GetNormals().empty());
    assert(!mesh.HasNormals());
    float mn[3] = {0, 0, 0}, mx[3] = {0, 0, 0};
    assert(!mesh.GetExtent(mn, mx) && "missing extent -> false");
    assert(mesh.GetUVs().empty() && "missing primvars:st/uv -> empty");
    assert(!mesh.HasUVs());
    assert(mesh.GetUVIndices().empty());
    assert(mesh.GetSubdivisionScheme() == "catmullClark" &&
           "missing subdivisionScheme -> schema fallback");
    assert(mesh.GetPointsAtTimecode(0.0).empty());
    assert(!mesh.HasAnimatedPoints());
    assert(mesh.GetPointsTimeSamples().empty());
  }

  // A Mesh with an authored default point value still resolves through the
  // interned-id path.
  {
    StageBuilder sb;
    sb.SetDefaultPrim("Test");
    auto& layer = sb.GetLayerBuilder();
    layer.begin_prim("PointMesh", "Mesh");
    std::vector<float> pts = {0, 0, 0, 1, 0, 0, 0, 1, 0};
    layer.add_property("points", Value::MakeFloat3Array(pts));
    layer.end_prim();
    layer.finalize();
    Stage stage2 = sb.Build();
    auto p2 = stage2.GetPrimAtPath("/PointMesh");
    if (!p2.IsValid()) { FAIL("PointMesh not found"); return; }
    UsdGeomMesh mesh2(p2);
    assert(mesh2.GetPointCount() == 3 && "authored points must resolve");
    assert(mesh2.GetPoints().size() == 9);
  }

  PASS();
}

void test_xform_schema() {
  TEST("IsXform");
  auto stage = MakeTestStage();
  auto prim = stage.GetPrimAtPath("/Test");
  if (!prim.IsValid()) { FAIL("prim not found"); return; }
  if (!IsXform(prim)) { FAIL("expected Xform"); return; }
  PASS();
}

void test_point_instancer_schema() {
  TEST("IsPointInstancer");
  auto stage = MakeTestStage();
  auto prim = stage.GetPrimAtPath("/Inst");
  if (!prim.IsValid()) { FAIL("prim not found"); return; }
  if (!IsPointInstancer(prim)) { FAIL("expected PointInstancer"); return; }
  UsdGeomPointInstancer pi(prim);
  assert(pi.IsValid());
  assert(pi.GetPrototypes().size() == 1);
  assert(pi.GetPrototypes()[0].str() == "/TestMesh");
  assert(pi.GetInstanceCount() == 2);
  assert(pi.GetProtoIndices() == std::vector<int32_t>({0, 0}));
  assert(pi.GetPositions() == std::vector<float>({0, 0, 0, 2, 0, 0}));
  assert(pi.GetScales() == std::vector<float>({1, 1, 1, 2, 2, 2}));
  assert(pi.GetVelocities() == std::vector<float>({0, 0, 1, 0, 0, 2}));
  assert(pi.GetAngularVelocities() ==
         std::vector<float>({0, 1, 0, 0, 2, 0}));
  assert(pi.GetIds() == std::vector<int64_t>({100, 101}));
  assert(pi.GetInvisibleIds() == std::vector<int64_t>({101}));
  std::string reason;
  assert(pi.HasValidInstanceArrays(0.0, &reason));
  assert(reason.empty());
  std::vector<PointInstancerTransform> transforms = pi.ComputeInstanceTransforms();
  assert(transforms.size() == 2);
  assert(transforms[0].matrix[12] == 0.0);
  assert(transforms[1].matrix[0] == 2.0);
  assert(transforms[1].matrix[12] == 2.0);

  // ComputeMaskAtTime: instance 0 (id 100) visible, instance 1 (id 101) is in
  // invisibleIds. Use explicit FAIL (assert is compiled out under NDEBUG).
  std::vector<bool> mask = pi.ComputeMaskAtTime();
  if (mask.size() != 2) { FAIL("mask size"); return; }
  if (!mask[0] || mask[1]) { FAIL("invisibleId not masked"); return; }

  auto all = GetAllPointInstancers(stage);
  assert(all.size() == 1);

  StageBuilder bad_sb;
  auto& bad_layer = bad_sb.GetLayerBuilder();
  bad_layer.begin_prim("Proto", "Mesh");
  bad_layer.end_prim();
  bad_layer.begin_prim("BadInst", "PointInstancer");
  bad_layer.add_relationship("prototypes", Path("/Proto"));
  bad_layer.add_property("protoIndices", Value::MakeIntArray({0, 0}));
  bad_layer.add_property("positions", Value::MakeFloat3Array({0, 0, 0, 1, 0, 0}));
  bad_layer.add_property("velocities", Value::MakeFloat3Array({0, 0, 1}));
  bad_layer.end_prim();
  bad_layer.finalize();
  Stage bad_stage = bad_sb.Build();
  UsdGeomPointInstancer bad_pi(bad_stage.GetPrimAtPath("/BadInst"));
  assert(!bad_pi.HasValidInstanceArrays(0.0, &reason));
  assert(reason == "velocities size does not match protoIndices");
  PASS();
}

// Regression: PointInstancer getters previously read time samples HELD
// (GetValueAtTime only), so animated positions/scales snapped to the
// earlier key. They must linearly interpolate between samples like the
// tydra render-extract path.
void test_point_instancer_interpolation() {
  TEST("PointInstancerInterpolation");
  StageBuilder sb;
  auto& layer = sb.GetLayerBuilder();
  layer.begin_prim("Proto", "Mesh");
  layer.end_prim();
  layer.begin_prim("Anim", "PointInstancer");
  layer.add_relationship("prototypes", Path("/Proto"));
  layer.add_property("protoIndices", Value::MakeIntArray({0}));
  layer.add_property("positions", Value::MakeFloat3Array({99, 0, 0}));
  layer.add_time_sample("protoIndices", 0.0, Value::MakeIntArray({0}));
  layer.add_time_sample("protoIndices", 20.0, Value::MakeIntArray({0, 0}));
  layer.add_time_sample("protoIndices", 30.0, Value::MakeIntArray({}));
  layer.add_time_sample("protoIndices", 40.0, Value::MakeIntArray({}));
  layer.add_time_sample("positions", 0.0,
                        Value::MakeFloat3Array({0, 0, 0}));
  layer.add_time_sample("positions", 10.0,
                        Value::MakeFloat3Array({4, 0, 0}));
  layer.add_time_sample("positions", 20.0,
                        Value::MakeFloat3Array({4, 0, 0, 8, 0, 0}));
  layer.add_time_sample("positions", 30.0, Value::MakeFloat3Array({}));
  layer.add_time_sample("positions", 40.0, Value::MakeFloat3Array({4, 0, 0}));
  layer.add_time_sample("positions", 50.0, Value::MakeBlock());
  layer.add_time_sample("positions", 60.0, Value::MakeFloat3Array({6, 0, 0}));
  layer.add_time_sample("scales", 0.0, Value::MakeFloat3Array({1, 1, 1}));
  layer.add_time_sample("scales", 10.0, Value::MakeFloat3Array({3, 3, 3}));
  layer.add_time_sample("scales", 20.0, Value::MakeFloat3Array({3, 3, 3, 2, 2, 2}));
  layer.add_time_sample("scales", 30.0, Value::MakeFloat3Array({}));
  layer.end_prim();
  layer.finalize();
  Stage stage = sb.Build();
  UsdGeomPointInstancer pi(stage.GetPrimAtPath("/Anim"));
  if (!pi.IsValid()) { FAIL("prim not found"); return; }

  // Exact sample times.
  if (pi.GetPositions(0.0) != std::vector<float>({0, 0, 0})) {
    FAIL("positions at t=0");
    return;
  }
  if (pi.GetPositions(10.0) != std::vector<float>({4, 0, 0})) {
    FAIL("positions at t=10");
    return;
  }
  // Midpoint must interpolate, not snap to the earlier key.
  if (pi.GetPositions(5.0) != std::vector<float>({2, 0, 0})) {
    FAIL("positions at t=5 not interpolated");
    return;
  }
  if (pi.GetScales(5.0) != std::vector<float>({2, 2, 2})) {
    FAIL("scales at t=5 not interpolated");
    return;
  }
  // Interpolated transforms flow through ComputeInstanceTransforms too.
  std::vector<PointInstancerTransform> xf = pi.ComputeInstanceTransforms(5.0);
  if (xf.size() != 1 || xf[0].matrix[12] != 2.0 || xf[0].matrix[0] != 2.0) {
    FAIL("interpolated instance transform");
    return;
  }
  xf = pi.ComputeInstanceTransforms(20.0);
  if (!pi.HasValidInstanceArrays(20.0) || xf.size() != 2 ||
      xf[1].matrix[12] != 8.0 || xf[1].matrix[0] != 2.0) {
    FAIL("instance transform after topology grows");
    return;
  }
  if (!pi.HasValidInstanceArrays(30.0) || pi.GetInstanceCount(30.0) != 0 ||
      !pi.ComputeInstanceTransforms(30.0).empty()) {
    FAIL("empty instance frame");
    return;
  }
  if (pi.HasValidInstanceArrays(40.0) || pi.GetInstanceCount(40.0) != 0) {
    FAIL("empty prototype indices with nonempty positions");
    return;
  }
  if (pi.GetPositions(45.0) != std::vector<float>({4, 0, 0}) ||
      !pi.GetPositions(50.0).empty() || !pi.GetPositions(55.0).empty() ||
      pi.GetPositions(60.0) != std::vector<float>({6, 0, 0})) {
    FAIL("blocked positions leaked a default or affected the preceding interval");
    return;
  }
  const std::vector<std::pair<double, Value>> samples = {
      {40.0, Value::MakeFloat3Array({4, 0, 0})},
      {50.0, Value::MakeBlock()},
      {60.0, Value::MakeFloat3Array({6, 0, 0})}};
  const auto before_block = TimeInterpolator::Interpolate(samples, 45.0);
  const auto after_block = TimeInterpolator::Interpolate(samples, 55.0);
  if (!before_block.success || before_block.blocked || before_block.interpolated ||
      !after_block.blocked || after_block.success) {
    FAIL("direct time sample interpolation disagrees with a blocked interval");
    return;
  }
  PASS();
}

void test_point_instancer_orientation_precision() {
  TEST("PointInstancerOrientationPrecision");
  const auto loaded = LoadUSDAFromString(R"usd(#usda 1.0
def Xform "Proto" {}
def PointInstancer "Preferred" {
    rel prototypes = </Proto>
    int[] protoIndices = [0]
    point3f[] positions = [(0,0,0)]
    quath[] orientations = [(0,1,0,0)]
    quatf[] orientationsf.timeSamples = {1: [(0,0,0,1)], 2: []}
}
def PointInstancer "Fallback" {
    rel prototypes = </Proto>
    int[] protoIndices = [0]
    point3f[] positions = [(0,0,0)]
    quath[] orientations = [(0,1,0,0)]
    quatf[] orientationsf = [(0,0,0,1)]
    quatf[] orientationsf.timeSamples = {1: [], 2: [(0,0,0,1)]}
}
def PointInstancer "Invalid" {
    rel prototypes = </Proto>
    int[] protoIndices = [0,0]
    point3f[] positions = [(2,0,0),(3,0,0)]
    float3[] scales = [(2,2,2),(2,2,2)]
    quatf[] orientationsf = [(1,inf,0,0),(nan,1,0,0)]
}
)usd");
  if (!loaded.success) { FAIL("failed to load orientation scene"); return; }
  const UsdGeomPointInstancer preferred(loaded.stage.GetPrimAtPath("/Preferred"));
  const UsdGeomPointInstancer fallback(loaded.stage.GetPrimAtPath("/Fallback"));
  const auto z_rotation = preferred.ComputeInstanceTransforms(1.0);
  const auto identity = preferred.ComputeInstanceTransforms(2.0);
  const auto x_rotation = fallback.ComputeInstanceTransforms(2.0);
  if (z_rotation.size() != 1 || z_rotation[0].matrix[0] != -1.0 ||
      identity.size() != 1 || identity[0].matrix[0] != 1.0 ||
      x_rotation.size() != 1 || x_rotation[0].matrix[5] != -1.0 ||
      fallback.GetOrientations(2.0) != std::vector<float>({0, 1, 0, 0})) {
    FAIL("unexpected selected orientation");
    return;
  }
  const UsdGeomPointInstancer invalid(loaded.stage.GetPrimAtPath("/Invalid"));
  const auto recovered = invalid.ComputeInstanceTransforms();
  if (recovered.size() != 2) { FAIL("missing recovered transforms"); return; }
  for (size_t i = 0; i < recovered.size(); ++i) {
    const auto& matrix = recovered[i].matrix;
    const double expected[16] = {2,0,0,0, 0,2,0,0, 0,0,2,0, 2.0 + i,0,0,1};
    for (size_t lane = 0; lane < 16; ++lane) {
      if (matrix[lane] != expected[lane]) {
        FAIL("invalid quaternion contaminated the transform");
        return;
      }
    }
  }
  PASS();
}

// Regression: ComposeTRS wrote the rotation*scale block row-major while
// consumers (and Gf) read m[c * 4 + r], so instance rotations were inverted and
// non-uniform scales hit the wrong axes. Also covers UsdGeomPointInstancer
// motion: velocities/accelerations/angularVelocities extrapolate from the
// lower bracketing sample (verified against OpenUSD by usdspec-conformance
// tests/next/test-domain-geom-runtime.py).
void test_point_instancer_layout_and_motion() {
  TEST("PointInstancerLayoutAndMotion");
  const auto loaded = LoadUSDAFromString(R"usd(#usda 1.0
(
    timeCodesPerSecond = 24
)
def Xform "Proto" {}
def PointInstancer "Layout" {
    rel prototypes = </Proto>
    int[] protoIndices = [0]
    point3f[] positions = [(-1,0,0.5)]
    quath[] orientations = [(0,0,1,0)]
    float3[] scales = [(2,0.5,1)]
}
def PointInstancer "Motion" {
    rel prototypes = </Proto>
    int[] protoIndices = [0]
    point3f[] positions.timeSamples = {0: [(0,0,0)], 24: [(24,0,0)]}
    vector3f[] velocities.timeSamples = {0: [(48,0,0)], 24: [(48,0,0)]}
    vector3f[] accelerations.timeSamples = {0: [(0,-8,0)]}
    quatf[] orientationsf.timeSamples = {0: [(1,0,0,0)]}
    vector3f[] angularVelocities.timeSamples = {0: [(0,0,90)]}
}
)usd");
  if (!loaded.success) { FAIL("failed to load instancer scene"); return; }
  // 180 degrees about y, scale (2, 0.5, 1): Gf layout rows are S * R.
  const auto layout =
      UsdGeomPointInstancer(loaded.stage.GetPrimAtPath("/Layout")).ComputeInstanceTransforms();
  const double want[16] = {-2,0,0,0, 0,0.5,0,0, 0,0,-1,0, -1,0,0.5,1};
  if (layout.size() != 1) { FAIL("missing layout transform"); return; }
  for (int k = 0; k < 16; ++k) {
    if (std::fabs(layout[0].matrix[k] - want[k]) > 1e-9) {
      FAIL("instance matrix is not in Gf layout");
      return;
    }
  }
  // t = 12: dt = 0.5 s from the t = 0 sample: x = 48 * 0.5 = 24 (not the
  // interpolated 12), y = -8 * 0.25 / 2 = -1, and 45 degrees about z.
  const auto motion =
      UsdGeomPointInstancer(loaded.stage.GetPrimAtPath("/Motion")).ComputeInstanceTransforms(12.0);
  const double c = std::sqrt(0.5);
  if (motion.size() != 1 || std::fabs(motion[0].matrix[12] - 24.0) > 1e-5 ||
      std::fabs(motion[0].matrix[13] + 1.0) > 1e-5 ||
      std::fabs(motion[0].matrix[0] - c) > 1e-6 ||
      std::fabs(motion[0].matrix[1] - c) > 1e-6 ||
      std::fabs(motion[0].matrix[4] + c) > 1e-6) {
    FAIL("velocity/angular velocity motion");
    return;
  }
  PASS();
}

// UsdGeomBoundable::ComputeExtentFromPlugins rules (checked against OpenUSD
// and the Lean GeomRuntime model by usdspec-conformance
// test-domain-geom-runtime.py).
void test_compute_extent() {
  TEST("ComputeExtent");
  const auto loaded = LoadUSDAFromString(R"usd(#usda 1.0
def Cube "C" {}
def Capsule "Cap" {
    double height = 2
    double radius = 0.25
    uniform token axis = "Y"
}
def Points "P" {
    point3f[] points = [(0,0,0),(2,1,0)]
    float[] widths = [0.5, 1]
}
def Points "Constant" {
    point3f[] points = [(0,0,0),(2,1,0)]
    float[] widths = [1] (interpolation = "constant")
}
def BasisCurves "Curves" {
    int[] curveVertexCounts = [2]
    point3f[] points = [(0,0,0),(1,0,0)]
    float[] widths = [0.25, 0.5]
}
def Cylinder "Bad" {
    uniform token axis = "W"
}
)usd");
  if (!loaded.success) { FAIL("failed to load extent scene"); return; }
  auto extent = [&](const char* path, const double want[6]) {
    double e[6];
    if (!ComputeExtent(loaded.stage.GetPrimAtPath(path), 0.0, e)) return false;
    for (int k = 0; k < 6; ++k) if (std::fabs(e[k] - want[k]) > 1e-6) return false;
    return true;
  };
  const double cube[6] = {-1, -1, -1, 1, 1, 1};
  const double cap[6] = {-0.25, -1.25, -0.25, 0.25, 1.25, 0.25};
  const double pts[6] = {-0.25, -0.25, -0.5, 2.5, 1.5, 0.5};
  const double crv[6] = {-0.25, -0.25, -0.25, 1.25, 0.25, 0.25};
  double scratch[6];
  if (!extent("/C", cube) || !extent("/Cap", cap) || !extent("/P", pts) ||
      !extent("/Curves", crv) ||
      ComputeExtent(loaded.stage.GetPrimAtPath("/Constant"), 0.0, scratch) ||
      ComputeExtent(loaded.stage.GetPrimAtPath("/Bad"), 0.0, scratch)) {
    FAIL("unexpected computed extent");
    return;
  }
  PASS();
}

// UsdPhysics ownership resolution (OpenUSD parser parity; see
// usdspec-conformance test-domain-physics-runtime.py and PhysicsResolve.lean).
void test_resolve_physics() {
  TEST("ResolvePhysics");
  const auto loaded = LoadUSDAFromString(R"usd(#usda 1.0
(
    metersPerUnit = 0.01
    upAxis = "Z"
)
def PhysicsScene "S" {
    float physics:gravityMagnitude = -1
}
def Xform "On" (prepend apiSchemas = ["PhysicsRigidBodyAPI"]) {
    def Xform "Off" (prepend apiSchemas = ["PhysicsRigidBodyAPI"]) {
        bool physics:rigidBodyEnabled = 0
        def Cube "Col" (prepend apiSchemas = ["PhysicsCollisionAPI"]) {}
    }
}
def PhysicsFixedJoint "J" {
    rel physics:body0 = </On/Off/Col>
}
def PhysicsFixedJoint "JMissing" {
    rel physics:body0 = </Nope>
}
def Xform "Geo" {
    over "OnlyOver" {}
}
def PhysicsFixedJoint "JOver" {
    rel physics:body0 = </Geo/OnlyOver>
}
def PhysicsFixedJoint "JAnchor" {
}
def PhysicsCollisionGroup "G" {
}
)usd");
  if (!loaded.success) { FAIL("failed to load physics scene"); return; }
  const ResolvedPhysics r = ResolvePhysics(loaded.stage);
  if (r.scenes.size() != 1 || std::fabs(r.scenes[0].gravity_magnitude - 981.0f) > 1e-3f ||
      r.scenes[0].gravity_direction[2] != -1.0f || r.colliders.size() != 1 ||
      r.colliders[0].rigid_body != "/On" || r.joints.size() != 4 ||
      r.joints[0].body0 != "/On" || r.collision_groups.size() != 1 ||
      r.collision_groups[0].invert_filtered_groups) {
    FAIL("unexpected resolved physics");
    return;
  }
  // A dangling or over-only target resolves to the same empty body as no target
  // (OpenUSD parity: a world anchor) but is flagged as unresolved.
  std::map<std::string, const ResolvedPhysics::Joint*> joint;
  for (const auto& j : r.joints) joint[j.path] = &j;
  const auto* ok = joint["/J"];
  const auto* missing = joint["/JMissing"];
  const auto* over = joint["/JOver"];
  const auto* anchor = joint["/JAnchor"];
  if (!ok || !missing || !over || !anchor || ok->target0_unresolved ||
      !missing->target0_unresolved || !over->target0_unresolved || anchor->target0_unresolved ||
      !missing->body0.empty() || !over->body0.empty() || !anchor->body0.empty() ||
      missing->rel0 != "/Nope") {
    FAIL("unresolved joint targets were not flagged");
    return;
  }
  PASS();
}

// Physics under native instances (children come from the prototype) must be
// resolved at every instance path, not only at the prototype.
void test_resolve_physics_instances() {
  TEST("ResolvePhysics (native instances)");
  auto loaded = LoadUSDAFromString(R"usd(#usda 1.0
def Xform "Proto" (
    prepend apiSchemas = ["PhysicsRigidBodyAPI"]
) {
    def Cube "Col" (
        prepend apiSchemas = ["PhysicsCollisionAPI"]
    ) {}
}
def Xform "A" (
    instanceable = true
    references = </Proto>
) {}
def Xform "B" (
    instanceable = true
    references = </Proto>
) {}
)usd");
  if (!loaded.success) { FAIL("failed to load instanced physics scene"); return; }
  // Resolve the internal references as native instances (same policy as the C API loader).
  pcp::CompositionOptions co;
  co.flatten_instances = true;
  co.instance_flatten_mode = pcp::InstanceFlattenMode::Holder;
  std::string warn, err;
  if (!ComposeLoadedStage(&loaded.stage, &warn, &err, &co, "<memory>")) {
    FAIL(("composition failed: " + err).c_str());
    return;
  }
  const ResolvedPhysics r = ResolvePhysics(loaded.stage);
  std::map<std::string, std::string> body_of;  // collider path -> body
  for (const auto& c : r.colliders) body_of[c.path] = c.rigid_body;
  if (r.bodies.size() != 3 || body_of.size() != 3 || body_of["/Proto/Col"] != "/Proto" ||
      body_of["/A/Col"] != "/A" || body_of["/B/Col"] != "/B") {
    FAIL("colliders/bodies under native instances were not resolved");
    return;
  }
  PASS();
}

// UsdRenderComputeSpec parity (usdspec-conformance test-domain-render-runtime).
void test_compute_render_spec() {
  TEST("ComputeRenderSpec");
  const auto loaded = LoadUSDAFromString(R"usd(#usda 1.0
def Camera "Cam" {
    float horizontalAperture = 36
    float verticalAperture = 12
}
def RenderSettings "S" {
    rel camera = </Cam>
    int2 resolution = (800, 600)
    bool instantaneousShutter = 1
    rel products = [</P>, </NoCam>]
}
def RenderProduct "P" {
    uniform token aspectRatioConformPolicy = "adjustApertureWidth"
}
def RenderProduct "NoCam" {
    rel camera = </Missing>
}
)usd");
  if (!loaded.success) { FAIL("failed to load render scene"); return; }
  RenderSpec spec;
  if (!ComputeRenderSpec(loaded.stage, loaded.stage.GetPrimAtPath("/S"), &spec) ||
      spec.products.size() != 1 || spec.products[0].resolution[0] != 800 ||
      std::fabs(spec.products[0].aperture[0] - 16.0f) > 1e-4f ||
      !spec.products[0].disable_motion_blur) {
    FAIL("unexpected render spec");
    return;
  }
  PASS();
}

// Regression: GetPointsAtTimecode / GetTranslationAtTimecode (formerly
// *AtTime) sampled held-only; they must interpolate between samples.
void test_mesh_xform_timecode_interpolation() {
  TEST("MeshXformTimecodeInterpolation");
  StageBuilder sb;
  auto& layer = sb.GetLayerBuilder();
  layer.begin_prim("AnimMesh", "Mesh");
  layer.add_time_sample("points", 0.0, Value::MakeFloat3Array({0, 0, 0}));
  layer.add_time_sample("points", 10.0, Value::MakeFloat3Array({4, 2, 0}));
  layer.end_prim();
  layer.begin_prim("AnimXf", "Xform");
  layer.add_property("xformOpOrder",
                     Value::MakeTokenArray({"xformOp:translate"}));
  layer.add_time_sample("xformOp:translate", 0.0,
                        Value::MakeFloat3(0, 0, 0));
  layer.add_time_sample("xformOp:translate", 10.0,
                        Value::MakeFloat3(4, 0, 8));
  layer.end_prim();
  layer.finalize();
  Stage stage = sb.Build();

  UsdGeomMesh mesh(stage.GetPrimAtPath("/AnimMesh"));
  if (!mesh.IsValid()) { FAIL("mesh prim not found"); return; }
  if (mesh.GetPointsAtTimecode(0.0) != std::vector<float>({0, 0, 0})) {
    FAIL("points at t=0");
    return;
  }
  if (mesh.GetPointsAtTimecode(5.0) != std::vector<float>({2, 1, 0})) {
    FAIL("points at t=5 not interpolated");
    return;
  }
  if (mesh.GetPointsAtTimecode(20.0) != std::vector<float>({4, 2, 0})) {
    FAIL("points past last sample not held");
    return;
  }

  UsdGeomXform xf(stage.GetPrimAtPath("/AnimXf"));
  if (!xf.IsValid()) { FAIL("xform prim not found"); return; }
  float x = -1, y = -1, z = -1;
  if (!xf.GetTranslationAtTimecode(5.0, &x, &y, &z)) {
    FAIL("translation read failed");
    return;
  }
  if (x != 2.0f || y != 0.0f || z != 4.0f) {
    FAIL("translation at t=5 not interpolated");
    return;
  }
  PASS();
}

void test_camera_schema() {
  TEST("IsCamera");
  auto stage = MakeTestStage();
  auto prim = stage.GetPrimAtPath("/TestCam");
  if (!prim.IsValid()) { FAIL("prim not found"); return; }
  if (!IsCamera(prim)) { FAIL("expected Camera"); return; }
  CameraData data;
  if (!GetCameraData(stage, prim, &data)) { FAIL("GetCameraData"); return; }
  PASS();
}

void test_light_schema() {
  TEST("IsLight");
  auto stage = MakeTestStage();
  auto prim = stage.GetPrimAtPath("/TestLight");
  if (!prim.IsValid()) { FAIL("prim not found"); return; }
  auto lt = GetLightType(prim);
  if (lt != LightType::SphereLight) { FAIL("expected SphereLight"); return; }
  LightData data;
  if (!GetLightData(stage, prim, &data)) { FAIL("GetLightData"); return; }

  StageBuilder distant_builder;
  LayerBuilder& layer = distant_builder.GetLayerBuilder();
  layer.begin_prim("Sun", "DistantLight");
  layer.end_prim();
  layer.begin_prim("AuthoredSun", "DistantLight");
  layer.add_property("inputs:intensity", Value(12.0f));
  layer.end_prim();
  Stage distant_stage = distant_builder.Build();
  const UsdPrim sun = distant_stage.GetPrimAtPath("/Sun");
  DistantLightData sun_data;
  if (!GetDistantLightData(distant_stage, sun, &sun_data) ||
      std::abs(sun_data.intensity - 50000.0f) > 0.01f ||
      std::abs(GetLightIntensity(distant_stage, sun) - 50000.0f) > 0.01f) {
    FAIL("DistantLight schema intensity fallback"); return;
  }
  const UsdPrim authored = distant_stage.GetPrimAtPath("/AuthoredSun");
  if (std::abs(GetLightIntensity(distant_stage, authored) - 12.0f) > 0.01f) {
    FAIL("authored DistantLight intensity override"); return;
  }
  PASS();
}

void test_shade_schema() {
  TEST("IsMaterial");
  auto stage = MakeTestStage();
  auto mat = stage.GetPrimAtPath("/TestMat");
  if (!mat.IsValid()) { FAIL("mat not found"); return; }
  if (!IsMaterial(mat)) { FAIL("expected Material"); return; }

  auto sh = stage.GetPrimAtPath("/TestShader");
  if (!sh.IsValid()) { FAIL("shader not found"); return; }
  if (!IsShader(sh)) { FAIL("expected Shader"); return; }
  auto id = GetShaderId(sh);
  if (id != "UsdPreviewSurface") { FAIL("expected UsdPreviewSurface"); return; }
  PASS();
}

void test_material_binding_resolution() {
  TEST("material binding fallback/inheritance");
  StageBuilder sb;
  LayerBuilder& layer = sb.GetLayerBuilder();

  layer.begin_prim("Root", "Xform");
  layer.add_relationship("material:binding", Path("/ParentMat"));
  layer.add_relationship("material:binding:back", Path("/ParentBackMat"));
  {
    PropMeta& pm =
        layer.current()->ensure_property_meta("material:binding");
    pm.authored |= PropMeta::kBindMaterialAs;
    pm.bindMaterialAs = "strongerThanDescendants";
  }
  {
    PropMeta& pm =
        layer.current()->ensure_property_meta("material:binding:back");
    pm.authored |= PropMeta::kBindMaterialAs;
    pm.bindMaterialAs = "strongerThanDescendants";
  }
  layer.begin_prim("Mesh", "Mesh");
  layer.add_relationship("material:binding:preview", Path("/MissingMat"));
  layer.add_relationship("material:binding", Path("/LeafMat"));
  layer.add_relationship("material:binding:back", Path("/LeafBackMat"));
  layer.end_prim();
  layer.end_prim();

  layer.begin_prim("LooseMesh", "Mesh");
  layer.add_relationship("material:binding:preview", Path("/MissingMat"));
  layer.add_relationship("material:binding", Path("/LeafMat"));
  layer.add_relationship("material:binding:full", Path("/FullMat"));
  layer.add_relationship("material:binding:back", Path("/MissingBackMat"));
  layer.end_prim();
  layer.begin_prim("ParentMat", "Material");
  layer.end_prim();
  layer.begin_prim("LeafMat", "Material");
  layer.end_prim();
  layer.begin_prim("FullMat", "Material");
  layer.end_prim();
  layer.begin_prim("ParentBackMat", "Material");
  layer.end_prim();
  layer.begin_prim("LeafBackMat", "Material");
  layer.end_prim();
  layer.finalize();
  Stage stage = sb.Build();

  const UsdPrim mesh = stage.GetPrimAtPath("/Root/Mesh");
  const UsdPrim direct = GetBoundMaterial(stage, mesh);
  if (!direct.IsValid() || direct.GetPath().str() != "/LeafMat") {
    FAIL("dangling preview binding did not fall through");
    return;
  }
  if (GetInheritedBoundMaterialPath(stage, "/Root/Mesh") != "/ParentMat") {
    FAIL("strong ancestor binding did not override leaf binding");
    return;
  }
  if (GetInheritedBoundMaterialPath(stage, "/LooseMesh") != "/LeafMat") {
    FAIL("valid same-prim fallback binding was not selected");
    return;
  }
  if (GetInheritedBoundMaterialPathForPurpose(stage, "/LooseMesh", "full") !=
      "/FullMat") {
    FAIL("full-purpose binding did not outrank all-purpose/preview bindings");
    return;
  }
  if (GetInheritedBoundMaterialPathForPurpose(stage, "/Root/Mesh", "back") !=
      "/ParentBackMat") {
    FAIL("strong ancestor back-purpose binding did not override leaf binding");
    return;
  }
  if (!GetInheritedBoundMaterialPathForPurpose(stage, "/LooseMesh", "back")
           .empty()) {
    FAIL("missing back-purpose binding did not remain empty");
    return;
  }
  PASS();
}

void test_prim_children() {
  TEST("GetChildren");
  auto stage = MakeTestStage();
  auto root_prims = stage.GetRootPrims();
  // Should have at least 6 root prims
  if (root_prims.size() < 6) {
    FAIL("expected >= 6 root prims");
    return;
  }
  PASS();
}

void test_color_transform_numeric() {
  TEST("ColorTransformNumeric");
  using lightusd::color::BuildColorTransform;
  using lightusd::color::ColorSpaceDesc;
  using lightusd::color::ColorTransform;
  using lightusd::color::GetBuiltinColorSpace;

  ColorSpaceDesc srgb, linear, ap0, raw;
  if (!GetBuiltinColorSpace("sRGB", &srgb) ||
      !GetBuiltinColorSpace("lin_srgb", &linear) ||
      !GetBuiltinColorSpace("lin_ap0_scene", &ap0) ||
      !GetBuiltinColorSpace("raw", &raw)) {
    FAIL("builtin or alias lookup"); return;
  }
  if (srgb.name != "srgb_rec709_scene" ||
      linear.name != "lin_rec709_scene" ||
      !lightusd::color::IsLinear(linear) ||
      !lightusd::color::IsData(raw)) {
    FAIL("builtin classification"); return;
  }

  ColorTransform decode;
  if (!BuildColorTransform(srgb, linear, &decode)) {
    FAIL("sRGB decode transform"); return;
  }
  float samples[6] = {0.04045f, 0.5f, -0.5f, 1.0f, 0.0f, 0.25f};
  lightusd::color::TransformRGBSpan(decode, samples, 2);
  const float decoded[6] = {0.0031308f, 0.21404114f, -0.21404114f,
                            1.0f, 0.0f, 0.05087609f};
  for (int i = 0; i < 6; ++i) {
    if (std::abs(samples[i] - decoded[i]) > 2.0e-5f) {
      FAIL("sRGB decode numeric reference"); return;
    }
  }

  ColorTransform encode;
  if (!BuildColorTransform(linear, srgb, &encode)) {
    FAIL("sRGB encode transform"); return;
  }
  float rgba[8] = {samples[0], samples[1], samples[2], 0.125f,
                   samples[3], samples[4], samples[5], 0.75f};
  lightusd::color::TransformRGBASpan(encode, rgba, 2);
  const float roundtrip[8] = {0.04045f, 0.5f, -0.5f, 0.125f,
                              1.0f, 0.0f, 0.25f, 0.75f};
  for (int i = 0; i < 8; ++i) {
    if (std::abs(rgba[i] - roundtrip[i]) > 2.0e-5f) {
      FAIL("sRGB roundtrip or alpha preservation"); return;
    }
  }

  ColorTransform gamut;
  if (!BuildColorTransform(ap0, linear, &gamut)) {
    FAIL("AP0 gamut transform"); return;
  }
  const float expected_matrix[9] = {
      2.52168619f, -1.13413099f, -0.38755520f,
     -0.27647991f,  1.37271909f, -0.09623917f,
     -0.01537806f, -0.15297534f,  1.16835340f};
  for (int i = 0; i < 9; ++i) {
    if (std::abs(gamut.matrix[i] - expected_matrix[i]) > 3.0e-5f) {
      FAIL("AP0 to Rec.709 matrix reference"); return;
    }
  }
  float macbeth_dark_skin[3] = {0.11877f, 0.08709f, 0.05895f};
  lightusd::color::TransformRGB(gamut, macbeth_dark_skin);
  const float expected_patch[3] = {0.17788282f, 0.08103929f, 0.05372536f};
  for (int i = 0; i < 3; ++i) {
    if (std::abs(macbeth_dark_skin[i] - expected_patch[i]) > 3.0e-5f) {
      FAIL("Macbeth AP0 patch reference"); return;
    }
  }

  struct MatrixReference {
    const char* token;
    float matrix[9];  // Row-major RGB to linear Rec.709, from cmlib.
    float sample[3];
  };
  const MatrixReference matrix_references[] = {
      {"lin_displayp3",
       {1.22494018f, -0.22494018f, 0.0f,
        -0.04205695f, 1.04205695f, 0.0f,
        -0.01963755f, -0.07863605f, 1.09827360f},
       {0.19376496f, 0.51051424f, 0.77947779f}},
      {"lin_rec2020",
       {1.66049100f, -0.58764114f, -0.07284986f,
        -0.12455047f, 1.13289990f, -0.00834942f,
        -0.01815076f, -0.10057890f, 1.11872966f},
       {0.06666478f, 0.52905026f, 0.78422011f}},
      {"lin_adobergb",
       {1.39835574f, -0.39835574f, 0.0f,
        0.0f, 1.0f, 0.0f,
        0.0f, -0.04292899f, 1.04292899f},
       {0.15041106f, 0.5f, 0.76073225f}},
      {"lin_ciexyzd65_scene",
       {3.24096994f, -1.53738318f, -0.49861076f,
        -0.96924364f, 1.87596750f, 0.04155506f,
        0.05563008f, -0.20397696f, 1.05697151f},
       {-0.33240717f, 0.72683913f, 0.70464768f}},
  };
  for (const MatrixReference& reference : matrix_references) {
    ColorSpaceDesc source;
    ColorTransform transform;
    if (!GetBuiltinColorSpace(reference.token, &source) ||
        !BuildColorTransform(source, linear, &transform)) {
      FAIL("cmlib builtin color-space transform"); return;
    }
    for (int i = 0; i < 9; ++i) {
      if (std::abs(transform.matrix[i] - reference.matrix[i]) > 3.0e-5f) {
        FAIL("cmlib matrix coefficient parity"); return;
      }
    }
    float rgb[3] = {0.25f, 0.5f, 0.75f};
    lightusd::color::TransformRGB(transform, rgb);
    for (int i = 0; i < 3; ++i) {
      if (std::abs(rgb[i] - reference.sample[i]) > 3.0e-5f) {
        FAIL("cmlib transformed RGB parity"); return;
      }
    }
  }

  struct GammaMatrixReference {
    const char* token;
    float matrix[9];
    float sample[3];
  };
  const GammaMatrixReference gamma_references[] = {
      {"g18_rec709",
       {1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f},
       {0.08246924f, 0.28717459f, 0.59581341f}},
      {"g22_rec709",
       {1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f},
       {0.04736614f, 0.21763764f, 0.53104923f}},
      {"g24_rec709",
       {1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f},
       {0.03589682f, 0.18946457f, 0.50135694f}},
      {"g22_ap1",
       {1.70505099f, -0.62179212f, -0.08325887f,
        -0.13025642f, 1.14080474f, -0.01054832f,
        -0.02400336f, -0.12896898f, 1.15297233f},
       {-0.09877824f, 0.23651063f, 0.58307961f}},
      {"g563_adobergb",
       {1.39835574f, -0.39835574f, 0.0f,
        0.0f, 1.0f, 0.0f,
        0.0f, -0.04292899f, 1.04292899f},
       {-0.02043767f, 0.21775553f, 0.54462310f}},
  };
  for (const GammaMatrixReference& reference : gamma_references) {
    ColorSpaceDesc source;
    ColorTransform transform;
    if (!GetBuiltinColorSpace(reference.token, &source) ||
        !BuildColorTransform(source, linear, &transform)) {
      FAIL("cmlib gamma color-space transform"); return;
    }
    for (int i = 0; i < 9; ++i) {
      if (std::abs(transform.matrix[i] - reference.matrix[i]) > 3.0e-5f) {
        FAIL("cmlib gamma matrix coefficient parity"); return;
      }
    }
    float rgb[3] = {0.25f, 0.5f, 0.75f};
    lightusd::color::TransformRGB(transform, rgb);
    for (int i = 0; i < 3; ++i) {
      if (std::abs(rgb[i] - reference.sample[i]) > 3.0e-5f) {
        FAIL("cmlib gamma transformed RGB parity"); return;
      }
    }
  }

  {
    // cmlib rec709_display decode is pow(max(in, 0), 2.4): negatives clamp to
    // zero, unlike signed g24_rec709 which mirrors them.
    ColorSpaceDesc display, signed_gamma;
    ColorTransform dt, st;
    if (!GetBuiltinColorSpace("rec709_display", &display) ||
        !GetBuiltinColorSpace("g24_rec709", &signed_gamma) ||
        !BuildColorTransform(display, linear, &dt) ||
        !BuildColorTransform(signed_gamma, linear, &st)) {
      FAIL("rec709_display transform"); return;
    }
    float d[3] = {-0.5f, 0.5f, 1.0f};
    float g[3] = {-0.5f, 0.5f, 1.0f};
    lightusd::color::TransformRGB(dt, d);
    lightusd::color::TransformRGB(st, g);
    if (std::abs(d[0]) > 3.0e-5f || std::abs(d[1] - 0.18946457f) > 3.0e-5f ||
        std::abs(d[2] - 1.0f) > 3.0e-5f) {
      FAIL("rec709_display clamp decode"); return;
    }
    if (!(g[0] < -0.1f)) { FAIL("g24_rec709 stays signed"); return; }
  }

  ColorTransform bypass;
  if (!BuildColorTransform(raw, linear, &bypass) || !bypass.bypass) {
    FAIL("raw bypass transform"); return;
  }
  float data[3] = {-2.0f, 0.5f, 4.0f};
  lightusd::color::TransformRGB(bypass, data);
  if (data[0] != -2.0f || data[1] != 0.5f || data[2] != 4.0f) {
    FAIL("raw values changed"); return;
  }

  const float degenerate[2] = {0.0f, 0.0f};
  const float white[2] = {0.3127f, 0.3290f};
  ColorSpaceDesc invalid;
  if (lightusd::color::MakeColorSpaceFromChromaticities(
          "invalid", degenerate, degenerate, degenerate, white, 1.0f, 0.0f,
          &invalid)) {
    FAIL("degenerate primaries accepted"); return;
  }
  PASS();
}

void test_color_management() {
  TEST("ColorManagement");
  const std::string usda = R"USD(#usda 1.0
(
    renderSettingsPrimPath = "/World/Render/settings"
)
def Scope "World" (
    prepend apiSchemas = ["ColorSpaceAPI", "ColorSpaceDefinitionAPI:studio",
        "ColorSpaceDefinitionAPI:studio_ap0",
        "ColorSpaceDefinitionAPI:dupA", "ColorSpaceDefinitionAPI:dupB"]
)
{
    uniform token colorSpace:name = "srgb_rec709_scene"
    uniform token colorSpaceDefinition:studio:name = "studio_linear"
    float2 colorSpaceDefinition:studio:redChroma = (0.64, 0.33)
    float2 colorSpaceDefinition:studio:greenChroma = (0.30, 0.60)
    float2 colorSpaceDefinition:studio:blueChroma = (0.15, 0.06)
    float2 colorSpaceDefinition:studio:whitePoint = (0.3127, 0.3290)
    float colorSpaceDefinition:studio:gamma = 1
    float colorSpaceDefinition:studio:linearBias = 0
    uniform token colorSpaceDefinition:studio_ap0:name = "studio_ap0"
    float2 colorSpaceDefinition:studio_ap0:redChroma = (0.7348552434, 0.2642253252)
    float2 colorSpaceDefinition:studio_ap0:greenChroma = (-0.0061709125, 1.0113149590)
    float2 colorSpaceDefinition:studio_ap0:blueChroma = (0.0159675593, -0.0642355031)
    float2 colorSpaceDefinition:studio_ap0:whitePoint = (0.3127, 0.3290)
    float colorSpaceDefinition:studio_ap0:gamma = 1
    float colorSpaceDefinition:studio_ap0:linearBias = 0
    uniform token colorSpaceDefinition:dupA:name = "ambiguous"
    float2 colorSpaceDefinition:dupA:redChroma = (0.64, 0.33)
    float2 colorSpaceDefinition:dupA:greenChroma = (0.30, 0.60)
    float2 colorSpaceDefinition:dupA:blueChroma = (0.15, 0.06)
    float2 colorSpaceDefinition:dupA:whitePoint = (0.3127, 0.3290)
    float colorSpaceDefinition:dupA:gamma = 1
    float colorSpaceDefinition:dupA:linearBias = 0
    uniform token colorSpaceDefinition:dupB:name = "ambiguous"
    float2 colorSpaceDefinition:dupB:redChroma = (0.64, 0.33)
    float2 colorSpaceDefinition:dupB:greenChroma = (0.30, 0.60)
    float2 colorSpaceDefinition:dupB:blueChroma = (0.15, 0.06)
    float2 colorSpaceDefinition:dupB:whitePoint = (0.3127, 0.3290)
    float colorSpaceDefinition:dupB:gamma = 1
    float colorSpaceDefinition:dupB:linearBias = 0
    def Shader "Shader"
    {
        color3f inputs:baseColor = (0.5, 0.25, 0.75) (
            colorSpace = "lin_ap1_scene"
        )
    }
    def Scope "Render"
    {
        def RenderSettings "settings"
        {
            uniform token renderingColorSpace = "studio_linear"
        }
        def RenderSettings "override"
        {
            uniform token renderingColorSpace = "lin_rec2020_scene"
        }
        def RenderSettings "nonlinear"
        {
            uniform token renderingColorSpace = "srgb_rec709_scene"
        }
    }
}
def Scope "Legacy" (
    prepend apiSchemas = ["ColorSpaceDefinitionAPI"]
)
{
    uniform token name = "legacy_linear"
    float2 redChroma = (0.64, 0.33)
    float2 greenChroma = (0.30, 0.60)
    float2 blueChroma = (0.15, 0.06)
    float2 whitePoint = (0.3127, 0.3290)
    float gamma = 1
    float linearBias = 0
    def Shader "Shader" {}
}
)USD";
  LoadResult loaded = LoadUSDAFromString(usda);
  if (!loaded.success) { FAIL("parse"); return; }

  const UsdPrim shader = loaded.stage.GetPrimAtPath("/World/Shader");
  std::string source;
  bool authored = false;
  if (!color_management::ComputeColorSpaceName(
          shader, "inputs:baseColor", &source, &authored) ||
      !authored || source != "lin_ap1_scene") {
    FAIL("property colorSpace precedence"); return;
  }
  if (!color_management::ComputeColorSpaceName(shader, "missing", &source,
                                                &authored) ||
      !authored || source != "srgb_rec709_scene") {
    FAIL("inherited ColorSpaceAPI"); return;
  }

  color_management::RenderingColorConfig config;
  std::string warning;
  if (!color_management::ResolveRenderingColorConfig(
          loaded.stage, std::string(), &config, &warning) ||
      config.working_space != "studio_linear" || config.used_fallback ||
      !warning.empty()) {
    FAIL("RenderSettings working space"); return;
  }

  warning.clear();
  if (!color_management::ResolveRenderingColorConfig(
          loaded.stage, "/World/Render/override", &config, &warning) ||
      !config.used_override || config.used_fallback ||
      config.working_space != "lin_rec2020_scene" || !warning.empty()) {
    FAIL("RenderSettings override precedence"); return;
  }
  warning.clear();
  if (!color_management::ResolveRenderingColorConfig(
          loaded.stage, "/World/Render/nonlinear", &config, &warning) ||
      !config.used_override || !config.used_fallback ||
      config.working_space != "lin_rec709_scene" || warning.empty()) {
    FAIL("nonlinear working-space fallback"); return;
  }
  warning.clear();
  if (!color_management::ResolveRenderingColorConfig(
          loaded.stage, "/missing", &config, &warning) ||
      !config.used_fallback || config.working_space != "lin_rec709_scene" ||
      warning.empty()) {
    FAIL("invalid RenderSettings fallback"); return;
  }

  const UsdPrim legacy = loaded.stage.GetPrimAtPath("/Legacy/Shader");
  color_management::ColorSpaceDesc legacy_definition;
  std::string definition_error;
  if (!color_management::ResolveColorSpaceDefinition(
          legacy, "legacy_linear", &legacy_definition, &definition_error) ||
      !lightusd::color::IsLinear(legacy_definition) ||
      !definition_error.empty()) {
    FAIL("legacy ColorSpaceDefinitionAPI"); return;
  }

  if (!color_management::ComputeColorSpaceName(
          loaded.stage.GetPrimAtPath("/Legacy"), "missing", &source,
          &authored) || authored || source != "lin_rec709_scene") {
    FAIL("default color space"); return;
  }

  color_management::ColorTransform transform;
  std::string error;
  if (!color_management::BuildColorTransform(
          shader, "srgb_rec709_scene", "lin_rec709_scene", &transform,
          &error)) {
    FAIL("sRGB transform build"); return;
  }
  float linear[3] = {0.5f, 0.5f, 0.5f};
  ::lightusd::color::TransformRGB(transform, linear);
  if (std::abs(linear[0] - 0.214041f) > 1.0e-4f ||
      std::abs(linear[1] - linear[0]) > 1.0e-5f ||
      std::abs(linear[2] - linear[0]) > 1.0e-5f) {
    FAIL("sRGB numeric transform"); return;
  }

  color_management::ColorTransform custom_gamut;
  error.clear();
  if (!color_management::BuildColorTransform(
          shader, "studio_ap0", "lin_rec709_scene", &custom_gamut, &error)) {
    FAIL("custom wide-gamut transform build"); return;
  }
  float custom_patch[3] = {0.11877f, 0.08709f, 0.05895f};
  ::lightusd::color::TransformRGB(custom_gamut, custom_patch);
  const float expected_patch[3] = {0.17788282f, 0.08103929f, 0.05372536f};
  for (int i = 0; i < 3; ++i) {
    if (std::abs(custom_patch[i] - expected_patch[i]) > 4.0e-5f) {
      FAIL("custom AP0 definition numeric reference"); return;
    }
  }

  color_management::ColorSpaceDesc rejected;
  error.clear();
  if (color_management::ResolveColorSpaceDefinition(
          shader, "ambiguous", &rejected, &error) ||
      error.find("Ambiguous ColorSpaceDefinitionAPI") == std::string::npos) {
    FAIL("ambiguous custom definition diagnostic"); return;
  }
  error.clear();
  if (color_management::ResolveColorSpaceDefinition(
          shader, "missing_custom_space", &rejected, &error) ||
      error.find("Unknown color space") == std::string::npos) {
    FAIL("unknown color-space diagnostic"); return;
  }
  PASS();
}

int main() {
  printf("Schema Tests\n");
  printf("============\n\n");

  test_mesh_schema();
  test_mesh_schema_missing_arrays();
  test_point_instancer_schema();
  test_point_instancer_interpolation();
  test_point_instancer_orientation_precision();
  test_point_instancer_layout_and_motion();
  test_compute_extent();
  test_resolve_physics();
  test_resolve_physics_instances();
  test_compute_render_spec();
  test_mesh_xform_timecode_interpolation();
  test_xform_schema();
  test_camera_schema();
  test_light_schema();
  test_shade_schema();
  test_material_binding_resolution();
  test_prim_children();
  test_color_transform_numeric();
  test_color_management();

  printf("\n%d/%d tests passed\n", pass_count, test_count);
  return pass_count == test_count ? 0 : 1;
}
