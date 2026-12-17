// SPDX-License-Identifier: Apache-2.0
// Compiled material-graph shapes for the path-tracer kernel (LU_GRAPH_SHAPES).
//
// A shape is a slotted graph's structure: its node count and, per node, the
// op word (op | dst slot << 8 | bump source << 16) and the three input slots
// (or -1 for an inline constant). Materials whose graphs share a structure
// share a shape; their constants and texture ids still come from the rows.
// BuildGraphShapeSource emits, for the kernel's evalGraphRangeT template, one
// struct per shape whose fields are constexpr, the material -> shape switch
// and the dispatch case list; the kernel then folds each node's op switch to
// its one case and indexes values[] with constants.
#pragma once

#include <cstdint>
#include <cstdio>
#include <map>
#include <string>
#include <vector>

#include "mtlx_graph_slots.hh"

namespace lusdview {

// Generated source for the scene's shapes, or empty when there is nothing to
// compile (no graph, or more than `maxShapes` distinct shapes). `key` is a
// stable hash of the source for program caching.
inline std::string BuildGraphShapeSource(const float* slotted, int numMats,
                                         int maxShapes, uint64_t* key) {
  if (key) *key = 0;
  if (!slotted || numMats <= 0) return std::string();
  std::map<std::vector<int>, int> shapeIds;
  std::vector<std::vector<int>> shapes;
  std::vector<int> matShape(static_cast<size_t>(numMats), -1);
  for (int m = 0; m < numMats; ++m) {
    const float* g = slotted + static_cast<size_t>(m) * kSlottedGraphFloats;
    const int count = static_cast<int>(g[0] + 0.5f);
    if (count <= 0 || count > 64) continue;
    std::vector<int> shape;
    shape.reserve(1 + static_cast<size_t>(count) * 4);
    shape.push_back(count);
    for (int i = 0; i < count; ++i) {
      const float* n = g + kSlottedGraphHeaderFloats + i * kSlottedGraphNodeFloats;
      shape.push_back(static_cast<int>(n[0]));
      for (int k = 1; k <= 3; ++k) {
        const int s = static_cast<int>(n[k]);
        shape.push_back(s >= 0 && s < count ? s : -1);  // kernel's slot test
      }
    }
    auto it = shapeIds.find(shape);
    if (it == shapeIds.end()) {
      if (static_cast<int>(shapes.size()) >= maxShapes) {
        std::fprintf(stderr, "[graph shapes] over %d distinct shapes, using the interpreter\n",
                     maxShapes);
        return std::string();
      }
      it = shapeIds.emplace(shape, static_cast<int>(shapes.size())).first;
      shapes.push_back(shape);
    }
    matShape[static_cast<size_t>(m)] = it->second;
  }
  if (shapes.empty()) return std::string();

  std::string src = "#define LU_GRAPH_SHAPES 1\n// " + std::to_string(shapes.size()) +
                    " shapes\n";
  char buf[96];
  auto field = [&](const std::vector<int>& sh, const char* name, int k) {
    const int count = sh[0];
    src += "  __device__ static constexpr int ";
    src += name;
    src += "(int i) { return ";
    for (int i = 0; i < count; ++i) {
      std::snprintf(buf, sizeof(buf), "i==%d?%d:", i, sh[1 + i * 4 + k]);
      src += buf;
    }
    src += "0; }\n";
  };
  for (size_t s = 0; s < shapes.size(); ++s) {
    std::snprintf(buf, sizeof(buf),
                  "struct LuShape%zu {\n  static constexpr bool kStatic = true;\n"
                  "  static constexpr int N = %d;\n",
                  s, shapes[s][0]);
    src += buf;
    field(shapes[s], "opw", 0);
    field(shapes[s], "ia", 1);
    field(shapes[s], "ib", 2);
    field(shapes[s], "ic", 3);
    src += "};\n";
  }
  src += "__device__ __forceinline__ int luMaterialShape(int mid) {\n  switch (mid) {\n";
  for (int m = 0; m < numMats; ++m) {
    if (matShape[static_cast<size_t>(m)] < 0) continue;
    std::snprintf(buf, sizeof(buf), "    case %d: return %d;\n", m,
                  matShape[static_cast<size_t>(m)]);
    src += buf;
  }
  src += "    default: return -1;\n  }\n}\n#define LU_GRAPH_SHAPE_CASES(CALL)";
  for (size_t s = 0; s < shapes.size(); ++s) {
    std::snprintf(buf, sizeof(buf), " case %zu: CALL(LuShape%zu)", s, s);
    src += buf;
  }
  src += "\n";
  if (key) {
    uint64_t h = 1469598103934665603ull;  // FNV-1a
    for (unsigned char c : src) { h ^= c; h *= 1099511628211ull; }
    *key = h;
  }
  return src;
}

}  // namespace lusdview
