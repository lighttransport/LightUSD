// SPDX-License-Identifier: Apache-2.0
// The backend supplies GraphRow and GraphSample and maps the vector intrinsics.
#ifndef GRAPH_ROW_PARAM
#define GRAPH_ROW_PARAM
#define GRAPH_ROW_ARG
#define GRAPH_TEXTURE_PARAMS
#define GRAPH_OUT out
#define GRAPH_VALUES V4 values[GRAPH_NODES]
#endif

V4 GraphSplat(float x) { return V4(x, x, x, x); }

V4 GraphRead4(int base GRAPH_ROW_PARAM) {
  return V4(GraphRow(base), GraphRow(base + 1),
            GraphRow(base + 2), GraphRow(base + 3));
}

float GraphTransfer(float x, int mode) {
  float a = abs(x);
  if ((mode >= 1 && mode <= 5) || mode == 11) {
    x = sign(x) * (a <= 0.0031308 ? 12.92 * a : 1.055 * pow(a, 1.0 / 2.4) - 0.055);
    if (mode == 1) return x;
  }
  int transfer = mode >= 11 ? 6 : (mode >= 6 ? mode - 5 : mode);
  a = abs(x);
  if (transfer == 6) return pow(max(x, 0.0), 2.4);
  if (transfer == 1)
    return sign(x) * (a <= 0.04045 ? a / 12.92 : pow((a + 0.055) / 1.055, 2.4));
  float gamma = transfer == 2 ? 2.2 : (transfer == 3 ? 1.8 :
                (transfer == 4 ? 2.4 : 563.0 / 256.0));
  return sign(x) * pow(a, gamma);
}

V3 GraphColor(V3 c, int primaries, int transfer) {
  if (transfer != 0)
    c = V3(GraphTransfer(c.r, transfer), GraphTransfer(c.g, transfer),
           GraphTransfer(c.b, transfer));
  if (primaries == 1) return V3(dot(c, V3(1.70505, -0.62179, -0.08326)),
                               dot(c, V3(-0.13026, 1.14080, -0.01054)),
                               dot(c, V3(-0.02400, -0.12897, 1.15297)));
  if (primaries == 2) return V3(dot(c, V3(2.52169, -1.13413, -0.38756)),
                               dot(c, V3(-0.27648, 1.37272, -0.09624)),
                               dot(c, V3(-0.01538, -0.15298, 1.16836)));
  if (primaries == 3) return V3(dot(c, V3(1.66049, -0.58764, -0.07285)),
                               dot(c, V3(-0.12455, 1.13290, -0.00835)),
                               dot(c, V3(-0.01815, -0.10058, 1.11873)));
  if (primaries == 4) return V3(dot(c, V3(1.22494, -0.22494, 0.0)),
                               dot(c, V3(-0.04206, 1.04206, 0.0)),
                               dot(c, V3(-0.01964, -0.07864, 1.09828)));
  if (primaries == 5)
    return V3(1.39835536 * c.r - 0.39835569 * c.g, c.g,
              -0.04292889 * c.g + 1.04292905 * c.b);
  return c;
}

void EvaluateRasterGraph(V2 uv0, V2 uv1, GRAPH_OUT V4 values[GRAPH_NODES] GRAPH_ROW_PARAM GRAPH_TEXTURE_PARAMS) {
  int count = int(GraphRow(0));
  for (int i = 0; i < GRAPH_NODES; ++i) values[i] = GraphSplat(0.0);
  for (int i = 0; i < count; ++i) {
    int p = GRAPH_HEADER + i * GRAPH_NODE_STRIDE;
    int op = int(GraphRow(p));
    int ia = int(GraphRow(p + 1));
    int ib = int(GraphRow(p + 2));
    int ic = int(GraphRow(p + 3));
    V4 a = ia >= 0 && ia < i ? values[ia] : GraphRead4(p + 4 GRAPH_ROW_ARG);
    V4 b = ib >= 0 && ib < i ? values[ib] : GraphRead4(p + 8 GRAPH_ROW_ARG);
    V4 c = ic >= 0 && ic < i ? values[ic] : GraphRead4(p + 12 GRAPH_ROW_ARG);
    V4 result = a;
    if (op == 1 || op == 2) {
      int coord = int(GraphRow(p + 15));
      V2 uv = uv0;
      if (coord == 0) uv = a.xy;
      if (coord == 1) uv = b.xy;
      if (coord == 2) uv = c.xy;
      uv = uv * V2(GraphRow(p + 17), GraphRow(p + 18)) +
           V2(GraphRow(p + 19), GraphRow(p + 20));
      result = GraphSample(int(GraphRow(p + 16)), uv);
      result.rgb = GraphColor(result.rgb, int(GraphRow(p + 12)), int(GraphRow(p + 13)));
    } else if (op == 4) result = a + b;
    else if (op == 5) result = a - b;
    else if (op == 6) result = a * b;
    else if (op == 7) result = a / max(abs(b), GraphSplat(1e-6));
    else if (op == 8) result = GRAPH_MIX(a, b, c);
    else if (op == 9) result = clamp(a, b, c);
    else if (op == 10 || op == 11 || op == 28) {
      int width = clamp(ic, 1, 4);
      float d = width == 1 ? a.x * b.x : (width == 2 ? dot(a.xy, b.xy) :
                (width == 3 ? dot(a.xyz, b.xyz) : dot(a, b)));
      float lengthA = width == 1 ? abs(a.x) : (width == 2 ? length(a.xy) :
                      (width == 3 ? length(a.xyz) : length(a)));
      if (op == 10) result = GraphSplat(d);
      if (op == 28) result = GraphSplat(lengthA);
      if (op == 11 && lengthA > 1e-6) {
        for (int lane = 0; lane < width; ++lane) result[lane] /= lengthA;
      }
    } else if (op == 12) result = pow(max(a, GraphSplat(0.0)), b);
    else if (op == 13) result = min(a, b);
    else if (op == 14) result = max(a, b);
    else if (op == 15) result = abs(a);
    else if (op == 16) result = sqrt(max(a, GraphSplat(0.0)));
    else if (op == 17) result = sin(a);
    else if (op == 18) result = cos(a);
    else if (op == 19) {
      float l = dot(a.xyz, V3(0.2126, 0.7152, 0.0722));
      result = V4(l, l, l, a.w);
    } else if (op == 20) result = a.x >= 0.5 ? b : c;
    else if (op == 21) result = V4((ic >= 0 ? c.x == 1.0 : GraphRow(p + 14) > 0.5)
                                  ? uv1 : uv0, 0.0, 1.0);
    else if (op == 22) result = floor(a);
    else if (op == 23) result = ceil(a);
    else if (op == 24) result = GRAPH_FRACT(a);
    else if (op == 25) result = step(a, b);
    else if (op == 26) {
      V4 t = clamp((a - b) / max(c - b, GraphSplat(1e-6)),
                   GraphSplat(0.0), GraphSplat(1.0));
      result = t * t * (GraphSplat(3.0) - 2.0 * t);
    } else if (op == 27) result = V4(cross(a.xyz, b.xyz), a.w);
    else if (op == 34) result = GraphSplat(1.0) - a;
    else if (op == 44) result = V4(a.x, b.x, c.x, 1.0);
    else if (op == 45) result = GraphSplat(a[clamp(int(round(b.x)), 0, 3)]);
    else if (op == 53) {
      for (int lane = 0; lane < 4; ++lane) {
        int source = clamp(int(round(b[lane])), 0, 5);
        result[lane] = source < 4 ? a[source] : (source == 5 ? 1.0 : 0.0);
      }
    } else if (op == 59 || op == 60) {
      V2 uv = ic >= 0 ? c.xy : uv0;
      result = GRAPH_MIX(a, b, clamp(op == 59 ? uv.x : uv.y, 0.0, 1.0));
    }
    values[i] = result;
  }
}

V4 RasterGraphOutput(int route, V4 fallback, GRAPH_VALUES GRAPH_ROW_PARAM) {
  int node = int(GraphRow(1 + route));
  return node >= 0 && node < int(GraphRow(0)) ? values[node] : fallback;
}
