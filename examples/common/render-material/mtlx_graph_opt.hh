// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>
#include <vector>

#include "gpu_scene.hh"

namespace lusdview {

struct MaterialXGraphOptStats {
  int nodesIn{0};
  int nodesOut{0};
  int bypassed{0};  // Constant/Convert nodes that only forwarded their input
  int folded{0};    // nodes whose inputs were all constant, evaluated here
  int merged{0};    // nodes equal to an earlier node (same op, inputs, params)
  bool skipped{false};  // graph uses positional operators: left unchanged
};

// Host-side simplification of a packed-order MaterialX runtime graph, after
// Cycles' ShaderGraph::clean (blender intern/cycles/scene/shader_graph.cpp):
// forwarding nodes are bypassed, all-constant arithmetic is folded, equal
// nodes are merged, and nodes no output reaches are removed.
//
// `nodes` must be in dependency-first order (every input index is lower than
// the node's own). Every runtime backend evaluates the result exactly as it
// evaluated the input graph: only operators whose GPU form is a single exact
// IEEE operation per lane are folded (no Mix, Divide or Power, which compilers
// may contract or approximate), and nothing is folded where an input or result
// is NaN, infinite or denormal. Graphs with operators that address node
// ranges by position (ramps, matrices, flake, artistic IOR) are not touched.
//
// LUSDVIEW_GRAPH_OPT=0 disables the pass; LUSDVIEW_GRAPH_OPT_LOG=1 logs each
// graph's node counts.
MaterialXGraphOptStats OptimizeMaterialXGraphRuntime(
    std::vector<MaterialXGraphNodeCPU>* nodes,
    std::array<int, MaterialXGraphRuntimeCPU::kOutputCount>* outputs);

}  // namespace lusdview
