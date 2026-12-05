// SPDX-License-Identifier: Apache-2.0
// Copyright 2024-Present Light Transport Entertainment Inc.
//
// Test host for lusdr_host.hh: lusdrender with an asset translator for a
// made-up ".lusdrtri" format (one line "x0 y0 z0 x1 y1 z1 x2 y2 z2": a single
// triangle), emitted as a USDA Mesh.
#include <fstream>
#include <sstream>

#include "lusdr_host.hh"

static bool TranslateTriangle(const std::string &path, std::vector<uint8_t> *out,
                              std::string *err) {
  std::ifstream in(path, std::ios::binary);
  double v[9];
  for (double &x : v) {
    if (!(in >> x)) {
      if (err) *err += "lusdrtri: expected 9 numbers\n";
      return false;
    }
  }
  std::ostringstream usda;
  usda << "#usda 1.0\n(\n  defaultPrim = \"Tri\"\n  upAxis = \"Y\"\n)\n"
       << "def Mesh \"Tri\" {\n  point3f[] points = [";
  for (int i = 0; i < 3; ++i)
    usda << (i ? ", " : "") << "(" << v[3 * i] << ", " << v[3 * i + 1] << ", " << v[3 * i + 2] << ")";
  usda << "]\n  int[] faceVertexCounts = [3]\n  int[] faceVertexIndices = [0, 1, 2]\n"
       << "  uniform token subdivisionScheme = \"none\"\n}\n";
  const std::string text = usda.str();
  out->assign(text.begin(), text.end());
  return true;
}

int main(int argc, char **argv) {
  lusdrender::HostHooks hooks;
  hooks.configure_resolver = [](lightusd::ResolverConfig &config) {
    config.translators.push_back({"lusdrtri", TranslateTriangle});
  };
  return lusdrender::Run(argc, argv, hooks);
}
