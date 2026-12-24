// SPDX-License-Identifier: Apache-2.0
// usdPDB tests: atoms, bonds and folds of PDB entries (CC0, wwPDB), time
// samples, computed atoms (chemistry, energy, fixed file atoms), and truncated
// and corrupted input. Run under ASan/UBSan to catch memory errors. The files
// are named .ent because .gitignore drops *.pdb (MSVC debug files).
//
//   test_pdb_reader TESTS_PDB_DIR
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include "lightusd-core.hh"
#include "pcp/layer-registry.hh"
#include "reader/pdb-reader.hh"
#include "writer/usda-writer.hh"

using namespace lightusd;

#define REQUIRE(c)                                              \
  do {                                                          \
    if (!(c)) {                                                 \
      std::cerr << __FILE__ << ":" << __LINE__ << ": " #c "\n"; \
      std::exit(1);                                             \
    }                                                           \
  } while (0)

namespace {

std::string Read(const std::string& path) {
  std::ifstream f(path, std::ios::binary);
  std::stringstream ss;
  ss << f.rdbuf();
  REQUIRE(!ss.str().empty());
  return ss.str();
}

pdb::Molecule Load(const std::string& text) {
  pdb::Molecule m;
  std::string warn, err;
  REQUIRE(pdb::Parse(text.data(), text.size(), &m, &warn, &err));
  return m;
}

double Distance(const std::vector<float>& f, uint32_t a, uint32_t b) {
  double s = 0;
  for (size_t k = 0; k < 3; ++k) {
    const double d = double(f[a * 3 + k]) - double(f[b * 3 + k]);
    s += d * d;
  }
  return std::sqrt(s);
}

uint32_t Find(const pdb::Molecule& m, int res, const std::string& name) {
  for (uint32_t i = 0; i < m.atoms.size(); ++i)
    if (m.atoms[i].res_seq == res && m.atoms[i].name == name) return i;
  return UINT32_MAX;
}

bool Bonded(const pdb::Molecule& m, uint32_t a, uint32_t b) {
  for (size_t i = 0; i < m.bonds.size(); i += 2)
    if (m.bonds[i] == std::min(a, b) && m.bonds[i + 1] == std::max(a, b)) return true;
  return false;
}

std::string FoldString(const pdb::Molecule& m) {
  std::string s;
  for (const pdb::Residue& r : m.residues)
    if (!m.atoms[r.first].hetero) s += "-HE"[size_t(r.fold)];
  return s;
}

void TestCrambin(const std::string& text) {
  pdb::Molecule m = Load(text);
  REQUIRE(m.atoms.size() == 327 && m.residues.size() == 46 && m.frames.size() == 1);
  // 327 heavy atoms in one chain of 46 residues; bonds = atoms - 1 + rings
  // (5 PRO, 2 TYR, 1 PHE) + 3 disulphides.
  REQUIRE(m.bonds.size() / 2 == 326 + 8 + 3);
  REQUIRE(Bonded(m, Find(m, 3, "SG"), Find(m, 40, "SG")));
  REQUIRE(Bonded(m, Find(m, 1, "C"), Find(m, 2, "N")));
  REQUIRE(!Bonded(m, Find(m, 1, "CA"), Find(m, 2, "N")));
  REQUIRE(m.has_fold_records && FoldString(m)[6] == 'H' && FoldString(m)[1] == 'E');
}

// The computed folds against the depositors' records.
void TestFolds(const std::string& text, const char* name, double least) {
  pdb::Molecule m = Load(text);
  const std::string file = FoldString(m);
  pdb::AssignFolds(&m);
  const std::string own = FoldString(m);
  size_t same = 0;
  for (size_t i = 0; i < file.size(); ++i) same += file[i] == own[i];
  const double part = double(same) / double(file.size());
  std::printf("%s file %s\n%s own  %s  %.0f%% agree\n", name, file.c_str(), name, own.c_str(),
              100 * part);
  REQUIRE(part >= least);
}

void TestComplete(const std::string& text) {
  const pdb::Molecule before = Load(text);
  pdb::Molecule m = before;
  pdb::CompleteReport r;
  pdb::Complete(&m, 300, &r);
  std::printf("crambin: +%zu heavy, +%zu H, %.0f -> %.0f kcal/mol in %d steps\n", r.heavy,
              r.hydrogens, r.energy_before, r.energy_after, r.steps);
  REQUIRE(r.heavy == 0);
  // C202 H315 N55 O64 S6. Ionised, one ASP, one GLU and the C-terminus lose a
  // hydrogen; two ARG and the N-terminus gain one.
  REQUIRE(r.hydrogens == 315);
  REQUIRE(r.energy_after < r.energy_before && std::isfinite(r.energy_after));
  size_t kept = 0;
  for (uint32_t i = 0; i < m.atoms.size(); ++i) {
    if (m.atoms[i].computed) continue;
    for (size_t k = 0; k < 3; ++k)
      REQUIRE(m.frames[0][i * 3 + k] == before.frames[0][kept * 3 + k]);
    REQUIRE(m.atoms[i].name == before.atoms[kept].name);
    ++kept;
  }
  REQUIRE(kept == before.atoms.size());
  for (size_t i = 0; i < m.bonds.size(); i += 2) {
    const uint32_t a = m.bonds[i], b = m.bonds[i + 1];
    if (!m.atoms[a].computed && !m.atoms[b].computed) continue;
    const double d = Distance(m.frames[0], a, b);
    REQUIRE(d > 0.85 && d < 1.5);
  }
  double closest = 1e9;
  for (uint32_t i = 0; i < m.atoms.size(); ++i)
    for (uint32_t j = 0; j < m.atoms.size(); ++j)
      if (i != j && m.atoms[i].computed) closest = std::min(closest, Distance(m.frames[0], i, j));
  REQUIRE(closest > 0.85);

  // Side chains rebuilt from the backbone: bond lengths near the real ones.
  std::string bare;
  std::istringstream lines(text);
  for (std::string l; std::getline(lines, l);) {
    const bool atom = l.compare(0, 4, "ATOM") == 0;
    const std::string n = atom ? l.substr(12, 4) : "";
    if (!atom || n == " N  " || n == " CA " || n == " C  " || n == " O  ") bare += l + "\n";
  }
  m = Load(bare);
  pdb::Complete(&m, 300, &r);
  std::printf("backbone: +%zu heavy, %.0f -> %.0f kcal/mol\n", r.heavy, r.energy_before,
              r.energy_after);
  REQUIRE(r.heavy == 327 - 4 * 46 - 1);  // all but OXT
  REQUIRE(r.energy_after < r.energy_before);
  double worst = 0;
  size_t n = 0;
  for (size_t i = 0; i < before.bonds.size(); i += 2) {
    const pdb::Atom &a = before.atoms[before.bonds[i]], &b = before.atoms[before.bonds[i + 1]];
    if (a.res_seq != b.res_seq || a.name == "OXT" || b.name == "OXT") continue;
    const uint32_t x = Find(m, a.res_seq, a.name), y = Find(m, b.res_seq, b.name);
    REQUIRE(x != UINT32_MAX && y != UINT32_MAX && Bonded(m, x, y));
    worst = std::max(worst, std::fabs(Distance(m.frames[0], x, y) -
                                      Distance(before.frames[0], before.bonds[i], before.bonds[i + 1])));
    ++n;
  }
  std::printf("backbone: %zu bonds, worst length error %.2f A\n", n, worst);
  REQUIRE(worst < 0.35);
}

void TestLayer(const std::string& dir) {
  std::string warn, err;
  auto l = pcp::LoadLayerFromFile(dir + "/1UBQ.ent", &warn, &err);
  REQUIRE(l);
  const std::string usda = WriteLayerToString(*l);
  for (const char* s : {"def BasisCurves \"Helix\"", "def BasisCurves \"Strand\"", "def Points \"Atoms\"",
                        "metersPerUnit = 1e-10", "uniform token basis = \"catmullRom\"",
                        "defaultPrim = \"Molecule\""})
    REQUIRE(usda.find(s) != std::string::npos);
  REQUIRE(usda.find("timeSamples") == std::string::npos);
  Stage stage;
  REQUIRE(LoadUSD(dir + "/1UBQ.ent", &stage, &warn, &err));
  REQUIRE(stage.GetPrimAtPath("/Molecule/Cartoon/Helix").IsValid());
  LoadUSDOptions small;
  small.limits.max_input_bytes = 1000;
  REQUIRE(!LoadUSD(dir + "/1UBQ.ent", &stage, small, &warn, &err));
  // An NMR entry: one time sample per model.
  l = pcp::LoadLayerFromFile(dir + "/1L2Y.ent", &warn, &err);
  REQUIRE(l && l->meta().endTimeCode == 3.0);
  REQUIRE(WriteLayerToString(*l).find("points.timeSamples") != std::string::npos);
}

void TestSmall() {
  // Water without elements, a duplicate site, CONECT to a missing atom.
  const std::string text =
      "HETATM    1  O   HOH A   1       0.000   0.000   0.000  1.00  0.00\n"
      "HETATM    2  H1 AHOH A   1       0.960   0.000   0.000  1.00  0.00\r\n"
      "HETATM    3  H1 BHOH A   1       0.900   0.100   0.000  1.00  0.00\n"
      "HETATM    4  H2  HOH A   1      -0.240   0.930   0.000\n"
      "HETATM    5 CA    CA A   2       5.000   0.000   0.000  1.00  0.00\n"
      "HETATM    6  X   BAD A   3       5.000     nan   0.000  1.00  0.00\n"
      "CONECT    1    5   99\n";
  const pdb::Molecule m = Load(text);
  REQUIRE(m.atoms.size() == 4 && m.bonds.size() == 6);
  REQUIRE(m.atoms[3].element == 20 && m.atoms[0].element == 8 && m.atoms[1].element == 1);
  std::string err;
  REQUIRE(!LoadPDBLayerFromMemory("x", reinterpret_cast<const uint8_t*>("HEADER"), 6, nullptr, &err));
  REQUIRE(!err.empty());
}

void TestBroken(const std::string& whole) {
  PDBOptions o;
  o.complete = true;
  o.relax_steps = 2;
  // The first residues are enough, and quick.
  const size_t at = whole.find("ATOM  ");
  const std::string text = whole.substr(at, 81 * 40);
  auto run = [&](const std::string& t) {
    std::string warn, err;
    auto l = LoadPDBLayerFromMemory("x", reinterpret_cast<const uint8_t*>(t.data()), t.size(), &warn,
                                    &err, o);
    REQUIRE(l || !err.empty());
  };
  for (size_t n = 0; n < text.size(); n += 7) run(text.substr(0, n));
  uint32_t seed = 1;
  auto next = [&] { return seed = seed * 1664525u + 1013904223u, seed >> 8; };
  for (int i = 0; i < 600; ++i) {
    std::string t = text;
    for (int k = 0; k < 1 + i % 40; ++k) {
      const char c = "0123456789 -.\nXCHN\xff"[next() % 19];
      t[next() % t.size()] = c;
    }
    run(t);
  }
}

}  // namespace

int main(int argc, char** argv) {
  REQUIRE(argc > 1);
  const std::string dir = argv[1];
  const std::string crambin = Read(dir + "/1CRN.ent");
  TestCrambin(crambin);
  TestFolds(crambin, "1CRN", 0.75);
  TestFolds(Read(dir + "/1UBQ.ent"), "1UBQ", 0.75);
  TestFolds(Read(dir + "/1L2Y.ent"), "1L2Y", 0.6);
  TestComplete(crambin);
  TestLayer(dir);
  TestSmall();
  TestBroken(crambin);
  std::puts("ok");
  return 0;
}
