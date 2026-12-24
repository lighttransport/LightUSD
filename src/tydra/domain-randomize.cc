// SPDX-License-Identifier: Apache-2.0
#include "tydra/domain-randomize.hh"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <functional>
#include <map>
#include <set>

#include "stage/stage.hh"
#include "tydra/stage-physics-util.hh"

namespace lightusd {
namespace tydra {

using namespace phys;

namespace {

struct Entry {
  std::string path, attr, group, type;  // type: "float" | "double" | "float3" | "double3" | "color3f" | "asset"
  double base[3] = {0, 0, 0};
  int n = 1;            // components
  bool column = false;  // reported in the parameter matrix (n components)
  bool per_component = false;  // independent factor per component (colors)
  double lo_clamp = 0, hi_clamp = 0;  // clamp when hi_clamp > lo_clamp
};

uint64_t Mix(uint64_t x) {
  x += 0x9E3779B97F4A7C15ull;
  x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
  x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
  return x ^ (x >> 31);
}

double Uniform01(uint64_t seed, size_t sample, const std::string& path, const std::string& group) {
  uint64_t h = 1469598103934665603ull;  // FNV-1a over the path and group, then mixed with seed and sample
  for (char c : path) h = (h ^ static_cast<unsigned char>(c)) * 1099511628211ull;
  h = (h ^ 0xFF) * 1099511628211ull;
  for (char c : group) h = (h ^ static_cast<unsigned char>(c)) * 1099511628211ull;
  const uint64_t r = Mix(Mix(h ^ Mix(seed)) ^ Mix(static_cast<uint64_t>(sample) + 1));
  return static_cast<double>(r >> 11) * (1.0 / 9007199254740992.0);
}

std::string F(double v) {
  char b[40];
  std::snprintf(b, sizeof b, "%.9g", v);
  return b;
}

const RandomizeRange* RangeFor(const RandomizeSpec& s, const std::string& group) {
  if (group == "mass") return &s.mass;
  if (group == "friction") return &s.friction;
  if (group == "restitution") return &s.restitution;
  if (group == "damping") return &s.damping;
  if (group == "stiffness") return &s.stiffness;
  if (group == "force") return &s.force;
  if (group == "gravity") return &s.gravity;
  if (group == "light") return &s.light;
  if (group == "color") return &s.color;
  return nullptr;
}

// The connection source of `prim.property`, or false when it is not connected.
bool Source(const Stage& stage, const UsdPrim& prim, const std::string& property, UsdPrim* node, std::string* name) {
  const PrimSpec* spec = prim.GetPrimSpec();
  const std::vector<Path>* c = spec ? spec->connection(property) : nullptr;
  if (!c || c->empty()) return false;
  const std::string target = (*c)[0].str();
  const size_t dot = target.rfind('.');
  if (dot == std::string::npos) return false;
  *node = stage.GetPrimAtPath(Path(target.substr(0, dot)));
  *name = target.substr(dot + 1);
  return static_cast<bool>(*node);
}

// From a connected base-color input, find the attribute that names the image file: follow node-graph and material
// interface connections to a node with `inputs:file`, then that input's own connections to where the value is authored.
bool ImageFileAttribute(const Stage& stage, UsdPrim prim, std::string property, std::string* path, std::string* attr) {
  UsdPrim node;
  std::string name;
  for (int depth = 0; depth < 16; ++depth) {
    if (!Source(stage, prim, property, &node, &name)) return false;
    UsdPrim source;
    std::string source_name;
    const bool file_connected = Source(stage, node, "inputs:file", &source, &source_name);
    if (file_connected || Prop(node, "inputs:file")) {
      std::string at = "inputs:file";
      for (int hop = 0; hop < 16 && Source(stage, node, at, &source, &source_name); ++hop) node = source, at = source_name;
      if (!Prop(node, at.c_str())) return false;
      *path = node.GetPath().str();
      *attr = at;
      return true;
    }
    prim = node;
    property = name;
  }
  return false;
}

bool Validate(const RandomizeRange& r, const char* name, std::string* err) {
  if (!r.enabled) return true;
  if (!(r.lo >= 0) || !(r.hi >= r.lo) || (r.log_uniform && !(r.lo > 0))) {
    *err = std::string("invalid range for ") + name + ": need 0 <= lo <= hi (lo > 0 for log-uniform)";
    return false;
  }
  return true;
}

}  // namespace

bool RandomizePhysics(const Stage& stage, const RandomizeSpec& spec, RandomizeResult* out, std::string* err) {
  *out = RandomizeResult();
  std::string e;
  if (spec.count == 0) { *err = "count must be at least 1"; return false; }
  for (auto& kv : std::vector<std::pair<const RandomizeRange*, const char*>>{{&spec.mass, "mass"}, {&spec.friction, "friction"},
        {&spec.restitution, "restitution"}, {&spec.damping, "damping"}, {&spec.stiffness, "stiffness"}, {&spec.force, "force"},
        {&spec.gravity, "gravity"}, {&spec.light, "light"}, {&spec.color, "color"}})
    if (!Validate(*kv.first, kv.second, err)) return false;
  for (const std::string& t : spec.textures)
    if (t.empty() || t.find_first_of("@\n\r") != std::string::npos) {
      *err = "invalid texture path '" + t + "': it must be non-empty and free of '@' and line breaks";
      return false;
    }
  std::set<std::string> image_attributes;  // one entry per file attribute, however many materials share it

  std::vector<Entry> entries;
  auto add_scalar = [&](const UsdPrim& p, const std::string& attr, const char* group, double lo_clamp = 0, double hi_clamp = 0) {
    const Value* v = Prop(p, attr.c_str());
    double base;
    // A schema fallback is not a value of the asset.
    if (!p.HasAuthoredProperty(attr) || !Num(v, &base) || !std::isfinite(base)) return;
    if (base == 0) return;  // a zero (unset or disabled) value has nothing to scale
    Entry en;
    en.path = p.GetPath().str();
    en.attr = attr;
    en.group = group;
    en.type = v->as_float() ? "float" : "double";
    en.base[0] = base;
    en.column = true;
    en.lo_clamp = lo_clamp;
    en.hi_clamp = hi_clamp;
    entries.push_back(en);
  };
  stage.TraverseInstanceProxies([&](const UsdPrim& p) {
    const size_t before = entries.size();
    const auto drop_instanced = [&]() {
      if (entries.size() > before && BelowInstance(stage, p.GetPath().str())) {
        entries.resize(before);
        out->warnings.push_back(p.GetPath().str() + ": inside an instance, where an override is ignored; not randomized");
      }
    };
    if (spec.mass.enabled && p.HasAPI("PhysicsMassAPI")) {
      add_scalar(p, "physics:mass", "mass");
      add_scalar(p, "physics:density", "mass");
      double d[3];
      const Value* iv = Prop(p, "physics:diagonalInertia");
      if (p.HasAuthoredProperty("physics:diagonalInertia") && Vec(iv, 3, d)) {
        Entry en;
        en.path = p.GetPath().str();
        en.attr = "physics:diagonalInertia";
        en.group = "mass";
        en.type = iv->as_float3() ? "float3" : "double3";
        en.n = 3;
        for (int i = 0; i < 3; ++i) en.base[i] = d[i];
        entries.push_back(en);
      }
    }
    if (p.HasAPI("PhysicsMaterialAPI")) {
      if (spec.friction.enabled) {
        add_scalar(p, "physics:dynamicFriction", "friction");
        add_scalar(p, "physics:staticFriction", "friction");
      }
      if (spec.restitution.enabled) add_scalar(p, "physics:restitution", "restitution", 0, 1);
    }
    for (const std::string& api : p.GetAppliedSchemas()) {
      if (api.compare(0, 16, "PhysicsDriveAPI:") != 0) continue;
      const std::string pre = "drive:" + api.substr(16) + ":physics:";
      if (spec.damping.enabled) add_scalar(p, pre + "damping", "damping");
      if (spec.stiffness.enabled) add_scalar(p, pre + "stiffness", "stiffness");
      if (spec.force.enabled) add_scalar(p, pre + "maxForce", "force");
    }
    if (spec.light.enabled && p.GetTypeName().size() > 5 && p.GetTypeName().compare(p.GetTypeName().size() - 5, 5, "Light") == 0)
      add_scalar(p, "inputs:intensity", "light");
    if (spec.color.enabled && p.GetTypeName() == "Shader") {
      double c[3];
      const Value* cv = Prop(p, "inputs:diffuseColor");
      if (Vec(cv, 3, c)) {
        Entry en;
        en.path = p.GetPath().str();
        en.attr = "inputs:diffuseColor";
        en.group = "color";
        en.type = "color3f";
        en.n = 3;
        en.column = true;
        en.per_component = true;
        en.lo_clamp = 0, en.hi_clamp = 1;
        for (int i = 0; i < 3; ++i) en.base[i] = c[i];
        entries.push_back(en);
      }
    }
    if (!spec.textures.empty() && p.GetTypeName() == "Shader") {
      for (const char* input : {"inputs:diffuseColor", "inputs:baseColor", "inputs:base_color"}) {
        Entry en;
        if (!ImageFileAttribute(stage, p, input, &en.path, &en.attr)) continue;
        if (!image_attributes.insert(en.path + "." + en.attr).second) continue;
        en.group = "texture";
        en.type = "asset";
        en.base[0] = -1;
        en.column = true;
        entries.push_back(en);
      }
    }
    if (spec.gravity.enabled && p.GetTypeName() == "PhysicsScene") add_scalar(p, "physics:gravityMagnitude", "gravity");
    drop_instanced();
    return true;
  });
  std::stable_sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) {
    return a.path != b.path ? a.path < b.path : a.attr < b.attr;
  });
  if (entries.empty()) out->warnings.push_back("nothing to randomize: no authored value matches the requested parameters");

  for (const Entry& en : entries) {
    if (!en.column) continue;
    if (en.n == 1) out->parameters.push_back({en.path, en.attr, en.group, en.base[0]});
    else
      for (int i = 0; i < en.n; ++i) out->parameters.push_back({en.path, en.attr + (i == 0 ? ".r" : i == 1 ? ".g" : ".b"), en.group, en.base[i]});
  }

  for (size_t s = 0; s < spec.count; ++s) {
    struct Node {
      std::map<std::string, Node> kids;
      std::vector<std::string> lines;
    };
    Node root;
    std::vector<double> row;
    for (const Entry& en : entries) {
      double v[3] = {0, 0, 0};
      const bool texture = en.type == "asset";
      if (texture) {
        const double u = Uniform01(spec.seed, s, en.path, en.group);
        v[0] = static_cast<double>(std::min(spec.textures.size() - 1,
                                            static_cast<size_t>(u * static_cast<double>(spec.textures.size()))));
      }
      const RandomizeRange none;
      const RandomizeRange& r = texture ? none : *RangeFor(spec, en.group);
      for (int i = 0; !texture && i < en.n; ++i) {
        const double u = Uniform01(spec.seed, s, en.path, en.per_component ? en.group + std::to_string(i) : en.group);
        double factor = r.lo + (r.hi - r.lo) * u;
        if (r.log_uniform) factor = std::exp(std::log(r.lo) + (std::log(r.hi) - std::log(r.lo)) * u);
        v[i] = en.base[i] * factor;
      }
      if (en.hi_clamp > en.lo_clamp)
        for (int i = 0; i < en.n; ++i) v[i] = std::min(en.hi_clamp, std::max(en.lo_clamp, v[i]));
      if (en.column) for (int i = 0; i < en.n; ++i) row.push_back(v[i]);
      std::string line = en.type + " " + en.attr + " = ";
      if (texture) line += "@" + spec.textures[static_cast<size_t>(v[0])] + "@";
      else if (en.n == 1) line += F(v[0]);
      else line += "(" + F(v[0]) + ", " + F(v[1]) + ", " + F(v[2]) + ")";
      Node* n = &root;
      size_t at = 1;
      while (at <= en.path.size()) {
        const size_t slash = en.path.find('/', at);
        n = &n->kids[en.path.substr(at, slash == std::string::npos ? std::string::npos : slash - at)];
        if (slash == std::string::npos) break;
        at = slash + 1;
      }
      n->lines.push_back(line);
    }
    out->values.push_back(std::move(row));
    std::string text = "#usda 1.0\n(\n    doc = \"Domain randomization sample " + std::to_string(s) + " of " +
                       std::to_string(spec.count) + ", seed " + std::to_string(spec.seed) + " (usd-randomize)\"\n)\n";
    std::function<void(const Node&, const std::string&, int)> emit = [&](const Node& node, const std::string& name, int depth) {
      const std::string pad(static_cast<size_t>(depth) * 4, ' ');
      text += pad + "over \"" + name + "\"\n" + pad + "{\n";
      for (const std::string& l : node.lines) text += pad + "    " + l + "\n";
      for (const auto& kv : node.kids) emit(kv.second, kv.first, depth + 1);
      text += pad + "}\n";
    };
    for (const auto& kv : root.kids) emit(kv.second, kv.first, 0);
    out->layers.push_back(std::move(text));
  }
  return true;
}

}  // namespace tydra
}  // namespace lightusd
