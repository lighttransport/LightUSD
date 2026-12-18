// SPDX-License-Identifier: Apache-2.0
#include "mtlx_graph_slots.hh"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

#include "gpu_material_abi.h"

namespace lusdview {
namespace {

int Decode(float f) { return static_cast<int>(std::floor(f + 0.5f)); }

// Ops whose `tex` field the device reads as a node index (values[tex]).
bool TexIsNode(int op) {
  return op == 61 || op == 62 || (op >= 64 && op <= 66) || op == 95 || op == 98 ||
         (op >= 101 && op <= 105);
}

}  // namespace

int SlotMaterialGraph(const float* rows, float* out) {
  constexpr int kHeader = LIGHTUSD_GPU_GRAPH_HEADER_FLOATS;
  constexpr int kNode = LIGHTUSD_GPU_GRAPH_NODE_FLOATS;
  constexpr int kMax = LIGHTUSD_GPU_GRAPH_MAX_NODES;
  constexpr int kOutHeader = kSlottedGraphHeaderFloats;
  constexpr int kOutNode = kSlottedGraphNodeFloats;
  static_assert(kSlottedGraphFloats == kOutHeader + LIGHTUSD_GPU_GRAPH_MAX_NODES * kOutNode, "");
  std::memset(out, 0, sizeof(float) * kSlottedGraphFloats);
  std::memcpy(out, rows, sizeof(float) * kHeader);
  for (int n = 0; n < kMax; ++n)
    std::memcpy(out + kOutHeader + n * kOutNode, rows + kHeader + n * kNode, sizeof(float) * kNode);
  const int count = static_cast<int>(std::fmin(std::fmax(rows[0], 0.f), static_cast<float>(kMax)));
  if (count <= 0) return 0;
  // Index fields as exact integers (the device casts them).
  for (int n = 0; n < count; ++n) {
    float* node = out + kOutHeader + n * kOutNode;
    for (int f : {1, 2, 3, 16}) node[f] = static_cast<float>(static_cast<int>(std::floor(node[f] + 0.5f)));
  }
  auto at = [&](int node, int field) { return rows[kHeader + node * kNode + field]; };
  std::vector<int> op(count);
  bool identity = false;
  for (int i = 0; i < count; ++i) {
    op[i] = static_cast<int>(at(i, 0) + 0.5f);  // as the device decodes it
    if (op[i] >= 107 && op[i] <= 113) identity = true;
    if (op[i] < 0 || op[i] > 255) {  // unexpected: values[node], op as packed
      for (int n = 0; n < count; ++n) {
        float* node = out + kOutHeader + n * kOutNode;
        node[0] = static_cast<float>((static_cast<int>(at(n, 0) + 0.5f) & 255) | (n << 8));
      }
      return count;
    }
  }
  // References: a field the device reads as a node index that names an
  // EARLIER node (a later or own index is not a dependency: e.g. the dot
  // width in input 2).
  auto isRef = [&](int i, int v) { return v >= 0 && v < count && v < i; };
  std::vector<int> lastUse(count, -1);
  auto use = [&](int i, int v) {
    if (isRef(i, v)) lastUse[v] = std::max(lastUse[v], i);
  };
  for (int i = 0; i < count; ++i) {
    for (int f = 1; f <= 3; ++f) use(i, Decode(at(i, f)));
    if (TexIsNode(op[i])) use(i, Decode(at(i, 16)));
  }
  for (int r = 0; r < LIGHTUSD_GPU_GRAPH_OUTPUTS; ++r) {
    const int n = Decode(rows[1 + r]);
    if (n >= 0 && n < count) lastUse[n] = count;  // read after the graph
  }
  // Bump (op 49): its input followed through extract/convert (45/46), up to
  // four hops, as the float interpreter does.
  std::vector<int> bump(count, -1);
  for (int i = 0; i < count; ++i) {
    if (op[i] != 49) continue;
    int src = Decode(at(i, 1));
    for (int hop = 0; hop < 4 && src >= 0 && src < count; ++hop) {
      const int q = static_cast<int>(at(src, 0) + 0.5f);
      if (q == 45 || q == 46) src = Decode(at(src, 1));
      else break;
    }
    bump[i] = (src >= 0 && src < count) ? src : -1;
  }
  std::vector<int> slot(count);
  int slots = 0;
  if (identity) {
    for (int i = 0; i < count; ++i) slot[i] = i;
    slots = count;
  } else {
    // Node i takes the lowest slot whose node is no longer needed: last
    // used before i (node i reads its inputs, then writes its slot).
    std::vector<int> owner;  // per slot: the node in it
    for (int i = 0; i < count; ++i) {
      int s = 0;
      while (s < static_cast<int>(owner.size()) && lastUse[owner[s]] >= i) ++s;
      if (s == static_cast<int>(owner.size())) owner.push_back(i);
      else owner[s] = i;
      slot[i] = s;
    }
    slots = static_cast<int>(owner.size());
  }
  for (int i = 0; i < count; ++i) {
    float* node = out + kOutHeader + i * kOutNode;
    for (int f = 1; f <= 3; ++f) {
      const int v = Decode(at(i, f));
      if (isRef(i, v)) node[f] = static_cast<float>(slot[v]);
      else if (v >= 0 && v < count) node[f] = -1.f;  // own/later index: no value
    }
    if (TexIsNode(op[i])) {
      const int v = Decode(at(i, 16));
      if (isRef(i, v)) node[16] = static_cast<float>(slot[v]);
      else if (v >= 0 && v < count) node[16] = -1.f;
    }
    node[0] = static_cast<float>(op[i] | (slot[i] << 8) | ((bump[i] + 1) << 16));
  }
  return slots;
}

}  // namespace lusdview
