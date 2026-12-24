// SPDX-License-Identifier: Apache-2.0
// Unit test for the USD -> MJCF exporter (src/tydra/usd-to-mjcf.cc) on a small hand-written stage:
// kinematic tree from the joint graph, joint frame/limits/dynamics, deferred actuator attributes
// (dampratio, inheritRange) written back as the MJCF attributes, mirrored transforms, sites, excludes.
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>

#include "load-usd.hh"
#include "stage/stage.hh"
#include "tydra/usd-to-mjcf.hh"

namespace {
int g_failures = 0;
void Check(bool ok, const char* what, const std::string& detail = {}) {
  if (!ok) {
    ++g_failures;
    std::fprintf(stderr, "FAIL: %s %s\n", what, detail.c_str());
  }
}
bool Has(const std::string& xml, const std::string& needle) { return xml.find(needle) != std::string::npos; }

const char* kStage = R"(#usda 1.0
(
    defaultPrim = "World"
    upAxis = "Z"
)
def Xform "World"
{
    def PhysicsScene "PhysicsScene"
    {
        vector3f physics:gravityDirection = (0, 0, -1)
        float physics:gravityMagnitude = 9.81
        uniform double mjc:option:timestep = 0.004
        uniform token mjc:option:integrator = "rk4"
    }
    def Xform "Links"
    {
        def Xform "base" (prepend apiSchemas = ["PhysicsRigidBodyAPI", "PhysicsMassAPI", "LusdAffordanceAPI:top"])
        {
            uniform token affordance:top:type = "grasp"
            matrix4d affordance:top:pose = ((1, 0, 0, 0), (0, 1, 0, 0), (0, 0, 1, 0), (0, 0.1, 0.2, 1))
            float affordance:top:width = 0.05
            float physics:mass = 2
            float3 physics:diagonalInertia = (0.1, 0.2, 0.3)
            point3f physics:centerOfMass = (0, 0, 0.1)
            quatf physics:principalAxes = (1, 0, 0, 0.0002)
            uniform double lusd:freeJoint:damping = 5
            matrix4d xformOp:transform = ((1, 0, 0, 0), (0, 1, 0, 0), (0, 0, 1, 0), (0, 0, 1, 1))
            uniform token[] xformOpOrder = ["xformOp:transform"]
            def Capsule "geom" (prepend apiSchemas = ["PhysicsCollisionAPI", "PhysicsMassAPI"])
            {
                float physics:density = 250
                uniform token axis = "X"
                double radius = 0.05
                double height = 0.2
                uniform int mjc:contype = 1
                uniform int mjc:conaffinity = 1
                matrix4d xformOp:transform = ((1, 0, 0, 0), (0, 1, 0, 0), (0, 0, 1, 0), (0, 0, 0, 1))
                uniform token[] xformOpOrder = ["xformOp:transform"]
            }
            def Sphere "tip" (prepend apiSchemas = ["MjcSiteAPI"])
            {
                double radius = 0.01
                matrix4d xformOp:transform = ((1, 0, 0, 0), (0, 1, 0, 0), (0, 0, 1, 0), (0.5, 0, 0, 1))
                uniform token[] xformOpOrder = ["xformOp:transform"]
            }
            rel physics:filteredPairs = </World/Links/arm>
        }
        def Xform "arm" (prepend apiSchemas = ["PhysicsRigidBodyAPI", "PhysicsMassAPI"])
        {
            double mjc:gravcomp = 0.5
            float physics:mass = 1
            float3 physics:diagonalInertia = (0.01, 0.01, 0.01)
            matrix4d xformOp:transform = ((1, 0, 0, 0), (0, 1, 0, 0), (0, 0, 1, 0), (0, 0, 1.5, 1))
            uniform token[] xformOpOrder = ["xformOp:transform"]
            def Mesh "egg" (prepend apiSchemas = ["PhysicsCollisionAPI"])
            {
                point3f[] points = [(0, 0, 0), (1, 0, 0), (0, 1, 0)]
                int[] faceVertexCounts = [3]
                int[] faceVertexIndices = [0, 1, 2]
                uniform token mjc:geomType = "ellipsoid"
                uniform double[] mjc:geomSize = [0.1, 0.2, 0.3]
            }
            def Camera "wrist"
            {
                matrix4d xformOp:transform = ((1, 0, 0, 0), (0, 1, 0, 0), (0, 0, 1, 0), (0, 0, 0.1, 1))
                uniform token[] xformOpOrder = ["xformOp:transform"]
            }
            def Mesh "mirrored"
            {
                point3f[] points = [(0, 0, 0), (1, 0, 0), (0, 1, 0)]
                int[] faceVertexCounts = [3]
                int[] faceVertexIndices = [0, 1, 2]
                matrix4d xformOp:transform = ((-1, 0, 0, 0), (0, 1, 0, 0), (0, 0, 1, 0), (0, 0, 0, 1))
                uniform token[] xformOpOrder = ["xformOp:transform"]
            }
        }
    }
    def Xform "Joints"
    {
        def PhysicsRevoluteJoint "shoulder" (prepend apiSchemas = ["MjcJointAPI"])
        {
            uniform token physics:axis = "Y"
            rel physics:body0 = </World/Links/base>
            rel physics:body1 = </World/Links/arm>
            point3f physics:localPos1 = (0, 0, 0)
            quatf physics:localRot1 = (1, 0, 0, 0)
            float physics:lowerLimit = -90
            float physics:upperLimit = 45
            float newton:armature = 0.01
            uniform double mjc:damping = 0.5
            uniform double mjc:ref = 30
            uniform double mjc:springref = -15
            uniform double mjc:actuatorfrcrange:min = -12
            uniform double mjc:actuatorfrcrange:max = 12
            uniform token mjc:actuatorfrclimited = "true"
        }
    }
    def Xform "Equalities"
    {
        def PhysicsSphericalJoint "close" (prepend apiSchemas = ["MjcEqualityConnectAPI"])
        {
            rel physics:body0 = </World/Links/base>
            rel physics:body1 = </World/Links/arm>
            uniform token lusd:equalitySite1 = "tip"
            uniform token lusd:equalitySite2 = "tip"
        }
    }
    def Xform "MjcActuators"
    {
        def MjcActuator "motor"
        {
            uniform double[] mjc:gainPrm = [100, 0, 0, 0, 0, 0, 0, 0, 0, 0]
            uniform double[] mjc:biasPrm = [0, -100, 2, 0, 0, 0, 0, 0, 0, 0]
            uniform token mjc:biasType = "affine"
            uniform double mjc:inheritRange = 1
            rel mjc:target = </World/Joints/shoulder>
        }
    }
}
)";
}  // namespace

namespace {
// A plain scene (UsdPhysics gravity fallbacks), a body that is its own shape, and malformed meshes.
void TestFallbacksAndMalformedMeshes() {
  const char* path = "test_usd_to_mjcf_plain.usda";
  {
    std::ofstream f(path, std::ios::binary);
    f << R"(#usda 1.0
(
    upAxis = "Y"
    metersPerUnit = 0.01
)
def PhysicsScene "scene"
{
}
def Cube "crate" (prepend apiSchemas = ["PhysicsRigidBodyAPI", "PhysicsCollisionAPI"])
{
    double size = 2
    float3 xformOp:scale = (1, 2, 3)
    uniform token[] xformOpOrder = ["xformOp:scale"]
}
def Mesh "negative" (prepend apiSchemas = ["PhysicsCollisionAPI"])
{
    int[] faceVertexCounts = [-3, 3]
    int[] faceVertexIndices = [0, 1, 2]
    point3f[] points = [(0, 0, 0), (1, 0, 0), (0, 1, 0)]
}
def Mesh "outside" (prepend apiSchemas = ["PhysicsCollisionAPI"])
{
    int[] faceVertexCounts = [3]
    int[] faceVertexIndices = [0, -1, 9]
    point3f[] points = [(0, 0, 0), (1, 0, 0), (0, 1, 0)]
}
)";
  }
  lightusd::Stage stage;
  std::string warn, err;
  Check(lightusd::LoadUSDComposed(path, &stage, &warn, &err), "load plain", err);
  lightusd::tydra::MjcfExportResult r;
  Check(lightusd::tydra::ExportMjcf(stage, {}, &r, &err), "export plain", err);
  Check(Has(r.xml, "gravity=\"0 -981 0\""), "gravity falls back to the down axis in stage units", r.xml);
  Check(!Has(r.xml, "nan") && !Has(r.xml, "inf"), "no NaN in the MJCF", r.xml);
  Check(Has(r.xml, "type=\"box\" size=\"1 2 3\""), "a body that is a Cube keeps its scaled shape", r.xml);
  Check(r.meshes.size() == 1, "only the mesh with a valid face is written", std::to_string(r.meshes.size()));
}

std::string ExportText(const char* name, const std::string& body, lightusd::tydra::MjcfExportResult* r) {
  const std::string path = std::string("test_usd_to_mjcf_") + name + ".usda";
  { std::ofstream(path, std::ios::binary) << "#usda 1.0\n" << body; }
  lightusd::Stage stage;
  std::string warn, err;
  Check(lightusd::LoadUSDComposed(path, &stage, &warn, &err), "load", name + (": " + err));
  Check(lightusd::tydra::ExportMjcf(stage, {}, r, &err), "export", name + (": " + err));
  return r->xml;
}

const char* kSi = "(\n    upAxis = \"Z\"\n    metersPerUnit = 1\n)\n";

void TestBodyScaleAndUnits() {
  lightusd::tydra::MjcfExportResult r;
  std::string xml = ExportText("scale", std::string(kSi) + R"(
def Xform "a" (prepend apiSchemas = ["PhysicsRigidBodyAPI", "PhysicsMassAPI"])
{
    float physics:mass = 1
    point3f physics:centerOfMass = (1, 0, 0)
    float3 physics:diagonalInertia = (1, 1, 1)
    double3 xformOp:scale = (0.1, 0.1, 0.1)
    uniform token[] xformOpOrder = ["xformOp:scale"]
    def Cube "c" (prepend apiSchemas = ["PhysicsCollisionAPI", "PhysicsMassAPI"])
    {
        double size = 1
        double3 xformOp:translate = (2, 0, 0)
        uniform token[] xformOpOrder = ["xformOp:translate"]
    }
}
)", &r);
  Check(Has(xml, "size=\"0.05 0.05 0.05\" pos=\"0.2 0 0\""), "body scale reaches the shape", xml);
  Check(Has(xml, "<inertial pos=\"0.1 0 0\""), "body scale reaches the center of mass", xml);
  Check(!Has(xml, "density="), "no density is invented", xml);
  xml = ExportText("cm", R"((
    upAxis = "Z"
    metersPerUnit = 0.01
)
def Cube "c" (prepend apiSchemas = ["PhysicsRigidBodyAPI", "PhysicsCollisionAPI"]) { double size = 10; }
)", &r);
  Check(Has(xml, "density=\"0.001\"") && !r.warnings.empty(), "default density in stage units", xml);
}

void TestJoints() {
  lightusd::tydra::MjcfExportResult r;
  const std::string body = " (prepend apiSchemas = [\"PhysicsRigidBodyAPI\", \"PhysicsCollisionAPI\"]) { double radius = 1; }\n";
  std::string bodies;
  for (const char* n : {"a", "b", "c", "d", "e"}) bodies += std::string("def Sphere \"") + n + "\"" + body;
  const std::string xml = ExportText("joints", std::string(kSi) + bodies + R"(
def PhysicsJoint "planar" (prepend apiSchemas = ["PhysicsLimitAPI:transX", "PhysicsLimitAPI:rotY", "PhysicsLimitAPI:rotZ", "PhysicsLimitAPI:transY"])
{
    rel physics:body0 = </a>
    rel physics:body1 = </b>
    float limit:transX:physics:low = 1
    float limit:transX:physics:high = -1
    float limit:rotY:physics:low = 1
    float limit:rotY:physics:high = -1
    float limit:rotZ:physics:low = 1
    float limit:rotZ:physics:high = -1
    float limit:transY:physics:low = -2
    float limit:transY:physics:high = 3
}
def PhysicsRevoluteJoint "off"
{
    rel physics:body0 = </a>
    rel physics:body1 = </c>
    bool physics:jointEnabled = false
}
def PhysicsRevoluteJoint "locked"
{
    rel physics:body0 = </a>
    rel physics:body1 = </d>
    float physics:lowerLimit = 1
    float physics:upperLimit = -1
}
def PhysicsRevoluteJoint "lead"
{
    rel physics:body0 = </b>
    rel physics:body1 = </e>
}
)", &r);
  Check(Has(xml, "name=\"planar_transY\" type=\"slide\" axis=\"0 1 0\" limited=\"true\" range=\"-2 3\"") &&
            Has(xml, "name=\"planar_transZ\" type=\"slide\"") && Has(xml, "name=\"planar_rotX\" type=\"hinge\"") &&
            !Has(xml, "planar_transX"), "generic joint", xml);
  Check(!Has(xml, "name=\"off\"") && Has(xml, "name=\"c_free\""), "disabled joint", xml);
  Check(!Has(xml, "name=\"locked\"") && !Has(xml, "name=\"d_free\""), "locked axis welds", xml);
  Check(r.warnings.size() >= 2, "both are reported", std::to_string(r.warnings.size()));
}

void TestMimicExcludeMocapWinding() {
  lightusd::tydra::MjcfExportResult r;
  const std::string xml = ExportText("misc", std::string(kSi) + R"(
def Cube "floor" (prepend apiSchemas = ["PhysicsCollisionAPI"]) { }
def Sphere "hand" (prepend apiSchemas = ["PhysicsRigidBodyAPI"]) { bool physics:kinematicEnabled = true; }
def Sphere "ball" (prepend apiSchemas = ["PhysicsRigidBodyAPI", "PhysicsFilteredPairsAPI"])
{
    rel physics:filteredPairs = [</floor>, </floor>]
}
def Xform "l1" (prepend apiSchemas = ["PhysicsRigidBodyAPI"])
{
    def Mesh "m" (prepend apiSchemas = ["PhysicsCollisionAPI"])
    {
        uniform token orientation = "leftHanded"
        point3f[] points = [(0, 0, 0), (1, 0, 0), (0, 1, 0), (0, 0, 1)]
        int[] faceVertexCounts = [3, 3, 3, 3]
        int[] faceVertexIndices = [0, 1, 2, 0, 3, 1, 0, 2, 3, 1, 3, 2]
    }
}
def Sphere "l2" (prepend apiSchemas = ["PhysicsRigidBodyAPI"]) { }
def PhysicsRevoluteJoint "j1" { rel physics:body1 = </l1>; }
def PhysicsRevoluteJoint "j2" (prepend apiSchemas = ["NewtonMimicAPI"])
{
    rel physics:body1 = </l2>
    rel newton:mimicJoint = </j1>
    float newton:mimicCoef0 = 180
    float newton:mimicCoef1 = 2
}
)", &r);
  Check(Has(xml, "<joint joint1=\"j2\" joint2=\"j1\" polycoef=\"3.141592654 2 0 0 0\""), "mimic joint", xml);
  const size_t first = xml.find("<exclude ");
  Check(Has(xml, "<exclude body1=\"ball\" body2=\"world\"/>") && xml.find("<exclude ", first + 1) == std::string::npos,
        "one exclude against the world body", xml);
  Check(Has(xml, "<body name=\"hand\" mocap=\"true\">"), "mocap flag", xml);
  Check(r.meshes.size() == 1 && Has(r.meshes[0].second, "f 1 3 2"), "left-handed winding", r.meshes.empty() ? "" : r.meshes[0].second);
}
}  // namespace

int main() {
  TestBodyScaleAndUnits();
  TestJoints();
  TestMimicExcludeMocapWinding();
  TestFallbacksAndMalformedMeshes();
  const char* path = "test_usd_to_mjcf_stage.usda";
  {
    std::ofstream f(path, std::ios::binary);
    f << kStage;
  }
  lightusd::Stage stage;
  std::string warn, err;
  Check(lightusd::LoadUSDComposed(path, &stage, &warn, &err), "load", err);
  lightusd::tydra::MjcfExportOptions opt;
  opt.model_name = "unit";
  lightusd::tydra::MjcfExportResult r;
  Check(lightusd::tydra::ExportMjcf(stage, opt, &r, &err), "export", err);
  const std::string& x = r.xml;

  Check(Has(x, "<mujoco model=\"unit\">"), "model name");
  Check(Has(x, "timestep=\"0.004\""), "timestep");
  Check(Has(x, "integrator=\"RK4\""), "case-sensitive integrator keyword", x);
  Check(Has(x, "gravity=\"0 0 -9.81\""), "gravity");
  // base is a world child with no joint: dynamic, so a free joint
  Check(Has(x, "<body name=\"base\" pos=\"0 0 1\">"), "base body", x);
  Check(Has(x, "<joint name=\"base_free\" type=\"free\" damping=\"5\"/>"), "free joint with dynamics uses the <joint> form", x);
  Check(Has(x, "<inertial pos=\"0 0 0.1\" mass=\"2\" diaginertia=\"0.1 0.2 0.3\" quat=\"1 0 0 0.0002\"/>"), "inertial keeps a small rotation whose w rounds to 1", x);
  // arm hangs off base through the revolute joint; pose relative to base is (0,0,0.5)
  Check(Has(x, "<body name=\"arm\" pos=\"0 0 0.5\" gravcomp=\"0.5\">"), "arm body relative pose", x);
  Check(Has(x, "type=\"hinge\""), "hinge");
  Check(Has(x, "axis=\"0 1 0\""), "axis", x);
  // limits are degrees in USD, radians in MJCF
  Check(Has(x, "range=\"-1.5707964 0.7853982\""), "limits in radians", x);
  Check(Has(x, "armature=\"0.01\"") && Has(x, "damping=\"0.5\""), "joint dynamics", x);
  // capsule axis X becomes a rotation, half-height from the USD height
  Check(Has(x, "type=\"capsule\" size=\"0.05 0.1\""), "capsule size", x);
  Check(Has(x, "contype=\"1\" conaffinity=\"1\""), "contact bits");
  Check(Has(x, "density=\"250\""), "geom density decides the inertia MuJoCo computes without an <inertial>", x);
  Check(Has(x, "<site name=\"tip\" type=\"sphere\" size=\"0.01\" pos=\"0.5 0 0\"/>"), "site", x);
  Check(Has(x, "<exclude body1=\"base\" body2=\"arm\"/>"), "filtered pair becomes an exclude", x);
  // a positive biasprm[2] is a dampratio, written back as <position dampratio>; inheritRange stays inheritrange
  Check(Has(x, "<position name=\"motor\" joint=\"shoulder\" kp=\"100\" dampratio=\"2\" inheritrange=\"1\"/>"), "position actuator", x);
  // the mirrored mesh is baked into the OBJ with a flipped winding (x negated: faces reversed)
  Check(r.meshes.size() == 1, "one mesh");
  if (!r.meshes.empty()) {
    Check(Has(r.meshes[0].second, "v -1 0 0"), "mirror baked into vertices", r.meshes[0].second);
    Check(Has(r.meshes[0].second, "f 1 3 2"), "winding flipped for a mirrored mesh", r.meshes[0].second);
  }
  // attributes that only show up when the model is simulated
  Check(Has(x, "gravcomp=\"0.5\""), "body gravcomp", x);
  Check(Has(x, "ref=\"0.5235988\"") && Has(x, "springref=\"-0.2617994\""), "hinge ref/springref in radians (importer keeps degrees)", x);
  Check(Has(x, "actuatorfrcrange=\"-12 12\"") && Has(x, "actuatorfrclimited=\"true\""), "joint actuatorfrcrange", x);
  Check(Has(x, "type=\"ellipsoid\" size=\"0.1 0.2 0.3\""), "baked ellipsoid written back as a primitive", x);
  Check(Has(x, "<site name=\"aff_grasp__top\" type=\"sphere\" size=\"0.025\" group=\"4\" pos=\"0 0.1 0.2\""), "grasp pose becomes a hidden site", x);
  {
    const size_t arm = x.find("<body name=\"arm\""), cam = x.find("<camera name=\"wrist\" pos=\"0 0 0.1\"");
    Check(arm != std::string::npos && cam != std::string::npos && cam > arm && cam < x.find("</body>", arm), "camera is written on the body it is mounted on", x);
  }
  Check(Has(x, "<connect site1=\"tip\" site2=\"tip\""), "site-form equality written back with its sites", x);
  Check(r.bodies == 2 && r.actuators == 1, "counts");
  std::remove(path);
  {  // instanced colliders are exported for every instance
    { std::ofstream f("test_usd_to_mjcf_asset.usda", std::ios::binary);
      f << "#usda 1.0\n(\n    defaultPrim = \"A\"\n)\ndef Xform \"A\"\n{\n    def Cube \"c\" (prepend apiSchemas = [\"PhysicsCollisionAPI\"])\n    {\n        double size = 1\n    }\n}\n"; }
    const std::string body = "def Xform \"NAME\" (prepend apiSchemas = [\"PhysicsRigidBodyAPI\"])\n{\n    def Xform \"i\" (\n"
                             "        instanceable = true\n        prepend references = @./test_usd_to_mjcf_asset.usda@\n    )\n    {\n    }\n}\n";
    auto named = [&](const char* n) { std::string b = body; b.replace(b.find("NAME"), 4, n); return b; };
    { std::ofstream f(path, std::ios::binary);
      f << "#usda 1.0\n(\n    defaultPrim = \"W\"\n    upAxis = \"Z\"\n)\ndef Xform \"W\"\n{\n" << named("one") << named("two") << "}\n"; }
    lightusd::Stage instanced;
    Check(lightusd::LoadUSDComposed(path, &instanced, &warn, &err), "load instanced", err);
    lightusd::tydra::MjcfExportResult out;
    Check(lightusd::tydra::ExportMjcf(instanced, opt, &out, &err), "export instanced", err);
    size_t geoms = 0;
    for (size_t at = out.xml.find("<geom "); at != std::string::npos; at = out.xml.find("<geom ", at + 1)) ++geoms;
    Check(geoms == 2, "a geom for each instance", out.xml);
    std::remove(path);
    std::remove("test_usd_to_mjcf_asset.usda");
  }
  if (g_failures) {
    std::fprintf(stderr, "%d failure(s)\n--- xml ---\n%s\n", g_failures, x.c_str());
    return 1;
  }
  std::puts("usd-to-mjcf tests passed");
  return 0;
}
