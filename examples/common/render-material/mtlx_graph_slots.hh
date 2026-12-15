// SPDX-License-Identifier: Apache-2.0
#pragma once

// Slotted MaterialX graph rows for the CUDA path tracer (kernel define
// LU_GRAPH_SLOTTED). The rows keep their layout (gpu_material_abi.h), but a
// node's value lives in a liveness-allocated slot instead of values[node]:
// a few slots per thread instead of 64 F4s of local memory.
//
// In the slotted copy:
// - node references (inputs 1..3, the image fallback/UV inputs, `tex` of the
//   ops that read it as a node) hold the referenced node's SLOT;
// - the op field holds op | slot << 8 | (bumpSource + 1) << 16, where
//   bumpSource is the row op 49 samples (its input followed through
//   extract/convert hops on the host, as the float interpreter does on the
//   device), -1 for none;
// - the header (count, output routes) keeps NODE indices; the kernel maps a
//   route's node to its slot through the node's op field.
// Graphs with the ops that read a run of node values (ramp, flake, matrix:
// 107-113) keep values[node] (slot = node).

namespace lusdview {

// Translates one material's rows (LIGHTUSD_GPU_GRAPH_FLOATS floats) into
// `out` (same size) and returns the slots it needs (0 for an empty graph).
int SlotMaterialGraph(const float* rows, float* out);

}  // namespace lusdview
