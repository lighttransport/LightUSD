// SPDX-License-Identifier: Apache-2.0
// The chemistry of usdPDB: PDB records, bonds, folds and missing atoms.
#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <map>
#include <unordered_map>

#include "pdb-reader.hh"

namespace lightusd {
namespace pdb {
namespace {

struct V3 {
  double x = 0, y = 0, z = 0;
};
V3 operator+(const V3& a, const V3& b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
V3 operator-(const V3& a, const V3& b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
V3 operator*(const V3& a, double s) { return {a.x * s, a.y * s, a.z * s}; }
double Dot(const V3& a, const V3& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
V3 Cross(const V3& a, const V3& b) {
  return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}
double Len(const V3& a) { return std::sqrt(Dot(a, a)); }
V3 Unit(const V3& a) {
  const double l = Len(a);
  return l > 1e-12 ? a * (1.0 / l) : V3{1, 0, 0};
}
V3 Across(const V3& a) {
  return Unit(Cross(a, std::fabs(a.x) < 0.7 ? V3{1, 0, 0} : V3{0, 1, 0}));
}
V3 At(const std::vector<float>& p, size_t i) {
  return {double(p[i * 3]), double(p[i * 3 + 1]), double(p[i * 3 + 2])};
}

const char* const kSymbols[] = {
    "",   "H",  "HE", "LI", "BE", "B",  "C",  "N",  "O",  "F",  "NE", "NA", "MG", "AL", "SI",
    "P",  "S",  "CL", "AR", "K",  "CA", "SC", "TI", "V",  "CR", "MN", "FE", "CO", "NI", "CU",
    "ZN", "GA", "GE", "AS", "SE", "BR", "KR", "RB", "SR", "Y",  "ZR", "NB", "MO", "TC", "RU",
    "RH", "PD", "AG", "CD", "IN", "SN", "SB", "TE", "I",  "XE", "CS", "BA", "LA", "CE", "PR",
    "ND", "PM", "SM", "EU", "GD", "TB", "DY", "HO", "ER", "TM", "YB", "LU", "HF", "TA", "W",
    "RE", "OS", "IR", "PT", "AU", "HG", "TL", "PB", "BI", "PO", "AT", "RN", "FR", "RA", "AC",
    "TH", "PA", "U"};

int FindElement(std::string s) {
  for (char& c : s) c = char(std::toupper(static_cast<unsigned char>(c)));
  if (s == "D") return 1;  // deuterium
  for (size_t i = 1; i < sizeof(kSymbols) / sizeof(kSymbols[0]); ++i)
    if (s == kSymbols[i]) return int(i);
  return 0;
}

// Covalent radii in Angstrom (Cordero et al. 2008) of what is common in the PDB.
double CovalentRadius(int e) {
  switch (e) {
    case 1: return 0.31;
    case 5: return 0.84;
    case 6: return 0.76;
    case 7: return 0.71;
    case 8: return 0.66;
    case 9: return 0.57;
    case 14: return 1.11;
    case 15: return 1.07;
    case 16: return 1.05;
    case 17: return 1.02;
    case 34: return 1.20;
    case 35: return 1.20;
    case 53: return 1.39;
    default: return 0.0;  // metals and noble gases: bonds only from CONECT
  }
}

std::string Trim(const std::string& s) {
  size_t a = 0, b = s.size();
  while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
  while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
  return s.substr(a, b - a);
}

// Columns are 1-based and inclusive, as in the format description.
std::string Col(const std::string& line, size_t from, size_t to) {
  return from > line.size() ? std::string() : line.substr(from - 1, to - from + 1);
}
bool ToFloat(const std::string& text, float* v) {
  const std::string s = Trim(text);
  if (s.empty()) return false;
  char* end = nullptr;
  const double d = std::strtod(s.c_str(), &end);
  if (*end || !std::isfinite(d) || std::fabs(d) > 1e7) return false;
  *v = float(d);
  return true;
}
bool ToInt(const std::string& text, int* v) {
  const std::string s = Trim(text);
  if (s.empty()) return false;
  char* end = nullptr;
  const long d = std::strtol(s.c_str(), &end, 10);
  if (*end || d < -100000000 || d > 100000000) return false;
  *v = int(d);
  return true;
}

int GuessElement(const std::string& line, const std::string& name, bool hetero) {
  const int e = FindElement(Trim(Col(line, 77, 78)));
  if (e) return e;
  // The symbol is right-justified in columns 13-14; "HG11" starts at 13 too.
  std::string s = Col(line, 13, 14);
  if (s.size() == 2 && s[0] != ' ' && !std::isdigit(static_cast<unsigned char>(s[0])) &&
      name.size() < 4 && hetero) {
    const int two = FindElement(Trim(s));
    if (two) return two;
  }
  for (char c : name)
    if (std::isalpha(static_cast<unsigned char>(c))) return FindElement(std::string(1, c));
  return 0;
}

// Cells of `size` over points, to visit the pairs closer than that.
struct Cells {
  struct Key {
    int x, y, z;
    bool operator==(const Key& o) const { return x == o.x && y == o.y && z == o.z; }
  };
  struct Hash {
    size_t operator()(const Key& k) const {
      return size_t(uint32_t(k.x) * 73856093u ^ uint32_t(k.y) * 19349663u ^
                    uint32_t(k.z) * 83492791u);
    }
  };
  double size;
  std::unordered_map<Key, std::vector<uint32_t>, Hash> map;
  explicit Cells(double s) : size(s) {}
  Key Of(const V3& p) const {
    return {int(std::floor(p.x / size)), int(std::floor(p.y / size)), int(std::floor(p.z / size))};
  }
  void Add(const V3& p, uint32_t i) { map[Of(p)].push_back(i); }
  template <class F>
  void Near(const V3& p, const F& f) const {
    const Key k = Of(p);
    for (int x = -1; x <= 1; ++x)
      for (int y = -1; y <= 1; ++y)
        for (int z = -1; z <= 1; ++z) {
          const auto it = map.find({k.x + x, k.y + y, k.z + z});
          if (it == map.end()) continue;
          for (uint32_t i : it->second) f(i);
        }
  }
};

void SortBonds(std::vector<uint32_t>* bonds) {
  std::vector<std::pair<uint32_t, uint32_t>> b;
  for (size_t i = 0; i + 1 < bonds->size(); i += 2)
    b.emplace_back(std::min((*bonds)[i], (*bonds)[i + 1]), std::max((*bonds)[i], (*bonds)[i + 1]));
  std::sort(b.begin(), b.end());
  b.erase(std::unique(b.begin(), b.end()), b.end());
  bonds->clear();
  for (const auto& e : b) {
    bonds->push_back(e.first);
    bonds->push_back(e.second);
  }
}

// Atoms closer than their covalent radii allow are bonded; a hydrogen only to
// its nearest neighbour.
void FindBonds(Molecule* m) {
  const auto& p = m->frames[0];
  Cells cells(2.9);  // two iodine atoms
  for (uint32_t i = 0; i < m->atoms.size(); ++i) cells.Add(At(p, i), i);
  for (uint32_t i = 0; i < m->atoms.size(); ++i) {
    const double ri = CovalentRadius(m->atoms[i].element);
    if (ri <= 0) continue;
    const bool hi = m->atoms[i].element == 1;
    double best = 1e9;
    uint32_t to = i;
    cells.Near(At(p, i), [&](uint32_t j) {
      const double rj = CovalentRadius(m->atoms[j].element);
      const bool hj = m->atoms[j].element == 1;
      if (j == i || rj <= 0 || (hi && hj)) return;
      const double d = Len(At(p, i) - At(p, j));
      if (d < 0.4 || d > ri + rj + (hi || hj ? 0.25 : 0.4)) return;
      if (hi) {
        if (d < best) best = d, to = j;
      } else if (!hj && i < j) {
        m->bonds.push_back(i);
        m->bonds.push_back(j);
      }
    });
    if (hi && to != i) {
      m->bonds.push_back(i);
      m->bonds.push_back(to);
    }
  }
  SortBonds(&m->bonds);
}

uint32_t FindAtom(const Molecule& m, const Residue& r, const char* name) {
  for (uint32_t i = r.first; i < r.first + r.count; ++i)
    if (m.atoms[i].name == name) return i;
  return UINT32_MAX;
}

}  // namespace

bool Parse(const char* data, size_t size, Molecule* out, std::string* warn, std::string* err) {
  Molecule m;
  struct Range {
    char chain;
    int from, to;
    Fold fold;
  };
  std::vector<Range> ranges;
  std::vector<std::pair<int, int>> conect;
  std::vector<float> frame;
  size_t in_model = 0;  // atoms read in the current MODEL
  size_t bad = 0, skipped_models = 0;
  bool first = true, ter = true, any_atom_in_model = false;
  std::vector<bool> keep;  // of the first model's atom records
  auto end_model = [&]() {
    if (!any_atom_in_model) return;
    if (first) {
      m.frames.push_back(std::move(frame));
      first = false;
    } else if (in_model == keep.size() && frame.size() == m.atoms.size() * 3) {
      m.frames.push_back(std::move(frame));
    } else {
      ++skipped_models;
    }
    frame.clear();
    in_model = 0;
    any_atom_in_model = false;
    ter = true;
  };
  const char* const stop = data + size;
  for (const char* q = data; q < stop;) {
    const char* nl = static_cast<const char*>(std::memchr(q, '\n', size_t(stop - q)));
    const char* e = nl ? nl : stop;
    std::string line(q, std::min<size_t>(size_t(e - q), 200));
    q = nl ? nl + 1 : stop;
    if (!line.empty() && line.back() == '\r') line.pop_back();
    const std::string rec = Trim(Col(line, 1, 6));
    if (rec == "ATOM" || rec == "HETATM") {
      float p[3];
      bool ok = true;
      for (size_t k = 0; k < 3; ++k) ok &= ToFloat(Col(line, 31 + 8 * k, 38 + 8 * k), &p[k]);
      if (!ok) {
        ++bad;
        continue;
      }
      any_atom_in_model = true;
      if (!first) {
        if (in_model < keep.size() && keep[in_model]) frame.insert(frame.end(), p, p + 3);
        ++in_model;
        continue;
      }
      Atom a;
      a.name = Trim(Col(line, 13, 16));
      a.res_name = Trim(Col(line, 18, 20));
      a.hetero = rec == "HETATM";
      a.element = uint8_t(GuessElement(line, a.name, a.hetero));
      a.chain = line.size() >= 22 ? line[21] : ' ';
      a.icode = line.size() >= 27 ? line[26] : ' ';
      ToInt(Col(line, 7, 11), &a.serial);
      ToInt(Col(line, 23, 26), &a.res_seq);
      ToFloat(Col(line, 55, 60), &a.occupancy);
      ToFloat(Col(line, 61, 66), &a.b_factor);
      const char alt = line.size() >= 17 ? line[16] : ' ';
      Residue* r = m.residues.empty() ? nullptr : &m.residues.back();
      const Atom* h = r ? &m.atoms[r->first] : nullptr;
      const bool same = r && !ter && h->chain == a.chain && h->res_seq == a.res_seq &&
                        h->icode == a.icode && (h->res_name == a.res_name || alt != ' ');
      // Of alternate locations the first one listed is kept.
      if (same && alt != ' ' && FindAtom(m, *r, a.name.c_str()) != UINT32_MAX) {
        keep.push_back(false);
        continue;
      }
      if (!same) {
        Residue n;
        n.first = uint32_t(m.atoms.size());
        n.new_chain = !r || ter || h->chain != a.chain;
        m.residues.push_back(n);
        ter = false;
      }
      m.residues.back().count++;
      keep.push_back(true);
      m.atoms.push_back(std::move(a));
      frame.insert(frame.end(), p, p + 3);
    } else if (rec == "TER") {
      ter = true;
    } else if (rec == "MODEL" || rec == "ENDMDL") {
      end_model();
    } else if (rec == "HELIX" || rec == "SHEET") {
      const bool helix = rec == "HELIX";
      Range r;
      r.fold = helix ? Fold::Helix : Fold::Strand;
      const size_t c = helix ? 20 : 22;
      if (line.size() >= c && ToInt(helix ? Col(line, 22, 25) : Col(line, 23, 26), &r.from) &&
          ToInt(Col(line, 34, 37), &r.to)) {
        r.chain = line[c - 1];
        ranges.push_back(r);
      } else {
        ++bad;
      }
    } else if (rec == "CONECT") {
      int a = 0;
      if (!ToInt(Col(line, 7, 11), &a)) continue;
      for (size_t k = 0; k < 4; ++k) {
        int b = 0;
        if (ToInt(Col(line, 12 + 5 * k, 16 + 5 * k), &b)) conect.emplace_back(a, b);
      }
    } else if (rec == "TITLE") {
      const std::string t = Trim(Col(line, 11, 80));
      m.title += (m.title.empty() || t.empty() ? "" : " ") + t;
    } else if (rec == "END") {
      break;
    }
  }
  end_model();
  if (m.atoms.empty()) {
    if (err) *err += "no ATOM or HETATM record with coordinates";
    return false;
  }
  if (warn && bad) *warn += std::to_string(bad) + " malformed records skipped\n";
  if (warn && skipped_models)
    *warn += std::to_string(skipped_models) + " MODELs with other atoms than the first skipped\n";

  FindBonds(&m);
  if (!conect.empty()) {
    std::unordered_map<int, uint32_t> by_serial;
    for (uint32_t i = 0; i < m.atoms.size(); ++i) by_serial.emplace(m.atoms[i].serial, i);
    for (const auto& c : conect) {
      const auto a = by_serial.find(c.first), b = by_serial.find(c.second);
      if (a == by_serial.end() || b == by_serial.end() || a->second == b->second) continue;
      m.bonds.push_back(a->second);
      m.bonds.push_back(b->second);
    }
    SortBonds(&m.bonds);
  }
  m.has_fold_records = !ranges.empty();
  if (m.has_fold_records) {
    for (Residue& r : m.residues) {
      const Atom& a = m.atoms[r.first];
      if (a.hetero && FindAtom(m, r, "CA") == UINT32_MAX) continue;
      for (const Range& g : ranges)
        if (g.chain == a.chain && a.res_seq >= g.from && a.res_seq <= g.to) r.fold = g.fold;
    }
  } else {
    AssignFolds(&m);
  }
  *out = std::move(m);
  return true;
}

void AssignFolds(Molecule* mol) {
  Molecule& m = *mol;
  const auto& p = m.frames[0];
  struct Back {
    uint32_t residue;
    V3 n, ca, c, o, h;
    bool has_h, joined;  // joined to the one before
  };
  std::vector<Back> b;
  for (uint32_t r = 0; r < m.residues.size(); ++r) {
    m.residues[r].fold = Fold::Coil;
    const uint32_t n = FindAtom(m, m.residues[r], "N"), ca = FindAtom(m, m.residues[r], "CA"),
                   c = FindAtom(m, m.residues[r], "C"), o = FindAtom(m, m.residues[r], "O");
    if (n == UINT32_MAX || ca == UINT32_MAX || c == UINT32_MAX || o == UINT32_MAX) continue;
    Back k{r, At(p, n), At(p, ca), At(p, c), At(p, o), {}, false, false};
    if (!b.empty() && !m.residues[r].new_chain && Len(k.n - b.back().c) < 2.5) {
      k.joined = true;
      // The amide hydrogen is opposite the C=O before it.
      k.h = k.n + Unit(b.back().c - b.back().o) * 1.0;
      k.has_h = m.atoms[m.residues[r].first].res_name != "PRO";
    }
    b.push_back(k);
  }
  const int count = int(b.size());
  auto linked = [&](int from, int to) {  // no chain break in between
    if (from < 0 || to >= count) return false;
    for (int i = from + 1; i <= to; ++i)
      if (!b[size_t(i)].joined) return false;
    return true;
  };
  // hb[d]: the acceptors a that residue d's N-H is bonded to, E < -0.5 kcal/mol.
  std::vector<std::vector<int>> hb(b.size());
  Cells cells(9.0);
  for (int i = 0; i < count; ++i) cells.Add(b[size_t(i)].ca, uint32_t(i));
  for (int d = 0; d < count; ++d) {
    if (!b[size_t(d)].has_h) continue;
    cells.Near(b[size_t(d)].ca, [&](uint32_t a) {
      if (int(a) == d || int(a) == d - 1) return;
      const Back &D = b[size_t(d)], &A = b[a];
      const double on = Len(A.o - D.n), ch = Len(A.c - D.h), oh = Len(A.o - D.h),
                   cn = Len(A.c - D.n);
      if (std::min(std::min(on, ch), std::min(oh, cn)) < 0.5) return;
      if (27.9 * (1 / on + 1 / ch - 1 / oh - 1 / cn) < -0.5) hb[size_t(d)].push_back(int(a));
    });
  }
  auto bonded = [&](int d, int a) {
    if (d < 0 || a < 0 || d >= count || a >= count) return false;
    return std::find(hb[size_t(d)].begin(), hb[size_t(d)].end(), a) != hb[size_t(d)].end();
  };
  std::vector<uint8_t> bridge(b.size(), 0);
  for (int i = 1; i + 1 < count; ++i) {
    if (!linked(i - 1, i + 1)) continue;
    cells.Near(b[size_t(i)].ca, [&](uint32_t u) {
      const int j = int(u);
      if (j < i + 3 || j + 1 >= count || !linked(j - 1, j + 1)) return;
      const bool parallel = (bonded(j, i - 1) && bonded(i + 1, j)) ||
                            (bonded(i, j - 1) && bonded(j + 1, i));
      const bool anti = (bonded(i, j) && bonded(j, i)) ||
                        (bonded(j + 1, i - 1) && bonded(i + 1, j - 1));
      if (parallel || anti) bridge[size_t(i)] = bridge[size_t(j)] = 1;
    });
  }
  // A lone gap in a strand (a bulge) is filled, a lone bridge is no strand.
  for (int i = 1; i + 1 < count; ++i)
    if (!bridge[size_t(i)] && bridge[size_t(i - 1)] && bridge[size_t(i + 1)] && linked(i - 1, i + 1))
      bridge[size_t(i)] = 1;
  for (int i = 0; i < count; ++i) {
    const bool l = i > 0 && b[size_t(i)].joined && bridge[size_t(i - 1)];
    const bool r = i + 1 < count && b[size_t(i + 1)].joined && bridge[size_t(i + 1)];
    if (bridge[size_t(i)] && (l || r)) m.residues[b[size_t(i)].residue].fold = Fold::Strand;
  }
  // Two 4-turns in a row make an alpha helix of the residues inside them.
  for (int i = 1; i + 4 < count; ++i)
    if (linked(i - 1, i + 4) && bonded(i + 3, i - 1) && bonded(i + 4, i))
      for (int k = i; k < i + 4; ++k) m.residues[b[size_t(k)].residue].fold = Fold::Helix;
}

// ---------------------------------------------------------------------------
// Missing atoms

namespace {

// A heavy side chain atom from three placed ones: bonded to `a`, at `angle` to
// a-b, turned by `dihedral` about a-b from b-c. Common rotamers.
struct Build {
  const char *name, *a, *b, *c;
  float length, angle, dihedral;
};
// Hydrogens on a heavy atom. sp2: in the plane of its neighbours.
struct Hydro {
  const char* on;
  int count;
  bool sp2;
};
struct Amino {
  const char* name;
  std::vector<Build> build;
  std::vector<Hydro> hydro;
  std::vector<const char*> flat;  // atoms that keep their shape (rings)
};

const std::vector<Amino>& Aminos() {
  static const Build cb{"CB", "CA", "C", "N", 1.53f, 110.1f, 122.7f};
  static const std::vector<Amino> t = {
      {"GLY", {}, {{"CA", 2, false}}, {}},
      {"ALA", {cb}, {{"CA", 1, false}, {"CB", 3, false}}, {}},
      {"SER", {cb, {"OG", "CB", "CA", "N", 1.42f, 110.8f, -63.3f}},
       {{"CA", 1, false}, {"CB", 2, false}, {"OG", 1, false}}, {}},
      {"CYS", {cb, {"SG", "CB", "CA", "N", 1.81f, 113.8f, -62.2f}},
       {{"CA", 1, false}, {"CB", 2, false}, {"SG", 1, false}}, {}},
      {"THR", {cb, {"OG1", "CB", "CA", "N", 1.43f, 109.2f, 60.0f},
               {"CG2", "CB", "CA", "N", 1.53f, 111.1f, -60.0f}},
       {{"CA", 1, false}, {"CB", 1, false}, {"OG1", 1, false}, {"CG2", 3, false}}, {}},
      {"VAL", {cb, {"CG1", "CB", "CA", "N", 1.53f, 110.7f, 177.2f},
               {"CG2", "CB", "CA", "N", 1.53f, 110.4f, -63.3f}},
       {{"CA", 1, false}, {"CB", 1, false}, {"CG1", 3, false}, {"CG2", 3, false}}, {}},
      {"LEU", {cb, {"CG", "CB", "CA", "N", 1.53f, 116.1f, -60.1f},
               {"CD1", "CG", "CB", "CA", 1.52f, 110.3f, 174.9f},
               {"CD2", "CG", "CB", "CA", 1.52f, 110.6f, 66.7f}},
       {{"CA", 1, false}, {"CB", 2, false}, {"CG", 1, false}, {"CD1", 3, false}, {"CD2", 3, false}},
       {}},
      {"ILE", {cb, {"CG1", "CB", "CA", "N", 1.53f, 110.7f, -61.0f},
               {"CG2", "CB", "CA", "N", 1.53f, 110.4f, 175.0f},
               {"CD1", "CG1", "CB", "CA", 1.51f, 113.9f, 169.8f}},
       {{"CA", 1, false}, {"CB", 1, false}, {"CG1", 2, false}, {"CG2", 3, false}, {"CD1", 3, false}},
       {}},
      {"MET", {cb, {"CG", "CB", "CA", "N", 1.52f, 113.7f, -64.5f},
               {"SD", "CG", "CB", "CA", 1.81f, 112.7f, -178.1f},
               {"CE", "SD", "CG", "CB", 1.79f, 100.6f, -179.7f}},
       {{"CA", 1, false}, {"CB", 2, false}, {"CG", 2, false}, {"CE", 3, false}}, {}},
      {"PRO", {cb, {"CG", "CB", "CA", "N", 1.49f, 104.2f, 29.6f},
               {"CD", "CG", "CB", "CA", 1.50f, 105.0f, -34.8f}},
       {{"CA", 1, false}, {"CB", 2, false}, {"CG", 2, false}, {"CD", 2, false}}, {}},
      {"LYS", {cb, {"CG", "CB", "CA", "N", 1.52f, 113.8f, -64.5f},
               {"CD", "CG", "CB", "CA", 1.52f, 111.8f, -178.1f},
               {"CE", "CD", "CG", "CB", 1.46f, 111.7f, -179.6f},
               {"NZ", "CE", "CD", "CG", 1.33f, 111.8f, 179.6f}},
       {{"CA", 1, false}, {"CB", 2, false}, {"CG", 2, false}, {"CD", 2, false}, {"CE", 2, false},
        {"NZ", 3, false}}, {}},
      {"ARG", {cb, {"CG", "CB", "CA", "N", 1.52f, 113.8f, -65.2f},
               {"CD", "CG", "CB", "CA", 1.52f, 111.8f, -179.2f},
               {"NE", "CD", "CG", "CB", 1.46f, 111.7f, -179.3f},
               {"CZ", "NE", "CD", "CG", 1.33f, 124.8f, -178.7f},
               {"NH1", "CZ", "NE", "CD", 1.33f, 120.6f, 0.0f},
               {"NH2", "CZ", "NE", "CD", 1.33f, 119.6f, 180.0f}},
       {{"CA", 1, false}, {"CB", 2, false}, {"CG", 2, false}, {"CD", 2, false}, {"NE", 1, true},
        {"NH1", 2, true}, {"NH2", 2, true}}, {"NE", "CZ", "NH1", "NH2"}},
      {"ASP", {cb, {"CG", "CB", "CA", "N", 1.52f, 113.1f, -66.4f},
               {"OD1", "CG", "CB", "CA", 1.25f, 119.2f, -46.7f},
               {"OD2", "CG", "CB", "CA", 1.25f, 118.2f, 133.3f}},
       {{"CA", 1, false}, {"CB", 2, false}}, {"CB", "CG", "OD1", "OD2"}},
      {"ASN", {cb, {"CG", "CB", "CA", "N", 1.52f, 112.6f, -65.5f},
               {"OD1", "CG", "CB", "CA", 1.23f, 120.9f, -58.3f},
               {"ND2", "CG", "CB", "CA", 1.33f, 116.5f, 121.7f}},
       {{"CA", 1, false}, {"CB", 2, false}, {"ND2", 2, true}}, {"CB", "CG", "OD1", "ND2"}},
      {"GLU", {cb, {"CG", "CB", "CA", "N", 1.52f, 113.8f, -63.8f},
               {"CD", "CG", "CB", "CA", 1.52f, 113.3f, -179.8f},
               {"OE1", "CD", "CG", "CB", 1.25f, 119.0f, -6.2f},
               {"OE2", "CD", "CG", "CB", 1.25f, 118.1f, 173.8f}},
       {{"CA", 1, false}, {"CB", 2, false}, {"CG", 2, false}}, {"CG", "CD", "OE1", "OE2"}},
      {"GLN", {cb, {"CG", "CB", "CA", "N", 1.52f, 113.8f, -60.2f},
               {"CD", "CG", "CB", "CA", 1.52f, 112.8f, -69.6f},
               {"OE1", "CD", "CG", "CB", 1.24f, 120.9f, -50.5f},
               {"NE2", "CD", "CG", "CB", 1.33f, 116.5f, 129.5f}},
       {{"CA", 1, false}, {"CB", 2, false}, {"CG", 2, false}, {"NE2", 2, true}},
       {"CG", "CD", "OE1", "NE2"}},
      {"HIS", {cb, {"CG", "CB", "CA", "N", 1.49f, 113.7f, -63.2f},
               {"ND1", "CG", "CB", "CA", 1.38f, 122.8f, -75.7f},
               {"CD2", "CG", "CB", "CA", 1.35f, 130.6f, 104.3f},
               {"CE1", "ND1", "CG", "CB", 1.32f, 108.5f, 180.0f},
               {"NE2", "CD2", "CG", "CB", 1.35f, 108.5f, 180.0f}},
       {{"CA", 1, false}, {"CB", 2, false}, {"ND1", 1, true}, {"CD2", 1, true}, {"CE1", 1, true}},
       {"CB", "CG", "ND1", "CD2", "CE1", "NE2"}},
      {"PHE", {cb, {"CG", "CB", "CA", "N", 1.50f, 113.9f, -64.7f},
               {"CD1", "CG", "CB", "CA", 1.39f, 120.0f, 93.3f},
               {"CD2", "CG", "CB", "CA", 1.39f, 120.0f, -86.7f},
               {"CE1", "CD1", "CG", "CB", 1.39f, 120.0f, 180.0f},
               {"CE2", "CD2", "CG", "CB", 1.39f, 120.0f, 180.0f},
               {"CZ", "CE1", "CD1", "CG", 1.39f, 120.0f, 0.0f}},
       {{"CA", 1, false}, {"CB", 2, false}, {"CD1", 1, true}, {"CD2", 1, true}, {"CE1", 1, true},
        {"CE2", 1, true}, {"CZ", 1, true}},
       {"CB", "CG", "CD1", "CD2", "CE1", "CE2", "CZ"}},
      {"TYR", {cb, {"CG", "CB", "CA", "N", 1.51f, 113.8f, -64.3f},
               {"CD1", "CG", "CB", "CA", 1.39f, 120.0f, 93.1f},
               {"CD2", "CG", "CB", "CA", 1.39f, 120.0f, -86.9f},
               {"CE1", "CD1", "CG", "CB", 1.39f, 120.0f, 180.0f},
               {"CE2", "CD2", "CG", "CB", 1.39f, 120.0f, 180.0f},
               {"CZ", "CE1", "CD1", "CG", 1.39f, 120.0f, 0.0f},
               {"OH", "CZ", "CE1", "CD1", 1.37f, 119.8f, 180.0f}},
       {{"CA", 1, false}, {"CB", 2, false}, {"CD1", 1, true}, {"CD2", 1, true}, {"CE1", 1, true},
        {"CE2", 1, true}, {"OH", 1, true}},
       {"CB", "CG", "CD1", "CD2", "CE1", "CE2", "CZ", "OH"}},
      {"TRP", {cb, {"CG", "CB", "CA", "N", 1.50f, 114.1f, -66.4f},
               {"CD1", "CG", "CB", "CA", 1.37f, 127.1f, 96.3f},
               {"CD2", "CG", "CB", "CA", 1.43f, 126.7f, -83.7f},
               {"NE1", "CD1", "CG", "CB", 1.38f, 108.5f, 180.0f},
               {"CE2", "CD2", "CG", "CB", 1.40f, 108.5f, 180.0f},
               {"CE3", "CD2", "CG", "CB", 1.40f, 133.8f, 0.0f},
               {"CZ2", "CE2", "CD2", "CG", 1.40f, 120.0f, 180.0f},
               {"CZ3", "CE3", "CD2", "CG", 1.40f, 120.0f, 180.0f},
               {"CH2", "CZ2", "CE2", "CD2", 1.40f, 120.0f, 0.0f}},
       {{"CA", 1, false}, {"CB", 2, false}, {"CD1", 1, true}, {"NE1", 1, true}, {"CE3", 1, true},
        {"CZ2", 1, true}, {"CZ3", 1, true}, {"CH2", 1, true}},
       {"CB", "CG", "CD1", "CD2", "NE1", "CE2", "CE3", "CZ2", "CZ3", "CH2"}},
  };
  return t;
}

V3 Place(const V3& a, const V3& b, const V3& c, double length, double angle, double dihedral) {
  const double k = 3.14159265358979323846 / 180;
  const V3 ab = Unit(b - a), n = Unit(Cross(b - c, a - b)), m = Cross(n, ab * -1.0);
  const double s = std::sin(angle * k);
  return a + (ab * std::cos(angle * k) + m * (s * std::cos(dihedral * k)) +
              n * (s * std::sin(dihedral * k))) * length;
}

// Directions for `count` hydrogens on an atom with these heavy neighbours (unit
// vectors); `ref` fixes the turn of an end group.
void HydrogenDirections(const std::vector<V3>& nb, int count, bool sp2, const V3& ref, V3 out[3]) {
  if (nb.size() >= 3) {
    out[0] = Unit((nb[0] + nb[1] + nb[2]) * -1.0);
  } else if (nb.size() == 2) {
    const V3 back = Unit((nb[0] + nb[1]) * -1.0);
    const V3 side = Unit(Cross(nb[0], nb[1]));
    if (sp2 || count == 1) {
      out[0] = back;
    } else {  // half of 109.5 degrees to each side
      out[0] = back * 0.5774 + side * 0.8165;
      out[1] = back * 0.5774 - side * 0.8165;
    }
  } else {
    const V3 axis = nb.empty() ? V3{0, 0, 1} : nb[0];
    V3 x = ref - axis * Dot(ref, axis);
    x = Len(x) > 1e-3 ? Unit(x) : Across(axis);
    const V3 y = Cross(axis, x);
    const double c = sp2 ? -0.5 : -1.0 / 3, s = std::sqrt(1 - c * c);
    for (int i = 0; i < count; ++i) {
      const double w = sp2 ? 3.14159265358979 * i : 3.14159265358979 * (1.0 + 2.0 * i / 3);
      out[i] = axis * c + (x * std::cos(w) + y * std::sin(w)) * s;
    }
  }
}

double HydrogenLength(int e) { return e == 7 ? 1.01 : e == 8 ? 0.96 : e == 16 ? 1.34 : 1.09; }

struct LJ {
  double radius, depth;  // Rmin/2 and well depth, AMBER-like
};
LJ LennardJones(const Atom& a, int bonded_to) {
  switch (a.element) {
    case 1: return bonded_to == 6 ? LJ{1.39, 0.0157} : LJ{0.60, 0.0157};
    case 6: return {1.91, 0.10};
    case 7: return {1.82, 0.17};
    case 8: return {1.70, 0.21};
    case 15: return {2.10, 0.20};
    case 16: return {2.00, 0.25};
    default: return {1.80, 0.10};
  }
}

// Partial charges in the manner of CHARMM: each hydrogen's charge comes from
// its heavy atom, and the ionised groups add up to their charge at pH 7.
std::vector<double> Charges(const Molecule& m, const std::vector<std::vector<uint32_t>>& nb) {
  std::vector<double> q(m.atoms.size(), 0.0);
  auto add_h = [&](uint32_t i) {
    const int e = m.atoms[i].element;
    const double h = e == 7 ? 0.31 : e == 8 ? 0.43 : e == 16 ? 0.16 : 0.09;
    for (uint32_t j : nb[i])
      if (m.atoms[j].element == 1) {
        q[j] = h;
        q[i] -= h;
      }
  };
  for (uint32_t i = 0; i < m.atoms.size(); ++i)
    if (m.atoms[i].element != 1) add_h(i);
  for (const Residue& r : m.residues) {
    const std::string& n = m.atoms[r.first].res_name;
    auto pair = [&](const char* c, const char* o, double d) {
      const uint32_t a = FindAtom(m, r, c), b = FindAtom(m, r, o);
      if (a == UINT32_MAX || b == UINT32_MAX) return;
      q[a] += d;
      q[b] -= d;
    };
    auto ion = [&](std::initializer_list<const char*> names, double total) {
      for (const char* s : names) {
        const uint32_t a = FindAtom(m, r, s);
        if (a != UINT32_MAX) q[a] += total / double(names.size());
      }
    };
    pair("C", "O", 0.51);
    if (n == "ASN") pair("CG", "OD1", 0.55);
    if (n == "GLN") pair("CD", "OE1", 0.55);
    if (n == "ASP") { pair("CG", "OD1", 0.3); pair("CG", "OD2", 0.3); ion({"OD1", "OD2"}, -1); }
    if (n == "GLU") { pair("CD", "OE1", 0.3); pair("CD", "OE2", 0.3); ion({"OE1", "OE2"}, -1); }
    if (n == "LYS") ion({"NZ"}, 1);
    if (n == "ARG") ion({"NE", "CZ", "NH1", "NH2"}, 1);
    ion({"OXT"}, -1);
  }
  return q;
}

// Energy of the atoms placed here among all atoms, kcal/mol and Angstrom.
struct Field {
  std::vector<uint32_t> moving;
  std::vector<int> slot;  // atom -> index in moving, or -1
  struct Spring { uint32_t a, b; double rest, k; };
  struct Pair { uint32_t a, b; double rmin, depth, qq; };
  std::vector<Spring> springs;
  std::vector<Pair> pairs;

  double Energy(const std::vector<V3>& p, std::vector<V3>* grad) const {
    double e = 0;
    if (grad) grad->assign(moving.size(), V3{});
    auto push = [&](uint32_t a, uint32_t b, const V3& d, double de_over_r) {
      if (!grad) return;
      if (slot[a] >= 0) (*grad)[size_t(slot[a])] = (*grad)[size_t(slot[a])] + d * de_over_r;
      if (slot[b] >= 0) (*grad)[size_t(slot[b])] = (*grad)[size_t(slot[b])] - d * de_over_r;
    };
    for (const Spring& s : springs) {
      const V3 d = p[s.a] - p[s.b];
      const double r = std::max(Len(d), 1e-6), x = r - s.rest;
      e += s.k * x * x;
      push(s.a, s.b, d, 2 * s.k * x / r);
    }
    for (const Pair& s : pairs) {
      const V3 d = p[s.a] - p[s.b];
      // Below 0.8 Angstrom the force stays finite: templates may overlap.
      const double r2 = std::max(Dot(d, d), 0.64);
      if (r2 > 100.0) continue;
      const double t = s.rmin * s.rmin / r2, t6 = t * t * t;
      // Coulomb's law, 332.06 qa qb / (eps r), with eps = 4 r for the solvent.
      const double c = 332.06 * s.qq / (4 * r2);
      e += s.depth * (t6 * t6 - 2 * t6) + c;
      push(s.a, s.b, d, (-12 * s.depth * (t6 * t6 - t6) - 2 * c) / r2);
    }
    return e;
  }
};

}  // namespace

void Complete(Molecule* mol, int max_steps, CompleteReport* report) {
  Molecule& m = *mol;
  CompleteReport rep;
  const size_t old_n = m.atoms.size(), nf = m.frames.size();
  // Atoms are appended to their residue, so the arrays are built anew.
  std::vector<Atom> atoms;
  std::vector<std::vector<float>> frames(nf);
  std::vector<uint32_t> moved(old_n);  // old index -> new
  std::vector<uint32_t> extra;         // bonds of new atoms
  std::vector<std::pair<uint32_t, uint32_t>> flat;  // pairs that keep their distance
  std::vector<std::vector<uint32_t>> nb(old_n);
  for (size_t i = 0; i < m.bonds.size(); i += 2) {
    nb[m.bonds[i]].push_back(m.bonds[i + 1]);
    nb[m.bonds[i + 1]].push_back(m.bonds[i]);
  }
  for (Residue& r : m.residues) {
    const uint32_t begin = uint32_t(atoms.size());
    for (uint32_t i = r.first; i < r.first + r.count; ++i) {
      moved[i] = uint32_t(atoms.size());
      atoms.push_back(m.atoms[i]);
      for (size_t f = 0; f < nf; ++f)
        frames[f].insert(frames[f].end(), m.frames[f].begin() + i * 3, m.frames[f].begin() + i * 3 + 3);
    }
    const Amino* t = nullptr;
    for (const Amino& a : Aminos())
      if (m.atoms[r.first].res_name == a.name) t = &a;
    auto find = [&](const char* name) {
      for (uint32_t i = begin; i < atoms.size(); ++i)
        if (atoms[i].name == name) return i;
      return UINT32_MAX;
    };
    auto add = [&](const std::string& name, int element, uint32_t on) {
      Atom a = atoms[begin];
      a.name = name;
      a.element = uint8_t(element);
      a.serial = 0;
      a.occupancy = 0.0f;
      a.b_factor = 0.0f;
      a.computed = true;
      atoms.push_back(a);
      extra.push_back(on);
      extra.push_back(uint32_t(atoms.size() - 1));
      for (auto& f : frames) f.insert(f.end(), 3, 0.0f);
      return uint32_t(atoms.size() - 1);
    };
    auto put = [&](size_t f, uint32_t i, const V3& p) {
      frames[f][i * 3] = float(p.x);
      frames[f][i * 3 + 1] = float(p.y);
      frames[f][i * 3 + 2] = float(p.z);
    };
    const uint32_t ca = find("CA"), n = find("N"), c = find("C");
    if (t && ca != UINT32_MAX && n != UINT32_MAX && c != UINT32_MAX) {
      for (const Build& b : t->build) {
        if (find(b.name) != UINT32_MAX) continue;
        const uint32_t x = find(b.a), y = find(b.b), z = find(b.c);
        if (x == UINT32_MAX || y == UINT32_MAX || z == UINT32_MAX) continue;
        const uint32_t i = add(b.name, FindElement(std::string(1, b.name[0])), x);
        for (size_t f = 0; f < nf; ++f)
          put(f, i, Place(At(frames[f], x), At(frames[f], y), At(frames[f], z), double(b.length),
                          double(b.angle), double(b.dihedral)));
        ++rep.heavy;
      }
      // Rings close: bonds between placed atoms that no Build line names.
      static const char* const closing[][3] = {
          {"PRO", "CD", "N"},     {"PHE", "CE2", "CZ"},  {"TYR", "CE2", "CZ"},
          {"HIS", "CE1", "NE2"},  {"TRP", "NE1", "CE2"}, {"TRP", "CZ3", "CH2"}};
      for (const auto& k : closing) {
        const uint32_t x = find(k[1]), y = find(k[2]);
        if (std::strcmp(t->name, k[0]) || x == UINT32_MAX || y == UINT32_MAX ||
            (!atoms[x].computed && !atoms[y].computed)) continue;
        extra.push_back(x);
        extra.push_back(y);
      }
      for (size_t a = 0; a < t->flat.size(); ++a)
        for (size_t b = a + 1; b < t->flat.size(); ++b) {
          const uint32_t x = find(t->flat[a]), y = find(t->flat[b]);
          if (x != UINT32_MAX && y != UINT32_MAX && (atoms[x].computed || atoms[y].computed))
            flat.emplace_back(x, y);
        }
      std::vector<Hydro> hydro = t->hydro;
      const uint32_t heavy_end = uint32_t(atoms.size());
      const Residue* prev = &r == m.residues.data() || r.new_chain ? nullptr : &r - 1;
      if (std::strcmp(t->name, "PRO") != 0) hydro.push_back({"N", 1, true});
      else if (!prev) hydro.push_back({"N", 2, false});
      for (const Hydro& h : hydro) {
        const uint32_t on = find(h.on);
        if (on == UINT32_MAX) continue;
        bool has = false;
        std::vector<uint32_t> heavy, later;  // later: old indices, not moved yet
        auto see = [&](uint32_t i) {
          if (atoms[i].element == 1) has = true;
          else if (std::find(heavy.begin(), heavy.end(), i) == heavy.end()) heavy.push_back(i);
        };
        if (on - begin < r.count)
          for (uint32_t j : nb[r.first + (on - begin)]) {
            if (j >= r.first && j < r.first + r.count) see(begin + (j - r.first));
            else if (j < r.first) see(moved[j]);
            else if (m.atoms[j].element == 1) has = true;
            else later.push_back(j);
          }
        for (size_t k = 0; k + 1 < extra.size(); k += 2) {
          if (extra[k] == on && extra[k + 1] < heavy_end) see(extra[k + 1]);
          if (extra[k + 1] == on) see(extra[k]);
        }
        if (has) continue;  // the file has this atom's hydrogens
        int count = h.count;
        const bool amide = std::strcmp(h.on, "N") == 0;
        bool sp2 = h.sp2;
        if (amide && heavy.size() < 2) {
          // Only the start of a chain is charged; after a gap one H is right.
          if (prev) continue;
          count = 3;
          sp2 = false;
        }
        // A disulphide or another link takes the place of a hydrogen.
        const int e = atoms[on].element;
        count = std::min(count, (e == 8 || e == 16 ? 2 : sp2 ? 3 : 4) -
                                    int(heavy.size() + later.size()));
        if (count <= 0) continue;
        std::vector<uint32_t> made;
        for (int k = 0; k < count; ++k) {
          std::string name = std::string("H") + (amide ? "" : h.on + 1) +
                             (count > 1 ? std::string(1, char('1' + k)) : "");
          made.push_back(add(name, 1, on));
          ++rep.hydrogens;
        }
        for (size_t f = 0; f < nf; ++f) {
          std::vector<V3> d;
          const V3 at = At(frames[f], on);
          for (uint32_t j : heavy) d.push_back(Unit(At(frames[f], j) - at));
          for (uint32_t j : later) d.push_back(Unit(At(m.frames[f], j) - at));
          V3 ref = At(frames[f], c) - at;
          if (heavy.size() == 1) {  // staggered (or flat) against what is behind
            for (uint32_t j = begin; j < heavy_end; ++j) {
              if (j == on || j == heavy[0] || atoms[j].element == 1) continue;
              const V3 x = At(frames[f], j) - At(frames[f], heavy[0]);
              if (Len(x) < 1.95) { ref = x; break; }
            }
          }
          V3 out[3];
          HydrogenDirections(d, count, sp2, ref, out);
          for (int k = 0; k < count; ++k)
            put(f, made[size_t(k)], at + out[k] * HydrogenLength(atoms[on].element));
        }
      }
    }
    r.first = begin;
    r.count = uint32_t(atoms.size()) - begin;
  }
  for (uint32_t& i : m.bonds) i = moved[i];
  m.bonds.insert(m.bonds.end(), extra.begin(), extra.end());
  SortBonds(&m.bonds);
  m.atoms = std::move(atoms);
  m.frames = std::move(frames);

  // ---- relax ----
  Field field;
  const size_t count = m.atoms.size();
  field.slot.assign(count, -1);
  for (uint32_t i = 0; i < count; ++i)
    if (m.atoms[i].computed) {
      field.slot[i] = int(field.moving.size());
      field.moving.push_back(i);
    }
  if (!field.moving.empty() && max_steps > 0) {
    nb.assign(count, {});
    for (size_t i = 0; i < m.bonds.size(); i += 2) {
      nb[m.bonds[i]].push_back(m.bonds[i + 1]);
      nb[m.bonds[i + 1]].push_back(m.bonds[i]);
    }
    const std::vector<double> q = Charges(m, nb);
    std::vector<LJ> lj;
    for (uint32_t i = 0; i < count; ++i)
      lj.push_back(LennardJones(m.atoms[i], nb[i].empty() ? 0 : m.atoms[nb[i][0]].element));
    for (size_t f = 0; f < nf; ++f) {
      std::vector<V3> p(count);
      Cells cells(10.0);
      for (uint32_t i = 0; i < count; ++i) {
        p[i] = At(m.frames[f], i);
        cells.Add(p[i], i);
      }
      // Bond lengths, angles (as distances) and rings keep the template's shape.
      field.springs.clear();
      field.pairs.clear();
      auto moving = [&](uint32_t a, uint32_t b) { return field.slot[a] >= 0 || field.slot[b] >= 0; };
      std::vector<std::pair<uint32_t, uint32_t>> held;
      auto hold = [&](uint32_t a, uint32_t b, double k) {
        if (a == b || !moving(a, b)) return;
        const auto key = std::make_pair(std::min(a, b), std::max(a, b));
        held.push_back(key);
        field.springs.push_back({key.first, key.second, Len(p[a] - p[b]), k});
      };
      for (uint32_t i = 0; i < count; ++i) {
        for (uint32_t j : nb[i])
          if (i < j) hold(i, j, 300.0);
        for (size_t a = 0; a < nb[i].size(); ++a)
          for (size_t b = a + 1; b < nb[i].size(); ++b) hold(nb[i][a], nb[i][b], 60.0);
      }
      for (const auto& k : flat) hold(k.first, k.second, 60.0);
      std::sort(held.begin(), held.end());
      for (uint32_t i : field.moving)
        cells.Near(p[i], [&](uint32_t j) {
          if (j == i || (field.slot[j] >= 0 && j < i) || Len(p[i] - p[j]) > 10.0) return;
          if (std::binary_search(held.begin(), held.end(),
                                 std::make_pair(std::min(i, j), std::max(i, j)))) return;
          bool far = true;  // more than three bonds apart
          for (uint32_t a : nb[i])
            for (uint32_t b : nb[j]) far &= std::find(nb[a].begin(), nb[a].end(), b) == nb[a].end();
          const double s = far ? 1.0 : 0.5;
          field.pairs.push_back({i, j, lj[i].radius + lj[j].radius,
                                 s * std::sqrt(lj[i].depth * lj[j].depth), s * q[i] * q[j]});
        });
      std::vector<V3> g, trial = p;
      double e = field.Energy(p, &g), step = 0.02;
      if (f == 0) rep.energy_before = e;
      int it = 0;
      for (; it < max_steps && step > 1e-5; ++it) {
        double top = 0;
        for (const V3& v : g) top = std::max(top, Len(v));
        if (top < 0.05) break;
        for (size_t k = 0; k < g.size(); ++k)  // the steepest atom moves by `step`
          trial[field.moving[k]] = p[field.moving[k]] - g[k] * (step / top);
        std::vector<V3> g2;
        const double e2 = field.Energy(trial, &g2);
        if (e2 < e) {
          for (uint32_t i : field.moving) p[i] = trial[i];
          e = e2;
          g = std::move(g2);
          step = std::min(step * 1.3, 0.2);
        } else {
          step *= 0.4;
        }
      }
      if (f == 0) {
        rep.energy_after = e;
        rep.steps = it;
      }
      for (uint32_t i : field.moving) {
        m.frames[f][i * 3] = float(p[i].x);
        m.frames[f][i * 3 + 1] = float(p[i].y);
        m.frames[f][i * 3 + 2] = float(p[i].z);
      }
    }
  }
  if (report) *report = rep;
}

}  // namespace pdb
}  // namespace lightusd
