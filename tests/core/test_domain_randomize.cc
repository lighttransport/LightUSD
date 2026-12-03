// SPDX-License-Identifier: Apache-2.0
// Unit test for tydra::RandomizePhysics (src/tydra/domain-randomize.cc): ranges respected, deterministic by seed,
// draws independent of unrelated prims, consistent groups (mass+inertia, static>=dynamic friction), zero stays zero,
// and each emitted layer re-read through a composed stage reproduces the parameter matrix.
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>

#include "load-usd.hh"
#include "stage/stage.hh"
#include "tydra/domain-randomize.hh"
#include "tydra/stage-physics-util.hh"

namespace {
int g_failures = 0;
void Check(bool ok, const char* what, const std::string& detail = {}) {
  if (!ok) {
    ++g_failures;
    std::fprintf(stderr, "FAIL: %s %s\n", what, detail.c_str());
  }
}
bool Near(double a, double b, double rel = 1e-6) { return std::fabs(a - b) <= rel * std::max(1e-12, std::fabs(b)); }

std::string Base(bool extra_body) {
  std::string s = R"(#usda 1.0
(
    defaultPrim = "World"
)
def Xform "World"
{
    def PhysicsScene "PhysicsScene"
    {
        float physics:gravityMagnitude = 9.81
    }
    def Xform "a" (prepend apiSchemas = ["PhysicsRigidBodyAPI", "PhysicsMassAPI"])
    {
        float physics:mass = 2
        float3 physics:diagonalInertia = (0.1, 0.2, 0.4)
    }
    def Xform "z" (prepend apiSchemas = ["PhysicsRigidBodyAPI", "PhysicsMassAPI"])
    {
        float physics:mass = 0
        float physics:density = 500
    }
    def Material "rubber" (prepend apiSchemas = ["PhysicsMaterialAPI"])
    {
        float physics:dynamicFriction = 0.8
        float physics:staticFriction = 1.0
        float physics:restitution = 0.5
    }
    def PhysicsRevoluteJoint "j" (prepend apiSchemas = ["PhysicsDriveAPI:angular"])
    {
        float drive:angular:physics:damping = 2
        float drive:angular:physics:stiffness = 100
        float drive:angular:physics:maxForce = 0
    }
)";
  if (extra_body)
    s += "    def Xform \"b\" (prepend apiSchemas = [\"PhysicsRigidBodyAPI\", \"PhysicsMassAPI\"])\n    {\n        float physics:mass = 5\n    }\n";
  s += "}\n";
  return s;
}

void Write(const std::string& path, const std::string& text) { std::ofstream(path, std::ios::binary) << text; }

double Column(const lightusd::tydra::RandomizeResult& r, size_t sample, const std::string& path, const std::string& attr) {
  for (size_t c = 0; c < r.parameters.size(); ++c)
    if (r.parameters[c].path == path && r.parameters[c].attribute == attr) return r.values[sample][c];
  return std::nan("");
}
}  // namespace

int main() {
  using namespace lightusd::tydra;
  Write("test_randomize_base.usda", Base(false));
  Write("test_randomize_base2.usda", Base(true));
  lightusd::Stage stage, stage2;
  std::string warn, err;
  Check(lightusd::LoadUSDComposed("test_randomize_base.usda", &stage, &warn, &err), "load", err);
  Check(lightusd::LoadUSDComposed("test_randomize_base2.usda", &stage2, &warn, &err), "load2", err);

  RandomizeSpec spec;
  spec.seed = 7;
  spec.count = 4;
  spec.mass = {true, 0.5, 2.0, false};
  spec.friction = {true, 0.6, 1.4, false};
  spec.restitution = {true, 0.5, 3.0, false};
  spec.damping = {true, 0.5, 2.0, true};
  spec.stiffness = {true, 0.9, 1.1, false};
  spec.force = {true, 1.0, 2.0, false};
  spec.gravity = {true, 0.9, 1.1, false};
  RandomizeResult r1, r2, r3;
  Check(RandomizePhysics(stage, spec, &r1, &err), "randomize", err);
  Check(RandomizePhysics(stage, spec, &r2, &err), "randomize again", err);
  Check(r1.layers == r2.layers && r1.values == r2.values, "deterministic for equal seed");
  spec.seed = 8;
  Check(RandomizePhysics(stage, spec, &r3, &err), "randomize other seed", err);
  Check(r3.layers != r1.layers, "different seed gives different layers");
  spec.seed = 7;

  Check(r1.layers.size() == 4 && r1.values.size() == 4, "one layer and one row per sample");
  // columns: gravity, a mass, z density (z mass 0 is skipped), material friction x2 + restitution, drive damping + stiffness (maxForce 0 skipped)
  Check(r1.parameters.size() == 8, "parameter count", std::to_string(r1.parameters.size()));
  bool varies = false;
  for (size_t s = 0; s < r1.values.size(); ++s) {
    const double mass = Column(r1, s, "/World/a", "physics:mass");
    Check(mass >= 1.0 - 1e-9 && mass <= 4.0 + 1e-9, "mass inside the scaled range", std::to_string(mass));
    const double dyn = Column(r1, s, "/World/rubber", "physics:dynamicFriction");
    const double sta = Column(r1, s, "/World/rubber", "physics:staticFriction");
    Check(Near(sta / dyn, 1.25), "static/dynamic friction ratio preserved", std::to_string(sta / dyn));
    const double rest = Column(r1, s, "/World/rubber", "physics:restitution");
    Check(rest >= 0 && rest <= 1, "restitution clamped to [0,1]", std::to_string(rest));
    const double damp = Column(r1, s, "/World/j", "drive:angular:physics:damping");
    Check(damp >= 1.0 - 1e-9 && damp <= 4.0 + 1e-9, "log-uniform damping inside range", std::to_string(damp));
    Check(std::isnan(Column(r1, s, "/World/j", "drive:angular:physics:maxForce")), "zero is not randomized");
    Check(std::isnan(Column(r1, s, "/World/z", "physics:mass")), "zero mass is not randomized");
    if (s && mass != Column(r1, 0, "/World/a", "physics:mass")) varies = true;
  }
  Check(varies, "samples differ from each other");

  // an unrelated extra body must not move the draws of the existing ones
  Check(RandomizePhysics(stage2, spec, &r3, &err), "randomize with extra body", err);
  Check(Near(Column(r3, 2, "/World/a", "physics:mass"), Column(r1, 2, "/World/a", "physics:mass")), "draws independent of other prims");
  Check(!std::isnan(Column(r3, 0, "/World/b", "physics:mass")), "extra body randomized");

  // re-read each layer through a composed stage and compare against the matrix
  for (size_t s = 0; s < r1.layers.size(); ++s) {
    Write("test_randomize_layer.usda", r1.layers[s]);
    Write("test_randomize_root.usda",
          "#usda 1.0\n(\n    subLayers = [@./test_randomize_layer.usda@, @./test_randomize_base.usda@]\n)\n");
    lightusd::Stage comp;
    Check(lightusd::LoadUSDComposed("test_randomize_root.usda", &comp, &warn, &err), "load composed layer", err);
    for (size_t c = 0; c < r1.parameters.size(); ++c) {
      const RandomizedParameter& p = r1.parameters[c];
      const lightusd::UsdPrim prim = comp.GetPrimAtPath(lightusd::Path(p.path));
      double v = 0;
      Check(lightusd::tydra::phys::GetNum(prim, p.attribute.c_str(), &v) && Near(v, r1.values[s][c], 1e-6), "layer reproduces the matrix",
            p.path + "." + p.attribute + " sample " + std::to_string(s));
    }
    double d[3];
    const lightusd::UsdPrim a = comp.GetPrimAtPath(lightusd::Path("/World/a"));
    double mass = 0;
    lightusd::tydra::phys::GetNum(a, "physics:mass", &mass);
    Check(lightusd::tydra::phys::Vec(lightusd::tydra::phys::Prop(a, "physics:diagonalInertia"), 3, d) && Near(d[2], 0.4 * mass / 2.0, 1e-5),
          "inertia scales with the mass factor");
  }

  RandomizeSpec bad;
  bad.mass = {true, 2.0, 1.0, false};
  RandomizeResult rb;
  Check(!RandomizePhysics(stage, bad, &rb, &err), "reversed range rejected");
  bad.mass = {true, 0.0, 1.0, true};
  Check(!RandomizePhysics(stage, bad, &rb, &err), "log-uniform needs lo > 0");
  RandomizeSpec none;
  Check(RandomizePhysics(stage, none, &rb, &err) && !rb.warnings.empty() && rb.parameters.empty(), "nothing requested warns");

  std::remove("test_randomize_base.usda");
  std::remove("test_randomize_base2.usda");
  std::remove("test_randomize_layer.usda");
  std::remove("test_randomize_root.usda");
  if (g_failures) {
    std::fprintf(stderr, "%d failure(s)\n", g_failures);
    return 1;
  }
  std::puts("domain-randomize tests passed");
  return 0;
}
