// SPDX-License-Identifier: Apache-2.0
// Unit test for the sim-readiness linter (src/tydra/simready-lint.cc): a clean two-link robot scores 100, and a
// stage with one planted defect per rule reports exactly those rules.
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <set>
#include <string>

#include "load-usd.hh"
#include "stage/stage.hh"
#include "tydra/simready-lint.hh"

namespace {
int g_failures = 0;
void Check(bool ok, const char* what, const std::string& detail = {}) {
  if (!ok) {
    ++g_failures;
    std::fprintf(stderr, "FAIL: %s %s\n", what, detail.c_str());
  }
}

// A closed unit-ish box as a Mesh (outward winding), `s` = half edge.
std::string BoxMesh(const char* name, double s, const char* extra = "", const char* approx = "convexHull") {
  char buf[2048];
  std::snprintf(buf, sizeof buf, R"(
            def Mesh "%s" (prepend apiSchemas = ["PhysicsCollisionAPI", "PhysicsMeshCollisionAPI"])
            {
                uniform token physics:approximation = "%s"
                int[] faceVertexCounts = [4, 4, 4, 4, 4, 4]
                int[] faceVertexIndices = [0, 3, 2, 1, 4, 5, 6, 7, 0, 1, 5, 4, 1, 2, 6, 5, 2, 3, 7, 6, 3, 0, 4, 7]
                point3f[] points = [(-%g, -%g, -%g), (%g, -%g, -%g), (%g, %g, -%g), (-%g, %g, -%g), (-%g, -%g, %g), (%g, -%g, %g), (%g, %g, %g), (-%g, %g, %g)]
                %s
            }
)",
                name, approx, s, s, s, s, s, s, s, s, s, s, s, s, s, s, s, s, s, s, s, s, s, s, s, s, extra);
  return buf;
}

std::string Replace(std::string s, const std::string& from, const std::string& to) {
  const size_t at = s.find(from);
  if (at == std::string::npos) {
    std::fprintf(stderr, "test bug: %s not found\n", from.c_str());
    std::exit(2);
  }
  return s.replace(at, from.size(), to);
}

std::string Stage(const std::string& header, const std::string& body) {
  return "#usda 1.0\n(\n    defaultPrim = \"World\"\n" + header + ")\ndef Xform \"World\"\n{\n" + body + "}\n";
}

const char* kGoodHeader = "    upAxis = \"Z\"\n    metersPerUnit = 1\n    kilogramsPerUnit = 1\n";

std::string Robot(const std::string& base_mass_attrs, const std::string& joint_attrs, const std::string& extras = "",
                  const std::string& scene = "def PhysicsScene \"Scene\" {}\n",
                  const std::string& root_api = "\"PhysicsArticulationRootAPI\", ") {
  // 0.1 m cubes (mass 1 kg -> 1000 kg/m^3)
  return scene + "def Xform \"base\" (prepend apiSchemas = [" + root_api +
         "\"PhysicsRigidBodyAPI\", \"PhysicsMassAPI\", \"PhysicsFilteredPairsAPI\"])\n{\n" + base_mass_attrs +
         "    rel physics:filteredPairs = </World/arm>\n" + BoxMesh("col", 0.05) +
         "}\ndef Xform \"arm\" (prepend apiSchemas = [\"PhysicsRigidBodyAPI\", \"PhysicsMassAPI\"])\n{\n"
         "    float physics:mass = 1\n    float3 physics:diagonalInertia = (0.01, 0.01, 0.01)\n"
         "    matrix4d xformOp:transform = ((1, 0, 0, 0), (0, 1, 0, 0), (0, 0, 1, 0), (0, 0, 0.09, 1))\n"
         "    uniform token[] xformOpOrder = [\"xformOp:transform\"]\n" + BoxMesh("col", 0.05) +
         "}\ndef PhysicsRevoluteJoint \"j\" (prepend apiSchemas = [\"PhysicsDriveAPI:angular\"])\n{\n"
         "    rel physics:body0 = </World/base>\n    rel physics:body1 = </World/arm>\n"
         "    uniform token physics:axis = \"Y\"\n" + joint_attrs + "}\n" + extras;
}

const char* kGoodBase = "    float physics:mass = 1\n    float3 physics:diagonalInertia = (0.01, 0.01, 0.01)\n";
const char* kGoodJoint =
    "    float physics:lowerLimit = -90\n    float physics:upperLimit = 90\n"
    "    float drive:angular:physics:stiffness = 100\n    float drive:angular:physics:damping = 10\n";

std::set<std::string> Rules(const std::string& usda, lightusd::tydra::SimReadyReport* report = nullptr, bool affordances = false) {
  const char* path = "test_simready_lint_stage.usda";
  {
    std::ofstream f(path, std::ios::binary);
    f << usda;
  }
  lightusd::Stage stage;
  std::string warn, err;
  if (!lightusd::LoadUSDComposed(path, &stage, &warn, &err)) {
    Check(false, "load", err + "\n" + usda);
    return {};
  }
  if (!std::getenv("LIGHTUSD_KEEP_TEST_STAGE")) std::remove(path);
  lightusd::tydra::SimReadyReport r;
  lightusd::tydra::SimReadyOptions opt;
  opt.check_affordances = affordances;
  Check(lightusd::tydra::LintSimReady(stage, opt, &r, &err), "lint", err);
  std::set<std::string> rules;
  for (const auto& i : r.issues) rules.insert(i.rule);
  if (report) *report = r;
  return rules;
}

void Expect(const char* label, const std::string& usda, const char* rule, bool present = true) {
  lightusd::tydra::SimReadyReport r;
  const auto rules = Rules(usda, &r);
  std::string all;
  for (const auto& i : r.issues) all += "\n  " + i.rule + " " + i.path + ": " + i.message;
  Check((rules.count(rule) > 0) == present, label, std::string(present ? "missing " : "unexpected ") + rule + all);
}
}  // namespace

int main() {
  using lightusd::tydra::SimReadyReport;
  {
    SimReadyReport r;
    const auto rules = Rules(Stage(kGoodHeader, Robot(kGoodBase, kGoodJoint)), &r);
    std::string all;
    for (const auto& i : r.issues) all += "\n  " + i.rule + " " + i.path + ": " + i.message;
    // only the informational "no physics material" remains
    Check(r.errors == 0 && r.warnings == 0, "clean robot has no errors or warnings", all);
    Check(r.score >= 99 && r.bodies == 2 && r.joints == 1 && r.colliders == 2 && r.articulations == 1, "clean robot counts",
          std::to_string(r.score) + all);
  }
  {  // a negative face count must not run away
    SimReadyReport r;
    Rules(Stage(kGoodHeader, Replace(Robot(kGoodBase + BoxMesh("neg", 0.1), kGoodJoint), "[4, 4", "[-3, 4, 4")), &r);
    Check(r.bodies == 2, "negative face count", std::to_string(r.bodies));
  }
  const std::string good = kGoodHeader;
  Expect("no upAxis", Stage("    metersPerUnit = 1\n", Robot(kGoodBase, kGoodJoint)), "simready.stage.upAxis");
  Expect("no metersPerUnit", Stage("    upAxis = \"Z\"\n", Robot(kGoodBase, kGoodJoint)), "simready.stage.metersPerUnit");
  Expect("cm stage", Stage("    upAxis = \"Z\"\n    metersPerUnit = 0.01\n", Robot(kGoodBase, kGoodJoint)),
         "simready.stage.metersPerUnit");
  Expect("no scene", Stage(good, Robot(kGoodBase, kGoodJoint, "", "")), "simready.scene.missing");
  Expect("negative mass",
         Stage(good, Robot("    float physics:mass = -1\n    float3 physics:diagonalInertia = (0.01, 0.01, 0.01)\n", kGoodJoint)),
         "simready.mass.invalid");
  Expect("missing mass", Stage(good, Robot("    float3 physics:diagonalInertia = (0.01, 0.01, 0.01)\n", kGoodJoint)),
         "simready.mass.missing");
  Expect("missing inertia", Stage(good, Robot("    float physics:mass = 1\n", kGoodJoint)), "simready.inertia.missing");
  Expect("zero principal moment",
         Stage(good, Robot("    float physics:mass = 1\n    float3 physics:diagonalInertia = (0.01, -0.01, 0.01)\n", kGoodJoint)),
         "simready.inertia.invalid");
  Expect("triangle inequality",
         Stage(good, Robot("    float physics:mass = 1\n    float3 physics:diagonalInertia = (0.001, 0.001, 0.1)\n", kGoodJoint)),
         "simready.inertia.invalid");
  Expect("density too high (1000 kg in 0.001 m^3 = 1e6)",
         Stage(good, Robot("    float physics:mass = 1000\n    float3 physics:diagonalInertia = (0.01, 0.01, 0.01)\n", kGoodJoint)),
         "simready.mass.density");
  Expect("density plausible", Stage(good, Robot(kGoodBase, kGoodJoint)), "simready.mass.density", false);
  Expect("mass ratio",
         Stage(good, Robot("    float physics:mass = 1e6\n    float3 physics:diagonalInertia = (1, 1, 1)\n", kGoodJoint)),
         "simready.mass.ratio");
  Expect("limits reversed",
         Stage(good, Robot(kGoodBase, "    float physics:lowerLimit = 90\n    float physics:upperLimit = -90\n"
                                      "    float drive:angular:physics:stiffness = 1\n")),
         "simready.joint.limits");
  Expect("zero gains",
         Stage(good, Robot(kGoodBase, "    float physics:lowerLimit = -90\n    float physics:upperLimit = 90\n"
                                      "    float drive:angular:physics:stiffness = 0\n")),
         "simready.drive.gains");
  Expect("no actuation at all",
         Stage(good, Replace(Robot(kGoodBase, "    float physics:lowerLimit = -90\n    float physics:upperLimit = 90\n"),
                             " (prepend apiSchemas = [\"PhysicsDriveAPI:angular\"])", "")),
         "simready.control.none");
  Expect("no articulation root", Stage(good, Robot(kGoodBase, kGoodJoint, "", "def PhysicsScene \"Scene\" {}\n", "")),
         "simready.articulation.root");
  Expect("two roots on one tree",
         Stage(good, Replace(Robot(kGoodBase, kGoodJoint), "[\"PhysicsDriveAPI:angular\"]",
                             "[\"PhysicsArticulationRootAPI\", \"PhysicsDriveAPI:angular\"]")),
         "simready.articulation.root");
  Expect("dynamic triangle mesh",
         Stage(good, Replace(Robot(kGoodBase, kGoodJoint), "convexHull", "none")), "simready.collision.dynamicMesh");
  Expect("unfiltered overlap",
         Stage(good, Replace(Replace(Robot(kGoodBase, kGoodJoint), "    rel physics:filteredPairs = </World/arm>\n", ""),
                             "    rel physics:body0", "    bool physics:collisionEnabled = true\n    rel physics:body0")),
         "simready.collision.adjacent");
  Expect("jointed bodies do not collide by default",
         Stage(good, Replace(Robot(kGoodBase, kGoodJoint), "    rel physics:filteredPairs = </World/arm>\n", "")),
         "simready.collision.adjacent", false);
  Expect("filtered overlap",
         Stage(good, Replace(Robot(kGoodBase, kGoodJoint), "    rel physics:body0", "    bool physics:collisionEnabled = true\n    rel physics:body0")),
         "simready.collision.adjacent", false);
  const char* kScaled =
      "    matrix4d xformOp:transform = ((1, 0, 0, 0), (0, 2, 0, 0), (0, 0, 1, 0), (0, 0, 0, 1))\n"
      "    uniform token[] xformOpOrder = [\"xformOp:transform\"]\n";
  Expect("sphere with non-uniform scale",
         Stage(good, Robot(kGoodBase, kGoodJoint,
                           std::string("def Sphere \"s\" (prepend apiSchemas = [\"PhysicsCollisionAPI\"])\n{\n    double radius = 0.1\n") +
                               kScaled + "}\n")),
         "simready.collision.scale");
  Expect("box with non-uniform scale is fine",
         Stage(good, Robot(kGoodBase, kGoodJoint,
                           std::string("def Cube \"c\" (prepend apiSchemas = [\"PhysicsCollisionAPI\"])\n{\n    double size = 0.1\n") +
                               kScaled + "}\n")),
         "simready.collision.scale", false);
  {
    const std::string robot = Stage(good, Robot(kGoodBase, kGoodJoint));
    Check(Rules(robot).count("simready.affordance.missing") == 0, "affordance rules are off by default");
    Check(Rules(robot, nullptr, true).count("simready.affordance.missing") == 1, "light body without a grasp is reported when enabled");
  }
  if (g_failures) {
    std::fprintf(stderr, "%d failure(s)\n", g_failures);
    return 1;
  }
  std::puts("simready-lint tests passed");
  return 0;
}
