// SPDX-License-Identifier: Apache-2.0
// Golden tests for the host MaterialX graph optimizer (mtlx_graph_opt.hh).
#include <cfloat>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "mtlx_graph_opt.hh"

using lusdview::MaterialXGraphNodeCPU;
using lusdview::MaterialXGraphRuntimeCPU;
using Op = lusdview::MaterialXGraphOpCPU;
using Outputs = std::array<int, MaterialXGraphRuntimeCPU::kOutputCount>;

static int g_fail = 0;
#define CHECK(c)                                                          \
  do {                                                                    \
    if (!(c)) {                                                           \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); \
      ++g_fail;                                                           \
    }                                                                     \
  } while (0)

static MaterialXGraphNodeCPU N(Op op, int a = -1, int b = -1, int c = -1) {
  MaterialXGraphNodeCPU n;
  n.op = op;
  n.input[0] = a; n.input[1] = b; n.input[2] = c;
  return n;
}

static void Set(MaterialXGraphNodeCPU* n, int k, float x, float y, float z, float w) {
  n->value[k][0] = x; n->value[k][1] = y; n->value[k][2] = z; n->value[k][3] = w;
}

static Outputs Out(int base) {
  Outputs o;
  o.fill(-1);
  o[0] = base;
  return o;
}

int main() {
  // Convert/Constant forwarding is bypassed; dead nodes are dropped.
  {
    std::vector<MaterialXGraphNodeCPU> g{N(Op::Texcoord), N(Op::Convert, 0),
                                         N(Op::Position), N(Op::Sine, 1)};
    Outputs o = Out(3);
    auto st = lusdview::OptimizeMaterialXGraphRuntime(&g, &o);
    CHECK(!st.skipped);
    CHECK(st.bypassed == 1);
    CHECK(g.size() == 2);  // texcoord, sine (position unused)
    CHECK(g[1].op == Op::Sine && g[1].input[0] == 0 && o[0] == 1);
  }
  // Constant arithmetic folds, through constant nodes too.
  {
    std::vector<MaterialXGraphNodeCPU> g{N(Op::Constant), N(Op::Add, 0), N(Op::Texcoord),
                                         N(Op::Multiply, 2, 1)};
    Set(&g[0], 0, 1.5f, 2.0f, 3.0f, 1.0f);
    Set(&g[1], 1, 0.5f, 1.0f, -1.0f, 0.0f);
    Outputs o = Out(3);
    auto st = lusdview::OptimizeMaterialXGraphRuntime(&g, &o);
    CHECK(st.folded == 1);
    CHECK(g.size() == 3);
    const MaterialXGraphNodeCPU& c = g[static_cast<size_t>(g.back().input[1])];
    CHECK(c.op == Op::Constant && c.input[0] < 0);
    CHECK(c.value[0][0] == 2.0f && c.value[0][1] == 3.0f && c.value[0][2] == 2.0f &&
          c.value[0][3] == 1.0f);
  }
  // Multiply by one is bypassed; by anything else is kept.
  {
    std::vector<MaterialXGraphNodeCPU> g{N(Op::Texcoord), N(Op::Multiply, 0), N(Op::Multiply, 1)};
    Set(&g[1], 1, 1.0f, 1.0f, 1.0f, 1.0f);
    Set(&g[2], 1, 1.0f, 2.0f, 1.0f, 1.0f);
    Outputs o = Out(2);
    auto st = lusdview::OptimizeMaterialXGraphRuntime(&g, &o);
    CHECK(st.bypassed == 1);
    CHECK(g.size() == 2 && g[1].op == Op::Multiply && g[1].input[0] == 0);
  }
  // ifequal with constant comparands picks one branch; the other dies.
  {
    std::vector<MaterialXGraphNodeCPU> g{N(Op::Noise3D), N(Op::CellNoise3D),
                                         N(Op::IfEqual, -1, -1, 0)};
    g[2].auxInput = 1;
    Set(&g[2], 0, 2.0f, 0, 0, 1);  // value1
    Set(&g[2], 1, 3.0f, 0, 0, 1);  // value2: not equal -> aux (cellnoise)
    Outputs o = Out(2);
    auto st = lusdview::OptimizeMaterialXGraphRuntime(&g, &o);
    CHECK(st.bypassed == 1);
    CHECK(g.size() == 1 && g[0].op == Op::CellNoise3D && o[0] == 0);
  }
  // Equal nodes merge.
  {
    std::vector<MaterialXGraphNodeCPU> g{N(Op::Position), N(Op::Position), N(Op::Add, 0, 1)};
    Outputs o = Out(2);
    auto st = lusdview::OptimizeMaterialXGraphRuntime(&g, &o);
    CHECK(st.merged == 1);
    CHECK(g.size() == 2 && g[1].input[0] == 0 && g[1].input[1] == 0);
  }
  // Denormal results are not folded (GPU fast-math may flush them).
  {
    std::vector<MaterialXGraphNodeCPU> g{N(Op::Multiply)};
    Set(&g[0], 0, FLT_MIN, 1, 1, 1);
    Set(&g[0], 1, 0.5f, 1, 1, 1);
    Outputs o = Out(0);
    auto st = lusdview::OptimizeMaterialXGraphRuntime(&g, &o);
    CHECK(st.folded == 0 && g[0].op == Op::Multiply);
  }
  // Positional operators leave the graph untouched.
  {
    std::vector<MaterialXGraphNodeCPU> g{N(Op::Texcoord), N(Op::Convert, 0), N(Op::Ramp, 1)};
    Outputs o = Out(2);
    auto st = lusdview::OptimizeMaterialXGraphRuntime(&g, &o);
    CHECK(st.skipped && g.size() == 3);
  }
  // HeightToNormal keeps the Convert chain to its image.
  {
    std::vector<MaterialXGraphNodeCPU> g{N(Op::Image), N(Op::Convert, 0), N(Op::HeightToNormal, 1)};
    Outputs o = Out(2);
    auto st = lusdview::OptimizeMaterialXGraphRuntime(&g, &o);
    CHECK(st.bypassed == 0 && g.size() == 3);
  }
  // LUSDVIEW_GRAPH_OPT=0 disables the pass.
  {
#if defined(_WIN32)
    _putenv_s("LUSDVIEW_GRAPH_OPT", "0");
#else
    setenv("LUSDVIEW_GRAPH_OPT", "0", 1);
#endif
    std::vector<MaterialXGraphNodeCPU> g{N(Op::Texcoord), N(Op::Convert, 0)};
    Outputs o = Out(1);
    auto st = lusdview::OptimizeMaterialXGraphRuntime(&g, &o);
    CHECK(st.skipped && g.size() == 2);
  }
  if (g_fail) {
    std::fprintf(stderr, "mtlx_graph_opt_test: %d failure(s)\n", g_fail);
    return 1;
  }
  std::printf("mtlx_graph_opt_test: ok\n");
  return 0;
}
