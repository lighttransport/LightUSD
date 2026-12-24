// SPDX-License-Identifier: Apache-2.0
//
// Protein Data Bank import (usdPDB): a `.pdb` file as a USD layer. Atoms become
// Points, bonds and the backbone cartoon BasisCurves, and the MODELs of a
// trajectory time samples. See doc/usdpdb.md.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "layer/layer.hh"

namespace lightusd {

namespace pdb {

struct Atom {
  std::string name, res_name;  // trimmed
  char chain = ' ', icode = ' ';
  int res_seq = 0;
  int serial = 0;
  uint8_t element = 0;  // atomic number, 0 = unknown
  float occupancy = 1.0f, b_factor = 0.0f;
  bool hetero = false;
  bool computed = false;  // placed by Complete(), not in the file
};

enum class Fold : uint8_t { Coil, Helix, Strand };

// A run of atoms with one chain, number and name.
struct Residue {
  uint32_t first = 0, count = 0;
  Fold fold = Fold::Coil;
  bool new_chain = false;  // begins after TER or in another chain
};

struct Molecule {
  std::string title;
  std::vector<Atom> atoms;
  std::vector<Residue> residues;
  std::vector<std::vector<float>> frames;  // xyz per atom, in Angstrom
  std::vector<uint32_t> bonds;             // two atoms each, lower first
  bool has_fold_records = false;           // HELIX or SHEET
};

struct CompleteReport {
  size_t heavy = 0, hydrogens = 0;       // atoms added
  double energy_before = 0, energy_after = 0;  // kcal/mol, of the first frame
  int steps = 0;
};

// Parses the text and finds the bonds and the folds. False with *err set when
// there is no atom to show.
bool Parse(const char* data, size_t size, Molecule* out, std::string* warn,
           std::string* err);

// Helices and strands from backbone hydrogen bonds, by the electrostatic energy
// of Kabsch and Sander (1983). Parse calls it for files without HELIX/SHEET.
void AssignFolds(Molecule* mol);

// Adds the side chain atoms and hydrogens that the 20 standard amino acids lack
// and relaxes them, and only them, with Coulomb, Lennard-Jones and spring terms.
void Complete(Molecule* mol, int max_steps, CompleteReport* report);

}  // namespace pdb

struct PDBOptions {
  enum class Style { Auto, Cartoon, BallAndStick, SpaceFill, All };
  Style style = Style::Auto;  // which prims are visible; all are written
  bool complete = false;      // pdb::Complete
  int relax_steps = 300;
  size_t max_input_bytes = 0;  // 0 = no limit
};

std::shared_ptr<Layer> LoadPDBLayerFromMemory(const std::string& source,
                                              const uint8_t* data, size_t size,
                                              std::string* warn,
                                              std::string* err,
                                              const PDBOptions& options = {});
std::shared_ptr<Layer> LoadPDBLayerFromFile(const std::string& path,
                                            std::string* warn,
                                            std::string* err,
                                            const PDBOptions& options = {});

}  // namespace lightusd
