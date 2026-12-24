// SPDX-License-Identifier: Apache-2.0
// Unit test for tydra::ComputeMassProperties (src/tydra/mass-properties.cc): closed-form mass and inertia of the
// primitives, a mesh against the same cube, parallel-axis combination, non-uniform scale, authored mass/density
// handling, and that the override layer parses.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>

#include "load-usd.hh"
#include "stage/stage.hh"
#include "tydra/mass-properties.hh"

namespace {
int g_failures = 0;
void Check(bool ok, const char* what, const std::string& detail = {}) {
  if (!ok) {
    ++g_failures;
    std::fprintf(stderr, "FAIL: %s %s\n", what, detail.c_str());
  }
}
bool Near(double a, double b, double rel = 1e-6) { return std::fabs(a - b) <= rel * std::max(1e-12, std::fabs(b)); }
std::string Num(double v) { char b[40]; std::snprintf(b, sizeof b, "%.9g", v); return b; }

std::string Body(const std::string& name, const std::string& attrs, const std::string& children) {
  return "def Xform \"" + name + "\" (prepend apiSchemas = [\"PhysicsRigidBodyAPI\"])\n{\n" + attrs + children + "}\n";
}
std::string Shape(const std::string& type, const std::string& name, const std::string& attrs, const std::string& xform = "") {
  return "def " + type + " \"" + name + "\" (prepend apiSchemas = [\"PhysicsCollisionAPI\"])\n{\n" + attrs +
         (xform.empty() ? "" : "    matrix4d xformOp:transform = " + xform + "\n    uniform token[] xformOpOrder = [\"xformOp:transform\"]\n") + "}\n";
}
std::string Translate(double x, double y, double z) {
  return "((1, 0, 0, 0), (0, 1, 0, 0), (0, 0, 1, 0), (" + Num(x) + ", " + Num(y) + ", " + Num(z) + ", 1))";
}
std::string Scale(double x, double y, double z) {
  return "((" + Num(x) + ", 0, 0, 0), (0, " + Num(y) + ", 0, 0), (0, 0, " + Num(z) + ", 0), (0, 0, 0, 1))";
}

const char* kBoxMesh = R"(def Mesh "m" (prepend apiSchemas = ["PhysicsCollisionAPI"])
{
    int[] faceVertexCounts = [4, 4, 4, 4, 4, 4]
    int[] faceVertexIndices = [0, 3, 2, 1, 4, 5, 6, 7, 0, 1, 5, 4, 1, 2, 6, 5, 2, 3, 7, 6, 3, 0, 4, 7]
    point3f[] points = [(-0.1, -0.1, -0.1), (0.1, -0.1, -0.1), (0.1, 0.1, -0.1), (-0.1, 0.1, -0.1), (-0.1, -0.1, 0.1), (0.1, -0.1, 0.1), (0.1, 0.1, 0.1), (-0.1, 0.1, 0.1)]
}
)";

lightusd::tydra::MassPropertiesResult Run(const std::string& prims, lightusd::tydra::MassPropertiesOptions opt = {},
                                          std::string* usda_out = nullptr,
                                          const char* units = "    metersPerUnit = 1\n") {
  const char* path = "test_mass_properties_stage.usda";
  {
    std::ofstream f(path, std::ios::binary);
    f << "#usda 1.0\n(\n    defaultPrim = \"W\"\n    upAxis = \"Z\"\n" << units << ")\ndef Xform \"W\"\n{\n" << prims << "}\n";
  }
  lightusd::Stage stage;
  std::string warn, err;
  Check(lightusd::LoadUSDComposed(path, &stage, &warn, &err), "load", err);
  std::remove(path);
  lightusd::tydra::MassPropertiesResult r;
  Check(lightusd::tydra::ComputeMassProperties(stage, opt, &r, &err), "compute", err);
  if (usda_out) *usda_out = lightusd::tydra::MassPropertiesToUsda(r);
  return r;
}

void Sorted(const double* d, double* out) {
  std::copy(d, d + 3, out);
  std::sort(out, out + 3);
}

void ExpectInertia(const lightusd::tydra::BodyMassProperties& b, double a, double bb, double c, const char* what) {
  double got[3], want[3] = {a, bb, c};
  Sorted(b.diagonal_inertia, got);
  std::sort(want, want + 3);
  for (int i = 0; i < 3; ++i)
    Check(Near(got[i], want[i], 1e-5), what,
          "got " + Num(got[0]) + " " + Num(got[1]) + " " + Num(got[2]) + " want " + Num(want[0]) + " " + Num(want[1]) + " " + Num(want[2]));
}
}  // namespace

int main() {
  const double pi = 3.14159265358979323846;
  {  // cube 0.2 m, 1000 kg/m^3: m = 8, I = m s^2 / 6
    auto r = Run(Body("b", "", Shape("Cube", "c", "    double size = 0.2\n")));
    Check(r.bodies.size() == 1, "one body");
    const auto& b = r.bodies[0];
    Check(Near(b.mass, 8.0), "cube mass", Num(b.mass));
    ExpectInertia(b, 8 * 0.04 / 6, 8 * 0.04 / 6, 8 * 0.04 / 6, "cube inertia");
    Check(std::fabs(b.com[0]) < 1e-12 && b.write_mass && b.write_inertia, "cube com and writes");
  }
  {  // the default density is in kg/m^3; without metersPerUnit a stage is in centimeters, as in OpenUSD
    const std::string box = Body("b", "", Shape("Cube", "c", "    double size = 10\n"));
    for (const char* units : {"    metersPerUnit = 0.01\n", ""}) {
      const auto r = Run(box, {}, nullptr, units);
      Check(r.bodies.size() == 1 && Near(r.bodies[0].mass, 1.0), "default density of a stage in cm",
            r.bodies.empty() ? "" : Num(r.bodies[0].mass));
      Check(r.warnings.empty() == (*units != 0), "assumed units are reported");
    }
  }
  {  // the scale of the body applies to its shapes; the center of mass is in the body's space
    const std::string box = "        def Cube \"c\" (prepend apiSchemas = [\"PhysicsCollisionAPI\", \"PhysicsMassAPI\"])\n        {\n"
        "            double size = 1\n            double3 xformOp:translate = (2, 0, 0)\n            uniform token[] xformOpOrder = [\"xformOp:translate\"]\n        }\n";
    auto r = Run(Body("b", "        double3 xformOp:scale = (0.1, 0.1, 0.1)\n        uniform token[] xformOpOrder = [\"xformOp:scale\"]\n", box));
    Check(r.bodies.size() == 1 && Near(r.bodies[0].mass, 1.0), "scaled body mass, MassAPI without a density", r.bodies.empty() ? "" : Num(r.bodies[0].mass));
    if (r.bodies.size() == 1) Check(Near(r.bodies[0].com[0], 2.0), "scaled body com", Num(r.bodies[0].com[0]));
  }
  {  // a negative face count is skipped, the rest of the mesh still counts
    std::string mesh = kBoxMesh;
    mesh.replace(mesh.find("[4, 4"), 1, "[-3, ");
    auto r = Run(Body("b", "", mesh));
    Check(r.bodies.size() == 1 && Near(r.bodies[0].mass, 8.0), "negative face count", r.bodies.empty() ? "" : Num(r.bodies[0].mass));
  }
  {  // sphere
    const double m = 1000 * 4.0 / 3 * pi * 0.001;
    auto r = Run(Body("b", "", Shape("Sphere", "s", "    double radius = 0.1\n")));
    ExpectInertia(r.bodies[0], 0.4 * m * 0.01, 0.4 * m * 0.01, 0.4 * m * 0.01, "sphere inertia");
    Check(Near(r.bodies[0].mass, m), "sphere mass");
  }
  {  // cylinder along Y
    const double rad = 0.05, h = 0.4, m = 1000 * pi * rad * rad * h;
    auto r = Run(Body("b", "", Shape("Cylinder", "c", "    double radius = 0.05\n    double height = 0.4\n    uniform token axis = \"Y\"\n")));
    ExpectInertia(r.bodies[0], m * (3 * rad * rad + h * h) / 12, 0.5 * m * rad * rad, m * (3 * rad * rad + h * h) / 12, "cylinder inertia");
  }
  {  // capsule along X: cylinder plus two hemispheres
    const double rad = 0.05, h = 0.3, mc = 1000 * pi * rad * rad * h, mh = 1000 * 2.0 / 3 * pi * rad * rad * rad;  // one hemisphere
    const double axial = 0.5 * mc * rad * rad + 2 * mh * 0.4 * rad * rad;
    const double radial = mc * (3 * rad * rad + h * h) / 12 +
                          2 * mh * (0.4 * rad * rad + h * h / 4 + 3 * h * rad / 8);
    auto r = Run(Body("b", "", Shape("Capsule", "c", "    double radius = 0.05\n    double height = 0.3\n    uniform token axis = \"X\"\n")));
    Check(Near(r.bodies[0].mass, mc + 2 * mh), "capsule mass");
    ExpectInertia(r.bodies[0], axial, radial, radial, "capsule inertia");
  }
  {  // mesh == the same cube
    auto r = Run(Body("b", "", kBoxMesh));
    Check(Near(r.bodies[0].mass, 8.0), "mesh mass", Num(r.bodies[0].mass));
    ExpectInertia(r.bodies[0], 8 * 0.04 / 6, 8 * 0.04 / 6, 8 * 0.04 / 6, "mesh inertia");
  }
  {  // two cubes: parallel axis. Each 0.2 m (m=8, I0=0.05333); centers at x = +-1
    auto r = Run(Body("b", "", Shape("Cube", "a", "    double size = 0.2\n", Translate(1, 0, 0)) +
                                  Shape("Cube", "c", "    double size = 0.2\n", Translate(-1, 0, 0))));
    const auto& b = r.bodies[0];
    const double I0 = 8 * 0.04 / 6;
    Check(Near(b.mass, 16.0) && std::fabs(b.com[0]) < 1e-9, "pair mass and com");
    ExpectInertia(b, 2 * I0, 2 * (I0 + 8.0), 2 * (I0 + 8.0), "pair inertia (parallel axis)");
  }
  {  // off-center shape: com follows, and an unequal scale makes a 0.1 x 0.2 x 0.3 box
    auto r = Run(Body("b", "", Shape("Cube", "c", "    double size = 1\n", Scale(0.1, 0.2, 0.3))));
    const double m = 1000 * 0.006;
    ExpectInertia(r.bodies[0], m * (0.04 + 0.09) / 12, m * (0.01 + 0.09) / 12, m * (0.01 + 0.04) / 12, "scaled box inertia");
    auto o = Run(Body("b", "", Shape("Cube", "c", "    double size = 0.2\n", Translate(0.5, 0, 0))));
    Check(Near(o.bodies[0].com[0], 0.5) && Near(o.bodies[0].diagonal_inertia[0] + o.bodies[0].diagonal_inertia[1] + o.bodies[0].diagonal_inertia[2],
                                               3 * 8 * 0.04 / 6),
          "inertia is about the center of mass");
  }
  {  // authored values: complete bodies are kept, an authored mass keeps its value and scales the inertia
    const std::string cube = Shape("Cube", "c", "    double size = 0.2\n");
    auto kept = Run(Body("b", "    float physics:mass = 3\n    float3 physics:diagonalInertia = (0.1, 0.1, 0.1)\n", cube));
    Check(kept.bodies.empty(), "complete body is left alone");
    auto over = Run(Body("b", "    float physics:mass = 3\n    float3 physics:diagonalInertia = (0.1, 0.1, 0.1)\n", cube), {1000.0, true, false});
    Check(over.bodies.size() == 1 && Near(over.bodies[0].mass, 8.0), "overwrite recomputes");
    auto scaled = Run(Body("b", "    float physics:mass = 4\n", cube));
    Check(scaled.bodies.size() == 1 && Near(scaled.bodies[0].mass, 4.0) && !scaled.bodies[0].write_mass && scaled.bodies[0].write_inertia,
          "authored mass is kept");
    ExpectInertia(scaled.bodies[0], 4 * 0.04 / 6, 4 * 0.04 / 6, 4 * 0.04 / 6, "inertia scaled to the authored mass");
  }
  {  // per-shape density 0 carries no mass; shape mass overrides density; body density replaces the default
    auto r = Run(Body("b", "", Shape("Cube", "visual", "    double size = 0.2\n    float physics:density = 0\n") +
                                  Shape("Cube", "heavy", "    double size = 0.2\n    float physics:mass = 5\n")));
    Check(r.bodies.size() == 1 && Near(r.bodies[0].mass, 5.0) && r.bodies[0].shapes == 1, "shape mass and zero density",
          Num(r.bodies[0].mass));
    auto d = Run(Body("b", "    float physics:density = 500\n", Shape("Cube", "c", "    double size = 0.2\n")));
    Check(Near(d.bodies[0].mass, 4.0), "body density");
    auto e = Run(Body("b", "", Shape("Cube", "c", "    double size = 0.2\n")), {250.0, false, false});
    Check(Near(e.bodies[0].mass, 2.0), "default density option");
  }
  {  // shapes without CollisionAPI count only with all_shapes
    const std::string visual = "def Cube \"v\"\n{\n    double size = 0.2\n}\n";
    Check(Run(Body("b", "", visual)).bodies.empty(), "visual shape ignored");
    Check(Run(Body("b", "", visual), {1000.0, false, true}).bodies.size() == 1, "all_shapes counts it");
  }
  {  // a disabled collider carries no mass, whatever it authors
    const std::string cube = "    double size = 0.2\n";
    auto r = Run(Body("b", "", Shape("Cube", "on", cube) +
                                  Shape("Cube", "off", cube + "    bool physics:collisionEnabled = false\n    float physics:mass = 500\n")));
    Check(r.bodies.size() == 1 && Near(r.bodies[0].mass, 8.0) && r.bodies[0].shapes == 1, "disabled collider ignored");
    auto all = Run(Body("b", "", Shape("Cube", "off", cube + "    bool physics:collisionEnabled = false\n    float physics:mass = 500\n")),
                   {1000.0, false, true});
    Check(all.bodies.size() == 1 && Near(all.bodies[0].mass, 8.0), "all_shapes counts the shape but not its ignored mass");
  }
  {  // a disabled nested body owns nothing: its collider counts for the enabled body above
    const std::string cube = Shape("Cube", "c", "    double size = 0.2\n");
    const std::string off = "    bool physics:rigidBodyEnabled = false\n    float physics:density = 1\n";
    auto r = Run(Body("outer", "", cube + Body("inner", off, Shape("Cube", "d", "    double size = 0.2\n"))));
    Check(r.bodies.size() == 1 && r.bodies[0].path == "/W/outer" && Near(r.bodies[0].mass, 16.0) && r.bodies[0].shapes == 2,
          "disabled nested body skipped", r.bodies.empty() ? "no bodies" : Num(r.bodies[0].mass));
    Check(Run(Body("b", off, cube)).bodies.empty(), "a disabled body gets no mass properties");
  }
  {  // instanced geometry counts for every instance, not only the one that holds the prototype's children
    const char* asset = "test_mass_properties_asset.usda";
    { std::ofstream f(asset, std::ios::binary);
      f << "#usda 1.0\n(\n    defaultPrim = \"A\"\n)\ndef Xform \"A\"\n{\n" << Shape("Cube", "c", "    double size = 0.2\n") << "}\n"; }
    const std::string instance =
        "def Xform \"i\" (\n    instanceable = true\n    prepend references = @./test_mass_properties_asset.usda@\n)\n{\n}\n";
    auto r = Run(Body("first", "", instance) + Body("second", "", instance));
    Check(r.bodies.size() == 2 && Near(r.bodies[0].mass, 8.0) && Near(r.bodies[1].mass, 8.0), "every instance has its mass",
          Num(static_cast<double>(r.bodies.size())));
    // a body below an instance cannot be authored: reported, not written
    { std::ofstream f(asset, std::ios::binary);
      f << "#usda 1.0\n(\n    defaultPrim = \"A\"\n)\ndef Xform \"A\"\n{\n" << Body("inner", "", Shape("Cube", "c", "    double size = 0.2\n")) << "}\n"; }
    auto in = Run("def Xform \"i\" (\n    instanceable = true\n    prepend references = @./test_mass_properties_asset.usda@\n)\n{\n}\n");
    Check(in.bodies.empty() && in.warnings.size() == 1 && in.warnings[0].find("inside an instance") != std::string::npos,
          "instanced body is skipped with a warning");
    std::remove(asset);
  }
  {  // the override layer parses and names the nested prims
    std::string usda;
    Run("def Xform \"robot\"\n{\n" + Body("link", "", Shape("Cube", "c", "    double size = 0.2\n")) + "}\n", {}, &usda);
    Check(usda.find("over \"W\"") != std::string::npos && usda.find("over \"robot\"") != std::string::npos &&
              usda.find("float physics:mass = 8") != std::string::npos && usda.find("quatf physics:principalAxes") != std::string::npos,
          "override layer text", usda);
    const char* path = "test_mass_properties_over.usda";
    { std::ofstream f(path, std::ios::binary); f << usda; }
    lightusd::Stage stage;
    std::string warn, err;
    Check(lightusd::LoadUSDComposed(path, &stage, &warn, &err), "override layer parses", err + "\n" + usda);
    std::remove(path);
  }
  if (g_failures) {
    std::fprintf(stderr, "%d failure(s)\n", g_failures);
    return 1;
  }
  std::puts("mass-properties tests passed");
  return 0;
}
