// SPDX-License-Identifier: Apache-2.0
// lusdpdb: a Protein Data Bank file to USD, with the options that opening the
// .pdb as a layer does not have. See doc/usdpdb.md.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "reader/pdb-reader.hh"
#include "writer/usda-writer.hh"
#include "writer/usdc-writer.hh"

using namespace lightusd;

static int Usage() {
  std::fprintf(stderr,
               "usage: lusdpdb in.pdb -o out.usda|out.usdc [options]\n"
               "  -style auto|cartoon|ballstick|spacefill|all  what is visible\n"
               "  -complete        add missing side chain atoms and hydrogens\n"
               "  -relaxSteps N    steps to relax the added atoms (default 300)\n");
  return 2;
}

int main(int argc, char** argv) {
  std::string in, out;
  PDBOptions options;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    const char* v = i + 1 < argc ? argv[i + 1] : nullptr;
    if (a == "-complete") {
      options.complete = true;
    } else if (a == "-o" && v) {
      out = argv[++i];
    } else if (a == "-relaxSteps" && v) {
      options.relax_steps = std::atoi(argv[++i]);
    } else if (a == "-style" && v) {
      static const char* const names[] = {"auto", "cartoon", "ballstick", "spacefill", "all"};
      int k = 0;
      while (k < 5 && std::strcmp(v, names[k])) ++k;
      if (k == 5) return Usage();
      options.style = PDBOptions::Style(k);
      ++i;
    } else if (a[0] != '-' && in.empty()) {
      in = a;
    } else {
      return Usage();
    }
  }
  if (in.empty() || out.size() < 5) return Usage();
  std::string warn, err;
  const auto layer = LoadPDBLayerFromFile(in, &warn, &err, options);
  if (!warn.empty()) std::fprintf(stderr, "%s", warn.c_str());
  if (!layer) {
    std::fprintf(stderr, "%s\n", err.c_str());
    return 1;
  }
  const std::string ext = out.substr(out.size() - 5);
  bool ok = false;
  if (ext == ".usdc") ok = WriteLayerToUSDCFile(out, *layer).success;
  else if (ext == ".usda") ok = WriteLayerToFile(out, *layer).success;
  else return Usage();
  if (!ok) std::fprintf(stderr, "cannot write %s\n", out.c_str());
  return ok ? 0 : 1;
}
