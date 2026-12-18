// SPDX-License-Identifier: Apache-2.0
#include "mtlx_graph_opt.hh"

#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>

namespace lusdview {
namespace {

using Op = MaterialXGraphOpCPU;

bool PositionalOp(Op op) {
  return op == Op::Ramp || op == Op::RampGradient || op == Op::Flake ||
         op == Op::MatrixTransform || op == Op::MatrixTranspose ||
         op == Op::MatrixInverse || op == Op::MatrixDeterminant ||
         op == Op::ArtisticIor;
}

// Operators folded on the host. Each is evaluated per lane exactly as the GPU
// interpreters do (raytracer_kernel_src.txt evalMaterialXGraphRange), reading
// only the a/b/c input values.
bool FoldableOp(Op op) {
  switch (op) {
    case Op::Add: case Op::Subtract: case Op::Multiply: case Op::Minimum:
    case Op::Maximum: case Op::Absolute: case Op::Floor: case Op::Ceil:
    case Op::Invert: case Op::Clamp: case Op::Combine: case Op::Extract:
      return true;
    default:
      return false;
  }
}

int FoldInputs(Op op) {
  switch (op) {
    case Op::Absolute: case Op::Floor: case Op::Ceil: case Op::Invert:
      return 1;
    case Op::Clamp: case Op::Combine:
      return 3;
    default:
      return 2;
  }
}

// Plain value: finite and not denormal (GPU fast-math may flush denormals).
bool Plain(float x) {
  return std::isfinite(x) && (x == 0.0f || std::fabs(x) >= FLT_MIN);
}

bool Fold(Op op, const float a[4], const float b[4], const float c[4], float out[4]) {
  for (int l = 0; l < 4; ++l) {
    float r = 0.0f;
    switch (op) {
      case Op::Add: r = a[l] + b[l]; break;
      case Op::Subtract: r = a[l] - b[l]; break;
      case Op::Multiply: r = a[l] * b[l]; break;
      case Op::Minimum: r = std::fmin(a[l], b[l]); break;
      case Op::Maximum: r = std::fmax(a[l], b[l]); break;
      case Op::Absolute: r = std::fabs(a[l]); break;
      case Op::Floor: r = std::floor(a[l]); break;
      case Op::Ceil: r = std::ceil(a[l]); break;
      case Op::Invert: r = 1.0f - a[l]; break;
      case Op::Clamp: r = std::fmin(std::fmax(a[l], b[l]), c[l]); break;
      case Op::Combine: r = l == 0 ? a[0] : (l == 1 ? b[0] : (l == 2 ? c[0] : 1.0f)); break;
      case Op::Extract: {
        int lane = static_cast<int>(std::floor(b[0] + 0.5f));
        lane = lane < 0 ? 0 : (lane > 3 ? 3 : lane);
        r = a[lane];
        break;
      }
      default:
        return false;
    }
    if (!Plain(r)) return false;
    out[l] = r;
  }
  return true;
}

void AppendBytes(std::string* key, const void* p, size_t n) {
  key->append(static_cast<const char*>(p), n);
}

// Everything the runtime reads from a node except its name. Value lanes are
// included even for connected inputs: several operators keep parameters there.
std::string NodeKey(const MaterialXGraphNodeCPU& n) {
  std::string key;
  key.reserve(160 + n.geomPropName.size() + n.imagePath.size() + n.colorSpaceToken.size());
  const uint32_t op = static_cast<uint32_t>(n.op);
  AppendBytes(&key, &op, sizeof(op));
  AppendBytes(&key, &n.components, sizeof(n.components));
  AppendBytes(&key, &n.inputComponents, sizeof(n.inputComponents));
  AppendBytes(&key, n.input, sizeof(n.input));
  AppendBytes(&key, n.value, sizeof(n.value));
  AppendBytes(&key, &n.textureId, sizeof(n.textureId));
  AppendBytes(&key, &n.colorSpaceTransferCorrection, sizeof(n.colorSpaceTransferCorrection));
  AppendBytes(&key, &n.auxInput, sizeof(n.auxInput));
  AppendBytes(&key, n.auxValue, sizeof(n.auxValue));
  const char udim = n.isUdim ? 1 : 0;
  AppendBytes(&key, &udim, 1);
  AppendBytes(&key, n.uvScale, sizeof(n.uvScale));
  AppendBytes(&key, n.uvOffset, sizeof(n.uvOffset));
  for (const std::string* s : {&n.geomPropName, &n.imagePath, &n.colorSpaceToken}) {
    const uint32_t len = static_cast<uint32_t>(s->size());
    AppendBytes(&key, &len, sizeof(len));
    key += *s;
  }
  return key;
}

bool EnvFlag(const char* name, bool fallback) {
  const char* v = std::getenv(name);
  if (!v || !*v) return fallback;
  return !(v[0] == '0' && v[1] == '\0');
}

}  // namespace

MaterialXGraphOptStats OptimizeMaterialXGraphRuntime(
    std::vector<MaterialXGraphNodeCPU>* nodesPtr,
    std::array<int, MaterialXGraphRuntimeCPU::kOutputCount>* outputs) {
  MaterialXGraphOptStats st;
  std::vector<MaterialXGraphNodeCPU>& nodes = *nodesPtr;
  const int count = static_cast<int>(nodes.size());
  st.nodesIn = st.nodesOut = count;
  if (!EnvFlag("LUSDVIEW_GRAPH_OPT", true) || count == 0) {
    st.skipped = true;
    return st;
  }
  bool anyOutput = false;
  for (int o : *outputs) anyOutput = anyOutput || o >= 0;
  for (int i = 0; i < count; ++i) {
    const MaterialXGraphNodeCPU& n = nodes[static_cast<size_t>(i)];
    bool ordered = true;
    for (int in : n.input) ordered = ordered && in < i;
    ordered = ordered && n.auxInput < i;
    if (PositionalOp(n.op) || !ordered) {
      st.skipped = true;
      return st;
    }
  }
  if (!anyOutput) {  // standalone graph: the caller keeps every node
    st.skipped = true;
    return st;
  }

  // HeightToNormal looks back through up to four Extract/Convert nodes to find
  // the image it differentiates (GPU, Vulkan and CPU interpreters alike):
  // keep that chain's Convert nodes so the search reaches the same node.
  std::vector<unsigned char> keepForward(static_cast<size_t>(count), 0);
  for (int i = 0; i < count; ++i) {
    if (nodes[static_cast<size_t>(i)].op != Op::HeightToNormal) continue;
    int src = nodes[static_cast<size_t>(i)].input[0];
    for (int hop = 0; hop < 5 && src >= 0 && src < count; ++hop) {
      keepForward[static_cast<size_t>(src)] = 1;
      const MaterialXGraphNodeCPU& s = nodes[static_cast<size_t>(src)];
      if (s.op != Op::Extract && s.op != Op::Convert) break;
      src = s.input[0];
    }
  }

  std::vector<int> alias(static_cast<size_t>(count));
  for (int i = 0; i < count; ++i) alias[static_cast<size_t>(i)] = i;
  auto resolve = [&](int x) {
    return x >= 0 && x < count ? alias[static_cast<size_t>(x)] : x;
  };
  // A node that is a bare constant: Constant with no input.
  auto constantValue = [&](int x) -> const float* {
    if (x < 0 || x >= count) return nullptr;
    const MaterialXGraphNodeCPU& n = nodes[static_cast<size_t>(x)];
    return n.op == Op::Constant && n.input[0] < 0 ? n.value[0] : nullptr;
  };
  std::unordered_map<std::string, int> seen;
  seen.reserve(static_cast<size_t>(count) * 2);
  for (int i = 0; i < count; ++i) {
    MaterialXGraphNodeCPU& n = nodes[static_cast<size_t>(i)];
    for (int& in : n.input) in = resolve(in);
    n.auxInput = resolve(n.auxInput);
    // Forwarding nodes: the interpreters copy input a unchanged.
    if ((n.op == Op::Constant || n.op == Op::Convert) && n.input[0] >= 0 &&
        !keepForward[static_cast<size_t>(i)]) {
      alias[static_cast<size_t>(i)] = n.input[0];
      ++st.bypassed;
      continue;
    }
    // Multiply by an all-ones constant: x * 1 == x for every float x.
    if (n.op == Op::Multiply && !keepForward[static_cast<size_t>(i)]) {
      int other = -1;
      for (int k = 0; k < 2 && other < 0; ++k) {
        const float* one = n.input[k] < 0 ? n.value[k] : constantValue(n.input[k]);
        const int x = n.input[1 - k];
        if (one && x >= 0 && one[0] == 1.0f && one[1] == 1.0f && one[2] == 1.0f &&
            one[3] == 1.0f)
          other = x;
      }
      if (other >= 0) {
        alias[static_cast<size_t>(i)] = other;
        ++st.bypassed;
        continue;
      }
    }
    // ifgreater / ifgreatereq / ifequal with constant comparands select one
    // branch: input c when taken, else the aux node or the aux fallback lanes.
    if ((n.op == Op::IfGreater || n.op == Op::IfGreaterEqual || n.op == Op::IfEqual) &&
        !keepForward[static_cast<size_t>(i)]) {
      const float* av = n.input[0] < 0 ? n.value[0] : constantValue(n.input[0]);
      const float* bv = n.input[1] < 0 ? n.value[1] : constantValue(n.input[1]);
      if (av && bv && Plain(av[0]) && Plain(bv[0])) {
        const bool take = n.op == Op::IfGreater ? av[0] > bv[0]
                        : (n.op == Op::IfGreaterEqual ? av[0] >= bv[0] : av[0] == bv[0]);
        const int src = take ? n.input[2] : n.auxInput;
        if (src >= 0) {
          alias[static_cast<size_t>(i)] = src;
          ++st.bypassed;
          continue;
        }
        float lanes[4];
        std::memcpy(lanes, take ? n.value[2] : n.auxValue, sizeof(lanes));
        n.op = Op::Constant;
        n.auxInput = -1;
        for (int k = 0; k < 3; ++k) {
          n.input[k] = -1;
          n.value[k][0] = n.value[k][1] = n.value[k][2] = 0.0f;
          n.value[k][3] = 1.0f;
        }
        n.auxValue[0] = n.auxValue[1] = n.auxValue[2] = 0.0f;
        n.auxValue[3] = 1.0f;
        std::memcpy(n.value[0], lanes, sizeof(lanes));
        ++st.folded;
      }
    }
    if (FoldableOp(n.op) && n.auxInput < 0) {
      const int used = FoldInputs(n.op);
      float lanes[3][4];
      bool all = true;
      for (int k = 0; k < 3 && all; ++k) {
        const float* src = nullptr;
        if (k >= used) {
          src = n.value[k];
        } else if (n.input[k] < 0) {
          src = n.value[k];
        } else {
          src = constantValue(n.input[k]);
        }
        if (!src) { all = false; break; }
        for (int l = 0; l < 4; ++l) {
          if (k < used && !Plain(src[l])) all = false;
          lanes[k][l] = src[l];
        }
      }
      float out[4];
      if (all && Fold(n.op, lanes[0], lanes[1], lanes[2], out)) {
        n.op = Op::Constant;
        for (int k = 0; k < 3; ++k) {
          n.input[k] = -1;
          n.value[k][0] = n.value[k][1] = n.value[k][2] = 0.0f;
          n.value[k][3] = 1.0f;
        }
        std::memcpy(n.value[0], out, sizeof(out));
        ++st.folded;
      }
    }
    auto ins = seen.emplace(NodeKey(n), i);
    if (!ins.second) {
      alias[static_cast<size_t>(i)] = ins.first->second;
      ++st.merged;
    }
  }
  for (int& o : *outputs) o = resolve(o);

  // Keep the nodes some output reaches, in their current (dependency-first)
  // order. Inputs always point backwards, so one reverse sweep marks them.
  std::vector<unsigned char> live(static_cast<size_t>(count), 0);
  for (int o : *outputs)
    if (o >= 0 && o < count) live[static_cast<size_t>(o)] = 1;
  for (int i = count - 1; i >= 0; --i) {
    if (!live[static_cast<size_t>(i)]) continue;
    const MaterialXGraphNodeCPU& n = nodes[static_cast<size_t>(i)];
    for (int in : n.input)
      if (in >= 0 && in < count) live[static_cast<size_t>(in)] = 1;
    if (n.auxInput >= 0 && n.auxInput < count) live[static_cast<size_t>(n.auxInput)] = 1;
  }
  std::vector<int> oldToNew(static_cast<size_t>(count), -1);
  std::vector<MaterialXGraphNodeCPU> kept;
  kept.reserve(static_cast<size_t>(count));
  for (int i = 0; i < count; ++i) {
    if (!live[static_cast<size_t>(i)]) continue;
    oldToNew[static_cast<size_t>(i)] = static_cast<int>(kept.size());
    kept.push_back(std::move(nodes[static_cast<size_t>(i)]));
  }
  for (MaterialXGraphNodeCPU& n : kept) {
    for (int& in : n.input)
      if (in >= 0) in = oldToNew[static_cast<size_t>(in)];
    if (n.auxInput >= 0) n.auxInput = oldToNew[static_cast<size_t>(n.auxInput)];
  }
  for (int& o : *outputs)
    if (o >= 0) o = oldToNew[static_cast<size_t>(o)];
  nodes = std::move(kept);
  st.nodesOut = static_cast<int>(nodes.size());
  if (EnvFlag("LUSDVIEW_GRAPH_OPT_LOG", false)) {
    std::fprintf(stderr,
                 "[mtlx-graph-opt] nodes %d -> %d (bypassed %d, folded %d, merged %d)\n",
                 st.nodesIn, st.nodesOut, st.bypassed, st.folded, st.merged);
  }
  return st;
}

}  // namespace lusdview
