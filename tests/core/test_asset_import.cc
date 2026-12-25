// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#if defined(__linux__)
#include <pthread.h>
#endif
#include <map>
#include <set>
#include <string>
#include <vector>

#include "c-api/lightusd-import-c.h"
#include "core/minijson.hh"
#include "tydra/asset-import/import.hh"

static lightusd::minijson::Value Report(lightusd_stage* stage) {
  lightusd_string* text = nullptr;
  assert((stage ? lightusd_stage_import_report(stage, &text)
                : lightusd_import_last_report(&text)) == LIGHTUSD_OK);
  auto view = lightusd_string_view(text);
  lightusd::minijson::Value report;
  assert(lightusd::minijson::Parse(std::string(view.data, view.len), &report));
  lightusd_string_destroy(text);
  return report;
}

static lightusd_stage* Import(const char* text, uint32_t format) {
  lightusd_import_options options;
  lightusd_import_options_init(&options);
  options.format = format;
  lightusd_stage* stage = nullptr;
  auto status = lightusd_import_memory(reinterpret_cast<const uint8_t*>(text),
                                       std::strlen(text), "", &options, &stage);
  if (status != LIGHTUSD_OK) std::cerr << lightusd_last_error() << "\n";
  assert(status == LIGHTUSD_OK && stage);
  return stage;
}

// Importer payload checks. A failure is reported and the rest still run.
static int g_failures = 0;
#define CHECK(c)                                              \
  do {                                                        \
    if (!(c)) {                                               \
      std::cerr << __FILE__ << ":" << __LINE__ << ": " #c "\n"; \
      ++g_failures;                                           \
    }                                                         \
  } while (0)

using lightusd::minijson::Value;
namespace import_asset = lightusd::tydra::import_asset;

struct Imported {
  bool ok = false;
  std::string error;
  Value payload;
  std::string warnings;

  // Element of payload[section] by name (null when missing).
  const Value& Named(const char* section, const std::string& name) const {
    static const Value none;
    const Value* list = payload.find(section);
    if (list && list->is_array())
      for (const Value& v : *list)
        if (v.value<std::string>("name", "") == name) return v;
    return none;
  }
  // Shape of a link, `kind` being "visuals" or "collisions".
  const Value& Shape(const std::string& link, const char* kind, const std::string& name) const {
    static const Value none;
    const Value* list = Named("links", link).find(kind);
    if (list && list->is_array())
      for (const Value& v : *list)
        if (v.value<std::string>("name", "") == name) return v;
    return none;
  }
};

using Files = std::map<std::string, std::string>;

// Import `main` from an in-memory file set through a read hook.
static Imported Load(const Files& files, const std::string& main, const char* profile = "newton",
                     bool tessellate = false, size_t* reads = nullptr) {
  import_asset::Options options;
  options.profile = profile;
  options.tessellate_collision_shapes = tessellate;
  options.read = [&files, reads](const std::string& name, const std::string&, std::vector<uint8_t>* data,
                                 std::string* resolved, std::string* err) {
    if (reads) ++*reads;
    const auto found = files.find(name);
    if (found == files.end()) {
      if (err) *err = "no such file: " + name;
      return false;
    }
    data->assign(found->second.begin(), found->second.end());
    *resolved = name;
    return true;
  };
  import_asset::Result result;
  Imported out;
  out.ok = import_asset::BuildPayload(files.at(main), main, options, &result, &out.error);
  out.payload = std::move(result.payload);
  out.warnings = result.warnings;
  return out;
}

static Imported LoadMJCF(const std::string& body, const char* profile = "newton",
                         bool tessellate = false) {
  return Load({{"m.xml", "<mujoco>" + body + "</mujoco>"}}, "m.xml", profile, tessellate);
}

static double At(const Value& array, size_t i) {
  return array.is_array() && i < array.size() ? array[i].get<double>() : std::nan("");
}
static bool Close(double a, double b, double eps = 1e-5) { return std::abs(a - b) <= eps; }
// Column `c` of a column-major 4x4 matrix.
static bool Column(const Value& m, size_t c, double x, double y, double z, double eps = 1e-5) {
  return Close(At(m, 4 * c), x, eps) && Close(At(m, 4 * c + 1), y, eps) && Close(At(m, 4 * c + 2), z, eps);
}
static bool Color(const Value& shape, double r, double g, double b) {
  const Value& c = shape["rgba"];
  return Close(At(c, 0), r) && Close(At(c, 1), g) && Close(At(c, 2), b);
}
// Six times the signed volume of a triangle mesh; positive when it faces out.
static double SignedVolume(const Value& geometry) {
  const Value &p = geometry["positions"], &idx = geometry["indices"];
  double volume = 0;
  for (size_t f = 0; f + 2 < idx.size(); f += 3) {
    double v[3][3];
    for (size_t k = 0; k < 3; ++k)
      for (size_t c = 0; c < 3; ++c) v[k][c] = At(p, 3 * idx[f + k].get<size_t>() + c);
    volume += v[0][0] * (v[1][1] * v[2][2] - v[1][2] * v[2][1]) -
              v[0][1] * (v[1][0] * v[2][2] - v[1][2] * v[2][0]) +
              v[0][2] * (v[1][0] * v[2][1] - v[1][1] * v[2][0]);
  }
  return volume;
}

static const char* kTriangleObj = "v 0 0 0\nv 1 0 0\nv 0 1 0\nv 0 0 1\nf 1 3 2\nf 1 2 4\nf 1 4 3\nf 2 3 4\n";

// Expected values were read from MuJoCo 3.17 (compiled models) and its source.
static void TestMjcfDefaultsAndAttach() {
  // Every top-level <default> writes into the same main class.
  Imported m = LoadMJCF(
      "<default><geom rgba='1 0 0 1' density='50'/><joint damping='7'/></default>"
      "<default><default class='q'><geom rgba='0 0 1 1'/></default></default><worldbody>"
      "<body name='b'><joint name='j'/><geom name='g' size='.1'/><geom name='q' class='q' size='.1'/>"
      "</body></worldbody>");
  CHECK(m.ok);
  CHECK(Color(m.Shape("b", "collisions", "g"), 1, 0, 0));
  CHECK(Color(m.Shape("b", "collisions", "q"), 0, 0, 1));
  CHECK(Close(m.Shape("b", "collisions", "q")["mjc"]["density"].get<double>(), 50));
  CHECK(Close(m.Named("joints", "j")["dynamics"]["damping"].get<double>(), 7));

  Files files;
  files["p.xml"] =
      "<mujoco><compiler angle='radian'/><default><geom density='50'/></default>"
      "<asset><model name='k' file='sub/k.xml'/></asset><worldbody><body name='p'>"
      "<geom name='pg' size='.1'/><attach model='k' prefix='x_'/></body></worldbody></mujoco>";
  files["sub/k.xml"] =
      "<mujoco><compiler eulerseq='ZYX' meshdir='meshes'/>"
      "<default><geom rgba='0 1 0 1' contype='0' conaffinity='0'/><motor ctrlrange='-3 3'/>"
      "<default class='c'><geom rgba='0 0 1 1'/></default></default>"
      "<asset><mesh file='part.obj'/><model name='g' file='g.xml'/></asset>"
      "<worldbody><geom name='wg' size='.1'/>"
      "<body name='kb' euler='10 20 30'><joint name='kj'/><geom name='kg' size='.1'/>"
      "<geom name='kc' class='c' size='.1'/><geom name='km' type='mesh' mesh='part'/><site name='s1'/>"
      "<site name='s2'/><attach model='g' body='gb' prefix='y_'/></body></worldbody>"
      "<equality><weld name='w' body1='world' body2='kb'/></equality>"
      "<actuator><motor name='km' joint='kj'/><motor name='kp' jointinparent='kj'/></actuator>"
      "<sensor><actuatorpos name='a' actuator='km'/>"
      "<framepos name='f' objtype='site' objname='s1' reftype='site' refname='s2'/></sensor></mujoco>";
  files["sub/g.xml"] =
      "<mujoco><worldbody><body name='gb'><geom name='gg' size='.1'/></body></worldbody></mujoco>";
  files["sub/meshes/part.obj"] = kTriangleObj;
  m = Load(files, "p.xml");
  if (!m.ok) std::cerr << m.error << "\n";
  CHECK(m.ok);
  // The child's main defaults stay with the child, the parent's with the parent.
  CHECK(Color(m.Shape("p", "collisions", "pg"), .5, .5, .5));
  CHECK(Close(m.Shape("p", "collisions", "pg")["mjc"]["density"].get<double>(), 50));
  CHECK(Color(m.Shape("x_kb", "visuals", "x_kg"), 0, 1, 0));
  CHECK(!m.Shape("x_kb", "visuals", "x_kg")["mjc"].contains("density"));
  CHECK(Color(m.Shape("x_kb", "visuals", "x_kc"), 0, 0, 1));
  CHECK(Color(m.Shape("x_y_gb", "collisions", "x_y_gg"), .5, .5, .5));  // nested attach
  CHECK(!m.Shape("x_y_gb", "collisions", "x_y_gg")["mjc"].contains("density"));
  // Without `body` the child's whole world is attached; its unnamed mesh asset
  // is known by its prefixed file stem.
  CHECK(Color(m.Shape("p", "visuals", "x_wg"), 0, 1, 0));
  CHECK(m.Shape("x_kb", "visuals", "x_km").is_object());
  // Quaternion (0.944, 0.269, 0.145, 0.128): the child's own euler sequence.
  const double w = 0.943714, x = 0.268536, y = 0.144878, z = 0.127679;
  CHECK(Column(m.Named("links", "x_kb")["matrix"], 0, 1 - 2 * (y * y + z * z), 2 * (x * y + w * z),
               2 * (x * z - w * y), 1e-3));
  // References follow their prefixed targets; the world body keeps its name.
  CHECK(m.Named("sensors", "x_a")["objname"].get<std::string>() == "x_km");
  CHECK(m.Named("sensors", "x_f")["refname"].get<std::string>() == "x_s2");
  CHECK(m.Named("equalities", "x_w")["body1"].get<std::string>().empty());
  CHECK(m.Named("equalities", "x_w")["body2"].get<std::string>() == "x_kb");
  CHECK(Close(At(m.Named("mjcActuators", "x_km")["ctrlRange"], 1), 3));
  CHECK(m.Named("mjcActuators", "x_kp")["targetJoint"].get<std::string>() == "x_kj");

  // A child whose main defaults make visuals leaves the parent's colliders alone.
  m = Load({{"p.xml", "<mujoco><asset><model name='k' file='k.xml'/></asset><worldbody><body name='p'>"
                      "<geom name='pg' size='.1'/><attach model='k' body='kb' prefix='x_'/></body></worldbody></mujoco>"},
            {"k.xml", "<mujoco><default><geom rgba='0 1 0 1' contype='0' conaffinity='0'/></default><worldbody>"
                      "<body name='kb'><geom name='kg' size='.1'/></body></worldbody></mujoco>"}}, "p.xml");
  CHECK(m.ok);
  CHECK(Color(m.Shape("p", "collisions", "pg"), .5, .5, .5));
  CHECK(Color(m.Shape("x_kb", "visuals", "x_kg"), 0, 1, 0));

  // Elements that refer to parts of the model that were not attached stay out.
  const std::string parts =
      "<mujoco><worldbody><body name='a'><joint name='ja'/><geom name='ga' size='.1'/><site name='sa'/></body>"
      "<body name='b'><joint name='jb'/><geom name='gb' size='.1'/><site name='sb'/></body></worldbody>"
      "<tendon><fixed name='tb'><joint joint='jb' coef='1'/></fixed></tendon>"
      "<actuator><motor name='ma' joint='ja'/><motor name='mb' joint='jb'/><motor name='mt' tendon='tb'/></actuator>"
      "<sensor><jointpos name='pa' joint='ja'/><jointpos name='pb' joint='jb'/>"
      "<actuatorpos name='qb' actuator='mb'/>"
      "<framepos name='fab' objtype='site' objname='sa' reftype='site' refname='sb'/></sensor>"
      "<equality><weld name='wa' body1='world' body2='a'/><weld name='wab' body1='a' body2='b'/></equality></mujoco>";
  const auto attach_parts = [&](const std::string& attached) {
    return Load({{"p.xml", "<mujoco><asset><model name='k' file='k.xml'/></asset><worldbody>" + attached +
                               "</worldbody></mujoco>"},
                 {"k.xml", parts}}, "p.xml");
  };
  const auto names = [](const Imported& i, const char* key) {
    std::multiset<std::string> out;
    if (i.payload.contains(key))
      for (const auto& e : i.payload[key]) out.insert(e["name"].get<std::string>());
    return out;
  };
  const auto actuators = [&](const Imported& i) {
    auto out = names(i, "mjcActuators");
    const auto pd = names(i, "actuators");
    out.insert(pd.begin(), pd.end());
    return out;
  };
  using Names = std::multiset<std::string>;
  m = attach_parts("<attach model='k' body='a' prefix='x_'/>");
  CHECK(m.ok);
  CHECK(actuators(m) == Names{"x_ma"});
  CHECK(names(m, "sensors") == Names{"x_pa"});
  CHECK(names(m, "equalities") == Names{"x_wa"});
  // Both parts under one prefix bring everything, once.
  m = attach_parts("<attach model='k' body='a' prefix='x_'/><attach model='k' body='b' prefix='x_'/>");
  CHECK(m.ok);
  CHECK((actuators(m) == Names{"x_ma", "x_mb", "x_mt"}));
  CHECK((names(m, "sensors") == Names{"x_fab", "x_pa", "x_pb", "x_qb"}));
  CHECK((names(m, "equalities") == Names{"x_wa", "x_wab"}));

  // A model that attaches itself fails instead of recursing.
  CHECK(!Load({{"p.xml", "<mujoco><asset><model name='p' file='p.xml'/></asset><worldbody>"
                         "<attach model='p' prefix='a'/></worldbody></mujoco>"}}, "p.xml").ok);

  // Tiny models that each attach the next one twice stop at the expansion budget.
  Files chain;
  for (int i = 0; i < 40; ++i)
    chain["b" + std::to_string(i) + ".xml"] =
        "<mujoco><asset><model name='k' file='b" + std::to_string(i + 1) + ".xml'/></asset><worldbody>"
        "<attach model='k' prefix='a'/><attach model='k' prefix='b'/></worldbody></mujoco>";
  chain["b40.xml"] = "<mujoco><worldbody/></mujoco>";
  size_t reads = 0;
  m = Load(chain, "b0.xml", "newton", false, &reads);
  CHECK(!m.ok && m.error.find("element budget") != std::string::npos && reads < 20000);

  // Asset paths are joined once, for relative sources too.
  Files dirs;
  dirs["dir/r.xml"] =
      "<mujoco><compiler meshdir='meshes'/><asset><mesh name='a' file='a.obj'/></asset><worldbody>"
      "<body name='b'><geom name='g' type='mesh' mesh='a'/></body></worldbody></mujoco>";
  dirs["dir/meshes/a.obj"] = kTriangleObj;
  m = Load(dirs, "dir/r.xml");
  CHECK(m.ok && m.Shape("b", "collisions", "g").is_object());
}

static void TestMjcfAssets() {
  // Inline meshes: explicit faces, or the hull of the vertices.
  Imported m = LoadMJCF(
      "<asset><mesh name='h' vertex='0 0 0 1 0 0 0 1 0 0 0 1' scale='2 2 2'/>"
      "<mesh name='f' vertex='0 0 0 1 0 0 0 1 0 0 0 1' face='0 2 1 0 1 3 0 3 2 1 2 3' "
      "texcoord='0 0 1 0 0 1 1 1'/></asset><worldbody><body name='b'>"
      "<geom name='h' type='mesh' mesh='h'/><geom name='f' type='mesh' mesh='f'/></body></worldbody>");
  CHECK(m.ok);
  CHECK(Close(SignedVolume(m.Shape("b", "collisions", "h")["geometry"]), 1));
  CHECK(Close(At(m.Shape("b", "collisions", "h")["matrix"], 0), 2));
  CHECK(Close(SignedVolume(m.Shape("b", "collisions", "f")["geometry"]), 1));
  CHECK(Close(At(m.Shape("b", "collisions", "f")["geometry"]["uvs"], 1), 1));  // V up
  const std::string bad_face =
      "<asset><mesh name='f' vertex='0 0 0 1 0 0 0 1 0 0 0 1' face='0 2 9'/></asset>"
      "<worldbody><geom type='mesh' mesh='f'/></worldbody>";
  m = LoadMJCF(bad_face);
  CHECK(!m.ok && m.error.find("face index") != std::string::npos);

  // Heightfield text runs top to bottom; without elevations it is flat.
  const std::string tail = "/></asset><worldbody><geom name='g' type='hfield' hfield='h'/></worldbody>";
  m = LoadMJCF("<asset><hfield name='h' nrow='2' ncol='2' size='1 1 .1 .1' elevation='1 1 0 0'" + tail);
  CHECK(m.ok);
  const Value& high = m.Shape("__world_geoms", "collisions", "g")["geometry"]["positions"];
  for (size_t v = 0; v < 4; ++v) CHECK(Close(At(high, 3 * v + 2), At(high, 3 * v + 1) > 0 ? .1 : 0));
  m = LoadMJCF("<asset><hfield name='h' nrow='4' ncol='4' size='1 1 .1 .1'" + tail);
  CHECK(m.ok);
  CHECK(m.Shape("__world_geoms", "collisions", "g")["geometry"]["positions"].size() == 48);
  m = LoadMJCF("<asset><hfield name='h' nrow='2' ncol='2' size='1 1 .1 .1' elevation='1 1 0'" + tail);
  CHECK(!m.ok && m.error.find("elevation") != std::string::npos);
  CHECK(!LoadMJCF("<asset><hfield name='h' nrow='2000000000' ncol='2000000000' size='1 1 1 1'" + tail).ok);

  // An unnamed texture is known by its file stem; <layer role="rgb"> is the
  // color texture and other roles are reported.
  Files files;
  files["wood.png"] = "png";
  files["m.xml"] =
      "<mujoco><asset><texture type='2d' file='wood.png'/><material name='w' texture='wood'/>"
      "<texture name='t' type='2d' builtin='checker' width='4' height='4'/>"
      "<material name='lay'><layer texture='t' role='rgb'/><layer texture='t' role='normal'/></material>"
      "</asset><worldbody/></mujoco>";
  m = Load(files, "m.xml");
  CHECK(m.ok);
  CHECK(m.Named("materials", "w")["texture"].get<std::string>() == "wood.png");
  CHECK(m.Named("materials", "lay")["texture"].get<std::string>().find("builtin_t") != std::string::npos);
  CHECK(m.warnings.find("role `normal`") != std::string::npos);

  // Authored materials keep any name next to a mesh file's.
  files.clear();
  files["a.obj"] = std::string("mtllib a.mtl\nusemtl red\n") + kTriangleObj;
  files["a.mtl"] = "newmtl red\nKd 1 0 0\n";
  files["m.xml"] =
      "<mujoco><asset><mesh name='a' file='a.obj'/><material name='obj_red' rgba='1 0 0 1'/>"
      "<material name='obj_0_red' rgba='0 0 1 1'/></asset><worldbody><body name='b'>"
      "<geom name='s' size='.1' material='obj_red'/><geom name='g' type='mesh' mesh='a'/></body>"
      "</worldbody></mujoco>";
  m = Load(files, "m.xml");
  CHECK(m.ok);
  CHECK(m.payload["materials"].size() == 3);
  CHECK(m.Named("materials", "obj_red").is_object());
  CHECK(Close(At(m.Named("materials", "obj_0_red")["rgba"], 2), 1));
  const Value& g = m.Shape("b", "collisions", "g")["geometry"];
  CHECK(g["materialNames"][g["materialIndices"][0].get<size_t>()].get<std::string>() == "obj_0_red_");
}

static void TestMjcfShapes() {
  // fromto: local Z points from the second point to the first, and a box or
  // ellipsoid is as wide as it is deep.
  Imported m = LoadMJCF(
      "<worldbody><body name='b'><geom name='c' type='capsule' size='.05' fromto='0 0 0 0 0 1'/>"
      "<geom name='x' type='box' size='.02' fromto='0 0 0 .3 .2 .5'/>"
      "<geom name='y' type='box' size='.02 .07' fromto='0 0 0 0 0 1'/>"
      "<site name='s' type='capsule' size='.01' fromto='0 0 0 0 0 1'/>"
      "<site name='e' type='ellipsoid' size='.01 .03' fromto='0 0 0 0 0 1'/></body>"
      "<body name='d'><geom type='box' size='.02 .07' density='1000' fromto='0 0 0 0 0 1'/></body></worldbody>");
  CHECK(m.ok);
  CHECK(Column(m.Shape("b", "collisions", "c")["matrix"], 2, 0, 0, -1));
  CHECK(Column(m.Shape("b", "collisions", "c")["matrix"], 0, 1, 0, 0));
  const Value& box = m.Shape("b", "collisions", "x")["matrix"];
  const auto length = [&](const Value& matrix, size_t c) {
    return std::sqrt(At(matrix, 4 * c) * At(matrix, 4 * c) + At(matrix, 4 * c + 1) * At(matrix, 4 * c + 1) +
                     At(matrix, 4 * c + 2) * At(matrix, 4 * c + 2));
  };
  CHECK(Close(length(box, 0), .02) && Close(length(box, 1), .02) && Close(length(box, 2), .308221));
  CHECK(Column(box, 2, -.15, -.1, -.25));
  CHECK(Close(length(m.Shape("b", "collisions", "y")["matrix"], 1), .02));
  CHECK(Column(m.Named("sites", "s")["matrix"], 2, 0, 0, -1));
  CHECK(Close(At(m.Named("sites", "e")["sizes"], 1), .01) && Close(At(m.Named("sites", "e")["sizes"], 2), .5));
  CHECK(Close(m.Named("links", "d")["inertial"]["mass"].get<double>(), 8 * .02 * .02 * .5 * 1000));

  // Tessellated shapes face out, and a plane's surface stays at z = 0.
  m = LoadMJCF(
      "<worldbody><geom name='p' type='plane' size='2 3 .05'/><body name='b'>"
      "<geom name='x' type='box' size='.5 .5 .5'/><geom name='c' type='cylinder' size='.5 .5'/>"
      "</body></worldbody>", "newton", true);
  CHECK(m.ok);
  CHECK(Close(SignedVolume(m.Shape("b", "collisions", "x")["geometry"]), 6));
  CHECK(Close(SignedVolume(m.Shape("b", "collisions", "c")["geometry"]), 6 * .772542));  // a 20-gon
  const Value& plane = m.Shape("__world_geoms", "collisions", "p")["geometry"]["positions"];
  double top = -1;
  for (size_t i = 2; i < plane.size(); i += 3) top = std::max(top, At(plane, i));
  CHECK(plane.size() > 0 && top == 0);
}

static void TestMjcfElements() {
  Imported m = LoadMJCF(
      "<worldbody><body name='a'><joint name='ball' type='ball'/><geom name='a' size='.1'/>"
      "<site name='crank'/></body><body name='b'><joint name='sl' type='slide'/><geom name='g' size='.1'/>"
      "<site name='slide'/></body></worldbody>"
      "<actuator><motor name='m' jointinparent='ball' gear='1 0 0'/>"
      "<motor name='c' cranksite='crank' slidersite='slide' cranklength='.3'/>"
      "<motor name='r' joint='sl' jointinparent='true'/></actuator>"
      "<sensor><distance name='d' geom1='a' body2='b' cutoff='1'/></sensor>"
      "<equality><weld name='w' body1='world' body2='b'/></equality>");
  CHECK(m.ok);
  CHECK(m.Named("mjcActuators", "m")["targetJoint"].get<std::string>() == "ball");
  CHECK(m.Named("mjcActuators", "m")["jointInParent"].get<bool>());
  CHECK(m.Named("mjcActuators", "c")["targetSite"].get<std::string>() == "crank");
  CHECK(m.Named("mjcActuators", "c")["sliderSite"].get<std::string>() == "slide");
  CHECK(m.Named("mjcActuators", "r")["targetJoint"].get<std::string>() == "sl");
  CHECK(m.Named("mjcActuators", "r")["jointInParent"].get<bool>());
  const Value& d = m.Named("sensors", "d");
  CHECK(d["objtype"].get<std::string>() == "geom" && d["objname"].get<std::string>() == "a");
  CHECK(d["reftype"].get<std::string>() == "body" && d["refname"].get<std::string>() == "b");
  // The weld to the world survives to USD.
  auto* stage = Import(
      "<mujoco><worldbody><body name='b'><freejoint/><geom size='.1'/></body></worldbody>"
      "<equality><weld name='w' body1='world' body2='b'/></equality></mujoco>", LIGHTUSD_IMPORT_MJCF);
  auto weld = lightusd_stage_prim_at_path(stage, "/World/Equalities/w");
  CHECK(lightusd_prim_is_valid(weld) && lightusd_rel_target_count(weld, "physics:body1") == 1);
  lightusd_stage_destroy(stage);
}

static std::string Dae(const std::string& primitives, const std::string& nodes,
                       const std::string& scene) {
  return "<COLLADA><asset><up_axis>Z_UP</up_axis></asset><library_geometries><geometry id='g'><mesh>"
         "<source id='p'><float_array>0 0 0 1 0 3 0 1 0</float_array><technique_common><accessor stride='3'/>"
         "</technique_common></source>"
         "<source id='n'><float_array>-0.948683298 0 0.316227766</float_array><technique_common>"
         "<accessor stride='3'/></technique_common></source>"
         "<source id='t'><float_array>0.25 0.5</float_array><technique_common><accessor stride='2'/>"
         "</technique_common></source>"
         "<vertices id='v'><input semantic='POSITION' source='#p'/></vertices>" + primitives +
         "</mesh></geometry></library_geometries><library_nodes>" + nodes + "</library_nodes>"
         "<library_visual_scenes><visual_scene id='s'>" + scene + "</visual_scene></library_visual_scenes>"
         "<scene><instance_visual_scene url='#s'/></scene></COLLADA>";
}

static Imported LoadDae(const std::string& dae) {
  return Load({{"r.urdf", "<robot name='r'><link name='l'><visual name='v'><geometry><mesh filename='a.dae'/>"
                          "</geometry></visual></link></robot>"}, {"a.dae", dae}}, "r.urdf");
}

static void TestDae() {
  const std::string full =
      "<triangles><input semantic='VERTEX' source='#v' offset='0'/><input semantic='NORMAL' source='#n' "
      "offset='1'/><input semantic='TEXCOORD' source='#t' offset='2'/><p>0 0 0 1 0 0 2 0 0</p></triangles>";
  const std::string plain =
      "<triangles><input semantic='VERTEX' source='#v' offset='0'/><p>0 1 2</p></triangles>";
  const std::string instance = "<instance_geometry url='#g'/>";
  // Each node instances the next twice: 2^60 paths to an empty node.
  std::string nodes;
  for (int i = 0; i < 60; ++i) {
    const std::string next = "<instance_node url='#n" + std::to_string(i + 1) + "'/>";
    nodes += "<node id='n" + std::to_string(i) + "'>" + next + next + "</node>";
  }
  nodes += "<node id='n60'/>";
  Imported bomb = LoadDae(Dae(full, nodes, "<node>" + instance + "<instance_node url='#n0'/></node>"));
  CHECK(!bomb.ok && bomb.error.find("instances exceed") != std::string::npos);
  // A <vertices> that names itself as its source.
  CHECK(!LoadDae(Dae("<vertices id='w'><input semantic='POSITION' source='#w'/></vertices><triangles>"
                     "<input semantic='VERTEX' source='#w'/><p>0 1 2</p></triangles>", "",
                     "<node>" + instance + "</node>")).ok);
  CHECK(!LoadDae(Dae(full, "<node id='c'><instance_node url='#c'/></node>",
                     "<node>" + instance + "<instance_node url='#c'/></node>")).ok);

  // Normals follow a non-uniform scale by the inverse transpose.
  const auto geometry = [](const Imported& m) -> const Value& {
    return m.Named("links", "l")["visuals"][0]["geometry"];
  };
  // (-3, 0, 1) / sqrt(10) on the plane z = 3x; scaled by 3 in z: z = 9x.
  Imported m = LoadDae(Dae(full, "", "<node><scale>1 1 3</scale>" + instance + "</node>"));
  CHECK(m.ok);
  CHECK(Close(At(geometry(m)["normals"], 0), -9 / std::sqrt(82.0)) &&
        Close(At(geometry(m)["normals"], 2), 1 / std::sqrt(82.0)));
  // A mirrored part keeps its winding in line with its normals.
  m = LoadDae(Dae(full, "", "<node><scale>-1 1 1</scale>" + instance + "</node>"));
  CHECK(m.ok);
  {
    const Value &p = geometry(m)["positions"], &i = geometry(m)["indices"], &n = geometry(m)["normals"];
    double v[3][3], dot = 0;
    for (size_t k = 0; k < 3; ++k)
      for (size_t c = 0; c < 3; ++c) v[k][c] = At(p, 3 * i[k].get<size_t>() + c);
    for (size_t c = 0; c < 3; ++c) {
      const size_t a = (c + 1) % 3, b = (c + 2) % 3;
      dot += At(n, c) * ((v[1][a] - v[0][a]) * (v[2][b] - v[0][b]) - (v[1][b] - v[0][b]) * (v[2][a] - v[0][a]));
    }
    CHECK(dot > 0);
  }
  // Parts with and without UVs and normals in one mesh.
  for (const std::string& both : {full + plain, plain + full}) {
    m = LoadDae(Dae(both, "", "<node>" + instance + "</node>"));
    CHECK(m.ok);
    const Value &uvs = geometry(m)["uvs"], &normals = geometry(m)["normals"];
    const size_t textured = both.compare(0, full.size(), full) == 0 ? 0 : 3, bare = 3 - textured;
    CHECK(uvs.size() == 12 && Close(At(uvs, 2 * textured), .25) && Close(At(uvs, 2 * bare), 0));
    CHECK(normals.size() == 18 && Close(At(normals, 3 * bare), -3 / std::sqrt(10.0)));
  }
}

static void TestUrdfMaterialsAndObjTags() {
  const std::string shape = "<geometry><sphere radius='.1'/></geometry>";
  Imported m = Load({{"r.urdf", "<robot name='r'><link name='a'>"
      "<visual name='x'>" + shape + "<material name=''><color rgba='1 0 0 1'/></material></visual>"
      "<visual name='y'>" + shape + "<material><color rgba='0 1 0 1'/></material></visual>"
      "<visual name='z'>" + shape + "<material><color rgba='0 0 1 1'/></material></visual>"
      "<visual name='n'>" + shape + "<material name='a_material_1'><color rgba='1 1 1 1'/></material></visual>"
      "</link></robot>"}}, "r.urdf");
  CHECK(m.ok);
  const auto bound = [&](const char* visual, size_t channel) {
    const std::string name = m.Shape("a", "visuals", visual).value<std::string>("material", "");
    const Value& rgba = m.Named("materials", name)["rgba"];
    double sum = At(rgba, 0) + At(rgba, 1) + At(rgba, 2);
    return !name.empty() && Close(At(rgba, channel), 1) && Close(sum, 1);
  };
  CHECK(bound("x", 0) && bound("y", 1) && bound("z", 2));

  // Subdivision tags need the index tables; other imports expand the corners.
  const std::string obj =
      "v 0 0 0\nv 1 0 0\nv 1 1 0\nv 0 1 0\nvt 0 0\nvt 1 0\nvt 1 1\nvt 0 1\n"
      "vn 0 0 1\nf 1/4/1 2/3/1 3/2/1\nf 1/4/1 3/2/1 4/1/1\n";
  for (const char* tag : {"", "t scheme 0/0/1 catmark\n"}) {
    const std::string text = obj + tag;
    for (const char* kind : {"obj", "mjcf", "urdf"}) {
      Value geometry;
      if (std::string(kind) == "obj") {
        m = Load({{"a.obj", text}}, "a.obj");
        geometry = m.Named("links", "Geometry")["visuals"][0]["geometry"];
      } else if (std::string(kind) == "mjcf") {
        m = Load({{"a.obj", text}, {"m.xml", "<mujoco><asset><mesh name='a' file='a.obj'/></asset><worldbody>"
            "<body name='b'><geom name='g' type='mesh' mesh='a' contype='0' conaffinity='0' mass='1'/></body>"
            "</worldbody></mujoco>"}}, "m.xml");
        geometry = m.Shape("b", "visuals", "g")["geometry"];
      } else {
        m = Load({{"a.obj", text}, {"r.urdf", "<robot name='r'><link name='l'><visual><geometry>"
            "<mesh filename='a.obj'/></geometry></visual></link></robot>"}}, "r.urdf");
        geometry = m.Named("links", "l")["visuals"][0]["geometry"];
      }
      CHECK(m.ok);
      const size_t points = geometry["positions"].size() / 3;
      CHECK(points == 4 && geometry["normals"].size() == 12 && geometry["uvs"].size() == 8);
      for (size_t i = 0; i < points; ++i)  // the corner at the origin has vt 4
        if (Close(At(geometry["positions"], 3 * i), 0) && Close(At(geometry["positions"], 3 * i + 1), 0))
          CHECK(Close(At(geometry["uvs"], 2 * i), 0) && Close(At(geometry["uvs"], 2 * i + 1), 1));
      CHECK((m.warnings.find("subdivision tags") != std::string::npos) == (*tag != 0));
    }
  }
}

int main() {
  TestMjcfDefaultsAndAttach();
  TestMjcfAssets();
  TestMjcfShapes();
  TestMjcfElements();
  TestDae();
  TestUrdfMaterialsAndObjTags();
  auto* stage = Import("v 0 0 0\nv 1 0 0\nv 1 1 0\nv 0 1 0\nf 1 2 3 4\n",
                       LIGHTUSD_IMPORT_OBJ);
  auto mesh = lightusd_stage_prim_at_path(stage, "/World/Links/Geometry/mesh");
  assert(lightusd_prim_is_valid(mesh));
  lightusd_value_view counts{};
  assert(lightusd_attr_get(mesh, "faceVertexCounts", &counts) == LIGHTUSD_OK);
  assert(counts.count == 1 && static_cast<const int32_t*>(counts.data)[0] == 4);
  auto report = Report(stage);
  assert(report["version"].get<int>() == 1);
  assert(report["status"].get<std::string>() == "success");
  assert(report["counts"]["output_vertices"].get<int>() == 4);
  lightusd_string* warnings = nullptr;
  assert(lightusd_stage_take_warnings(stage, &warnings) == LIGHTUSD_OK);
  lightusd_string_destroy(warnings);
  assert(Report(stage).dump() == report.dump());
  lightusd_stage_destroy(stage);
#ifdef LIGHTUSD_WITH_USDFBX
  {
    // FBX: explicit format, AUTO by extension and by binary magic.
#define FBX_REQUIRE(c) do { if (!(c)) { std::cerr << "FBX: " #c "\n"; std::exit(1); } } while (0)
    const char* fbx =
        "FBXHeaderExtension: {\nFBXVersion: 7400\n}\nObjects: {\n"
        "Geometry: 1, \"Geometry::tri\", \"Mesh\" {\nVertices: *9 { a: 0,0,0,1,0,0,0,1,0 }\n"
        "PolygonVertexIndex: *3 { a: 0,1,-3 }\n}\nModel: 2, \"Model::tri\", \"Mesh\" {\n}\n"
        "Model: 3, \"Model::curve\", \"NurbsCurve\" {\n}\nGeometry: 4, \"Geometry::curve\", \"NurbsCurve\" {\n}\n}\n"
        "Connections: {\nC: \"OO\",1,2\nC: \"OO\",2,0\nC: \"OO\",3,0\nC: \"OO\",4,3\n}\n";
    for (int mode = 0; mode < 2; ++mode) {
      lightusd_import_options options;
      lightusd_import_options_init(&options);
      options.format = mode == 0 ? LIGHTUSD_IMPORT_FBX : LIGHTUSD_IMPORT_AUTO;
      lightusd_stage* fs = nullptr;
      FBX_REQUIRE(lightusd_import_memory(reinterpret_cast<const uint8_t*>(fbx), std::strlen(fbx),
                                         mode == 0 ? "" : "scene.fbx", &options, &fs) == LIGHTUSD_OK);
      auto tri = lightusd_stage_prim_at_path(fs, "/World/Geometry/tri");
      FBX_REQUIRE(lightusd_prim_is_valid(tri));
      lightusd_value_view pts{};
      FBX_REQUIRE(lightusd_attr_get(tri, "points", &pts) == LIGHTUSD_OK && pts.count == 3);
      auto rep = Report(fs);
      FBX_REQUIRE(rep["status"].get<std::string>() == "success");
      FBX_REQUIRE(rep.dump().find("fbx.geometry_NurbsCurve") != std::string::npos);
      lightusd_stage_destroy(fs);
    }
    // unsupported_policy=error rejects the NURBS curve
    lightusd_import_options strict;
    lightusd_import_options_init(&strict);
    strict.format = LIGHTUSD_IMPORT_FBX;
    strict.settings_json = "{\"unsupported_policy\":\"error\"}";
    lightusd_stage* fs = nullptr;
    FBX_REQUIRE(lightusd_import_memory(reinterpret_cast<const uint8_t*>(fbx), std::strlen(fbx), "", &strict,
                                       &fs) != LIGHTUSD_OK && !fs);
    // binary magic (no extension); a truncated header is a parse error
    const uint8_t bin[] = {'K', 'a', 'y', 'd', 'a', 'r', 'a', ' ', 'F', 'B', 'X', ' ', 'B', 'i', 'n', 'a',
                           'r', 'y', ' ', ' ', 0, 0x1a, 0, 0xe8, 0x1c, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    lightusd_import_options autodetect;
    lightusd_import_options_init(&autodetect);
    FBX_REQUIRE(lightusd_import_memory(bin, sizeof(bin), "", &autodetect, &fs) == LIGHTUSD_OK && fs);
    FBX_REQUIRE(lightusd_prim_is_valid(lightusd_stage_prim_at_path(fs, "/World")));
    lightusd_stage_destroy(fs);
    fs = nullptr;
    FBX_REQUIRE(lightusd_import_memory(bin, 26, "", &autodetect, &fs) == LIGHTUSD_ERR_PARSE && !fs);
    // format 6 is not a format (4 is glTF, 5 is FBX)
    lightusd_import_options reserved;
    lightusd_import_options_init(&reserved);
    reserved.format = 7;  // 6 is Maya
    FBX_REQUIRE(lightusd_import_memory(bin, sizeof(bin), "", &reserved, &fs) == LIGHTUSD_ERR_INVALID_ARG);
#undef FBX_REQUIRE
  }
#endif
  const char* solver = R"(<mujoco><option solver="Newton" integrator="RK4" noslip_tolerance="0"/>
<default><geom solimp=".8 .9 .02 .4 3" solref=".03 .8"/>
<default class="child"><geom solimp=".7 .85 .01" solref=".05"/></default></default>
<worldbody><body name="body"><joint name="j"/>
<geom name="shape" class="child" type="sphere" size=".2" solimp=".6 .8"/>
</body></worldbody></mujoco>)";
  stage = Import(solver, LIGHTUSD_IMPORT_MJCF);
  // A visible collider is one prim (its visual and collider roles merged).
  const auto shape = lightusd_stage_prim_at_path(stage, "/World/Links/body/shape");
  assert(!lightusd_prim_is_valid(lightusd_stage_prim_at_path(stage, "/World/Links/body/shape1")));
  lightusd_value_view values{};
  assert(lightusd_attr_get(shape, "mjc:solimp", &values) == LIGHTUSD_OK);
  assert(values.is_array && values.storage == LIGHTUSD_COMP_FLOAT64 && values.count == 5);
  const double expected[] = {.6, .8, .01, .4, 3.};
  for (size_t i = 0; i < 5; ++i)
    assert(std::abs(static_cast<const double*>(values.data)[i] - expected[i]) < 1e-12);
  assert(lightusd_attr_get(shape, "mjc:solref", &values) == LIGHTUSD_OK);
  assert(values.is_array && values.storage == LIGHTUSD_COMP_FLOAT64 && values.count == 2);
  assert(std::abs(static_cast<const double*>(values.data)[0] - .05) < 1e-12);
  assert(std::abs(static_cast<const double*>(values.data)[1] - .8) < 1e-12);
  assert(Report(stage)["counts"]["completed_solver_arrays"].get<int>() > 0);
  lightusd_stage_destroy(stage);
  // A link without inertia or shapes would be a ghost frame (no APIs).
  stage = Import("<robot><link name='base'><inertial><mass value='1'/>"
                 "<inertia ixx='1' iyy='1' izz='1' ixy='0' ixz='0' iyz='0'/></inertial>"
                 "</link></robot>", LIGHTUSD_IMPORT_URDF);
  auto base = lightusd_stage_prim_at_path(stage, "/World/Links/base");
  lightusd_value* schemas = nullptr;
  assert(lightusd_prim_get_metadata(base, "apiSchemas", &schemas) ==
         LIGHTUSD_OK);
  lightusd_value_destroy(schemas);
  lightusd_stage_destroy(stage);
  lightusd_import_options options;
  lightusd_import_options_init(&options);
  options.format = LIGHTUSD_IMPORT_OBJ;
  options.max_memory_bytes = 4;
  stage = reinterpret_cast<lightusd_stage*>(uintptr_t(1));
  assert(lightusd_import_memory(reinterpret_cast<const uint8_t*>("invalid"), 7,
                                "", &options,
                                &stage) == LIGHTUSD_ERR_RESOURCE_LIMIT);
  assert(!stage);
  report = Report(nullptr);
  assert(report["status"].get<std::string>() == "failed");
  assert(report["limits"]["max_memory_bytes"].get<int>() == 4);
  options.struct_size = 0;
  assert(lightusd_import_memory(nullptr, 0, "", &options, &stage) ==
         LIGHTUSD_ERR_INVALID_ARG);
  assert(!stage);
  assert(Report(nullptr).empty());
  lightusd_string* invalid = reinterpret_cast<lightusd_string*>(uintptr_t(1));
  assert(lightusd_stage_import_report(nullptr, &invalid) == LIGHTUSD_ERR_INVALID_ARG);
  assert(!invalid);
  assert(lightusd_import_last_report(nullptr) == LIGHTUSD_ERR_INVALID_ARG);
  lightusd_import_options_init(&options);
  options.format = LIGHTUSD_IMPORT_MJCF;
  const char* oversized = "<mujoco><worldbody><body><geom size='.1' solref='1 2 3'/></body></worldbody></mujoco>";
  assert(lightusd_import_memory(reinterpret_cast<const uint8_t*>(oversized),
      std::strlen(oversized), "memory:physics.xml", &options, &stage) == LIGHTUSD_ERR_PARSE);
  assert(!stage);
  assert(Report(nullptr)["error"].get<std::string>().find("Too many MJCF solver values") != std::string::npos);
  options.settings_json = "{\"unsupported_policy\":\"error\"}";
  const char* unsupported = "<mujoco><worldbody><body name='base'/></worldbody><deformable><flex name='cloth'/></deformable></mujoco>";
  assert(lightusd_import_memory(reinterpret_cast<const uint8_t*>(unsupported),
      std::strlen(unsupported), "memory:physics.xml", &options, &stage) == LIGHTUSD_ERR_PARSE);
  assert(!stage);
  report = Report(nullptr);
  assert(report["status"].get<std::string>() == "failed");
  assert(report["features"][size_t(0)]["disposition"].get<std::string>() == "rejected");
  options.settings_json = "{\"unsupported_policy\":\"preserve\"}";
  assert(lightusd_import_memory(reinterpret_cast<const uint8_t*>(unsupported),
      std::strlen(unsupported), "memory:physics.xml", &options, &stage) == LIGHTUSD_OK);
  assert(Report(stage)["features"][size_t(0)]["disposition"].get<std::string>() == "preserved");
  lightusd_string* text = nullptr;
  assert(lightusd_stage_export_usda(stage, &text) == LIGHTUSD_OK);
  const auto view = lightusd_string_view(text);
  assert(std::string(view.data, view.len).find("lightusdImportUnsupported") != std::string::npos);
  lightusd_string_destroy(text);
  lightusd_stage_destroy(stage);

  // The importer can approximate reduced flexcomp DOFs and skip interpolated
  // raw flexes, but preserve mode must retain the original non-executable XML.
  const char* reduced_flexcomp =
      "<mujoco><worldbody><flexcomp name='radial' type='grid' dim='2' "
      "count='2 2 1' spacing='.1 .1 .1' dof='radial'/></worldbody></mujoco>";
  lightusd_import_options_init(&options);
  options.format = LIGHTUSD_IMPORT_MJCF;
  options.settings_json = "{\"profile\":\"newton\",\"unsupported_policy\":\"preserve\"}";
  assert(lightusd_import_memory(reinterpret_cast<const uint8_t*>(reduced_flexcomp),
      std::strlen(reduced_flexcomp), "memory:reduced-flexcomp.xml", &options, &stage) ==
      LIGHTUSD_OK);
  report = Report(stage);
  assert(report["features"][size_t(0)]["disposition"].get<std::string>() == "preserved");
  assert(lightusd_stage_export_usda(stage, &text) == LIGHTUSD_OK);
  auto preserved = lightusd_string_view(text);
  const std::string reduced_usda(preserved.data, preserved.len);
  assert(reduced_usda.find("lightusdImportUnsupported") != std::string::npos);
  assert(reduced_usda.find("dof") != std::string::npos &&
         reduced_usda.find("radial") != std::string::npos);
  lightusd_string_destroy(text);
  lightusd_stage_destroy(stage);

  const char* interpolated_flex = R"(<mujoco><worldbody>
    <body name="v0"/><body name="v1"/>
  </worldbody><deformable><flex name="interpolated" body="v0 v1"
    vertex="0 0 0 1 0 0" element="0 1" dim="1" node="0 1" dof="0 1"/>
  </deformable></mujoco>)";
  assert(lightusd_import_memory(reinterpret_cast<const uint8_t*>(interpolated_flex),
      std::strlen(interpolated_flex), "memory:interpolated-flex.xml", &options, &stage) ==
      LIGHTUSD_OK);
  report = Report(stage);
  assert(report["features"][size_t(0)]["disposition"].get<std::string>() == "preserved");
  assert(!lightusd_prim_is_valid(
      lightusd_stage_prim_at_path(stage, "/World/Deformables/interpolated")));
  assert(lightusd_stage_export_usda(stage, &text) == LIGHTUSD_OK);
  preserved = lightusd_string_view(text);
  const std::string interpolated_usda(preserved.data, preserved.len);
  assert(interpolated_usda.find("lightusdImportUnsupported") != std::string::npos);
  assert(interpolated_usda.find("node") != std::string::npos &&
         interpolated_usda.find("dof") != std::string::npos);
  lightusd_string_destroy(text);
  lightusd_stage_destroy(stage);

  // Newton profile paths in one model (also the sanitizer target): inferred
  // inertia, stacked joints, expanded actuators, sites below bodies, every
  // equality kind and physics materials; then the legacy and openusd profiles.
  const char* robot = R"(<mujoco><compiler inertiagrouprange="0 4"/><worldbody>
<body name="a" pos="0 0 1"><freejoint/><geom type="capsule" fromto="0 0 0 .2 0 0" size=".05" friction=".8"/>
<geom type="box" size=".1 .1 .1" contype="0" conaffinity="0" group="4"/><site name="sa" pos=".1 0 0"/>
<body name="b" pos=".3 0 0"><joint name="j1" axis="0 1 0" range="-30 30" damping="2" armature=".1"/>
<joint name="j2" type="slide" axis="1 0 0" limited="false" range="-1 1"/>
<geom type="ellipsoid" size=".05 .06 .07" density="300"/><site name="sb" pos="-.1 0 0"/></body>
<body name="c" pos="0 .3 0"><joint name="j3" axis="1 0 0"/><geom type="sphere" size=".04"/></body></body>
</worldbody><equality><connect site1="sa" site2="sb"/><weld body1="c"/>
<joint joint1="j3" joint2="j1" polycoef="0 -1 0 0 0" active="false"/></equality>
<actuator><position joint="j1" kp="5" kv=".5"/><motor joint="j3" gear="2"/>
<velocity joint="j2"/></actuator></mujoco>)";
  for (const char* profile : {"newton", "legacy", "openusd"}) {
    lightusd_import_options_init(&options);
    options.format = LIGHTUSD_IMPORT_MJCF;
    const std::string settings = std::string("{\"profile\":\"") + profile + "\"}";
    options.settings_json = settings.c_str();
    assert(lightusd_import_memory(reinterpret_cast<const uint8_t*>(robot), std::strlen(robot),
                                  "memory:robot.xml", &options, &stage) == LIGHTUSD_OK);
    const bool legacy = std::string(profile) == "legacy";
    auto a = lightusd_stage_prim_at_path(stage, "/World/Links/a");
    lightusd_value_view mass{};
    assert((lightusd_attr_get(a, "physics:mass", &mass) == LIGHTUSD_OK) == !legacy);
    auto site = lightusd_stage_prim_at_path(stage, "/World/Links/a/sa");
    assert(lightusd_prim_is_valid(site) == !legacy);
    // Unnamed equalities are numbered in kept order (legacy skips the site
    // connect), so find the weld by name prefix.
    auto weld = lightusd_stage_prim_at_path(stage, legacy ? "/World/Equalities/weld_0"
                                                          : "/World/Equalities/weld_1");
    assert(lightusd_prim_is_valid(weld));
    auto drive = lightusd_stage_prim_at_path(stage, legacy ? "/World/Actuators/position_j1"
                                                           : "/World/MjcActuators/position_j1");
    // openusd keeps MjcPhysics records (MjcActuator) but no Newton data.
    assert(lightusd_prim_is_valid(drive));
    lightusd_string* usda = nullptr;
    assert(lightusd_stage_export_usda(stage, &usda) == LIGHTUSD_OK);
    const auto out = lightusd_string_view(usda);
    const std::string body(out.data, out.len);
    assert((body.find("newton:") != std::string::npos) == (std::string(profile) != "openusd"));
    assert((body.find("PhysicsMaterialAPI") != std::string::npos) == !legacy);
    lightusd_string_destroy(usda);
    lightusd_stage_destroy(stage);
  }
  options.settings_json = "{\"profile\":\"bogus\"}";
  assert(lightusd_import_memory(reinterpret_cast<const uint8_t*>(robot), std::strlen(robot),
                                "memory:robot.xml", &options, &stage) == LIGHTUSD_ERR_INVALID_ARG);
  // Macro elements and soft bodies (newton profile): replicate, a cable
  // composite, a pinned flexcomp cloth and a spatial tendon with a wrap
  // cylinder, side site and pulley.
  const char* soft = R"(<mujoco><worldbody>
    <replicate count="2" offset=".3 0 0" sep="r"><body name="ball" pos="0 0 1"><freejoint/>
      <geom size=".05"/><site name="tip"/></body></replicate>
    <body name="hook" pos="0 1 1">
      <composite type="cable" prefix="c" curve="s" count="5 1 1" size=".4">
        <geom type="capsule" size=".01"/></composite>
      <flexcomp name="cloth" type="grid" dim="2" count="3 3 1" spacing=".1 .1 .1"><pin id="0"/></flexcomp>
      <site name="s0" pos="0 0 .2"/>
      <geom name="wrap" type="cylinder" size=".03 .02" pos=".1 0 0" contype="0" conaffinity="0"/>
      <site name="side" pos=".1 .05 0"/></body>
    <body name="arm" pos="0 1 0"><joint name="h" axis="0 1 0"/><geom size=".05"/>
      <site name="s1" pos="0 0 .2"/><site name="s2" pos=".1 0 .2"/></body>
  </worldbody>
  <tendon><spatial name="rope"><site site="s0"/><site site="tip"/></spatial>
    <spatial name="t"><site site="s0"/><geom geom="wrap" sidesite="side"/><site site="s1"/>
      <pulley divisor="2"/><site site="s1"/><site site="s2"/></spatial></tendon></mujoco>)";
  options.settings_json = "{\"profile\":\"newton\"}";
  assert(lightusd_import_memory(reinterpret_cast<const uint8_t*>(soft), std::strlen(soft),
                                "memory:soft.xml", &options, &stage) == LIGHTUSD_OK);
  for (const char* path : {"/World/Links/ballr0", "/World/Links/ballr1", "/World/Links/cB_first",
                           "/World/Links/cB_last", "/World/Tendons/roper0", "/World/Tendons/roper1",
                           "/World/Deformables/cloth", "/World/Deformables/cloth_pins"})
    assert(lightusd_prim_is_valid(lightusd_stage_prim_at_path(stage, path)));
  auto tendon = lightusd_stage_prim_at_path(stage, "/World/Tendons/t");
  assert(lightusd_rel_target_count(tendon, "mjc:path") == 4);
  lightusd_value_view segments{};
  assert(lightusd_attr_get(tendon, "mjc:path:segments", &segments) == LIGHTUSD_OK);
  assert(segments.count == 5 && static_cast<const int32_t*>(segments.data)[4] == 1);
  lightusd_stage_destroy(stage);
  // The longest accepted cable nests 511 bodies: every tree walker must cope.
  const char* cable = "<mujoco><worldbody><body name='h'><composite type='cable' curve='s' "
                      "count='512 1 1' size='10'><geom type='capsule' size='.001'/></composite>"
                      "</body></worldbody></mujoco>";
  assert(lightusd_import_memory(reinterpret_cast<const uint8_t*>(cable), std::strlen(cable),
                                "memory:cable.xml", &options, &stage) == LIGHTUSD_OK);
  assert(lightusd_prim_is_valid(lightusd_stage_prim_at_path(stage, "/World/Links/B_last")));
  lightusd_stage_destroy(stage);
  // Progress callbacks: cancellation and callers built before the fields.
  {
    lightusd_import_options progress_options;
    lightusd_import_options_init(&progress_options);
    progress_options.format = LIGHTUSD_IMPORT_MJCF;
    static int calls = 0;
    progress_options.progress = [](void*, const char* phase, uint64_t, uint64_t) {
      ++calls;
      return std::strcmp(phase, "convert") == 0 ? 1 : 0;
    };
    assert(lightusd_import_memory(reinterpret_cast<const uint8_t*>(cable), std::strlen(cable),
                                  "memory:cable.xml", &progress_options, &stage) == LIGHTUSD_ERR_CANCELLED);
    assert(!stage && calls > 0);
    lightusd_import_options old_options = progress_options;
    old_options.struct_size = static_cast<uint32_t>(offsetof(lightusd_import_options, progress));
    old_options.progress = nullptr;
    assert(lightusd_import_memory(reinterpret_cast<const uint8_t*>(cable), std::strlen(cable),
                                  "memory:cable.xml", &old_options, &stage) == LIGHTUSD_OK);
    lightusd_stage_destroy(stage);
  }
  // Hostile inputs fail cleanly and quickly instead of expanding, spinning or
  // reading non-finite data.
  {
    lightusd_import_options limits;
    lightusd_import_options_init(&limits);
    limits.format = LIGHTUSD_IMPORT_MJCF;
    auto rejected = [&](const std::string& xml, uint64_t max_memory = 0) {
      lightusd_import_options o = limits;
      if (max_memory) o.max_memory_bytes = max_memory;
      lightusd_stage* s = nullptr;
      const lightusd_status st = lightusd_import_memory(
          reinterpret_cast<const uint8_t*>(xml.data()), xml.size(), "memory:bad.xml", &o, &s);
      if (s) lightusd_stage_destroy(s);
      return st != LIGHTUSD_OK && !s;
    };
    // An empty <replicate> still adds one <frame> per copy.
    assert(rejected("<mujoco><worldbody><replicate count='2000000'/></worldbody></mujoco>"));
    assert(rejected("<mujoco><worldbody><flexcomp name='f' type='grid' dim='3' "
                    "count='2 2 2' spacing='.1 .1 .1' dof='trilnear'/>"
                    "</worldbody></mujoco>"));
    // Cable composites share the expansion budget (each is 512 vertices).
    std::string cables = "<mujoco><worldbody>";
    for (int i = 0; i < 300; ++i)
      cables += "<body name='h" + std::to_string(i) + "'><composite prefix='c" + std::to_string(i) +
                "' type='cable' curve='s' count='512 1 1' size='1'><geom type='capsule' "
                "size='.001'/></composite></body>";
    cables += "</worldbody></mujoco>";
    assert(rejected(cables));
    // A pin range far outside the lattice does not iterate it.
    assert(rejected("<mujoco><worldbody><flexcomp name='f' type='grid' dim='2' count='3 3 1' "
                    "spacing='.1 .1 .1'><pin gridrange='0 0 2147483647 2'/></flexcomp>"
                    "</worldbody></mujoco>"));
    for (const char* pin : {"<pin id='1.5'/>", "<pin id='2147483648'/>",
                            "<pin range='0'/>", "<pin grid='0'/>",
                            "<pin gridrange='0 0 1'/>", "<pin range='99 -1'/>",
                            "<pin gridrange='99 0 -1 2'/>"}) {
      const std::string bad = std::string("<mujoco><worldbody><flexcomp name='f' type='grid' ") +
          "dim='2' count='3 3 1' spacing='.1 .1 .1'>" + pin +
          "</flexcomp></worldbody></mujoco>";
      assert(rejected(bad));
    }
    // Connectivity is integral: truncating 2.5 would silently turn a bad
    // direct triangle into a different, otherwise valid triangle.
    for (const char* elements : {"0 1 2.5", "0 1 2147483648", "0 1 -1"}) {
      const std::string bad = std::string("<mujoco><worldbody><flexcomp name='f' type='direct' ") +
          "dim='2' point='0 0 0 1 0 0 0 1 0' element='" + elements +
          "'/></worldbody></mujoco>";
      assert(rejected(bad));
    }
    const char* direct = "<mujoco><worldbody><flexcomp name='f' type='direct' dim='2' "
                         "point='0 0 0 1 0 0 0 1 0' element='0 1 2'/>"
                         "</worldbody></mujoco>";
    lightusd_stage* direct_stage = nullptr;
    assert(lightusd_import_memory(reinterpret_cast<const uint8_t*>(direct), std::strlen(direct),
                                  "memory:direct.xml", &limits, &direct_stage) == LIGHTUSD_OK);
    assert(direct_stage);
    lightusd_stage_destroy(direct_stage);
    // MuJoCo combines pin attributes across elements before parsing tuples.
    const char* split_pins = "<mujoco><worldbody><flexcomp name='f' type='grid' "
        "dim='2' count='3 3 1' spacing='.1 .1 .1'><pin range='0'/><pin range='1'/>"
        "<pin grid='1'/><pin grid='2'/><pin gridrange='2 0'/><pin gridrange='2 1'/>"
        "<pin range='2 1' gridrange='1 2 0 1'/>"
        "</flexcomp></worldbody></mujoco>";
    lightusd_stage* pin_stage = nullptr;
    assert(lightusd_import_memory(reinterpret_cast<const uint8_t*>(split_pins),
                                  std::strlen(split_pins), "memory:pins.xml", &limits,
                                  &pin_stage) == LIGHTUSD_OK);
    auto pins = lightusd_stage_prim_at_path(pin_stage, "/World/Deformables/f_pins");
    assert(lightusd_prim_is_valid(pins));
    lightusd_value_view pin_indices{};
    assert(lightusd_attr_get(pins, "physics:indices0", &pin_indices) == LIGHTUSD_OK);
    const int32_t expected_pins[] = {0, 1, 5, 6, 7};
    assert(pin_indices.count == 5 &&
           std::memcmp(pin_indices.data, expected_pins, sizeof(expected_pins)) == 0);
    lightusd_stage_destroy(pin_stage);
    // A 10M-point lattice is charged before it is built.
    assert(rejected("<mujoco><worldbody><flexcomp name='f' type='grid' dim='3' "
                    "count='215 215 215' spacing='.1 .1 .1'/></worldbody></mujoco>",
                    64ull << 20));
    // A binary STL with a NaN vertex is rejected, not welded into the mesh.
    const char* tmp = std::getenv("TMPDIR");
    const std::string dir = (tmp && *tmp) ? tmp : "/tmp";
    const std::string stl = dir + "/lightusd_nan_" + std::to_string(reinterpret_cast<uintptr_t>(&limits)) + ".stl";
    const std::string xml = stl.substr(0, stl.size() - 4) + ".xml";
    {
      unsigned char bytes[84 + 50] = {};
      const uint32_t one = 1;
      std::memcpy(bytes + 80, &one, 4);
      const float v[9] = {0, 0, 0, 1, 0, 0, 0, std::nanf(""), 0};
      std::memcpy(bytes + 84 + 12, v, sizeof(v));
      FILE* f = std::fopen(stl.c_str(), "wb");
      const size_t wrote = f ? std::fwrite(bytes, 1, sizeof(bytes), f) : 0;
      assert(wrote == sizeof(bytes));
      if (f) std::fclose(f);
      const std::string model = "<mujoco><asset><mesh name='m' file='" + stl +
                                "'/></asset><worldbody><geom type='mesh' mesh='m'/></worldbody></mujoco>";
      f = std::fopen(xml.c_str(), "wb");
      const size_t wrote_xml = f ? std::fwrite(model.data(), 1, model.size(), f) : 0;
      assert(wrote_xml == model.size());
      if (f) std::fclose(f);
    }
    lightusd_stage* s = nullptr;
    const lightusd_status nan_status = lightusd_import_file(xml.c_str(), &limits, &s);
    assert(nan_status != LIGHTUSD_OK && !s);
    assert(std::string(lightusd_last_error()).find("not finite") != std::string::npos);
    std::remove(stl.c_str());
    std::remove(xml.c_str());
  }
  // MJCF OBJ meshes keep the file's `v` order (MuJoCo's hull and contacts
  // depend on it), not the order in which the faces first use the vertices.
  {
    // in the working directory (ctest's), so no platform temp path is assumed
    const std::string obj = "lightusd_vorder_test.obj";
    FILE* f = std::fopen(obj.c_str(), "wb");
    assert(f);
    std::fputs("v 0 0 0\nv 1 0 0\nv 0 1 0\nv 0 0 1\nvn 0 0 1\n"
               "f 4//1 2//1 3//1\nf 1//1 3//1 2//1\nf 1//1 2//1 4//1\nf 1//1 4//1 3//1\n", f);
    std::fclose(f);
    const std::string model = "<mujoco><asset><mesh name='m' file='" + obj +
                              "'/></asset><worldbody><geom type='mesh' mesh='m'/></worldbody></mujoco>";
    lightusd_import_options_init(&options);
    options.format = LIGHTUSD_IMPORT_MJCF;
    lightusd_stage* imported = nullptr;
    const std::string xml = "lightusd_vorder_test.xml";
    f = std::fopen(xml.c_str(), "wb");
    assert(f);
    std::fputs(model.c_str(), f);
    std::fclose(f);
    assert(lightusd_import_file(xml.c_str(), &options, &imported) == LIGHTUSD_OK ||
           (std::cerr << lightusd_last_error() << "\n", false));
    std::remove(xml.c_str());
    lightusd_string* text = nullptr;
    assert(lightusd_stage_export_usda(imported, &text) == LIGHTUSD_OK);
    const auto view = lightusd_string_view(text);
    const std::string usda(view.data, view.len);
    lightusd_string_destroy(text);
    lightusd_stage_destroy(imported);
    std::remove(obj.c_str());
    if (usda.find("points = [(0, 0, 0), (1, 0, 0), (0, 1, 0), (0, 0, 1)]") == std::string::npos ||
        usda.find("faceVertexIndices = [3, 1, 2, 0, 2, 1, 0, 1, 3, 0, 3, 2]") == std::string::npos) {
      std::cerr << usda << "\n";
      assert(false && "MJCF OBJ vertex order");
    }
  }
  // openusd profile: MuJoCo data without a UsdPhysics home is authored in the
  // MjcPhysics schema (mjc:*, Mjc* APIs/prims) instead of being dropped, and
  // survives USDA, USDC and USDZ reload. No newton:* data is authored.
  {
    const char* model = R"(<mujoco><option timestep=".004" iterations="7" impratio="2">
<flag gravity="disable"/></option>
<worldbody><body name="a" pos="0 0 1"><freejoint/>
<geom name="ga" size=".05" margin=".01" gap=".002" priority="2" solref=".01 1.5" solimp=".8 .9 .01 .5 2" friction=".7 .02 .003"/>
<body name="b" pos=".3 0 0"><joint name="h" axis="0 1 0" range="-30 30" armature=".25" damping="3" frictionloss=".4"
 stiffness="5" springref="10" ref="2" margin=".03" solreflimit=".03 1.1"/>
<geom name="gb" type="box" size=".05 .05 .05" shellinertia="true"/><site name="s"/></body>
<body name="c" pos="0 .3 0"><joint name="k" axis="1 0 0"/><geom size=".04"/></body></body></worldbody>
<tendon><fixed name="t" stiffness="4"><joint joint="h" coef="1"/><joint joint="k" coef="-1"/></fixed></tendon>
<equality><joint joint1="k" joint2="h" polycoef=".1 2 0 0 0"/></equality>
<contact><exclude body1="a" body2="b"/><pair geom1="ga" geom2="gb" condim="4"/></contact>
<actuator><position joint="h" kp="9"/></actuator><sensor><jointpos joint="h"/></sensor>
<keyframe><key name="home" qpos="0 0 1 1 0 0 0 .5 .25"/></keyframe>
<custom><numeric name="n" data="1 2"/></custom></mujoco>)";
    lightusd_import_options_init(&options);
    options.format = LIGHTUSD_IMPORT_MJCF;
    options.settings_json = "{\"profile\":\"openusd\"}";
    lightusd_stage* imported = nullptr;
    assert(lightusd_import_memory(reinterpret_cast<const uint8_t*>(model), std::strlen(model),
                                  "memory:ext.xml", &options, &imported) == LIGHTUSD_OK ||
           (std::cerr << lightusd_last_error() << "\n", false));
    auto number = [](lightusd_stage* st, const char* path, const char* name) {
      lightusd_value_view v{};
      if (lightusd_attr_get(lightusd_stage_prim_at_path(st, path), name, &v) != LIGHTUSD_OK ||
          !v.data || v.is_array)
        return std::nan("");
      switch (v.storage) {
        case LIGHTUSD_COMP_FLOAT64: return *static_cast<const double*>(v.data);
        case LIGHTUSD_COMP_FLOAT32: return double(*static_cast<const float*>(v.data));
        case LIGHTUSD_COMP_INT32: return double(*static_cast<const int32_t*>(v.data));
        case LIGHTUSD_COMP_UINT8: return double(*static_cast<const uint8_t*>(v.data));
        default: return std::nan("");
      }
    };
    auto check = [&](lightusd_stage* st, const char* label) {
      lightusd_string* text = nullptr;
      assert(lightusd_stage_export_usda(st, &text) == LIGHTUSD_OK);
      const auto view = lightusd_string_view(text);
      const std::string usda(view.data, view.len);
      lightusd_string_destroy(text);
      if (std::getenv("LIGHTUSD_DUMP_OPENUSD_EXT")) std::cout << label << "\n" << usda << "\n";
      assert(usda.find("newton:") == std::string::npos);
      assert(usda.find("Newton") == std::string::npos);
      for (const char* needle :
           {"MjcSceneAPI", "MjcJointAPI", "MjcCollisionAPI",
            "MjcMaterialAPI", "MjcSiteAPI", "MjcEqualityJointAPI", "PhysicsFilteredPairsAPI",
            "def MjcActuator", "def MjcTendon", "def MjcKeyframe", "def MjcSensor", "mjc:solreflimit",
            "mjc:solimp", "mjc:solref", "mjc:target", "mjc:path", "mjc:qpos",
            "mjc:custom:n", "mjc:geom1", "mjc:shellinertia = 1"})
        if (usda.find(needle) == std::string::npos) {
          std::cerr << label << ": missing " << needle << "\n";
          assert(false);
        }
      const char* scene = "/World/PhysicsScene";
      const char* joint = "/World/Joints/h";
      assert(number(st, scene, "mjc:option:timestep") == 0.004);
      assert(number(st, scene, "mjc:option:iterations") == 7);
      assert(number(st, scene, "mjc:option:impratio") == 2);
      assert(number(st, scene, "mjc:flag:gravity") == 0);
      // MJCF units (per radian), not NewtonJointAPI's per-degree damping.
      assert(number(st, joint, "mjc:armature") == 0.25);
      assert(number(st, joint, "mjc:damping") == 3);
      assert(number(st, joint, "mjc:frictionloss") == 0.4);
      assert(number(st, joint, "mjc:stiffness") == 5);
      assert(number(st, joint, "mjc:margin") == 0.03);
      assert(number(st, "/World/Links/a/ga", "mjc:margin") == 0.01);
      assert(number(st, "/World/Links/a/ga", "mjc:gap") == 0.002);
      assert(number(st, "/World/Links/a/ga", "mjc:priority") == 2);
      assert(number(st, "/World/Joints/k", "mjc:coef0") == 0.1);
      assert(number(st, "/World/Joints/k", "mjc:coef1") == 2);
      assert(lightusd_rel_target_count(lightusd_stage_prim_at_path(st, "/World/Joints/k"),
                                       "mjc:target") == 1);
      // Unauthored MJCF values stay unauthored (no forced zero margin/gap).
      assert(std::isnan(number(st, "/World/Joints/k", "mjc:armature")));
      assert(std::isnan(number(st, "/World/Links/b/gb", "mjc:gap")));
      bool torsional = false;
      for (size_t i = 0; i < 4 && !torsional; ++i) {
        const std::string path = "/World/PhysicsMaterials/PhysicsMaterial" +
                                 (i ? "_" + std::to_string(i) : std::string());
        torsional = number(st, path.c_str(), "mjc:torsionalfriction") == 0.02 &&
                    number(st, path.c_str(), "mjc:rollingfriction") == 0.003;
      }
      assert(torsional);
    };
    check(imported, "imported");
    lightusd_string* crate = nullptr;
    assert(lightusd_stage_export_usdc(imported, &crate) == LIGHTUSD_OK);
    const auto crate_view = lightusd_string_view(crate);
    lightusd_stage* reloaded = nullptr;
    assert(lightusd_stage_load_from_memory(reinterpret_cast<const uint8_t*>(crate_view.data),
                                           crate_view.len, nullptr, &reloaded) == LIGHTUSD_OK);
    lightusd_string_destroy(crate);
    check(reloaded, "usdc");
    lightusd_stage_destroy(reloaded);
    const char* tmp = std::getenv("TMPDIR");
    const std::string base = std::string((tmp && *tmp) ? tmp : "/tmp") + "/lightusd_openusd_ext_" +
                             std::to_string(reinterpret_cast<uintptr_t>(&options));
    for (const char* ext : {".usda", ".usdc", ".usdz"}) {
      const std::string file = base + ext;
      assert(lightusd_stage_save(imported, file.c_str(), nullptr) == LIGHTUSD_OK);
      reloaded = nullptr;
      assert(lightusd_stage_load(file.c_str(), nullptr, &reloaded) == LIGHTUSD_OK);
      check(reloaded, ext);
      lightusd_stage_destroy(reloaded);
      if (!std::getenv("LIGHTUSD_KEEP_OPENUSD_EXT")) std::remove(file.c_str());
    }
    lightusd_stage_destroy(imported);
  }
#if defined(__linux__)
  // The walkers are iterative: a 1000-deep body chain plus a 512-vertex cable
  // imports on a 512 KB thread stack.
  {
    struct Job {
      std::string xml, error;
      lightusd_status status = LIGHTUSD_OK;
    } job;
    job.xml = "<mujoco><worldbody>";
    for (int i = 0; i < 1000; ++i) job.xml += "<body name='b" + std::to_string(i) + "'><geom size='.01'/>";
    job.xml += "<composite type='cable' curve='s' count='512 1 1' size='1'><geom type='capsule' "
               "size='.001'/></composite>";
    for (int i = 0; i < 1000; ++i) job.xml += "</body>";
    job.xml += "</worldbody></mujoco>";
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 512 * 1024);
    pthread_t thread;
    const int created = pthread_create(&thread, &attr, [](void* arg) -> void* {
      auto* j = static_cast<Job*>(arg);
      lightusd_import_options o;
      lightusd_import_options_init(&o);
      o.format = LIGHTUSD_IMPORT_MJCF;
      o.max_depth = 1024;
      lightusd_stage* s = nullptr;
      j->status = lightusd_import_memory(reinterpret_cast<const uint8_t*>(j->xml.data()),
                                         j->xml.size(), "memory:deep.xml", &o, &s);
      j->error = lightusd_last_error();  // per thread
      if (s) lightusd_stage_destroy(s);
      return nullptr;
    }, &job);
    assert(created == 0);
    if (created == 0) pthread_join(thread, nullptr);
    pthread_attr_destroy(&attr);
    if (job.status != LIGHTUSD_OK) std::cerr << job.error << "\n";
    assert(job.status == LIGHTUSD_OK);
  }
#endif
  if (g_failures) {
    std::cerr << g_failures << " importer check(s) failed\n";
    return 1;
  }
  std::cout << "Native import C API tests passed\n";
}
