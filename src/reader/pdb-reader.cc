// SPDX-License-Identifier: Apache-2.0
// usdPDB: the USD prims of a pdb::Molecule.
#include "pdb-reader.hh"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <functional>

namespace lightusd {
namespace {

using pdb::Fold;
using pdb::Molecule;

struct Look {
  float radius;  // van der Waals, Angstrom (Bondi 1964)
  float rgb[3];
};
Look LookOf(int element) {
  switch (element) {
    case 1: return {1.10f, {0.90f, 0.90f, 0.90f}};
    case 6: return {1.70f, {0.30f, 0.30f, 0.30f}};
    case 7: return {1.55f, {0.08f, 0.16f, 0.85f}};
    case 8: return {1.52f, {0.85f, 0.05f, 0.05f}};
    case 9: return {1.47f, {0.30f, 0.75f, 0.20f}};
    case 11: return {2.27f, {0.40f, 0.15f, 0.80f}};
    case 12: return {1.73f, {0.15f, 0.60f, 0.10f}};
    case 15: return {1.80f, {0.90f, 0.35f, 0.03f}};
    case 16: return {1.80f, {0.90f, 0.75f, 0.08f}};
    case 17: return {1.75f, {0.12f, 0.75f, 0.12f}};
    case 20: return {2.31f, {0.15f, 0.55f, 0.10f}};
    case 26: return {2.00f, {0.75f, 0.25f, 0.08f}};
    case 30: return {1.39f, {0.35f, 0.35f, 0.55f}};
    case 35: return {1.85f, {0.40f, 0.05f, 0.04f}};
    case 53: return {1.98f, {0.35f, 0.03f, 0.40f}};
    default: return {1.80f, {0.75f, 0.20f, 0.60f}};
  }
}

constexpr float kBall = 0.25f;        // ball radius as a part of the above
constexpr float kBondWidth = 0.30f;   // diameters, Angstrom
constexpr float kCoilWidth = 0.60f;
constexpr float kRibbonWidth = 2.4f;  // helices and strands
constexpr float kArrowWidth = 3.8f;

struct F3 {
  float x = 0, y = 0, z = 0;
};
F3 operator+(const F3& a, const F3& b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
F3 operator-(const F3& a, const F3& b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
F3 operator*(const F3& a, float s) { return {a.x * s, a.y * s, a.z * s}; }
float Dot(const F3& a, const F3& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
F3 Cross(const F3& a, const F3& b) {
  return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}
F3 Unit(const F3& a, const F3& fallback) {
  const float l = std::sqrt(Dot(a, a));
  return l > 1e-6f ? a * (1.0f / l) : fallback;
}

using Points = std::vector<F3>;

class Author {
 public:
  Author(Layer* layer, const Molecule& m) : layer_(layer), m_(m) {}

  PrimSpec* Define(const std::string& path, const std::string& type) {
    const uint32_t id = layer_->define_prim_at_path(path, type);
    return id == UINT32_MAX ? nullptr : layer_->prim_mutable(id);
  }
  static void Set(PrimSpec* p, const std::string& name, Value v, const std::string& type,
                  bool uniform = false) {
    p->upsert_property(name, std::move(v), uniform ? PropSlot::kFlagUniform : 0);
    p->set_property_type_name(name, type);
  }
  static void Interpolation(PrimSpec* p, const std::string& name, const char* value) {
    auto& meta = p->ensure_property_meta(name);
    meta.interpolation = value;
    meta.authored |= PropMeta::kInterpolation;
  }
  static void Visible(PrimSpec* p, bool on) {
    if (!on) Set(p, "visibility", Value::MakeToken("invisible"), "token");
  }
  // One value, or a time sample per frame when there are several.
  void Animated(PrimSpec* p, const char* name, TypeId array, TypeId element, const char* type,
                const std::function<Points(const std::vector<float>&)>& at) {
    if (m_.frames.size() == 1) {
      const Points v = at(m_.frames[0]);
      Set(p, name, Value::MakeArrayFromRaw(element, v.data(), v.size()), type);
      return;
    }
    const PropNameId id = GetPropNameTable().intern(name);
    p->add_property_slot(id, array, PropSlot::kFlagTimeSampled | PropSlot::kFlagArray);
    for (size_t f = 0; f < m_.frames.size(); ++f) {
      const Points v = at(m_.frames[f]);
      p->add_time_sample(id, double(f), Value::MakeArrayFromRaw(element, v.data(), v.size()));
    }
    p->set_property_type_name(name, type);
  }
  // Points and an extent that holds them in every frame.
  void Positions(PrimSpec* p, float reach,
                 const std::function<Points(const std::vector<float>&)>& at) {
    F3 lo{1e30f, 1e30f, 1e30f}, hi{-1e30f, -1e30f, -1e30f};
    Animated(p, "points", TypeId::Point3f, TypeId::Point3f, "point3f[]",
             [&](const std::vector<float>& frame) {
               Points v = at(frame);
               for (const F3& q : v) {
                 lo = {std::min(lo.x, q.x), std::min(lo.y, q.y), std::min(lo.z, q.z)};
                 hi = {std::max(hi.x, q.x), std::max(hi.y, q.y), std::max(hi.z, q.z)};
               }
               return v;
             });
    const F3 e[2] = {lo - F3{reach, reach, reach}, hi + F3{reach, reach, reach}};
    Set(p, "extent", Value::MakeArrayFromRaw(TypeId::Float3, e, 2), "float3[]");
  }
  static void Colors(PrimSpec* p, const Points& c, const char* interpolation) {
    Set(p, "primvars:displayColor", Value::MakeArrayFromRaw(TypeId::Color3f, c.data(), c.size()),
        "color3f[]");
    Interpolation(p, "primvars:displayColor", interpolation);
  }
  static void Primvar(PrimSpec* p, const std::string& name, Value v, const char* type) {
    Set(p, "primvars:" + name, std::move(v), type);
    Interpolation(p, "primvars:" + name, "vertex");
  }

  bool Atoms(const std::string& path, const std::vector<uint32_t>& ids, float scale) {
    PrimSpec* p = Define(path, "Points");
    if (!p) return false;
    std::vector<float> width, b;
    std::vector<int32_t> element, residue, computed;
    std::vector<std::string> name, res_name, chain;
    Points color;
    float reach = 0;
    bool any_computed = false;
    for (uint32_t i : ids) {
      const pdb::Atom& a = m_.atoms[i];
      const Look l = LookOf(a.element);
      width.push_back(2 * l.radius * scale);
      reach = std::max(reach, l.radius * scale);
      color.push_back({l.rgb[0], l.rgb[1], l.rgb[2]});
      element.push_back(a.element);
      residue.push_back(a.res_seq);
      computed.push_back(a.computed);
      any_computed |= a.computed;
      b.push_back(a.b_factor);
      name.push_back(a.name);
      res_name.push_back(a.res_name);
      chain.push_back(a.chain == ' ' ? std::string() : std::string(1, a.chain));
    }
    Positions(p, reach, [&](const std::vector<float>& f) {
      Points v;
      v.reserve(ids.size());
      for (uint32_t i : ids) v.push_back(At(f, i));
      return v;
    });
    Set(p, "widths", Value::MakeFloatArray(width), "float[]");
    Interpolation(p, "widths", "vertex");
    Colors(p, color, "vertex");
    Primvar(p, "element", Value::MakeIntArray(element), "int[]");
    Primvar(p, "atomName", Value::MakeTokenArray(name), "token[]");
    Primvar(p, "residueName", Value::MakeTokenArray(res_name), "token[]");
    Primvar(p, "residue", Value::MakeIntArray(residue), "int[]");
    Primvar(p, "chain", Value::MakeTokenArray(chain), "token[]");
    Primvar(p, "bFactor", Value::MakeFloatArray(b), "float[]");
    if (any_computed) Primvar(p, "computed", Value::MakeIntArray(computed), "int[]");
    return true;
  }

  static void Curves(PrimSpec* p, const std::vector<int32_t>& counts, const char* type) {
    Set(p, "type", Value::MakeToken(type), "token", true);
    if (std::string(type) == "cubic")
      Set(p, "basis", Value::MakeToken("catmullRom"), "token", true);
    Set(p, "curveVertexCounts", Value::MakeIntArray(counts), "int[]");
  }

  // Each bond is two half curves, in the colours of its ends.
  bool Bonds(const std::string& path, const std::vector<uint32_t>& ids) {
    PrimSpec* p = Define(path, "BasisCurves");
    if (!p) return false;
    Curves(p, std::vector<int32_t>(ids.size(), 2), "linear");
    Points color;
    for (uint32_t i : ids) {
      const Look l = LookOf(m_.atoms[i].element);
      color.push_back({l.rgb[0], l.rgb[1], l.rgb[2]});
    }
    Positions(p, kBondWidth / 2, [&](const std::vector<float>& f) {
      Points v;
      v.reserve(ids.size() * 2);
      for (size_t i = 0; i + 1 < ids.size(); i += 2) {
        const F3 a = At(f, ids[i]), b = At(f, ids[i + 1]), mid = (a + b) * 0.5f;
        v.insert(v.end(), {a, mid, mid, b});
      }
      return v;
    });
    Set(p, "widths", Value::MakeFloatArray({kBondWidth}), "float[]");
    Interpolation(p, "widths", "constant");
    Colors(p, color, "uniform");
    return true;
  }

  // The residues a cartoon follows, by CA or P, and the runs of one fold.
  struct Node {
    uint32_t trace, side;  // atoms; side: O, or the trace atom when none
    Fold fold;
    bool joined;
  };
  struct Run {
    size_t first, last;  // nodes, both drawn
  };
  bool FindCartoon() {
    for (const pdb::Residue& r : m_.residues) {
      uint32_t ca = UINT32_MAX, ph = UINT32_MAX, o = UINT32_MAX;
      for (uint32_t i = r.first; i < r.first + r.count; ++i) {
        const pdb::Atom& a = m_.atoms[i];
        if (a.name == "CA" && a.element == 6) ca = i;
        if (a.name == "P" && a.element == 15) ph = i;
        if (a.name == "O") o = i;
      }
      const bool peptide = ca != UINT32_MAX;
      if (!peptide && ph == UINT32_MAX) continue;
      Node n{peptide ? ca : ph, o == UINT32_MAX || !peptide ? (peptide ? ca : ph) : o,
             peptide && o != UINT32_MAX ? r.fold : Fold::Coil, false};
      if (!nodes_.empty() && !r.new_chain) {
        const Node& b = nodes_.back();
        const F3 d = At(m_.frames[0], n.trace) - At(m_.frames[0], b.trace);
        n.joined = m_.atoms[b.trace].element == m_.atoms[n.trace].element &&
                   std::sqrt(Dot(d, d)) < (peptide ? 4.5f : 8.0f);
      }
      nodes_.push_back(n);
    }
    for (size_t i = 0; i < nodes_.size();) {
      size_t j = i;
      while (j + 1 < nodes_.size() && nodes_[j + 1].joined && nodes_[j + 1].fold == nodes_[i].fold)
        ++j;
      // A run ends on the first residue of the next, so that no gap shows.
      const size_t last = j + 1 < nodes_.size() && nodes_[j + 1].joined ? j + 1 : j;
      if (last > i) runs_[size_t(nodes_[i].fold)].push_back({i, last});
      i = j + 1;
    }
    return !(runs_[0].empty() && runs_[1].empty() && runs_[2].empty());
  }

  // Positions along a run. Strands are smoothed: their CAs zigzag.
  Points Path(const std::vector<float>& f, const Run& r, bool strand) const {
    Points v;
    for (size_t i = r.first; i <= r.last; ++i) {
      F3 q = At(f, nodes_[i].trace);
      if (strand && i > r.first && i < r.last)
        q = q * 0.5f + (At(f, nodes_[i - 1].trace) + At(f, nodes_[i + 1].trace)) * 0.25f;
      v.push_back(q);
    }
    return v;
  }

  bool Cartoon(const std::string& path, Fold fold, const F3& color) {
    const std::vector<Run>& runs = runs_[size_t(fold)];
    if (runs.empty()) return true;
    PrimSpec* p = Define(path, "BasisCurves");
    if (!p) return false;
    const bool strand = fold == Fold::Strand;
    std::vector<int32_t> counts;
    std::vector<float> width;  // varying: one per joint between segments
    for (const Run& r : runs) {
      const size_t n = r.last - r.first + 1;
      counts.push_back(int32_t(n + 2));
      for (size_t i = 0; i < n; ++i)
        width.push_back(fold == Fold::Coil             ? kCoilWidth
                        : strand && i + 1 == n         ? 0.2f
                        : strand && i + 2 == n         ? kArrowWidth
                                                       : kRibbonWidth);
    }
    Curves(p, counts, "cubic");
    Positions(p, fold == Fold::Coil ? kCoilWidth : kArrowWidth, [&](const std::vector<float>& f) {
      Points v;
      for (const Run& r : runs) {
        const Points q = Path(f, r, strand);
        v.push_back(q[0] * 2.0f - q[1]);  // Catmull-Rom begins at its second point
        v.insert(v.end(), q.begin(), q.end());
        v.push_back(q[q.size() - 1] * 2.0f - q[q.size() - 2]);
      }
      return v;
    });
    Set(p, "widths", Value::MakeFloatArray(width), "float[]");
    Interpolation(p, "widths", "varying");
    Colors(p, {color}, "constant");
    if (fold == Fold::Coil) return true;  // no normals: a round tube
    Animated(p, "normals", TypeId::Normal3f, TypeId::Normal3f, "normal3f[]",
             [&](const std::vector<float>& f) {
               Points v;
               for (const Run& r : runs) {
                 const Points q = Path(f, r, strand);
                 F3 before{};
                 for (size_t i = 0; i < q.size(); ++i) {
                   const F3 t = Unit(q[std::min(i + 1, q.size() - 1)] - q[i ? i - 1 : 0], {1, 0, 0});
                   // The ribbon's width lies along the C=O. In a strand they
                   // point to alternate sides.
                   const Node& n = nodes_[r.first + i];
                   F3 side = At(f, n.side) - At(f, n.trace);
                   side = side - t * Dot(side, t);
                   if (Dot(side, before) < 0) side = side * -1.0f;
                   if (i + 1 == q.size() && i) side = before - t * Dot(before, t);
                   side = Unit(side, Unit(Cross(t, {0.3f, 0.5f, 0.8f}), {0, 1, 0}));
                   before = side;
                   v.push_back(Unit(Cross(t, side), {0, 0, 1}));
                 }
               }
               return v;
             });
    Interpolation(p, "normals", "varying");
    return true;
  }

  static F3 At(const std::vector<float>& f, uint32_t i) {
    return {f[size_t(i) * 3], f[size_t(i) * 3 + 1], f[size_t(i) * 3 + 2]};
  }

 private:
  Layer* layer_;
  const Molecule& m_;
  std::vector<Node> nodes_;
  std::vector<Run> runs_[3];
};

bool IsWater(const std::string& n) {
  return n == "HOH" || n == "WAT" || n == "DOD" || n == "H2O" || n == "SOL";
}

}  // namespace

std::shared_ptr<Layer> LoadPDBLayerFromMemory(const std::string& source, const uint8_t* data,
                                              size_t size, std::string* warn, std::string* err,
                                              const PDBOptions& options) {
  if (options.max_input_bytes && size > options.max_input_bytes) {
    if (err) *err += "PDB '" + source + "': exceeds max input bytes";
    return nullptr;
  }
  Molecule m;
  std::string w, e;
  if (!data || !pdb::Parse(reinterpret_cast<const char*>(data), size, &m, &w, &e)) {
    if (err) *err += "PDB '" + source + "': " + (data ? e : "no data");
    return nullptr;
  }
  if (options.complete) {
    pdb::CompleteReport r;
    pdb::Complete(&m, options.relax_steps, &r);
    w += "computed positions: " + std::to_string(r.heavy) + " heavy atoms, " +
         std::to_string(r.hydrogens) + " hydrogens\n";
  }
  if (warn && !w.empty()) *warn += "PDB '" + source + "': " + w;

  auto layer = std::make_shared<Layer>();
  LayerMeta& meta = layer->meta();
  meta.defaultPrim = "Molecule";
  meta.defaultPrim_set = true;
  meta.metersPerUnit = 1e-10;  // Angstrom
  meta.metersPerUnit_set = true;
  meta.upAxis = "Y";
  meta.upAxis_set = true;
  if (!m.title.empty()) {
    meta.doc = m.title;
    meta.doc_set = true;
  }
  if (m.frames.size() > 1) {
    meta.startTimeCode = 0;
    meta.endTimeCode = double(m.frames.size() - 1);
    meta.timeCodesPerSecond = 24;
    meta.startTimeCode_set = meta.endTimeCode_set = meta.timeCodesPerSecond_set = true;
  }

  // Groups: 0 polymer, 1 ligands and ions, 2 water.
  std::vector<uint8_t> group(m.atoms.size(), 0);
  std::vector<uint32_t> atoms[3], bonds[3], all;
  for (const pdb::Residue& r : m.residues) {
    bool ca = false, n = false;
    for (uint32_t i = r.first; i < r.first + r.count; ++i) {
      ca |= m.atoms[i].name == "CA";
      n |= m.atoms[i].name == "N";
    }
    // Modified residues in a chain are HETATM too.
    const int g = IsWater(m.atoms[r.first].res_name)            ? 2
                  : m.atoms[r.first].hetero && !(ca && n)       ? 1
                                                                : 0;
    for (uint32_t i = r.first; i < r.first + r.count; ++i) {
      group[i] = uint8_t(g);
      atoms[g].push_back(i);
      all.push_back(i);
    }
  }
  for (size_t i = 0; i + 1 < m.bonds.size(); i += 2) {
    auto& b = bonds[std::max(group[m.bonds[i]], group[m.bonds[i + 1]])];
    b.push_back(m.bonds[i]);
    b.push_back(m.bonds[i + 1]);
  }

  Author a(layer.get(), m);
  const bool cartoon = a.FindCartoon();
  using Style = PDBOptions::Style;
  Style style = options.style;
  if (style == Style::Auto || (style == Style::Cartoon && !cartoon))
    style = cartoon ? Style::Cartoon : Style::BallAndStick;
  const bool every = style == Style::All;
  bool ok = a.Define("/Molecule", "Xform") != nullptr;
  auto scope = [&](const char* path, bool visible) {
    PrimSpec* p = a.Define(path, "Xform");
    if (p) Author::Visible(p, visible);
    ok &= p != nullptr;
  };
  if (cartoon) {
    scope("/Molecule/Cartoon", every || style == Style::Cartoon);
    ok = ok && a.Cartoon("/Molecule/Cartoon/Coil", Fold::Coil, {0.55f, 0.55f, 0.55f}) &&
         a.Cartoon("/Molecule/Cartoon/Helix", Fold::Helix, {0.70f, 0.08f, 0.12f}) &&
         a.Cartoon("/Molecule/Cartoon/Strand", Fold::Strand, {0.85f, 0.60f, 0.06f});
  }
  static const char* const kGroups[3] = {"/Molecule/Polymer", "/Molecule/Ligands",
                                         "/Molecule/Water"};
  for (int g = 0; g < 3; ++g) {
    if (atoms[g].empty()) continue;
    scope(kGroups[g], every || style == Style::BallAndStick || (g == 1 && style == Style::Cartoon));
    ok = ok && a.Atoms(std::string(kGroups[g]) + "/Atoms", atoms[g], kBall);
    if (!bonds[g].empty()) ok = ok && a.Bonds(std::string(kGroups[g]) + "/Bonds", bonds[g]);
  }
  scope("/Molecule/SpaceFill", every || style == Style::SpaceFill);
  ok = ok && a.Atoms("/Molecule/SpaceFill/Atoms", all, 1.0f);
  if (!ok) {
    if (err) *err += "PDB '" + source + "': cannot define the prims";
    return nullptr;
  }
  return layer;
}

std::shared_ptr<Layer> LoadPDBLayerFromFile(const std::string& path, std::string* warn,
                                            std::string* err, const PDBOptions& options) {
  std::ifstream f(path, std::ios::binary | std::ios::ate);
  const std::streamoff size = f ? std::streamoff(f.tellg()) : std::streamoff(-1);
  if (options.max_input_bytes && size > 0 && size_t(size) > options.max_input_bytes) {
    if (err) *err += "PDB '" + path + "': exceeds max input bytes";
    return nullptr;
  }
  std::vector<uint8_t> bytes(size > 0 ? size_t(size) : 0);
  f.seekg(0);
  if (size <= 0 || !f.read(reinterpret_cast<char*>(bytes.data()), size)) {
    if (err) *err += "PDB '" + path + "': cannot read";
    return nullptr;
  }
  return LoadPDBLayerFromMemory(path, bytes.data(), bytes.size(), warn, err, options);
}

}  // namespace lightusd
