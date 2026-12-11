// GENERATED once from raytrace_swbvh.comp (path variant) by
// slang/tools/glsl_to_slang.py, then maintained as native Slang.
#define LUSDVIEW_RT_PTEXTURE_IMAGE_CAP 256







































struct Node {
  float3 bmin;
  float3 bmax;
  int left;
  int right;
  int count;
};

struct Inst {
  float4 w2o[3];
  float4 o2w[3];
  float4 tint;
  int blasRoot;
  int instId;
  uint directLightMask;
  uint shadowLightMask;
};

struct GeomPropDesc { uint hash; uint components; uint valueOffset; };



// ---- Descriptor set 0 + push block of raytrace_swbvh.comp (same numbers). ----
struct PushBlock
{
    float4 invViewProj[4];  // GLSL mat4 columns
    float4 camPos;
    float4 lightDir;
    float4 clearColor;
    uint tlasNodeCount;
    uint sampleIndex;
    uint accumEnabled;
    uint pathParams;
};
[[vk::push_constant]] ConstantBuffer<PushBlock> pc;
float4 mulColumns(float4 c[4], float4 v) { return c[0] * v.x + c[1] * v.y + c[2] * v.z + c[3] * v.w; }

[[vk::binding(0, 0)]] StructuredBuffer<Node> tlasNodes;
[[vk::binding(1, 0)]] [[vk::image_format("rgba8")]] RWTexture2D<float4> outImg;
[[vk::binding(2, 0)]] StructuredBuffer<Node> blasNodes;
[[vk::binding(3, 0)]] StructuredBuffer<float4> matRows;
[[vk::binding(4, 0)]] StructuredBuffer<Inst> insts;
[[vk::binding(5, 0)]] [[vk::image_format("rgba32f")]] RWTexture2D<float4> accumImg;
[[vk::binding(6, 0)]] StructuredBuffer<float4> lrtRows;
[[vk::binding(7, 0)]] StructuredBuffer<float4> lightRows;
[[vk::binding(8, 0)]] SamplerCube uEnvCube;
[[vk::binding(9, 0)]] SamplerCube uPrefilteredCube;
[[vk::binding(10, 0)]] Sampler2D uBrdfLut;
[[vk::binding(11, 0)]] StructuredBuffer<uint> texelWords;
[[vk::binding(12, 0)]] StructuredBuffer<RtTexDesc> texDescs;
[[vk::binding(13, 0)]] StructuredBuffer<int> matTexIds;
[[vk::binding(14, 0)]] StructuredBuffer<float> matTexParams;
[[vk::binding(15, 0)]] StructuredBuffer<float> tris;
[[vk::binding(16, 0)]] StructuredBuffer<float> nrms;
[[vk::binding(17, 0)]] StructuredBuffer<float> cols;
[[vk::binding(18, 0)]] StructuredBuffer<float> uvs;
[[vk::binding(19, 0)]] StructuredBuffer<int> triMat;
[[vk::binding(20, 0)]] StructuredBuffer<int> faceIds;
[[vk::binding(21, 0)]] Sampler2D swPtexImages[LUSDVIEW_RT_PTEXTURE_IMAGE_CAP];
[[vk::binding(22, 0)]] StructuredBuffer<float> graphRows;
[[vk::binding(23, 0)]] StructuredBuffer<float> uvs1;
[[vk::binding(24, 0)]] StructuredBuffer<int> triBackMat;
[[vk::binding(25, 0)]] StructuredBuffer<GeomPropDesc> geomPropDescs;
[[vk::binding(26, 0)]] StructuredBuffer<float> geomPropValues;
[[vk::binding(27, 0)]] StructuredBuffer<float> gsS;
[[vk::binding(28, 0)]] StructuredBuffer<uint> gsN;
[[vk::binding(29, 0)]] StructuredBuffer<int> gsC;
[[vk::binding(30, 0)]] StructuredBuffer<float> gsF;

uint bufLen<T>(StructuredBuffer<T> b) { uint n, stride; b.GetDimensions(n, stride); return n; }
int2 imageSizeOf(RWTexture2D<float4> img) { uint w, h; img.GetDimensions(w, h); return int2(int(w), int(h)); }
float4 unpackUnorm4x8(uint w)
{
    return float4(float(w & 0xffu), float((w >> 8u) & 0xffu), float((w >> 16u) & 0xffu),
                  float(w >> 24u)) / 255.0;
}

static int swGeomPropTri = - 1;
static float2 swGeomPropBc = float2(0.0);

struct RtTexDesc {
  int offset; int width; int height; int wrapS; int wrapT; int srgb; int isUdim;
  int isPtex; int ptexCols; int ptexRows; int ptexTileEdge;
  int ptexRectTexelOffset; int ptexFaceCount; int ptexMipLevels; int mipCount; int firstMip;
  int imageSlot; int udimLayer[100];
};











float3 ptGgxEnergyComp(float nv, float rough, float3 f0, float metal) {
  float x = clamp(nv, 0.0, 1.0), y = max(rough * rough, 0.002), x2 = x * x, y2 = y * y;
  float4 r = float4(0.1003, 0.9345, 1.0, 1.0) + float4(- 0.6303, - 2.323, - 1.765, 0.2281) * x +
           float4(9.748, 2.229, 8.263, 15.94) * y + float4(- 2.038, - 3.748, 11.53, - 55.83) * x * y +
           float4(29.34, 1.424, 28.96, 13.08) * x2 + float4(- 8.245, - 0.7684, - 7.507, 41.26) * y2 +
           float4(- 26.44, 1.436, - 36.11, 54.9) * x2 * y + float4(19.99, 0.2913, 15.86, 300.2) * x * y2 +
           float4(- 5.448, 0.6286, 33.37, - 285.1) * x2 * y2;
  float2 ab = clamp(r.xy / r.zw, 0.0, 1.0);
  float ess = ab.x + ab.y;
  if (! (ess > 1.0e-4)) return float3(1.0);
  float3 favg = f0 + (float3(1.0) - f0) / 21.0;
  return float3(1.0) + clamp(metal, 0.0, 1.0) * favg * ( (1.0 - ess) / ess);
}




float3 ptCoatDarkening(float3 base, float3 ssColor, float ss, float metal, float specW,
                     float coatIor, float t) {
  float n = max(coatIor, 1.0), c = (n - 1.0) / (n + 1.0);
  float k = clamp(1.0 - (1.0 - c * c) / (n * n), 0.0, 0.9999);
  float3 e = lerp(lerp(base, ssColor, ss), base * max(specW, 0.0), metal);
  float3 f = float3(1.0 - k) / max(float3(1.0e-4), float3(1.0) - e * k);
  return lerp(float3(1.0), f, clamp(t, 0.0, 1.0));
}

float3 srgbToLinear(float3 c) {
  return lerp(c / 12.92, pow( (c + 0.055) / 1.055, float3(2.4)), step(0.04045, c));
}




float3 linearToSrgb(float3 c) {
  c = clamp(c, 0.0, 1.0);
  float3 lo = c * 12.92;
  float3 hi = 1.055 * pow(c, float3(1.0 / 2.4)) - 0.055;
  return select((c > float3(0.0031308)), hi, lo);
}

uint gsChunkCount() { return uint(bufLen(gsC)) / 2u; }
uint gsKeyCount() { return max(asuint(gsF[3]), 1u); }




static float g_gsTime = 0.5;

float gsHash(float3 p, uint seed) {
  uint h = 0x9e3779b9u ^ (seed * 0x85ebca6bu);
  for (int i = 0; i < 3; i ++) {
    uint b = asuint(p[i]);
    h ^= b + 0x7f4a7c15u + (h << 6) + (h >> 2);
    h = h * 747796405u + 2891336453u;
    h = ( (h >> ( (h >> 28u) + 4u)) ^ h) * 277803737u;
    h = (h >> 22u) ^ h;
  }
  return float(h >> 8) * (1.0 / 16777216.0);
}

bool gsBox(uint n, float3 o, float3 inv, float tmax, out float tnear) {
  uint b = n * 8u;
  float3 lo = float3(asfloat(gsN[b]), asfloat(gsN[b + 1u]),
                 asfloat(gsN[b + 2u]));
  float3 hi = float3(asfloat(gsN[b + 3u]), asfloat(gsN[b + 4u]),
                 asfloat(gsN[b + 5u]));
  float3 a = (lo - o) * inv, c = (hi - o) * inv;
  float3 tn = min(a, c), tf = max(a, c);
  float t0 = max(max(tn.x, tn.y), max(tn.z, 0.0));
  float t1 = min(min(tf.x, tf.y), min(tf.z, tmax));
  tnear = t0;
  return t0 <= t1;
}

float traceCyclesSplats(float3 o, float3 d, float tmax, uint seed, out int hit) {
  hit = - 1;
  uint chunkCount = gsChunkCount();
  if (chunkCount == 0u) return 1e30;
  uint K = gsKeyCount();
  uint kstep = 0u; float kt = 0.0;
  if (K > 1u) {
    float f = clamp(g_gsTime, 0.0, 1.0) * float(K - 1u);
    kstep = min(uint(f), K - 2u);
    kt = f - float(kstep);
  }
  float3 inv;
  for (int k = 0; k < 3; k ++) {
    float v = 1.0 / d[k];
    if (! (v >= - 1e18 && v <= 1e18)) v = (d[k] < 0.0) ? - 1e18 : 1e18;
    inv[k] = v;
  }
  float dd = dot(d, d);
  float best = tmax;
  for (uint c = 0u; c < chunkCount; ++ c) {
    uint nb = uint(gsC[c * 2u]), sb0 = uint(gsC[c * 2u + 1u]);
    uint stk[64]; int sp = 0; float tn;
    if (gsBox(nb, o, inv, best, tn)) stk[sp ++] = 0u;
    while (sp > 0) {
      uint n = nb + stk[-- sp];
      uint first = gsN[n * 8u + 6u], count = gsN[n * 8u + 7u];
      if (count == 0u) {
        float ta, tb;
        bool ha = gsBox(nb + first, o, inv, best, ta);
        bool hb = gsBox(nb + first + 1u, o, inv, best, tb);
        if (ha && hb && sp + 2 <= 64) {
          if (ta <= tb) { stk[sp ++] = first + 1u; stk[sp ++] = first; }
          else { stk[sp ++] = first; stk[sp ++] = first + 1u; }
        } else if (ha && sp < 64) stk[sp ++] = first;
        else if (hb && sp < 64) stk[sp ++] = first + 1u;
        continue;
      }
      for (uint i = sb0 + first; i < sb0 + first + count; i ++) {
        uint s = (i * K + kstep) * 16u;
        uint s2 = K > 1u ? s + 16u : s;

        float3 mu = float3(lerp(gsS[s + (0u)], gsS[s2 + (0u)], kt), lerp(gsS[s + (1u)], gsS[s2 + (1u)], kt), lerp(gsS[s + (2u)], gsS[s2 + (2u)], kt));
        float radius = lerp(gsS[s + (13u)], gsS[s2 + (13u)], kt);
        if (! (radius > 0.0)) continue;
        float3 oc = o - mu;
        float b = dot(oc, d);
        if (b * b - dd * (dot(oc, oc) - radius * radius) < 0.0) continue;
        float3 r0 = float3(lerp(gsS[s + (4u)], gsS[s2 + (4u)], kt), lerp(gsS[s + (5u)], gsS[s2 + (5u)], kt), lerp(gsS[s + (6u)], gsS[s2 + (6u)], kt));
        float3 r1 = float3(lerp(gsS[s + (7u)], gsS[s2 + (7u)], kt), lerp(gsS[s + (8u)], gsS[s2 + (8u)], kt), lerp(gsS[s + (9u)], gsS[s2 + (9u)], kt));
        float3 r2 = float3(lerp(gsS[s + (10u)], gsS[s2 + (10u)], kt), lerp(gsS[s + (11u)], gsS[s2 + (11u)], kt), lerp(gsS[s + (12u)], gsS[s2 + (12u)], kt));
        float3 og = float3(dot(r0, oc), dot(r1, oc), dot(r2, oc));
        float3 dg = float3(dot(r0, d), dot(r1, d), dot(r2, d));
        float t = - dot(og, dg) / dot(dg, dg);
        if (! (t > 0.0 && t <= best)) continue;
        float3 e = og + dg * t;
        float alpha = lerp(gsS[s + (3u)], gsS[s2 + (3u)], kt) * exp(- 0.5 * dot(e, e));

        if (gsHash(o + d * t, seed) > alpha) continue;
        best = t; hit = int(i);
      }
    }
  }
  return best;
}

float gsSrgbToLinear(float c) {
  return c < 0.04045 ? max(c, 0.0) * (1.0 / 12.92)
                     : pow( (c + 0.055) * (1.0 / 1.055), 2.4);
}


float3 cyclesSplatRadiance(int id, float3 d) {
  uint s = uint(id) * gsKeyCount() * 16u;
  uint shOff = asuint(gsS[s + 14u]);
  uint meta = asuint(gsS[s + 15u]);
  uint deg = meta & 3u, field = meta >> 8u;
  uint f = asuint(gsF[2]) + field * 12u;
  float3 v = float3(gsF[f] * d.x + gsF[f + 1u] * d.y + gsF[f + 2u] * d.z,
                gsF[f + 3u] * d.x + gsF[f + 4u] * d.y + gsF[f + 5u] * d.z,
                gsF[f + 6u] * d.x + gsF[f + 7u] * d.y + gsF[f + 8u] * d.z);
  float l = length(v);
  v = l > 0.0 ? v / l : float3(0, 0, 1);
  float x = v.x, y = v.y, z = v.z;
  float bs[16];
  bs[0] = 0.282094792;
  uint nb = 1u;
  if (deg >= 1u) {
    bs[1] = - 0.488602512 * y; bs[2] = 0.488602512 * z; bs[3] = - 0.488602512 * x;
    nb = 4u;
  }
  if (deg >= 2u) {
    bs[4] = 1.092548431 * x * y; bs[5] = - 1.092548431 * y * z;
    bs[6] = 0.315391565 * (3.0 * z * z - 1.0); bs[7] = - 1.092548431 * x * z;
    bs[8] = 0.546274215 * (x * x - y * y);
    nb = 9u;
  }
  if (deg >= 3u) {
    bs[9] = - 0.590043589 * y * (3.0 * x * x - y * y);
    bs[10] = 2.890611442 * x * y * z;
    bs[11] = - 0.457045799 * y * (5.0 * z * z - 1.0);
    bs[12] = 0.373176332 * z * (5.0 * z * z - 3.0);
    bs[13] = - 0.457045799 * x * (5.0 * z * z - 1.0);
    bs[14] = 1.445305721 * z * (x * x - y * y);
    bs[15] = - 0.590043590 * x * (x * x - 3.0 * y * y);
    nb = 16u;
  }
  float3 c = float3(0.5);
  for (uint i = 0u; i < nb; ++ i)
    c += float3(gsF[shOff + i * 3u], gsF[shOff + i * 3u + 1u],
              gsF[shOff + i * 3u + 2u]) * bs[i];


  uint dcBase = asuint(gsF[0]);
  uint K = gsKeyCount();
  if (dcBase != 0u && K > 1u) {
    float fk = clamp(g_gsTime, 0.0, 1.0) * float(K - 1u);
    uint st = min(uint(fk), K - 2u);
    float tk = fk - float(st);
    uint d0 = dcBase + (uint(id) * K + st) * 3u;
    float3 dc = lerp(float3(gsF[d0], gsF[d0 + 1u], gsF[d0 + 2u]), float3(gsF[d0 + 3u], gsF[d0 + 4u], gsF[d0 + 5u]), tk);
    float3 dc0 = float3(gsF[shOff], gsF[shOff + 1u], gsF[shOff + 2u]);
    c += (dc - dc0) * bs[0];
  }
  if ( (meta & 4u) != 0u)
    return float3(gsSrgbToLinear(c.x), gsSrgbToLinear(c.y), gsSrgbToLinear(c.z));
  return max(c, float3(0.0));
}

float3 mtlxCorrectSampleTransfer(float3 c, int correction) {
  if (correction == 0) return c;
  for (int i = 0; i < 3; ++ i) {
    float x = c[i];
    if (correction <= 5 || correction == 11) {
      if (correction == 1) {
        float a = abs(x);
        c[i] = sign(x) * (a <= 0.0031308 ? 12.92 * a
                    : 1.055 * pow(a, 1.0 / 2.4) - 0.055);
        continue;
      }
      float a = abs(x);
      x = sign(x) * (a <= 0.0031308 ? 12.92 * a
                   : 1.055 * pow(a, 1.0 / 2.4) - 0.055);
    }
    int transfer = correction >= 11 ? 6 : (correction >= 6 ? correction - 5 : correction);
    float a = abs(x), y;
    if (transfer == 1)
      y = a <= 0.04045 ? a / 12.92 : pow( (a + 0.055) / 1.055, 2.4);
    else if (transfer == 6)
      y = x > 0.0 ? pow(a, 2.4) : 0.0;
    else {
      float gamma = transfer == 2 ? 2.2 : transfer == 3 ? 1.8
                    : transfer == 4 ? 2.4 : 563.0 / 256.0;
      y = pow(a, gamma);
    }
    c[i] = sign(x) * y;
  }
  return c;
}



bool boxHit(float3 bmin, float3 bmax, float3 o, float3 inv, float best) {
  float3 a = (bmin - o) * inv;
  float3 b = (bmax - o) * inv;
  float3 lo = min(a, b), hi = max(a, b);
  return max(max(lo.x, lo.y), max(lo.z, 0.0)) <=
         min(min(hi.x, hi.y), min(hi.z, best));
}

float3 xformPoint(float4 m[3], float3 p) {
  return float3(dot(m[0].xyz, p) + m[0].w,
             dot(m[1].xyz, p) + m[1].w,
             dot(m[2].xyz, p) + m[2].w);
}
float3 xformDir(float4 m[3], float3 d) {
  return float3(dot(m[0].xyz, d), dot(m[1].xyz, d), dot(m[2].xyz, d));
}

uint swHash(uint x) {
  x ^= x >> 16u;
  x *= 0x7feb352du;
  x ^= x >> 15u;
  x *= 0x846ca68bu;
  return x ^ (x >> 16u);
}

float swRandom(inout uint state) {
  state = state * 747796405u + 2891336453u;
  uint r = ( (state >> ( (state >> 28u) + 4u)) ^ state) * 277803737u;
  return float( (r >> 22u) ^ r) / 4294967296.0;
}

float3 swSampleLightPosition(uint li, int lightType, inout uint state) {
  float3 center = lightRows[li * 20u + 1u].xyz;
  float radius = max(lightRows[li * 20u + 1u].w, 0.0);
  float4 dimensions = lightRows[li * 20u + 5u];
  float3 axisX = normalize(lightRows[li * 20u + 10u].xyz);
  float3 axisY = normalize(lightRows[li * 20u + 11u].xyz);
  float3 axisZ = normalize(lightRows[li * 20u + 12u].xyz);
  if (lightType == 1 && radius > 1e-7) {
    float z = 1.0 - 2.0 * swRandom(state);
    float a = 6.28318530718 * swRandom(state);
    float r = sqrt(max(0.0, 1.0 - z * z));
    return center + radius * float3(r * cos(a), r * sin(a), z);
  }
  if (lightType == 2 && radius > 1e-7) {
    float a = 6.28318530718 * swRandom(state);
    float r = radius * sqrt(swRandom(state));
    return center + axisX * (r * cos(a)) + axisY * (r * sin(a));
  }
  if (lightType == 3 && dimensions.x > 1e-7 && dimensions.y > 1e-7) {
    return center + axisX * ( (swRandom(state) - 0.5) * dimensions.x) +
           axisY * ( (swRandom(state) - 0.5) * dimensions.y);
  }
  if (lightType == 4 && radius > 1e-7 && dimensions.z > 1e-7) {
    float a = 6.28318530718 * swRandom(state);
    return center + axisY * (radius * cos(a)) +
           axisZ * (radius * sin(a)) +
           axisX * ( (swRandom(state) - 0.5) * dimensions.z);
  }
  return center;
}

float swIesSample(uint li, int index) {
  float4 row = lightRows[li * 20u + 14u + uint(index / 4)];
  return row[uint(index % 4)];
}

float swIesFactor(uint li, float3 lightToPoint) {
  float4 meta = lightRows[li * 20u + 13u];
  if (abs(meta.x - 2.0) > 0.25) return 1.0;
  float3 emissionDir = normalize(lightRows[li * 20u + 2u].xyz);
  float v = degrees(acos(clamp(dot(normalize(lightToPoint), emissionDir),
                               - 1.0, 1.0)));
  float fy = clamp(v / 60.0, 0.0, 3.0);
  int y0 = int(floor(fy));
  int y1 = min(y0 + 1, 3);
  float ty = fy - float(y0);
  float3 axisX = normalize(lightRows[li * 20u + 10u].xyz);
  float3 axisY = normalize(lightRows[li * 20u + 11u].xyz);
  float az = degrees(atan2(dot(normalize(lightToPoint), axisY), dot(normalize(lightToPoint), axisX)));
  if (az < 0.0) az += 360.0;
  float fx = az / 60.0;
  int x0 = int(floor(fx)) % 6;
  int x1 = (x0 + 1) % 6;
  float tx = frac(fx);
  float a0 = lerp(swIesSample(li, y0 * 6 + x0), swIesSample(li, y0 * 6 + x1), tx);
  float a1 = lerp(swIesSample(li, y1 * 6 + x0), swIesSample(li, y1 * 6 + x1), tx);
  return lerp(a0, a1, ty);
}

float3 swDomeRadiance(float3 direction) {
  uint count = uint(bufLen(lightRows)) / 20u;
  for (uint i = 0u; i < count; ++ i) {
    float4 lp0 = lightRows[i * 20u + 0u];
    if (int(lp0.x + 0.5) != 6) continue;
    if ( (int(lp0.y + 0.5) & (1 << 7)) == 0)
      return max(lightRows[i * 20u + 4u].rgb, float3(0.0));
    float3 d = float3(dot(lightRows[i * 20u + 10u].xyz, direction),
                  dot(lightRows[i * 20u + 11u].xyz, direction),
                  dot(lightRows[i * 20u + 12u].xyz, direction));
    float b[9];
    b[0] = 0.282095;
    b[1] = 0.488603 * d.y; b[2] = 0.488603 * d.z;
    b[3] = 0.488603 * d.x; b[4] = 1.092548 * d.x * d.y;
    b[5] = 1.092548 * d.y * d.z;
    b[6] = 0.315392 * (3.0 * d.z * d.z - 1.0);
    b[7] = 1.092548 * d.x * d.z;
    b[8] = 0.546274 * (d.x * d.x - d.y * d.y);
    float3 e = float3(0.0);
    [loop] for (int k = 0; k < 9; ++ k) {
      for (int c = 0; c < 3; ++ c) {
        uint coeff = uint(k * 3 + c);
        float4 row = lightRows[i * 20u + 13u + coeff / 4u];
        e[c] += b[k] * row[coeff % 4u];
      }
    }
    return max(e, float3(0.0)) * lightRows[i * 20u + 4u].rgb;
  }
  return float3(0.0);
}




float3 swDomeBackground(float3 direction, float3 fallback, bool cameraRay) {
  uint count = uint(bufLen(lightRows)) / 20u;
  for (uint i = 0u; i < count; ++ i) {
    float4 lp0 = lightRows[i * 20u + 0u];
    if (int(lp0.x + 0.5) != 6) continue;
    float3 color = max(lightRows[i * 20u + 4u].rgb, float3(0.0));
    int flags = int(lp0.y + 0.5);
    if (cameraRay && (flags & (1 << 9)) != 0) continue;
    if ( (flags & (1 << 7)) == 0) return color;
    float3 d = float3(dot(lightRows[i * 20u + 10u].xyz, direction),
                  dot(lightRows[i * 20u + 11u].xyz, direction),
                  dot(lightRows[i * 20u + 12u].xyz, direction));
    return max(uEnvCube.SampleLevel(d, 0.0).rgb, float3(0.0)) * color;
  }
  return fallback;
}

float3 swApplyThinFilm(float3 f0, float cosTheta, float weight,
                     float thickness, float ior) {
  float w = clamp(weight, 0.0, 1.0);
  if (w <= 0.0 || thickness <= 0.0) return f0;
  float phase = 6.28318530718 * max(ior, 1.0) * thickness *
                (1.0 - clamp(cosTheta, 0.0, 1.0));
  float3 film = 0.5 + 0.5 * cos(phase * float3(1.0, 1.17, 1.35) +
                              float3(0.0, 2.1, 4.2));
  return lerp(f0, clamp(f0 + (float3(1.0) - f0) * film * 0.65,
                       float3(0.0), float3(1.0)), w);
}

bool swSampleGeometryLight(uint li, inout uint state, out float3 position,
                           out float3 normal, out float3 emission,
                           out float totalArea) {
  float4 meta = lightRows[li * 20u + 13u];
  if (abs(meta.x - 3.0) > 0.25 || meta.z < 1.0 || meta.w < 0.0)
    return false;
  int triOffset = int(meta.y + 0.5);
  int triCount = int(meta.z + 0.5);
  int instId = int(meta.w + 0.5);
  if (triOffset < 0 || triCount <= 0 || instId < 0 ||
      instId >= int(bufLen(insts))) return false;
  Inst lightInst = insts[instId];
  int tri = - 1;
  totalArea = 0.0;



  [loop] for (int localTri = 0; localTri < triCount; ++ localTri) {
    int candidate = triOffset + localTri;
    if (candidate < 0 || candidate >= int(bufLen(triMat))) continue;
    float3 c0 = xformPoint(lightInst.o2w,
        float3(tris[candidate * 9 + 0], tris[candidate * 9 + 1],
             tris[candidate * 9 + 2]));
    float3 c1 = xformPoint(lightInst.o2w,
        float3(tris[candidate * 9 + 3], tris[candidate * 9 + 4],
             tris[candidate * 9 + 5]));
    float3 c2 = xformPoint(lightInst.o2w,
        float3(tris[candidate * 9 + 6], tris[candidate * 9 + 7],
             tris[candidate * 9 + 8]));
    float candidateArea = 0.5 * length(cross(c1 - c0, c2 - c0));
    if (candidateArea <= 1.0e-12) continue;
    totalArea += candidateArea;
    if (swRandom(state) < candidateArea / totalArea) tri = candidate;
  }
  if (tri < 0 || totalArea <= 1.0e-12) return false;
  if (tri < 0 || tri >= int(bufLen(triMat))) return false;
  float su = sqrt(swRandom(state));
  float bu = 1.0 - su;
  float bv = swRandom(state) * su;
  float bw = 1.0 - bu - bv;
  float3 v0 = float3(tris[tri * 9 + 0], tris[tri * 9 + 1], tris[tri * 9 + 2]);
  float3 v1 = float3(tris[tri * 9 + 3], tris[tri * 9 + 4], tris[tri * 9 + 5]);
  float3 v2 = float3(tris[tri * 9 + 6], tris[tri * 9 + 7], tris[tri * 9 + 8]);
  position = xformPoint(lightInst.o2w, v0 * bu + v1 * bv + v2 * bw);
  float3 e1 = v1 - v0;
  float3 e2 = v2 - v0;
  float3 nObj = normalize(cross(e1, e2));
  normal = normalize(float3(dot(float3(lightInst.w2o[0].x, lightInst.w2o[1].x,
                                    lightInst.w2o[2].x), nObj),
                             dot(float3(lightInst.w2o[0].y, lightInst.w2o[1].y,
                                    lightInst.w2o[2].y), nObj),
                             dot(float3(lightInst.w2o[0].z, lightInst.w2o[1].z,
                                    lightInst.w2o[2].z), nObj)));
  emission = lightRows[li * 20u + 3u].rgb;
  int mid = triMat[tri];
  if (mid >= 0 && mid < int(bufLen(matRows) / 3u)) {
    emission = matRows[ (mid) * 3u + (2u)].rgb;
    if (lrtRows[ (mid) * 20u + (12u)].w > 0.5) emission = lrtRows[ (mid) * 20u + (8u)].rgb * lrtRows[ (mid) * 20u + (8u)].w;
  }
  if (dot(emission, emission) < 1e-10) emission = lightRows[li * 20u + 3u].rgb;
  return true;
}

float swWrap(float x, int mode) {
  if (mode == 0 || mode == 3) return clamp(x, 0.0, 1.0);
  return mode == 2 ? (int(floor(x)) & 1) != 0 ? 1.0 - frac(x) : frac(x)
                   : frac(x);
}

float4 swTexel(RtTexDesc td, int x, int y) {
  uint word = texelWords[uint(td.offset / 4 + y * td.width + x)];
  float4 c = unpackUnorm4x8(word);
  if (td.srgb != 0) c.rgb = srgbToLinear(c.rgb);
  return c;
}

float2 swPtexUv(RtTexDesc td, float2 uv, uint face) {
  if (td.isPtex == 0 || face >= uint(td.ptexFaceCount)) return uv;
  uint value[4];
  for (uint c = 0u; c < 4u; ++ c) {
    uint lo = uint(td.offset / 4 + td.ptexRectTexelOffset) + face * 10u + c * 2u;
    value[c] = ( (texelWords[lo] >> 24u) & 255u) |
              ( ( (texelWords[lo + 1u] >> 24u) & 255u) << 8u);
  }
  float2 px = float2(value[0], value[1]) +
            float2(clamp(uv.x, 0.0, 1.0), 1.0 - clamp(uv.y, 0.0, 1.0)) *
            float2(max(value[2], 1u) - 1u, max(value[3], 1u) - 1u);
  return(px + float2(0.5)) / float2(td.width, td.height);
}

float swTextureLod(int id, float2 uv, float2 duvdx, float2 duvdy, uint face) {
  if (id < 0 || id >= int(bufLen(texDescs))) return 0.0;
  RtTexDesc td = texDescs[id];
  float2 a = uv;
  float2 b = uv + duvdx;
  float2 c = uv + duvdy;
  if (td.isPtex != 0) {
    a = swPtexUv(td, a, face);
    b = swPtexUv(td, b, face);
    c = swPtexUv(td, c, face);
  }
  float footprint = max(length( (b - a) * float2(td.width, td.height)),
                        length( (c - a) * float2(td.width, td.height)));
  return clamp(log2(max(footprint, 1.0)), 0.0,
               float(max(td.mipCount - 1, 0)));
}

float4 swSampleTexture(int id, float2 uv, float2 duvdx, float2 duvdy,
                     uint face, float4 missing) {
  if (id < 0 || id >= int(bufLen(texDescs))) return missing;
  RtTexDesc td = texDescs[id];
  if (td.isUdim != 0) {
    int2 tile = int2(floor(uv));
    int lut = tile.x + tile.y * 10;
    if (lut < 0 || lut >= 100) return missing;
    int tileId = td.udimLayer[lut];
    if (tileId < 0 || tileId >= int(bufLen(texDescs))) return missing;
    td = texDescs[tileId];
    uv = frac(uv);
  }
  if (td.width <= 0 || td.height <= 0) return missing;
  float2 sourceUv = uv;
  if (td.isPtex != 0 && td.imageSlot >= 0 &&
      td.imageSlot < 256) {
    float lod = swTextureLod(id, sourceUv, duvdx, duvdy, face);
    uv = swPtexUv(td, sourceUv, face);
    return swPtexImages[NonUniformResourceIndex(td.imageSlot)].SampleLevel(uv, lod);
  }
  uv = sourceUv;
  float2 p = float2(swWrap(uv.x, td.wrapS), swWrap(uv.y, td.wrapT)) *
           float2(td.width - 1, td.height - 1);
  int2 p0 = int2(clamp(floor(p), float2(0.0),
                          float2(td.width - 1, td.height - 1)));
  int2 p1 = min(p0 + int2(1), int2(td.width - 1, td.height - 1));
  float2 f = frac(p);
  return lerp(lerp(swTexel(td, p0.x, p0.y), swTexel(td, p1.x, p0.y), f.x), lerp(swTexel(td, p0.x, p1.y), swTexel(td, p1.x, p1.y), f.x), f.y);
}

float4 swSampleGraphTexture(int id, float2 uv, uint face, float4 missing,
                          int correction) {
  if (id < 0 || id >= int(bufLen(texDescs))) return missing;
  RtTexDesc td = texDescs[id];
  if (td.isUdim != 0) {
    int2 tile = int2(floor(uv));
    int lut = tile.x + tile.y * 10;
    if (lut < 0 || lut >= 100) return missing;
    int tileId = td.udimLayer[lut];
    if (tileId < 0 || tileId >= int(bufLen(texDescs))) return missing;
    td = texDescs[tileId];
    uv = frac(uv);
  }
  if (td.width <= 0 || td.height <= 0) return missing;
  if (td.isPtex != 0 && td.imageSlot >= 0 &&
      td.imageSlot < 256) {
    float4 value = swSampleTexture(id, uv, float2(0.0), float2(0.0), face, missing);
    value.rgb = mtlxCorrectSampleTransfer(value.rgb, correction);
    return value;
  }
  float2 p = float2(swWrap(uv.x, td.wrapS), swWrap(uv.y, td.wrapT)) *
           float2(td.width - 1, td.height - 1);
  int2 p0 = int2(clamp(floor(p), float2(0.0), float2(td.width - 1, td.height - 1)));
  int2 p1 = min(p0 + int2(1), int2(td.width - 1, td.height - 1));
  float2 f = frac(p);
  float4 c00 = swTexel(td, p0.x, p0.y), c10 = swTexel(td, p1.x, p0.y);
  float4 c01 = swTexel(td, p0.x, p1.y), c11 = swTexel(td, p1.x, p1.y);
  c00.rgb = mtlxCorrectSampleTransfer(c00.rgb, correction);
  c10.rgb = mtlxCorrectSampleTransfer(c10.rgb, correction);
  c01.rgb = mtlxCorrectSampleTransfer(c01.rgb, correction);
  c11.rgb = mtlxCorrectSampleTransfer(c11.rgb, correction);
  return lerp(lerp(c00, c10, f.x), lerp(c01, c11, f.x), f.y);
}




float3 mtlxColorPrimariesToRec709(float3 c, int mode) {
  if (mode == 1) return mul(c, float3x3(1.70505, - 0.13026, - 0.02400,
                            - 0.62179, 1.14080, - 0.12897,
                            - 0.08326, - 0.01054, 1.15297));
  if (mode == 2) return mul(c, float3x3(2.52169, - 0.27648, - 0.01538,
                            - 1.13413, 1.37272, - 0.15298,
                            - 0.38756, - 0.09624, 1.16836));
  if (mode == 3) return mul(c, float3x3(1.66049, - 0.12455, - 0.01815,
                            - 0.58764, 1.13290, - 0.10058,
                            - 0.07285, - 0.00835, 1.11873));
  if (mode == 4) return mul(c, float3x3(1.22494, - 0.04206, - 0.01964,
                            - 0.22494, 1.04206, - 0.07864,
                             0.0, 0.0, 1.09828));
  if (mode == 5) return mul(c, float3x3(1.39835536, 0.0, - 0.0,
                            - 0.39835569, 1.0, - 0.04292889,
                             0.0, - 0.0, 1.04292905));
  return c;
}





float4 swEvalMaterialXGraph(uint mid, int route, float2 uv0, float2 uv1, uint face) {
  const uint STRIDE = 1395u;
  uint base = mid * STRIDE;
  if (route < 0 || route >= 49 ||
      base + 1u + uint(route) >= uint(bufLen(graphRows))) return float4(0.0);
  int count = int(clamp(graphRows[base], 0.0, 64.0));
  int wanted = int(graphRows[base + 1u + uint(route)]);
  if (count <= 0 || wanted < 0 || wanted >= count) return float4(0.0);
  float4 v[64];

  [loop] for (int i = 0; i < count; ++ i) {
      uint p = base + 51u + uint(i) * 21u;
      int op = int(graphRows[p] + 0.5);
      int a = int(graphRows[p + 1u]);
      int b = int(graphRows[p + 2u]);
      int c = int(graphRows[p + 3u]);
      float4 av = (a >= 0 && a < i) ? v[a] : float4(graphRows[p + 4u], graphRows[p + 5u], graphRows[p + 6u], graphRows[p + 7u]);
      float4 bv = (b >= 0 && b < i) ? v[b] : float4(graphRows[p + 8u], graphRows[p + 9u], graphRows[p + 10u], graphRows[p + 11u]);
      float4 cv = (c >= 0 && c < i) ? v[c] : float4(graphRows[p + 12u], graphRows[p + 13u], graphRows[p + 14u], graphRows[p + 15u]);
      float4 value = av;
      int tex = int(graphRows[p + 16u]);
      float2 graphUv = uv0;
      int uvInput = int(floor(graphRows[p + 15u] + 0.5));
      if (uvInput == 0) graphUv = av.xy;
      else if (uvInput == 1) graphUv = bv.xy;
      else if (uvInput == 2) graphUv = cv.xy;
      graphUv = graphUv * float2(graphRows[p + 17u], graphRows[p + 18u]) +
                float2(graphRows[p + 19u], graphRows[p + 20u]);
      if (op == 0) v[i] = value;
      else if (op == 123) {
        v[i] = value;
        uint wanted = asuint(graphRows[p + 17u]);
        uint components = uint(clamp(floor(graphRows[p + 18u] + 0.5), 1.0, 4.0));
        if (swGeomPropTri >= 0) for (uint j = 0u; j < uint(bufLen(geomPropDescs)); ++ j) {
          GeomPropDesc d = geomPropDescs[j];
          if (d.hash != wanted || d.components != components) continue;
          uint start = d.valueOffset + uint(swGeomPropTri) * 3u * components;
          float w0 = 1.0 - swGeomPropBc.x - swGeomPropBc.y;
          for (uint lane = 0u; lane < components; ++ lane)
            v[i][lane] = w0 * geomPropValues[start + lane] +
                         swGeomPropBc.x * geomPropValues[start + components + lane] +
                         swGeomPropBc.y * geomPropValues[start + 2u * components + lane];
          if (components < 4u) v[i].w = 1.0;
          break;
        }
      }
      else if (op == 1 || op == 2) {
        int transfer = int(floor(graphRows[p + 13u] + 0.5));
        value = tex >= 0 ? swSampleGraphTexture(tex, graphUv, face, value, transfer)
                         : value;
        value.rgb = mtlxColorPrimariesToRec709(
            value.rgb, int(floor(graphRows[p + 12u] + 0.5)));
        v[i] = value;
      }
      else if (op == 3) v[i] = float4(normalize(av.xyz * 2.0 - 1.0) * 0.5 + 0.5, av.w);
      else if (op == 4) v[i] = av + bv;
      else if (op == 5) v[i] = av - bv;
      else if (op == 6) v[i] = av * bv;
      else if (op == 7) v[i] = av / max(abs(bv), float4(1e-6));
      else if (op == 8) v[i] = lerp(av, bv, cv);
      else if (op == 9) v[i] = clamp(av, bv, cv);
      else if (op == 10) {
        int width = clamp(int(floor(graphRows[p + 3u] + 0.5)), 1, 4);
        float d = width == 1 ? av.x * bv.x
                  : width == 2 ? dot(av.xy, bv.xy)
                  : width == 3 ? dot(av.xyz, bv.xyz)
                               : dot(av, bv);
        v[i] = float4(d);
      }
      else if (op == 11) {
        int width = clamp(int(floor(graphRows[p + 3u] + 0.5)), 1, 4);
        float nlength = width == 1 ? abs(av.x)
                        : width == 2 ? length(av.xy)
                        : width == 3 ? length(av.xyz) : length(av);
        float4 n = av;
        if (nlength > 1e-6)
          for (int lane = 0; lane < width; ++ lane) n[lane] = av[lane] / nlength;
        v[i] = n;
      }
      else if (op == 12) v[i] = pow(max(av, float4(0.0)), bv);
      else if (op == 136)
        v[i] = select((av == float4(0.0)), float4(0.0), sign(av) * pow(abs(av), bv));
      else if (op == 13) v[i] = min(av, bv);
      else if (op == 14) v[i] = max(av, bv);
      else if (op == 15) v[i] = abs(av);
      else if (op == 16) v[i] = sqrt(max(av, float4(0.0)));
      else if (op == 17) v[i] = sin(av);
      else if (op == 18) v[i] = cos(av);
      else if (op == 19) {
        float l = dot(av.xyz, float3(0.2126, 0.7152, 0.0722));
        v[i] = float4(l, l, l, av.w);
      } else if (op == 20) v[i] = av.x >= 0.5 ? bv : cv;
      else if (op == 21)
        v[i] = float4( (c >= 0 ? cv.x == 1.0 : graphRows[p + 14u] > 0.5)
                        ? uv1 : uv0, 0.0, 1.0);
      else if (op == 22) v[i] = floor(av);
      else if (op == 23) v[i] = ceil(av);
      else if (op == 24) v[i] = frac(av);
      else if (op == 25) v[i] = step(av, bv);
      else if (op == 26) {
        float4 t = clamp( (av - bv) / max(cv - bv, float4(1e-6)),
                       float4(0.0), float4(1.0));
        v[i] = t * t * (float4(3.0) - 2.0 * t);
      }
      else if (op == 27) v[i] = float4(cross(av.xyz, bv.xyz), av.w);
      else if (op == 28) {
        int width = clamp(int(floor(graphRows[p + 3u] + 0.5)), 1, 4);
        float l = width == 1 ? abs(av.x) : width == 2 ? length(av.xy)
                  : width == 3 ? length(av.xyz) : length(av);
        v[i] = float4(l);
      }
      else if (op == 29) v[i] = float4(frac(sin(dot(av.xy + uv0, float2(127.1, 311.7))) * 43758.5453));
      else if (op == 40) v[i] = float4(frac(sin(dot(av.xyz + float3(uv0, uv0.x + uv0.y),
                                                        float3(127.1, 311.7, 74.7))) *
                                           43758.5453));
      else if (op == 30) v[i] = tan(av);
      else if (op == 31) v[i] = exp(av);
      else if (op == 32) v[i] = log(max(av, float4(1e-6)));
      else if (op == 33) {
        float4 divisor = max(abs(bv), float4(1e-6));
        v[i] = av - divisor * trunc(av / divisor);
      }
      else if (op == 41) v[i] = atan2(av, bv);
      else if (op == 42) v[i] = sign(av);
      else if (op == 43) v[i] = round(av);
      else if (op == 34) v[i] = float4(1.0) - av;
      else if (op == 35) v[i] = (av - bv) / max(cv - bv, float4(1e-6));
      else if (op == 36) v[i] = float4(0.0, 0.0, 1.0, 1.0);
      else if (op == 37) v[i] = float4(1.0, 0.0, 0.0, 1.0);
      else if (op == 38) {
        float ang = radians(av.x);
        float3 q = cv.xyz;
        float axisLength = length(bv.xyz);
        if (axisLength > 1e-6) {
          float3 axis = bv.xyz / axisLength;
          v[i] = float4(q * cos(ang) + cross(axis, q) * sin(ang) +
                      axis * dot(axis, q) * (1.0 - cos(ang)), cv.w);
        } else v[i] = cv;
      }
      else if (op == 39) {
        float2 t = av.xy * float2(graphRows[p + 17u], graphRows[p + 18u]) +
                 float2(graphRows[p + 19u], graphRows[p + 20u]);
        float a2 = radians(graphRows[p + 15u]);
        v[i] = float4(float2(t.x * cos(a2) - t.y * sin(a2),
                         t.x * sin(a2) + t.y * cos(a2)), av.zw);
      }
      else if (op == 70) {
        int width = clamp(int(floor(graphRows[p + 3u] + 0.5)), 1, 4);
        float d = width == 1 ? distance(av.x, bv.x)
                  : width == 2 ? distance(av.xy, bv.xy)
                  : width == 3 ? distance(av.xyz, bv.xyz)
                               : distance(av, bv);
        v[i] = float4(d);
      }
      else v[i] = value;
  }
  return v[wanted];
}


float swGgxDAniso(float nh, float hT, float hB, float roughness,
                  float anisotropy) {
  float a = max(roughness * roughness, 0.002);
  float ax = max(a * (1.0 + anisotropy), 0.001);
  float ay = max(a * (1.0 - anisotropy), 0.001);
  float q = (hT * hT) / (ax * ax) + (hB * hB) / (ay * ay) + nh * nh;
  return 1.0 / max(3.14159265 * ax * ay * q * q, 1e-6);
}
float swGgxG1Aniso(float nv, float vT, float vB, float roughness,
                   float anisotropy) {
  float a = max(roughness * roughness, 0.002);
  float ax = max(a * (1.0 + anisotropy), 0.001);
  float ay = max(a * (1.0 - anisotropy), 0.001);
  float vn2 = max(nv * nv, 1e-6);
  float lambda = 0.5 * (- 1.0 + sqrt(1.0 +
      (vT * vT * ax * ax + vB * vB * ay * ay) / vn2));
  return 1.0 / max(1.0 + lambda, 1e-6);
}

float2 swMaterialUv(int mid, int slot, float2 uv) {
  uint b = uint(mid * 155 + slot * 6);
  return float2(matTexParams[b + 0u] * uv.x + matTexParams[b + 1u] * uv.y +
                  matTexParams[b + 2u],
              matTexParams[b + 3u] * uv.x + matTexParams[b + 4u] * uv.y +
                  matTexParams[b + 5u]);
}

bool swMaterialUsesUv1(int mid, int slot) {
  uint base = uint(mid) * 155u;
  int bits = slot < 12 ? int(matTexParams[base + 69u] + 0.5)
                       : (int(matTexParams[base + 99u] + 0.5) << 12);
  return(bits & (1 << slot)) != 0;
}

float2 swMaterialUvSets(int mid, int slot, float2 uv0, float2 uv1) {
  return swMaterialUv(mid, slot,
                      swMaterialUsesUv1(mid, slot) ? uv1 : uv0);
}

float swTexChannel(float4 value, int channel) {
  return channel == 1 ? value.g
       : channel == 2 ? value.b
       : channel == 3 ? value.a : value.r;
}

float swOpacityAtHit(int iid, int tri, float2 bc, out float alphaMode) {
  swGeomPropTri = tri;
  swGeomPropBc = bc;
  int mid = triMat[tri];
  alphaMode = 0.0;
  if (mid < 0 || mid >= int(bufLen(matRows) / 3u)) {
    alphaMode = insts[iid].tint.a < 1.0 ? 2.0 : 0.0;
    return clamp(insts[iid].tint.a, 0.0, 1.0);
  }
  alphaMode = matRows[ (mid) * 3u + (1u)].z;
  float alpha = matRows[ (mid) * 3u + (0u)].a;
  if (lrtRows[ (mid) * 20u + (12u)].w > 0.5) {
    alpha = lrtRows[ (mid) * 20u + (9u)].w;
  }
  float w0 = 1.0 - bc.x - bc.y;
  float2 uv = float2(uvs[tri * 6 + 0], uvs[tri * 6 + 1]) * w0 +
            float2(uvs[tri * 6 + 2], uvs[tri * 6 + 3]) * bc.x +
            float2(uvs[tri * 6 + 4], uvs[tri * 6 + 5]) * bc.y;
  float2 uv1 = uv;
  if (bufLen(uvs1) >= uint(tri * 6 + 6)) {
    uv1 = float2(uvs1[tri * 6 + 0], uvs1[tri * 6 + 1]) * w0 +
          float2(uvs1[tri * 6 + 2], uvs1[tri * 6 + 3]) * bc.x +
          float2(uvs1[tri * 6 + 4], uvs1[tri * 6 + 5]) * bc.y;
  }
  uint tb = uint(mid * 12);
  uint pb = uint(mid * 155);
  uint sourceFace = tri >= 0 && uint(tri) < uint(bufLen(faceIds)) &&
                            faceIds[tri] >= 0
                        ? uint(faceIds[tri]) : uint(max(tri, 0));
  float4 base = swSampleTexture(matTexIds[tb],
                              swMaterialUvSets(mid, 0, uv, uv1),
                              float2(0.0), float2(0.0), sourceFace, float4(1.0));
  base = base * float4(matTexParams[pb + 36u], matTexParams[pb + 37u],
                     matTexParams[pb + 38u], matTexParams[pb + 39u]) +
         float4(matTexParams[pb + 40u], matTexParams[pb + 41u],
              matTexParams[pb + 42u], matTexParams[pb + 43u]);
  alpha *= base.a;
  int opacityTex = matTexIds[tb + 5u];
  if (opacityTex >= 0) {
    float4 ot = swSampleTexture(opacityTex,
                              swMaterialUvSets(mid, 5, uv, uv1),
                              float2(0.0), float2(0.0), sourceFace, float4(1.0));
    int ch = int(matTexParams[pb + 66u] + 0.5);
    float channel = ch == 1 ? ot.g : (ch == 2 ? ot.b : (ch == 3 ? ot.a : ot.r));
    alpha *= channel * matTexParams[pb + 67u] + matTexParams[pb + 68u];
  }
  uint graphBase = uint(mid) * 1395u;

  if (graphBase + 4u < uint(bufLen(graphRows)) &&
      graphRows[graphBase + 4u] >= 0.0) {
    alpha = clamp(swEvalMaterialXGraph(uint(mid), 3,
                                       uv, uv, uint(max(tri, 0))).x, 0.0, 1.0);
  }

  alpha *= (cols[tri * 12 + 3] * w0 + cols[tri * 12 + 7] * bc.x +
            cols[tri * 12 + 11] * bc.y) * insts[iid].tint.a;
  alpha = clamp(alpha, 0.0, 1.0);
  float authoredOpacity = lrtRows[ (mid) * 20u + (12u)].w > 0.5
                              ? lrtRows[ (mid) * 20u + (9u)].w : matRows[ (mid) * 3u + (0u)].a;
  bool mixedOpacityAtlas = alphaMode > 1.5 && opacityTex >= 0 &&
                           authoredOpacity >= 0.999;
  if (mixedOpacityAtlas && alpha >= 0.5) alpha = 1.0;
  if (alphaMode > 0.5 && alphaMode < 1.5)
    alpha = alpha >= matRows[ (mid) * 3u + (1u)].w ? 1.0 : 0.0;
  return alpha;
}






float3 swApproxLayerColor(int iid, int tri, float2 bc) {
  swGeomPropTri = tri;
  swGeomPropBc = bc;
  int mid = triMat[tri];
  float3 base = float3(0.6);
  float3 tint = insts[iid].tint.rgb;
  float3 emission = float3(0.0);
  if (mid >= 0 && mid < int(bufLen(matRows) / 3u)) {
    base = matRows[ (mid) * 3u + (0u)].rgb;
    uint tb = uint(mid * 12);
    uint pb = uint(mid * 155);
    float w0 = 1.0 - bc.x - bc.y;
    float2 uv = float2(uvs[tri * 6 + 0], uvs[tri * 6 + 1]) * w0 +
              float2(uvs[tri * 6 + 2], uvs[tri * 6 + 3]) * bc.x +
              float2(uvs[tri * 6 + 4], uvs[tri * 6 + 5]) * bc.y;
    float4 tex = swSampleTexture(matTexIds[tb], swMaterialUv(mid, 0, uv),
                               float2(0.0), float2(0.0), 0u, float4(1.0));
    base *= tex.rgb * float3(matTexParams[pb + 36u], matTexParams[pb + 37u],
                           matTexParams[pb + 38u]) +
            float3(matTexParams[pb + 40u], matTexParams[pb + 41u],
                 matTexParams[pb + 42u]);
    if (lrtRows[ (mid) * 20u + (12u)].w > 0.5)
      base *= lrtRows[ (mid) * 20u + (0u)].rgb;
    tint *= float3(1.0);
    uint gb = uint(mid) * 1395u;

    if (gb + 9u < uint(bufLen(graphRows))) {
      if (graphRows[gb + 1u] >= 0.0)
        base = swEvalMaterialXGraph(uint(mid), 0, uv, uv, uint(max(tri, 0))).rgb;
    }

    float3 v0 = xformPoint(insts[iid].o2w,
                         float3(tris[tri * 9 + 0], tris[tri * 9 + 1], tris[tri * 9 + 2]));
    float3 v1 = xformPoint(insts[iid].o2w,
                         float3(tris[tri * 9 + 3], tris[tri * 9 + 4], tris[tri * 9 + 5]));
    float3 v2 = xformPoint(insts[iid].o2w,
                         float3(tris[tri * 9 + 6], tris[tri * 9 + 7], tris[tri * 9 + 8]));
    float3 hit = v0 * w0 + v1 * bc.x + v2 * bc.y;
    float3 N = normalize(cross(v1 - v0, v2 - v0));
    float3 V = normalize(pc.camPos.xyz - hit);
    float metallic = matRows[ (mid) * 3u + (1u)].x;
    float roughness = clamp(matRows[ (mid) * 3u + (1u)].y, 0.03, 1.0);
    float specAnisotropy = clamp(lrtRows[ (mid) * 20u + (14u)].y + 0.5 * lrtRows[ (mid) * 20u + (14u)].w,
                                 - 1.0, 1.0);
    float specRotation = lrtRows[ (mid) * 20u + (14u)].z;
    float transmission = clamp(lrtRows[ (mid) * 20u + (2u)].w, 0.0, 1.0);
    float3 transmissionColor = max(lrtRows[ (mid) * 20u + (2u)].rgb, float3(0.0));
    float subsurface = clamp(lrtRows[ (mid) * 20u + (4u)].w, 0.0, 1.0);
    float3 subsurfaceColor = max(lrtRows[ (mid) * 20u + (4u)].rgb, float3(0.0));
    float3 subsurfaceRadius = max(lrtRows[ (mid) * 20u + (5u)].rgb, float3(0.0));
    float subsurfaceScale = max(lrtRows[ (mid) * 20u + (5u)].w, 0.0);
    float3 coatColor = max(lrtRows[ (mid) * 20u + (6u)].rgb, float3(0.0));
    float coatWeight = clamp(lrtRows[ (mid) * 20u + (6u)].w, 0.0, 1.0);
    float coatRoughness = clamp(lrtRows[ (mid) * 20u + (11u)].x, 0.02, 1.0);
    float thinFilmWeight = clamp(lrtRows[ (mid) * 20u + (12u)].x, 0.0, 1.0);
    float thinFilmThickness = max(lrtRows[ (mid) * 20u + (12u)].y, 0.0);
    float thinFilmIor = max(lrtRows[ (mid) * 20u + (12u)].z, 1.0);

    if (gb + 9u < uint(bufLen(graphRows))) {
      if (graphRows[gb + 2u] >= 0.0)
        metallic = clamp(swEvalMaterialXGraph(uint(mid), 1, uv, uv, uint(max(tri, 0))).x, 0.0, 1.0);
      if (graphRows[gb + 3u] >= 0.0)
        roughness = clamp(swEvalMaterialXGraph(uint(mid), 2, uv, uv, uint(max(tri, 0))).x, 0.03, 1.0);
      if (graphRows[gb + 5u] >= 0.0)
        emission = max(swEvalMaterialXGraph(uint(mid), 4, uv, uv, uint(max(tri, 0))).rgb,
                       float3(0.0));
      if (graphRows[gb + 7u] >= 0.0)
        subsurface = clamp(swEvalMaterialXGraph(uint(mid), 6, uv, uv,
                                                uint(max(tri, 0))).x,
                           0.0, 1.0);
      if (graphRows[gb + 8u] >= 0.0)
        subsurfaceColor = max(swEvalMaterialXGraph(uint(mid), 7, uv, uv,
                                                   uint(max(tri, 0))).rgb,
                               float3(0.0));
      if (graphRows[gb + 9u] >= 0.0)
        subsurfaceRadius = max(swEvalMaterialXGraph(uint(mid), 8, uv, uv,
                                                    uint(max(tri, 0))).rgb,
                               float3(0.0));
    }

    float fd = 0.04;
    float3 f0 = lerp(float3(fd), base, metallic);
    if (thinFilmWeight > 0.0 && thinFilmThickness > 0.0) {
      float phase = 6.2831853 * thinFilmIor * thinFilmThickness;
      float3 film = 0.5 + 0.5 * cos(phase * float3(1.0, 1.17, 1.35) +
                                  float3(0.0, 2.1, 4.2));
      f0 = lerp(f0, clamp(f0 + (float3(1.0) - f0) * film * 0.65,
                         float3(0.0), float3(1.0)), thinFilmWeight);
    }
    float3 shaded = emission + base * 0.05;
    for (uint li = 0u; li < uint(bufLen(lightRows)) / 20u; ++ li) {
      float4 l0 = lightRows[li * 20u];
      int lt = int(l0.x + 0.5);
      if (lt < 0 || lt > 8) continue;
      int flags = int(l0.y + 0.5);
      if (lt == 6 ||
          (li < 32u && (insts[iid].directLightMask & (1u << li)) == 0u) ||
          (li >= 32u && (flags & (1 << 5)) == 0)) continue;
      float3 L;
      float attenuation = 1.0;
      if (lt == 5) {
        L = - normalize(lightRows[li * 20u + 2u].xyz);
      } else {
        uint seed = swHash(uint(max(tri, 0)) * 17u + uint(iid) * 131u + li);
        float3 d = swSampleLightPosition(li, lt, seed) - hit;
        float d2 = max(dot(d, d), 1e-6);
        L = d / sqrt(d2);
        attenuation = 1.0 / d2;
      }
      float nl = max(dot(N, L), 0.0);
      if (nl <= 0.0) continue;
      float3 H = normalize(L + V);
      float nv = max(dot(N, V), 1e-4);
      float nh = max(dot(N, H), 0.0), vh = max(dot(V, H), 0.0);
      float3 F = f0 + (float3(1.0) - f0) * pow(1.0 - vh, 5.0);
      float3 tangentRaw = v1 - v0 - N * dot(N, v1 - v0);
      float3 tangent = dot(tangentRaw, tangentRaw) > 1e-6
                         ? normalize(tangentRaw)
                         : normalize(abs(N.y) < 0.9 ? cross(N, float3(0, 1, 0))
                                                   : cross(N, float3(1, 0, 0)));
      float3 bitangent = normalize(cross(N, tangent));
      float rot = radians(specRotation);
      float3 rotatedT = tangent * cos(rot) + bitangent * sin(rot);
      float3 rotatedB = - tangent * sin(rot) + bitangent * cos(rot);
      float hT = dot(H, rotatedT), hB = dot(H, rotatedB);
      float vT = dot(V, rotatedT), vB = dot(V, rotatedB);
      float lT = dot(L, rotatedT), lB = dot(L, rotatedB);
      float D = swGgxDAniso(nh, hT, hB, roughness, specAnisotropy);
      float G = swGgxG1Aniso(nv, vT, vB, roughness, specAnisotropy) *
                swGgxG1Aniso(nl, lT, lB, roughness, specAnisotropy);
      float3 spec = D * G * F / max(4.0 * nv * nl, 1e-5);
      float3 diff = (float3(1.0) - F) * (1.0 - metallic) *
                  (1.0 - transmission) * base / 3.14159265;
      float3 transmissionLobe = transmissionColor * transmission *
                              (float3(1.0) - F) / 3.14159265;
      float radiusGain = clamp(sqrt(max(dot(subsurfaceRadius,
                                           float3(0.2126, 0.7152, 0.0722)) *
                                       subsurfaceScale, 0.0)) * 8.0,
                               0.0, 1.0);
      float diffusionShape = lerp(0.25 + 0.75 * pow(1.0 - nl, 2.0), 0.25 + 0.75 * (1.0 - nl), radiusGain);
      float3 subsurfaceLobe = subsurfaceColor * subsurface *
                            diffusionShape / 3.14159265;
      float coatNh = max(dot(N, H), 0.0), coatNv = max(dot(N, V), 1e-4);
      float coatNl = max(dot(N, L), 0.0);
      float3 coatF = f0 + (float3(1.0) - f0) * pow(1.0 - vh, 5.0);
      float coatA2 = coatRoughness * coatRoughness *
                     coatRoughness * coatRoughness;
      float coatDen = coatNh * coatNh * (coatA2 - 1.0) + 1.0;
      float coatD = coatA2 / max(3.14159265 * coatDen * coatDen, 1e-6);
      float coatK = (coatRoughness + 1.0) * (coatRoughness + 1.0) / 8.0;
      float coatG = (coatNv / max(coatNv * (1.0 - coatK) + coatK, 1e-6)) *
                    (coatNl / max(coatNl * (1.0 - coatK) + coatK, 1e-6));
      float3 coatLobe = coatD * coatG * coatF /
                      max(4.0 * coatNv * coatNl, 1e-5) * coatColor * coatWeight;
      float3 baseLobe = (diff + spec + transmissionLobe + subsurfaceLobe) *
                      (1.0 - 0.5 * coatWeight);
      shaded += (baseLobe + coatLobe) *
                lightRows[li * 20u + 3u].rgb *
                attenuation * nl;
    }
  return shaded * tint;
}

  if (mid >= 0 && mid < int(bufLen(matRows) / 3u) &&
                  lrtRows[ (mid) * 20u + (12u)].w > 0.5)
    emission = lrtRows[ (mid) * 20u + (8u)].rgb * lrtRows[ (mid) * 20u + (8u)].w;
  return base * tint * 0.35 + emission;
}

float3 swLayerTransmissionTint(int iid, int tri) {
  int mid = triMat[tri];
  if (mid < 0 || mid >= int(bufLen(lrtRows) / 20u)) return float3(1.0);
  float weight = clamp(lrtRows[ (mid) * 20u + (2u)].w, 0.0, 1.0);
  float depth = max(lrtRows[ (mid) * 20u + (3u)].w, 0.0);
  float3 absorption = max(float3(0.0), float3(1.0) -
                        clamp(lrtRows[ (mid) * 20u + (2u)].rgb, float3(0.0), float3(1.0)));
  absorption += max(lrtRows[ (mid) * 20u + (3u)].rgb, float3(0.0)) * 0.25;
  float dispersion = clamp(lrtRows[ (mid) * 20u + (15u)].x * lrtRows[ (mid) * 20u + (15u)].z, 0.0, 1.0);
  return exp(- weight * depth * absorption) *
         float3(1.0 + 0.35 * dispersion, 1.0, 1.0 - 0.25 * dispersion);
}

void swRayForPixel(int2 px, int2 size, out float3 origin, out float3 dir) {
  float seed = float(px.x * 1973 + px.y * 9277) +
               float(pc.sampleIndex) * 26699.0;
  float2 jitter = (pc.accumEnabled & 1u) != 0u
                    ? float2(frac(sin(seed) * 43758.5453),
                           frac(sin(seed * 1.37) * 22578.1459)) - 0.5
                    : float2(0.0);
  float2 uv = (float2(px) + 0.5 + jitter) / float2(size);
  float2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
  float4 nearH = mulColumns(pc.invViewProj, float4(ndc, 0.0, 1.0));
  float4 farH = mulColumns(pc.invViewProj, float4(ndc, 1.0, 1.0));
  float3 nearW = nearH.xyz / nearH.w;
  float3 farW = farH.xyz / farH.w;
  origin = nearW;
  dir = normalize(farW - nearW);



  if (pc.clearColor.w > 0.0 && pc.lightDir.w > 0.0) {
    uint lensSeed = swHash(uint(max(px.x, 0)) * 1973u ^
                           uint(max(px.y, 0)) * 9277u ^
                           (pc.sampleIndex + 1u) * 26699u ^ 0x68bc21ebu);
    float a = 6.28318530718 * swRandom(lensSeed);
    float r = pc.clearColor.w * sqrt(swRandom(lensSeed));
    float3 eye = pc.camPos.xyz;
    float4 rx0 = mulColumns(pc.invViewProj, float4(- 1.0, 0.0, 1.0, 1.0));
    float4 rx1 = mulColumns(pc.invViewProj, float4(1.0, 0.0, 1.0, 1.0));
    float4 uy0 = mulColumns(pc.invViewProj, float4(0.0, - 1.0, 1.0, 1.0));
    float4 uy1 = mulColumns(pc.invViewProj, float4(0.0, 1.0, 1.0, 1.0));
    float4 fc = mulColumns(pc.invViewProj, float4(0.0, 0.0, 1.0, 1.0));
    float3 right = normalize(rx1.xyz / rx1.w - rx0.xyz / rx0.w);
    float3 up = normalize(uy1.xyz / uy1.w - uy0.xyz / uy0.w);
    float3 forward = normalize(fc.xyz / fc.w - eye);
    float focusT = pc.lightDir.w / max(dot(dir, forward), 1.0e-4);
    float3 focusPoint = eye + dir * focusT;
    origin = eye + right * (cos(a) * r) + up * (sin(a) * r);
    dir = normalize(focusPoint - origin);
  }
}

float3 swPlanePoint(float3 ro, float3 rd, float3 n, float planeD) {
  float denom = dot(n, rd);
  float t = abs(denom) > 1e-7 ? (planeD - dot(n, ro)) / denom : 0.0;
  return ro + rd * t;
}

float3 swBarycentric(float3 p, float3 v0, float3 e1, float3 e2) {
  float d00 = dot(e1, e1);
  float d01 = dot(e1, e2);
  float d11 = dot(e2, e2);
  float3 vp = p - v0;
  float d20 = dot(vp, e1);
  float d21 = dot(vp, e2);
  float den = d00 * d11 - d01 * d01;
  if (abs(den) < 1e-12) return float3(1.0, 0.0, 0.0);
  float b1 = (d11 * d20 - d01 * d21) / den;
  float b2 = (d00 * d21 - d01 * d20) / den;
  return float3(1.0 - b1 - b2, b1, b2);
}









bool traceClosestSWRange(float3 o, float3 d, float minT, float maxT,
                         out int hitInst, out int hitTri, out float2 hitBc,
                         out bool hitFront, out float hitT) {
  hitInst = - 1; hitTri = - 1; hitBc = float2(0.0); hitFront = true; hitT = maxT;
  if (pc.tlasNodeCount == 0u) return false;
  float3 invD = 1.0 / d;

  int stackNode[64];
  int stackInst[64];
  int sp = 0;
  stackNode[sp] = 0; stackInst[sp] = - 1; sp ++;










  while (sp > 0) {

    sp --;
    int nodeIdx = stackNode[sp];
    int instIdx = stackInst[sp];
    if (instIdx < 0) {
      Node n = tlasNodes[nodeIdx];
      if (! boxHit(n.bmin, n.bmax, o, invD, hitT)) continue;
      if (n.count > 0) {
        for (int j = 0; j < n.count; ++ j) {
          int ii = n.left + j;
          if (sp >= 64) break;
          stackNode[sp] = insts[ii].blasRoot;
          stackInst[sp] = ii;
          sp ++;
        }
      } else {
        if (sp + 2 <= 64) {
          stackNode[sp] = n.left; stackInst[sp] = - 1; sp ++;
          stackNode[sp] = n.right; stackInst[sp] = - 1; sp ++;
        }
      }
    } else {
      Inst inst = insts[instIdx];
      float3 oo = xformPoint(inst.w2o, o);
      float3 od = xformDir(inst.w2o, d);
      float odLen = length(od);
      float3 oInv = 1.0 / od;
      Node n = blasNodes[nodeIdx];





      float bestObj = hitT * odLen;
      if (! boxHit(n.bmin, n.bmax, oo, oInv, bestObj)) continue;
      if (n.count > 0) {
        for (int j = 0; j < n.count; ++ j) {
          int tri = n.left + j;
          float3 v0 = float3(tris[tri * 9 + 0], tris[tri * 9 + 1], tris[tri * 9 + 2]);
          float3 v1 = float3(tris[tri * 9 + 3], tris[tri * 9 + 4], tris[tri * 9 + 5]);
          float3 v2 = float3(tris[tri * 9 + 6], tris[tri * 9 + 7], tris[tri * 9 + 8]);
          float3 e1 = v1 - v0, e2 = v2 - v0;
          float3 pvec = cross(od, e2);
          float det = dot(e1, pvec);
          if (abs(det) < 1e-9) continue;
          float invDet = 1.0 / det;
          float3 tvec = oo - v0;
          float u = dot(tvec, pvec) * invDet;
          if (u < 0.0 || u > 1.0) continue;
          float3 qvec = cross(tvec, e1);
          float v = dot(od, qvec) * invDet;
          if (v < 0.0 || u + v > 1.0) continue;
          float tObj = dot(e2, qvec) * invDet;
          if (tObj < minT * odLen || tObj >= bestObj) continue;
          bestObj = tObj;
          hitT = tObj / max(odLen, 1e-12);
          hitInst = instIdx;
          hitTri = tri;
          hitBc = float2(u, v);
          hitFront = det > 0.0;
        }
      } else {
        if (sp + 2 <= 64) {
          stackNode[sp] = n.left; stackInst[sp] = instIdx; sp ++;
          stackNode[sp] = n.right; stackInst[sp] = instIdx; sp ++;
        }
      }
    }
  }
  return hitInst >= 0;
}

bool traceClosestSW(float3 o, float3 d, out int hitInst, out int hitTri,
                    out float2 hitBc, out bool hitFront, out float hitT) {
  return traceClosestSWRange(o, d, 1e-4, 1e30, hitInst, hitTri, hitBc,
                             hitFront, hitT);
}

float swLayerTransmissionWeight(int iid, int tri, float2 bc) {
  int mid = triMat[tri];
  if (mid < 0 || mid >= int(bufLen(lrtRows) / 20u)) return 0.0;
  float transmission = clamp(lrtRows[ (mid) * 20u + (2u)].w, 0.0, 1.0);
  float alphaMode = 0.0;
  float opacity = swOpacityAtHit(iid, tri, bc, alphaMode);
  float ior = max(lrtRows[ (mid) * 20u + (10u)].w, 1.0);
  float authoredOpacity = lrtRows[ (mid) * 20u + (12u)].w > 0.5
                              ? lrtRows[ (mid) * 20u + (9u)].w : matRows[ (mid) * 3u + (0u)].a;



  if (alphaMode > 1.5 && ior > 1.01 && authoredOpacity < 0.999)
    transmission = max(transmission, 1.0 - opacity);
  return transmission;
}

float3 swLayerRefractedColor(int iid, int tri, float2 bc, bool front,
                           float3 rayOrigin, float3 rayDir,
                           out float3 walkOrigin, out float3 walkDir) {
  walkOrigin = rayOrigin;
  walkDir = rayDir;
  float3 throughput = float3(1.0);
  float3 currentDir = rayDir;
  int currentIid = iid;
  int currentTri = tri;
  float2 currentBc = bc;
  bool currentFront = front;
  for (int bounce = 0; bounce < 3; ++ bounce) {
    int mid = triMat[currentTri];
    if (mid < 0 || mid >= int(bufLen(lrtRows) / 20u)) return float3(0.0);
    float w0 = 1.0 - currentBc.x - currentBc.y;
    float3 p0 = xformPoint(insts[currentIid].o2w,
                         float3(tris[currentTri * 9 + 0], tris[currentTri * 9 + 1],
                              tris[currentTri * 9 + 2]));
    float3 p1 = xformPoint(insts[currentIid].o2w,
                         float3(tris[currentTri * 9 + 3], tris[currentTri * 9 + 4],
                              tris[currentTri * 9 + 5]));
    float3 p2 = xformPoint(insts[currentIid].o2w,
                         float3(tris[currentTri * 9 + 6], tris[currentTri * 9 + 7],
                              tris[currentTri * 9 + 8]));
    float3 hit = p0 * w0 + p1 * currentBc.x + p2 * currentBc.y;
    float3 N = normalize(cross(p1 - p0, p2 - p0));
    if (! currentFront) N = - N;
    float ior = max(lrtRows[ (mid) * 20u + (10u)].w, 1.0);
    float3 refrDir = refract(currentDir, N, currentFront ? 1.0 / ior : ior);
    if (dot(refrDir, refrDir) < 1.0e-8) refrDir = reflect(currentDir, N);
    throughput *= swLayerTransmissionTint(currentIid, currentTri);
    walkOrigin = hit + refrDir * 1.0e-3;
    walkDir = refrDir;
    int nextIid, nextTri; float2 nextBc; bool nextFront; float nextT;
    if (! traceClosestSWRange(hit + refrDir * 1.0e-3, refrDir, 1.0e-3,
                             1.0e30, nextIid, nextTri, nextBc, nextFront,
                             nextT))
      return throughput * swDomeBackground(refrDir, float3(0.0), false);
    currentDir = refrDir;
    currentIid = nextIid;
    currentTri = nextTri;
    currentBc = nextBc;
    currentFront = nextFront;
    if (bounce == 2)
      return throughput * swApproxLayerColor(currentIid, currentTri,
                                              currentBc);
  }
  return throughput * swDomeBackground(currentDir, float3(0.0), false);
}





struct SwPtSurface {
  float3 coatDark;
  float3 p; float3 n; float3 ng; float3 coatN; float3 tangent; float3 bitangent;
  float3 base; float3 emission; float3 transmissionColor;
  float3 transmissionScatter; float3 subsurfaceColor; float3 subsurfaceRadius;
  float3 specularColor; float3 coatColor; float3 sheenColor;
  float metallic; float roughness; float anisotropy; float anisotropyRotation;
  float transmission; float transmissionDepth; float ior; bool thinWalled;
  float dispersion; float dispersionAbbe;
  float subsurface; float specularWeight;
  float coatWeight; float coatRoughness; float coatIor; float coatAnisotropy;
  float coatRotation; float sheenWeight; float sheenRoughness;
  float subsurfaceAnisotropy; float subsurfaceScatterAnisotropy;
  float thinFilmWeight;
  float thinFilmThickness; float thinFilmIor;
  float volumeDensity; float3 volumeAlbedo; float3 volumeEmission;
};

float2 swPtUv(int mid, int slot, float2 uv0, float2 uv1) {
  return swMaterialUvSets(mid, slot, uv0, uv1);
}

int swPtMaterial(int tri, bool front) {
  if (tri < 0 || tri >= int(bufLen(triMat))) return - 1;
  if (! front && tri < int(bufLen(triBackMat)) && triBackMat[tri] >= 0)
    return triBackMat[tri];
  return triMat[tri];
}

bool swTraceAccepted(float3 o, float3 d, float minT, float maxT,
                     out int iid, out int tri, out float2 bc, out bool front,
                     out float hitT) {
  float cursor = minT;
  [loop] for (int pass = 0; pass < 32; ++ pass) {
    if (! traceClosestSWRange(o, d, cursor, maxT, iid, tri, bc, front, hitT))
      return false;
    float mode = 0.0;
    float alpha = swOpacityAtHit(iid, tri, bc, mode);
    if (! (mode > 0.5 && mode < 1.5 && alpha <= 0.0)) return true;
    cursor = hitT + 1.0e-4;
  }
  return false;
}


void swResolvePtSurface(int iid, int tri, float2 bc, bool front,
                        float3 viewDir, out SwPtSurface s) {
  swGeomPropTri = tri;
  swGeomPropBc = bc;
  Inst inst = insts[iid];
  float w0 = 1.0 - bc.x - bc.y;
  float3 o0 = float3(tris[tri * 9], tris[tri * 9 + 1], tris[tri * 9 + 2]);
  float3 o1 = float3(tris[tri * 9 + 3], tris[tri * 9 + 4], tris[tri * 9 + 5]);
  float3 o2 = float3(tris[tri * 9 + 6], tris[tri * 9 + 7], tris[tri * 9 + 8]);
  float3 p0 = xformPoint(inst.o2w, o0), p1 = xformPoint(inst.o2w, o1);
  float3 p2 = xformPoint(inst.o2w, o2);
  s.p = p0 * w0 + p1 * bc.x + p2 * bc.y;
  float3 geometricN = normalize(cross(p1 - p0, p2 - p0));
  float3 no = normalize(float3(nrms[tri * 9], nrms[tri * 9 + 1],
                           nrms[tri * 9 + 2]) * w0 +
                      float3(nrms[tri * 9 + 3], nrms[tri * 9 + 4],
                           nrms[tri * 9 + 5]) * bc.x +
                      float3(nrms[tri * 9 + 6], nrms[tri * 9 + 7],
                           nrms[tri * 9 + 8]) * bc.y);
  s.n = normalize(float3(dot(float3(inst.w2o[0].x, inst.w2o[1].x,
                                inst.w2o[2].x), no),
                         dot(float3(inst.w2o[0].y, inst.w2o[1].y,
                                inst.w2o[2].y), no),
                         dot(float3(inst.w2o[0].z, inst.w2o[1].z,
                                inst.w2o[2].z), no)));
  s.ng = dot(geometricN, viewDir) >= 0.0 ? geometricN : - geometricN;
  if (dot(s.n, s.ng) < 0.0) s.n = - s.n;
  if (! (dot(s.n, viewDir) > 1.0e-6)) s.n = s.ng;
  float2 t0 = float2(uvs[tri * 6], uvs[tri * 6 + 1]);
  float2 t1 = float2(uvs[tri * 6 + 2], uvs[tri * 6 + 3]);
  float2 t2 = float2(uvs[tri * 6 + 4], uvs[tri * 6 + 5]);
  float2 uv0 = t0 * w0 + t1 * bc.x + t2 * bc.y;
  float2 uv1 = uv0;
  if (tri * 6 + 5 < int(bufLen(uvs1))) {
    uv1 = float2(uvs1[tri * 6], uvs1[tri * 6 + 1]) * w0 +
          float2(uvs1[tri * 6 + 2], uvs1[tri * 6 + 3]) * bc.x +
          float2(uvs1[tri * 6 + 4], uvs1[tri * 6 + 5]) * bc.y;
  }
  float2 du1 = t1 - t0, du2 = t2 - t0;
  float det = du1.x * du2.y - du1.y * du2.x;
  float3 tangentRaw = abs(det) > 1.0e-12
      ? ( (p1 - p0) * du2.y - (p2 - p0) * du1.y) / det
      : cross(abs(s.n.z) < 0.999 ? float3(0, 0, 1)
                                  : float3(0, 1, 0), s.n);
  float3 bitangentRaw = abs(det) > 1.0e-12
      ? ( (p2 - p0) * du1.x - (p1 - p0) * du2.x) / det
      : cross(s.n, tangentRaw);
  s.tangent = normalize(tangentRaw - s.n * dot(s.n, tangentRaw));
  float tangentHandedness = dot(cross(s.n, s.tangent), bitangentRaw) < 0.0
                                ? - 1.0 : 1.0;
  s.bitangent = normalize(cross(s.n, s.tangent)) * tangentHandedness;
  s.coatN = s.n;
  s.base = float3(0.6); s.emission = float3(0.0);
  s.transmissionColor = float3(1.0); s.transmissionScatter = float3(0.0);
  s.subsurfaceColor = float3(0.8); s.subsurfaceRadius = float3(1.0);
  s.specularColor = float3(1.0); s.coatColor = float3(1.0);
  s.sheenColor = float3(1.0); s.metallic = 0.0; s.roughness = 0.5;
  s.anisotropy = 0.0; s.anisotropyRotation = 0.0;
  s.transmission = 0.0; s.transmissionDepth = 0.0; s.ior = 1.5;
  s.thinWalled = false;
  s.dispersion = 0.0; s.dispersionAbbe = 0.0;
  s.subsurface = 0.0; s.specularWeight = 1.0;
  s.coatWeight = 0.0; s.coatRoughness = 0.1; s.coatIor = 1.5;
  s.coatDark = float3(1.0);
  s.coatAnisotropy = 0.0; s.coatRotation = 0.0;
  s.sheenWeight = 0.0; s.sheenRoughness = 0.3;
  s.subsurfaceAnisotropy = 0.0; s.subsurfaceScatterAnisotropy = 0.0;
  s.thinFilmWeight = 0.0;
  s.thinFilmThickness = 0.0; s.thinFilmIor = 1.5;
  s.volumeDensity = 0.0; s.volumeAlbedo = float3(1.0);
  s.volumeEmission = float3(0.0);
  int mid = swPtMaterial(tri, front);
  if (mid < 0 || mid >= int(bufLen(matRows) / 3u)) {
    s.base *= inst.tint.rgb;
    return;
  }
  uint tb = uint(mid * 12), pb = uint(mid * 155);
  s.base = matRows[ (mid) * 3u + (0u)].rgb;
  float2 buv = swPtUv(mid, 0, uv0, uv1);
  float4 bt = swSampleTexture(matTexIds[tb], buv, float2(0.0), float2(0.0),
                            uint(max(faceIds[tri], 0)), float4(1.0));
  float3 baseTexFactor = bt.rgb * float3(matTexParams[pb + 36u], matTexParams[pb + 37u],
                                     matTexParams[pb + 38u]) +
                       float3(matTexParams[pb + 40u], matTexParams[pb + 41u],
                            matTexParams[pb + 42u]);
  s.base *= baseTexFactor;


  s.base *= float3(cols[tri * 12 + 0], cols[tri * 12 + 1], cols[tri * 12 + 2]) * w0 +
            float3(cols[tri * 12 + 4], cols[tri * 12 + 5], cols[tri * 12 + 6]) * bc.x +
            float3(cols[tri * 12 + 8], cols[tri * 12 + 9], cols[tri * 12 + 10]) * bc.y;
  s.metallic = clamp(matRows[ (mid) * 3u + (1u)].x, 0.0, 1.0);
  s.roughness = clamp(matRows[ (mid) * 3u + (1u)].y, 0.02, 1.0);
  s.emission = max(matRows[ (mid) * 3u + (2u)].rgb, float3(0.0));
  float4 mt = swSampleTexture(matTexIds[tb + 1u],
                            swPtUv(mid, 1, uv0, uv1), float2(0.0), float2(0.0),
                            uint(max(faceIds[tri], 0)), float4(1.0));
  float4 rt = swSampleTexture(matTexIds[tb + 2u],
                            swPtUv(mid, 2, uv0, uv1), float2(0.0), float2(0.0),
                            uint(max(faceIds[tri], 0)), float4(1.0));
  s.metallic = clamp(s.metallic *
      (swTexChannel(mt, int(matTexParams[pb + 60u] + 0.5)) *
       matTexParams[pb + 61u] + matTexParams[pb + 62u]), 0.0, 1.0);
  s.roughness = clamp(s.roughness *
      (swTexChannel(rt, int(matTexParams[pb + 63u] + 0.5)) *
       matTexParams[pb + 64u] + matTexParams[pb + 65u]), 0.02, 1.0);
  float3 emissionTexFactor = float3(1.0);
  int emissiveTex = matTexIds[tb + 4u];
  if (emissiveTex >= 0) {
    float4 et = swSampleTexture(emissiveTex, swPtUv(mid, 4, uv0, uv1),
                              float2(0.0), float2(0.0),
                              uint(max(faceIds[tri], 0)), float4(1.0));
    et = et * float4(matTexParams[pb + 52u], matTexParams[pb + 53u],
                   matTexParams[pb + 54u], matTexParams[pb + 55u]) +
         float4(matTexParams[pb + 56u], matTexParams[pb + 57u],
              matTexParams[pb + 58u], matTexParams[pb + 59u]);
    emissionTexFactor = et.rgb;
  }
  if (lrtRows[ (mid) * 20u + (12u)].w > 0.5) {



    s.base = max(lrtRows[ (mid) * 20u + (0u)].rgb, float3(0.0)) * lrtRows[ (mid) * 20u + (0u)].w * baseTexFactor;
    s.specularColor = max(lrtRows[ (mid) * 20u + (1u)].rgb, float3(0.0));
    s.specularWeight = clamp(lrtRows[ (mid) * 20u + (1u)].w, 0.0, 1.0);
    s.transmissionColor = max(lrtRows[ (mid) * 20u + (2u)].rgb, float3(0.0));
    s.transmission = clamp(lrtRows[ (mid) * 20u + (2u)].w, 0.0, 1.0);
    s.transmissionScatter = max(lrtRows[ (mid) * 20u + (3u)].rgb, float3(0.0));
    s.transmissionDepth = max(lrtRows[ (mid) * 20u + (3u)].w, 0.0);
    s.thinWalled = lrtRows[ (mid) * 20u + (17u)].w > 0.5;
    s.subsurfaceColor = max(lrtRows[ (mid) * 20u + (4u)].rgb, float3(0.0));
    s.subsurface = clamp(lrtRows[ (mid) * 20u + (4u)].w, 0.0, 1.0);
    s.subsurfaceRadius = max(lrtRows[ (mid) * 20u + (5u)].rgb * lrtRows[ (mid) * 20u + (5u)].w,
                             float3(0.0));
    s.coatColor = max(lrtRows[ (mid) * 20u + (6u)].rgb, float3(0.0));
    s.coatWeight = clamp(lrtRows[ (mid) * 20u + (6u)].w, 0.0, 1.0);
    s.sheenColor = max(lrtRows[ (mid) * 20u + (7u)].rgb, float3(0.0));
    s.sheenWeight = clamp(lrtRows[ (mid) * 20u + (7u)].w, 0.0, 1.0);
    s.emission = max(lrtRows[ (mid) * 20u + (8u)].rgb * lrtRows[ (mid) * 20u + (8u)].w, float3(0.0));
    s.ior = max(lrtRows[ (mid) * 20u + (10u)].w, 1.0001);
    s.coatRoughness = clamp(lrtRows[ (mid) * 20u + (11u)].x, 0.02, 1.0);
    s.coatIor = max(lrtRows[ (mid) * 20u + (11u)].y, 1.0001);
    s.sheenRoughness = clamp(lrtRows[ (mid) * 20u + (11u)].z, 0.02, 1.0);
    s.thinFilmWeight = clamp(lrtRows[ (mid) * 20u + (12u)].x, 0.0, 1.0);
    s.thinFilmThickness = max(lrtRows[ (mid) * 20u + (12u)].y, 0.0) * 1.0e-3;
    s.thinFilmIor = max(lrtRows[ (mid) * 20u + (12u)].z, 1.0);
    s.anisotropy = clamp(lrtRows[ (mid) * 20u + (14u)].y + 0.5 * lrtRows[ (mid) * 20u + (14u)].w,
                         - 0.95, 0.95);
    s.anisotropyRotation = lrtRows[ (mid) * 20u + (14u)].z;
    s.dispersion = max(lrtRows[ (mid) * 20u + (15u)].x * lrtRows[ (mid) * 20u + (15u)].z, 0.0);
    s.dispersionAbbe = max(lrtRows[ (mid) * 20u + (15u)].y, 0.0);
    s.subsurfaceAnisotropy = clamp(lrtRows[ (mid) * 20u + (15u)].w, - 0.95, 0.95);
    s.subsurfaceScatterAnisotropy = clamp(lrtRows[ (mid) * 20u + (16u)].x, - 0.95, 0.95);
    s.coatAnisotropy = clamp(lrtRows[ (mid) * 20u + (16u)].y + 0.5 * lrtRows[ (mid) * 20u + (17u)].y,
                             - 0.95, 0.95);
    s.coatRotation = lrtRows[ (mid) * 20u + (16u)].z;
    s.volumeAlbedo = max(lrtRows[ (mid) * 20u + (18u)].rgb, float3(0.0));
    s.volumeDensity = max(lrtRows[ (mid) * 20u + (18u)].w, 0.0);
    s.volumeEmission = max(lrtRows[ (mid) * 20u + (19u)].rgb * lrtRows[ (mid) * 20u + (19u)].w, float3(0.0));
  }
  s.emission *= emissionTexFactor;
  uint gb = uint(mid) * 1395u, sourceFace = uint(max(faceIds[tri], 0));

  if (gb + 49u < uint(bufLen(graphRows))) {
    if (graphRows[gb + 1u] >= 0.0)
      s.base = max(swEvalMaterialXGraph(uint(mid), 0, uv0, uv1, sourceFace).rgb,
                   float3(0.0));
    if (graphRows[gb + 2u] >= 0.0)
      s.metallic = clamp(swEvalMaterialXGraph(uint(mid), 1, uv0, uv1,
                                              sourceFace).x, 0.0, 1.0);
    if (graphRows[gb + 3u] >= 0.0)
      s.roughness = clamp(swEvalMaterialXGraph(uint(mid), 2, uv0, uv1,
                                               sourceFace).x, 0.02, 1.0);
    bool graphEmissionColor = graphRows[gb + 5u] >= 0.0;
    bool graphEmissionLuminance = graphRows[gb + 45u] >= 0.0;
    if (graphEmissionColor || graphEmissionLuminance) {
      float4 emission = lrtRows[ (uint(mid)) * 20u + (8u)];
      if (graphEmissionColor)
        emission.rgb = swEvalMaterialXGraph(uint(mid), 4, uv0, uv1, sourceFace).rgb;
      if (graphEmissionLuminance)
        emission.w = swEvalMaterialXGraph(uint(mid), 44, uv0, uv1, sourceFace).x;
      s.emission = max(emission.rgb, float3(0.0)) * max(emission.w, 0.0);
    }
    if (graphRows[gb + 7u] >= 0.0)
      s.subsurface = clamp(swEvalMaterialXGraph(uint(mid), 6, uv0, uv1,
                                                sourceFace).x, 0.0, 1.0);
    if (graphRows[gb + 8u] >= 0.0)
      s.subsurfaceColor = max(swEvalMaterialXGraph(uint(mid), 7, uv0, uv1,
                                                   sourceFace).rgb, float3(0.0));
    if (graphRows[gb + 9u] >= 0.0)
      s.subsurfaceRadius = max(
          swEvalMaterialXGraph(uint(mid), 8, uv0, uv1, sourceFace).rgb *
              max(lrtRows[ (uint(mid)) * 20u + (5u)].w, 0.0),
          float3(0.0));
    if (graphRows[gb + 10u] >= 0.0)
      s.specularWeight = clamp(swEvalMaterialXGraph(uint(mid), 9, uv0, uv1,
                                                    sourceFace).x, 0.0, 1.0);
    if (graphRows[gb + 11u] >= 0.0)
      s.specularColor = max(swEvalMaterialXGraph(uint(mid), 10, uv0, uv1,
                                                 sourceFace).rgb, float3(0.0));
    if (graphRows[gb + 12u] >= 0.0)
      s.transmission = clamp(swEvalMaterialXGraph(uint(mid), 11, uv0, uv1,
                                                  sourceFace).x, 0.0, 1.0);
    if (graphRows[gb + 13u] >= 0.0)
      s.transmissionColor = max(swEvalMaterialXGraph(uint(mid), 12, uv0, uv1,
                                                     sourceFace).rgb,
                                float3(0.0));
    if (graphRows[gb + 14u] >= 0.0)
      s.coatWeight = clamp(swEvalMaterialXGraph(uint(mid), 13, uv0, uv1,
                                                sourceFace).x, 0.0, 1.0);
    if (graphRows[gb + 15u] >= 0.0)
      s.coatColor = max(swEvalMaterialXGraph(uint(mid), 14, uv0, uv1,
                                             sourceFace).rgb, float3(0.0));
    if (graphRows[gb + 16u] >= 0.0)
      s.coatRoughness = clamp(swEvalMaterialXGraph(uint(mid), 15, uv0, uv1,
                                                   sourceFace).x, 0.02, 1.0);
    if (graphRows[gb + 17u] >= 0.0)
      s.sheenWeight = clamp(swEvalMaterialXGraph(uint(mid), 16, uv0, uv1,
                                                 sourceFace).x, 0.0, 1.0);
    if (graphRows[gb + 18u] >= 0.0)
      s.sheenColor = max(swEvalMaterialXGraph(uint(mid), 17, uv0, uv1,
                                              sourceFace).rgb, float3(0.0));
    if (graphRows[gb + 19u] >= 0.0)
      s.sheenRoughness = clamp(swEvalMaterialXGraph(uint(mid), 18, uv0, uv1,
                                                    sourceFace).x, 0.02, 1.0);
    if (graphRows[gb + 20u] >= 0.0)
      s.ior = max(swEvalMaterialXGraph(uint(mid), 19, uv0, uv1,
                                      sourceFace).x, 1.0001);
    if (graphRows[gb + 27u] >= 0.0)
      s.subsurfaceAnisotropy = clamp(
          swEvalMaterialXGraph(uint(mid), 26, uv0, uv1, sourceFace).x,
          - 0.95, 0.95);
    if (graphRows[gb + 49u] >= 0.0)
      s.subsurfaceScatterAnisotropy = clamp(
          swEvalMaterialXGraph(uint(mid), 48, uv0, uv1, sourceFace).x,
          - 0.95, 0.95);
  }

  float3 tangentNormal = float3(0.0, 0.0, 1.0);
  bool hasNormal = false;
  int normalTex = matTexIds[tb + 3u];
  if (normalTex >= 0) {
    float4 nt = swSampleTexture(normalTex, swPtUv(mid, 3, uv0, uv1),
                              float2(0.0), float2(0.0), sourceFace,
                              float4(0.5, 0.5, 1.0, 1.0));
    nt = nt * float4(matTexParams[pb + 44u], matTexParams[pb + 45u],
                   matTexParams[pb + 46u], matTexParams[pb + 47u]) +
         float4(matTexParams[pb + 48u], matTexParams[pb + 49u],
              matTexParams[pb + 50u], matTexParams[pb + 51u]);
    tangentNormal = nt.xyz; hasNormal = true;
  }

  if (gb + 6u < uint(bufLen(graphRows)) && graphRows[gb + 6u] >= 0.0) {
    int normalNode = int(graphRows[gb + 6u]);
    uint normalOffset = gb + 51u + uint(normalNode) * 21u;
    tangentNormal = swEvalMaterialXGraph(uint(mid), 5, uv0, uv1, sourceFace).xyz;
    if (normalNode < int(graphRows[gb]) && int(graphRows[normalOffset]) == 3)
      tangentNormal = tangentNormal * 2.0 - 1.0;
    hasNormal = true;
  }

  float3 smoothNormal = s.n;
  if (hasNormal) {
    float3 mapped = normalize(s.tangent * tangentNormal.x +
                            s.bitangent * tangentNormal.y + smoothNormal * tangentNormal.z);
    if (dot(mapped, s.ng) > 0.0 && dot(mapped, viewDir) > 1.0e-6) s.n = mapped;
  }
  s.coatN = s.n;
  int coatNormalTex = matTexIds[tb + 11u];
  if (coatNormalTex >= 0) {
    float2 source = int(matTexParams[pb + 146u] + 0.5) == 1 ? uv1 : uv0;
    float2 cuv = float2(matTexParams[pb + 140u] * source.x +
                         matTexParams[pb + 141u] * source.y +
                         matTexParams[pb + 142u],
                     matTexParams[pb + 143u] * source.x +
                         matTexParams[pb + 144u] * source.y +
                         matTexParams[pb + 145u]);
    float4 cn = swSampleTexture(coatNormalTex, cuv, float2(0.0), float2(0.0),
                              sourceFace, float4(0.5, 0.5, 1.0, 1.0));
    cn = cn * float4(matTexParams[pb + 147u], matTexParams[pb + 148u],
                   matTexParams[pb + 149u], matTexParams[pb + 150u]) +
         float4(matTexParams[pb + 151u], matTexParams[pb + 152u],
              matTexParams[pb + 153u], matTexParams[pb + 154u]);
    float3 mapped = normalize(s.tangent * cn.x + s.bitangent * cn.y + smoothNormal * cn.z);
    if (dot(mapped, s.ng) > 0.0 && dot(mapped, viewDir) > 1.0e-6) s.coatN = mapped;
  }
  float resolvedMode = 0.0;
  float resolvedOpacity = swOpacityAtHit(iid, tri, bc, resolvedMode);
  float authoredOpacity = lrtRows[ (mid) * 20u + (12u)].w > 0.5
                              ? lrtRows[ (mid) * 20u + (9u)].w : matRows[ (mid) * 3u + (0u)].a;
  if (resolvedMode > 1.5 && s.ior > 1.01 && authoredOpacity < 0.999)
    s.transmission = max(s.transmission, 1.0 - resolvedOpacity);
  {

    float coatDarkening = clamp(lrtRows[ (mid) * 20u + (17u)].z, 0.0, 1.0);

    if (gb + 49u < uint(bufLen(graphRows)) && graphRows[gb + 48u] >= 0.0)
      coatDarkening = clamp(swEvalMaterialXGraph(uint(mid), 47, uv0, uv1, sourceFace).x,
                            0.0, 1.0);

    s.coatDark = ptCoatDarkening(s.base, s.subsurfaceColor, s.subsurface, s.metallic,
                              s.specularWeight, s.coatIor, s.coatWeight * coatDarkening);
  }
  if (s.coatWeight > 0.0 && s.transmission <= 0.0) {
    float cw = s.coatWeight, ratio = s.ior / max(s.coatIor, 1.0e-4);
    s.ior = (1.0 - cw) * s.ior + cw * max(ratio, 1.0 / ratio);
    float sr = clamp(s.roughness, 0.0, 1.0), cr = clamp(s.coatRoughness, 0.0, 1.0);
    s.roughness = (1.0 - cw) * s.roughness +
                  cw * pow(min(1.0, 2.0 * cr * cr * cr * cr + sr * sr * sr * sr), 0.25);
  }
  s.base *= inst.tint.rgb;
}

void swPtBasis(float3 n, float rotation, out float3 t, out float3 b) {
  float3 t0 = normalize(abs(n.z) < 0.999 ? cross(float3(0, 0, 1), n)
                                       : cross(float3(0, 1, 0), n));
  float3 b0 = cross(n, t0);
  float a = radians(rotation);
  t = t0 * cos(a) + b0 * sin(a);
  b = - t0 * sin(a) + b0 * cos(a);
}

float3 swPtCosine(float3 n, inout uint seed) {
  float r = sqrt(swRandom(seed)), a = 6.28318530718 * swRandom(seed);
  float3 t, b; swPtBasis(n, 0.0, t, b);
  return normalize(t * (r * cos(a)) + b * (r * sin(a)) +
                   n * sqrt(max(0.0, 1.0 - r * r)));
}

float swPtGgxD(float nh, float ht, float hb, float rough, float anisotropy) {
  return swGgxDAniso(nh, ht, hb, rough, anisotropy);
}

float swPtGgxG1(float3 n, float3 w, float3 t, float3 b, float rough,
                float anisotropy) {
  return swGgxG1Aniso(max(dot(n, w), 1.0e-6), dot(w, t), dot(w, b),
                      rough, anisotropy);
}

float3 swPtSampleGgx(float3 n, float3 v, float rough, float anisotropy,
                   float rotation, inout uint seed, out float pdf) {
  float a = max(rough * rough, 0.002);
  float ax = max(a * (1.0 + anisotropy), 0.001);
  float ay = max(a * (1.0 - anisotropy), 0.001);
  float u1 = swRandom(seed), u2 = swRandom(seed);
  float phi = atan(ay / ax * tan(6.28318530718 * u2));
  if (u2 > 0.25 && u2 <= 0.75) phi += 3.14159265359;
  else if (u2 > 0.75) phi += 6.28318530718;
  float cp = cos(phi), sp = sin(phi);
  float alpha2 = 1.0 / (cp * cp / (ax * ax) + sp * sp / (ay * ay));
  float cosTheta = sqrt(max( (1.0 - u1) /
      (1.0 + (alpha2 - 1.0) * u1), 0.0));
  float sinTheta = sqrt(max(1.0 - cosTheta * cosTheta, 0.0));
  float3 t, b; swPtBasis(n, rotation, t, b);
  float3 h = normalize(t * (sinTheta * cp) + b * (sinTheta * sp) +
                     n * cosTheta);
  if (dot(h, v) < 0.0) h = - h;
  float3 l = reflect(- v, h);
  float nh = max(dot(n, h), 0.0), vh = max(dot(v, h), 1.0e-6);
  pdf = swPtGgxD(nh, dot(h, t), dot(h, b), rough, anisotropy) * nh /
        max(4.0 * vh, 1.0e-6);
  return normalize(l);
}

float swPtGgxPdf(float3 n, float3 v, float3 l, float rough, float anisotropy,
                 float rotation) {
  if (dot(n, l) <= 0.0) return 0.0;
  float3 h = normalize(v + l), t, b; swPtBasis(n, rotation, t, b);
  return swPtGgxD(max(dot(n, h), 0.0), dot(h, t), dot(h, b), rough,
                  anisotropy) * max(dot(n, h), 0.0) /
         max(4.0 * max(dot(v, h), 1.0e-6), 1.0e-6);
}

float3 swPtFresnel(float vh, float3 f0) {
  return f0 + (float3(1.0) - f0) * pow(1.0 - clamp(vh, 0.0, 1.0), 5.0);
}

float swPtFresnelDielectric(float cosThetaI, float etaI, float etaT) {
  float ci = clamp(abs(cosThetaI), 0.0, 1.0);
  float eta = etaI / max(etaT, 1.0e-6);
  float sinThetaT2 = eta * eta * max(0.0, 1.0 - ci * ci);
  if (sinThetaT2 >= 1.0) return 1.0;
  float ct = sqrt(max(0.0, 1.0 - sinThetaT2));
  float rs = (etaI * ci - etaT * ct) /
             max(etaI * ci + etaT * ct, 1.0e-6);
  float rp = (etaT * ci - etaI * ct) /
             max(etaT * ci + etaI * ct, 1.0e-6);
  return 0.5 * (rs * rs + rp * rp);
}

float swPtPower(float a, float b) {
  float aa = a * a, bb = b * b;
  return aa / max(aa + bb, 1.0e-20);
}

float swPtLum(float3 c) { return max(dot(c, float3(0.2126, 0.7152, 0.0722)), 0.0); }

float swPtSpectralIor(float iorD, float abbe, float dispersion, int channel) {
  if (dispersion <= 0.0 || abbe <= 0.0) return iorD;
  const float lc = 0.6562725, ld = 0.5875618, lf = 0.4861327;
  float delta = (iorD - 1.0) / max(abbe, 1.0) * dispersion;
  float ic = 1.0 / (lc * lc), id = 1.0 / (ld * ld);
  float iff = 1.0 / (lf * lf);
  float B = delta / max(iff - ic, 1.0e-6), A = iorD - B * id;
  float lambda = channel == 0 ? lc : (channel == 1 ? ld : lf);
  return max(A + B / (lambda * lambda), 1.0001);
}

float3 swPtEnvironment(float3 d, bool cameraRay) {
  return swDomeBackground(d, srgbToLinear(pc.clearColor.rgb), cameraRay);
}

float3 swPtEnvironmentCellDirection(int cell, float2 jitter) {
  int zCell = cell / 8, phiCell = cell - zCell * 8;
  float z = - 1.0 + 2.0 * (float(zCell) + jitter.y) / 4.0;
  float phi = 6.28318530718 * (float(phiCell) + jitter.x) / 8.0;
  float r = sqrt(max(0.0, 1.0 - z * z));
  return float3(r * cos(phi), r * sin(phi), z);
}

float swPtEnvironmentCellWeight(int cell) {
  return max(swPtLum(swPtEnvironment(
      swPtEnvironmentCellDirection(cell, float2(0.5)), false)), 1.0e-6);
}

float3 swPtSampleEnvironment(inout uint seed, out float pdf) {
  float total = 0.0; int selected = 0;
  [loop] for (int cell = 0; cell < 32; ++ cell) {
    float w = swPtEnvironmentCellWeight(cell); total += w;
    if (swRandom(seed) < w / total) selected = cell;
  }
  pdf = swPtEnvironmentCellWeight(selected) / max(total, 1.0e-20) *
        2.5464790894703255;
  return swPtEnvironmentCellDirection(selected,
                                      float2(swRandom(seed), swRandom(seed)));
}

float swPtEnvironmentPdf(float3 direction) {
  direction = normalize(direction);
  float phi = atan2(direction.y, direction.x);
  if (phi < 0.0) phi += 6.28318530718;
  int px = min(int(phi * (8.0 / 6.28318530718)), 7);
  int pz = clamp(int( (direction.z + 1.0) * 2.0), 0, 3);
  int selected = pz * 8 + px; float total = 0.0;
  [loop] for (int cell = 0; cell < 32; ++ cell)
    total += swPtEnvironmentCellWeight(cell);
  return swPtEnvironmentCellWeight(selected) / max(total, 1.0e-20) *
         2.5464790894703255;
}

float3 swPtUniformSphere(inout uint seed) {
  float z = 1.0 - 2.0 * swRandom(seed);
  float a = 6.28318530718 * swRandom(seed);
  float r = sqrt(max(0.0, 1.0 - z * z));
  return float3(r * cos(a), r * sin(a), z);
}

float3 swPtHg(float3 forward, float g, inout uint seed) {
  g = clamp(g, - 0.95, 0.95);
  float u = swRandom(seed), ct;
  if (abs(g) < 1.0e-3) ct = 1.0 - 2.0 * u;
  else { float q = (1.0 - g * g) / (1.0 - g + 2.0 * g * u);
         ct = (1.0 + g * g - q * q) / (2.0 * g); }
  ct = clamp(ct, - 1.0, 1.0);
  float a = 6.28318530718 * swRandom(seed);
  float st = sqrt(max(0.0, 1.0 - ct * ct));
  float3 t, b; swPtBasis(normalize(forward), 0.0, t, b);
  return normalize(t * (st * cos(a)) + b * (st * sin(a)) +
                   normalize(forward) * ct);
}



float3 ptFresnelBase(float c, float3 f0, float specW, float metal) {
  float f90 = 1.0 + (clamp(specW, 0.0, 1.0) - 1.0) * (1.0 - clamp(metal, 0.0, 1.0));
  float q = pow(1.0 - clamp(c, 0.0, 1.0), 5.0);
  return f0 + (float3(f90) - f0) * q;
}






float3 swPtFresnelF82(float c, float3 f0, float3 tint) {
  float x = clamp(c, 0.0, 1.0), om = 1.0 - x, p = pow(om, 5.0), dip = x * p * om;
  return f0 + (float3(1.0) - f0) * p -
         (f0 + (float3(1.0) - f0) * 0.4626644) * (float3(1.0) - tint) * 17.6513846 * dip;
}
float3 swPtFresnelOpenPbr(float c, float3 f0, SwPtSurface s) {
  if (s.thinFilmWeight > 0.0 && s.thinFilmThickness > 0.0)
    return ptFresnelBase(c, f0, s.specularWeight, s.metallic);
  float r = (s.ior - 1.0) / (s.ior + 1.0);
  float fd = clamp(r * r * max(s.specularWeight, 0.0), 0.0, 0.99999), rt = sqrt(fd);
  float fdi = rt > 1.0e-6 ? swPtFresnelDielectric(c, 1.0, (1.0 + rt) / (1.0 - rt)) : 0.0;
  float mt = clamp(s.metallic, 0.0, 1.0);
  float3 fm = swPtFresnelF82(c, s.base, s.specularColor);
  return lerp(s.specularColor * fdi, fm, mt);
}



float3 ptCoatComp(float nv, float rough, float3 f0, out float3 albedo) {
  float x = clamp(nv, 0.0, 1.0), y = max(rough * rough, 0.002), x2 = x * x, y2 = y * y;
  float r0 = .1003 - .6303 * x + 9.748 * y - 2.038 * x * y + 29.34 * x2 - 8.245 * y2 - 26.44 * x2 * y + 19.99 * x * y2 - 5.448 * x2 * y2;
  float r1 = .9345 - 2.323 * x + 2.229 * y - 3.748 * x * y + 1.424 * x2 - .7684 * y2 + 1.436 * x2 * y + .2913 * x * y2 + .6286 * x2 * y2;
  float r2 = 1. - 1.765 * x + 8.263 * y + 11.53 * x * y + 28.96 * x2 - 7.507 * y2 - 36.11 * x2 * y + 15.86 * x * y2 + 33.37 * x2 * y2;
  float r3 = 1. + .2281 * x + 15.94 * y - 55.83 * x * y + 13.08 * x2 + 41.26 * y2 + 54.9 * x2 * y + 300.2 * x * y2 - 285.1 * x2 * y2;
  float a = clamp(r0 / r2, 0.0, 1.0), b = clamp(r1 / r3, 0.0, 1.0), ess = a + b;
  if (! (ess > 1.0e-4)) { albedo = f0 + (float3(1.0) - f0) * pow(1.0 - x, 5.0); return float3(1.0); }
  float3 comp = float3(1.0) + (f0 + (float3(1.0) - f0) / 21.0) * ( (1.0 - ess) / ess);
  albedo = (a * f0 + float3(b)) * comp;
  return comp;
}
float3 swPtEvaluateReflection(SwPtSurface s, float3 v, float3 l,
    float3 diffuseC, float3 f0, float3 sheenC, float3 coatF0,
    float diffuseP, float glossyP, float coatP, out float pdf) {
  float nl = max(dot(s.n, l), 0.0), nv = max(dot(s.n, v), 1.0e-6);
  if (nl <= 0.0) { pdf = 0.0; return float3(0.0); }
  float3 h = normalize(v + l), t, b;
  swPtBasis(s.n, s.anisotropyRotation, t, b);
  float nh = max(dot(s.n, h), 0.0), vh = max(dot(v, h), 0.0);
  float3 F = swPtFresnelOpenPbr(vh, f0, s);
  float glossy = swPtGgxD(nh, dot(h, t), dot(h, b), s.roughness,
                           s.anisotropy) *
                 swPtGgxG1(s.n, v, t, b, s.roughness, s.anisotropy) *
                 swPtGgxG1(s.n, l, t, b, s.roughness, s.anisotropy) /
                 max(4.0 * nv * nl, 1.0e-6);
  float3 ch = normalize(v + l), ct, cb;
  swPtBasis(s.coatN, s.coatRotation, ct, cb);
  float cnl = max(dot(s.coatN, l), 0.0), cnv = max(dot(s.coatN, v), 1.0e-6);
  float cnh = max(dot(s.coatN, ch), 0.0), cvh = max(dot(v, ch), 0.0);
  float3 coatAlb; float3 coatComp = ptCoatComp(cnv, s.coatRoughness, coatF0, coatAlb);
  float3 coat = cnl > 0.0 ? swPtFresnel(cvh, coatF0) * coatComp * s.coatWeight *
      swPtGgxD(cnh, dot(ch, ct), dot(ch, cb), s.coatRoughness,
               s.coatAnisotropy) *
      swPtGgxG1(s.coatN, v, ct, cb, s.coatRoughness, s.coatAnisotropy) *
      swPtGgxG1(s.coatN, l, ct, cb, s.coatRoughness, s.coatAnisotropy) /
      max(4.0 * cnv * cnl, 1.0e-6) : float3(0.0);
  float3 sheen = sheenC * (0.5 + 0.5 * s.sheenRoughness) *
               pow(1.0 - nl, 5.0) / 3.14159265359;
  pdf = diffuseP * nl / 3.14159265359 +
        glossyP * swPtGgxPdf(s.n, v, l, s.roughness, s.anisotropy,
                             s.anisotropyRotation) +
        coatP * swPtGgxPdf(s.coatN, v, l, s.coatRoughness,
                           s.coatAnisotropy, s.coatRotation);




  float3 Fv = swPtFresnelOpenPbr(nv, f0, s);
  float sheenAlb = (0.5 + 0.5 * s.sheenRoughness) / 21.0;
  float3 sheenAtt = float3(1.0) - min(sheenC * sheenAlb, float3(1.0));
  float3 base = (float3(1.0) - Fv) * sheenAtt * diffuseC / 3.14159265359 +
              sheen + F * glossy * ptGgxEnergyComp(nv, s.roughness, f0, s.metallic);
  float3 coatFv = coatAlb * s.coatWeight;
  return base * (float3(1.0) - coatFv) * s.coatDark + coat;
}

float3 swPtVisibility(SwPtSurface s, float3 direction, float maxT,
                    uint lightIndex, int flags) {
  if (gsChunkCount() > 0u) {
    int splat;
    traceCyclesSplats(s.p + s.n * 1e-4, direction, maxT,
                      swHash(pc.sampleIndex ^ lightIndex), splat);
    if (splat >= 0) return float3(0.0);
  }
  float cursor = 1.0e-4;
  float3 visibility = float3(1.0);
  [loop] for (int pass = 0; pass < 32; ++ pass) {
    int ii, tri; float2 bc; bool front; float t;
    if (! traceClosestSWRange(s.p + s.ng * 1.0e-4, direction, cursor,
                             maxT, ii, tri, bc, front, t)) return visibility;
    bool linked = lightIndex < 32u
        ? (insts[ii].shadowLightMask & (1u << lightIndex)) != 0u
        : (flags & (1 << 6)) != 0;
    cursor = t + 1.0e-4;
    if (! linked) continue;
    float mode = 0.0;
    float alpha = swOpacityAtHit(ii, tri, bc, mode);
    if (mode > 0.5 && mode < 1.5 && alpha <= 0.0) continue;


    if (mode > 1.5 && lightIndex == 32u) return float3(0.0);
    if (mode > 1.5) {
      int mid = swPtMaterial(tri, front);
      float transmission = mid >= 0
          ? clamp(lrtRows[ (mid) * 20u + (2u)].w, 0.0, 1.0) : 0.0;
      float ior = mid >= 0 ? max(lrtRows[ (mid) * 20u + (10u)].w, 1.0) : 1.0;
      float authoredOpacity = mid >= 0
          ? (lrtRows[ (mid) * 20u + (12u)].w > 0.5 ? lrtRows[ (mid) * 20u + (9u)].w : matRows[ (mid) * 3u + (0u)].a)
          : 1.0;
      if (ior > 1.01 && authoredOpacity < 0.999)
        transmission = max(transmission, 1.0 - alpha);



      if (transmission > 1.0e-3) return float3(0.0);
      float3 tint = mid >= 0 ? max(lrtRows[ (mid) * 20u + (2u)].rgb, float3(0.0)) : float3(1.0);
      float f0 = pow( (ior - 1.0) / max(ior + 1.0, 1.0e-5), 2.0);
      visibility *= lerp(float3(1.0 - alpha), tint * (1.0 - f0), transmission);
      if (max(max(visibility.r, visibility.g), visibility.b) < 1.0e-3)
        return float3(0.0);
      continue;
    }
    return float3(0.0);
  }
  return float3(0.0);
}

float3 swPtSampleDirectMis(SwPtSurface s, int iid, float3 v, inout uint seed,
                         bool allowDefer, out bool deferred, out float3 deferredDir,
                         out float deferredLightPdf, out float eligibleOut) {
  deferred = false; deferredDir = float3(0.0, 0.0, 1.0);
  deferredLightPdf = 0.0; eligibleOut = 0.0;
  uint count = uint(bufLen(lightRows)) / 20u;
  float totalPower = 0.0; uint selected = 0u;
  for (uint li = 0u; li < count; ++ li) {
    int type = int(lightRows[li * 20u].x + 0.5);
    if (type < 0 || type > 8) continue;
    int flags = int(lightRows[li * 20u].y + 0.5);
    bool linked = li < 32u
        ? (insts[iid].directLightMask & (1u << li)) != 0u
        : (flags & (1 << 5)) != 0;
    float area = max(lightRows[li * 20u + 5u].w, 1.0);
    float power = swPtLum(lightRows[li * 20u + 3u].rgb) * area;
    if (type != 6 && linked && power > 1.0e-8) {
      totalPower += power;
      if (swRandom(seed) < power / totalPower) selected = li;
    }
  }
  if (totalPower <= 0.0) return float3(0.0);
  eligibleOut = totalPower;
  uint li = selected;
  int type = int(lightRows[li * 20u].x + 0.5);
  if (type < 0 || type > 8) return float3(0.0);
  int flags = int(lightRows[li * 20u].y + 0.5);
  float area = max(lightRows[li * 20u + 5u].w, 1.0);
  float selectPdf = swPtLum(lightRows[li * 20u + 3u].rgb) * area /
                    totalPower;
  float3 L, emitterN = float3(0.0), emission = lightRows[li * 20u + 3u].rgb;
  float geometryArea = 0.0;
  float maxT = 1.0e30, attenuation = 1.0, emitterCos = 1.0;
  if (type == 5) {
    float4 axisAngle = lightRows[li * 20u + 2u];
    L = - normalize(axisAngle.xyz);
    float limit = cos(radians(clamp(axisAngle.w, 0.0, 360.0) * 0.5));
    if (limit < 1.0) {
      float3 t, b;
      swPtBasis(L, 0.0, t, b);
      float z = lerp(1.0, limit, swRandom(seed)), phi = 6.28318530718 * swRandom(seed);
      float r = sqrt(max(0.0, 1.0 - z * z));
      L = L * z + r * (t * cos(phi) + b * sin(phi));
      attenuation = limit >= 0.0 ? 2.0 / (1.0 + limit)
                                : 2.0 * (1.0 - limit) / (1.0 + limit * limit);
    }
  } else {
    float3 lightP;
    if (type == 7) {
      if (! swSampleGeometryLight(li, seed, lightP, emitterN, emission,
                                 geometryArea))
        return float3(0.0);
    } else lightP = swSampleLightPosition(li, type == 8 ? 3 : type, seed);
    float3 delta = lightP - s.p;
    float d2 = max(dot(delta, delta), 1.0e-6);
    maxT = sqrt(d2); L = delta / maxT; attenuation = 1.0 / d2;
    if (type == 7) emitterCos = max(dot(emitterN, - L), 0.0);
    else if (type == 1)
      emitterCos = max(dot(normalize(lightP - lightRows[li * 20u + 1u].xyz), - L), 0.0);
    else if (type == 2 || type == 3)
      emitterCos = max(dot(normalize(lightRows[li * 20u + 2u].xyz), - L), 0.0);
    else if (type == 8)
      emitterCos = abs(dot(normalize(lightRows[li * 20u + 12u].xyz), - L));
    else if (type == 4) {
      float3 axis = normalize(lightRows[li * 20u + 10u].xyz);
      float3 q = lightP - lightRows[li * 20u + 1u].xyz;
      emitterCos = max(dot(normalize(q - axis * dot(q, axis)), - L), 0.0);
    }
    if (type == 8) {
      float3 env = swDomeRadiance(- L);
      if (dot(env, env) > 1.0e-10) emission = env;
    }
  }
  float nl = max(dot(s.n, L), 0.0);
  if (nl <= 0.0 || dot(s.ng, L) <= 0.0 || emitterCos <= 0.0) return float3(0.0);
  float shape = 1.0;
  if ( (flags & 4) != 0 && type != 5) {
    float cc = dot(normalize(lightRows[li * 20u + 2u].xyz), - L);
    float angle = clamp(lightRows[li * 20u + 6u].x, 0.0, 180.0);
    float softness = clamp(lightRows[li * 20u + 6u].y, 0.0, 1.0);
    float outer = cos(radians(angle));
    float inner = cos(radians(angle * (1.0 - softness)));
    shape = smoothstep(outer, max(inner, outer + 1.0e-5), cc) *
            pow(max(cc, 0.0), max(lightRows[li * 20u + 6u].z, 0.0));
  }
  shape *= swIesFactor(li, - L);
  if (shape <= 0.0) return float3(0.0);
  float3 visibility = (flags & 2) != 0
      ? swPtVisibility(s, L, max(maxT - 2.0e-4, 1.0e-4), li, flags)
      : float3(1.0);
  if (max(max(visibility.r, visibility.g), visibility.b) < 1.0e-4)
    return float3(0.0);
  float r = (s.ior - 1.0) / (s.ior + 1.0);
  float3 f0 = lerp(s.specularColor * (r * r * s.specularWeight), s.base, s.metallic);
  f0 = swApplyThinFilm(f0, max(dot(s.n, v), 0.0), s.thinFilmWeight,
                       s.thinFilmThickness, s.thinFilmIor);
  float3 diffuseC = s.base * (1.0 - s.metallic) * (1.0 - s.transmission) *
                  (1.0 - s.subsurface);
  float3 sheenC = s.sheenColor * s.sheenWeight * (1.0 - s.metallic) *
                (1.0 - s.transmission);
  float cr = (s.coatIor - 1.0) / (s.coatIor + 1.0);
  float3 coatF0 = s.coatColor * cr * cr;
  float ignored = 0.0;
  float3 brdf = swPtEvaluateReflection(s, v, L, diffuseC, f0, sheenC,
                                     coatF0, 0.0, 0.0, 0.0, ignored);
  float areaFactor = type == 7 ? geometryArea
      : (type >= 1 && type <= 4
          ? max(lightRows[li * 20u + 5u].w, 1.0e-7) : 1.0);
  float3 contribution = visibility * brdf * emission *
      (attenuation * areaFactor * emitterCos * shape * nl / max(selectPdf, 1.0e-8));



  if (allowDefer && (type == 2 || type == 3)) {
    deferred = true;
    deferredDir = L;
    deferredLightPdf = selectPdf /
        (max(attenuation, 1.0e-30) * areaFactor * max(emitterCos, 1.0e-6));
  }
  return contribution;
}

float3 swPtSampleDirect(SwPtSurface s, int iid, float3 v, inout uint seed) {
  bool deferred; float3 dir; float lightPdf, eligible;
  return swPtSampleDirectMis(s, iid, v, seed, false, deferred, dir, lightPdf, eligible);
}



bool swPtDeltaAreaLight(float3 origin, float3 direction, float maxT, uint lightMask,
                        out float3 emission, out float lightT, out int lightIndex) {
  bool found = false;
  lightIndex = - 1;
  emission = float3(0.0);
  lightT = maxT;
  uint count = uint(bufLen(lightRows)) / 20u;
  for (uint li = 0u; li < count; ++ li) {
    int type = int(lightRows[li * 20u].x + 0.5);
    int flags = int(lightRows[li * 20u].y + 0.5);
    bool linked = li < 32u ? (lightMask & (1u << li)) != 0u
                           : (flags & (1 << 5)) != 0;
    if ( (type != 2 && type != 3) || ! linked) continue;
    float3 normal = normalize(lightRows[li * 20u + 2u].xyz);
    float denominator = dot(direction, normal);
    if (denominator >= - 1.0e-6) continue;
    float3 center = lightRows[li * 20u + 1u].xyz;
    float t = dot(center - origin, normal) / denominator;
    if (t <= 1.0e-4 || t >= maxT) continue;
    float3 offset = origin + t * direction - center;
    float x = dot(offset, normalize(lightRows[li * 20u + 10u].xyz));
    float y = dot(offset, normalize(lightRows[li * 20u + 11u].xyz));
    float4 dimensions = lightRows[li * 20u + 5u];
    float radius = lightRows[li * 20u + 1u].w;
    bool inside = type == 2 ? x * x + y * y <= radius * radius
                            : abs(x) <= dimensions.x * 0.5 &&
                              abs(y) <= dimensions.y * 0.5;
    if (! inside) continue;
    float shape = 1.0;
    if ( (flags & 4) != 0) {
      float coneCos = dot(normal, - direction);
      float angle = clamp(lightRows[li * 20u + 6u].x, 0.0, 180.0);
      float softness = clamp(lightRows[li * 20u + 6u].y, 0.0, 1.0);
      float outer = cos(radians(angle));
      float inner = cos(radians(angle * (1.0 - softness)));
      shape = smoothstep(outer, max(inner, outer + 1.0e-5), coneCos) *
              pow(max(coneCos, 0.0), max(lightRows[li * 20u + 6u].z, 0.0));
    }
    shape *= swIesFactor(li, - direction);
    maxT = t;
    lightT = t;
    emission = max(lightRows[li * 20u + 3u].rgb, float3(0.0)) * shape;
    lightIndex = int(li);
    found = true;
  }
  return found;
}



float3 swPtLambertDirect(SwPtSurface sx, float3 n, float3 ng, int iid, inout uint seed) {
  sx.n = n; sx.ng = ng; sx.coatN = n;
  sx.base = float3(1.0); sx.metallic = 0.0; sx.transmission = 0.0;
  sx.subsurface = 0.0; sx.specularWeight = 0.0; sx.coatWeight = 0.0;
  sx.sheenWeight = 0.0; sx.thinFilmWeight = 0.0; sx.coatDark = float3(1.0);
  return swPtSampleDirect(sx, iid, n, seed);
}

float3 swProductionPath(float3 ro, float3 rd, uint seed, uint maxDepth,
                      uint rrDepth, uint maxSubsurfaceEvents) {
  float3 result = float3(0.0), throughput = float3(1.0);
  bool inSubsurface = false, previousDelta = true;


  bool lambertVertex = false;
  uint previousLightMask = 0xffffffffu;
  float3 sigma = float3(0.0), scatterAlbedo = float3(1.0);
  float3 walkW = float3(1.0), walkColor = float3(1.0);
  float scatterG = 0.0, previousBsdfPdf = 0.0, previousEligiblePower = 0.0;
  uint subsurfaceEvents = 0u;
  uint transparentEvents = 0u;
  float mediumIor[8]; float3 mediumSigma[8]; float3 mediumEmission[8];
  int mediumInstance[8]; int mediumDepth = 0, heroChannel = - 1;
  for (int level = 0; level < 8; ++ level) {
    mediumIor[level] = 1.0; mediumSigma[level] = float3(0.0);
    mediumEmission[level] = float3(0.0); mediumInstance[level] = - 1;
  }
  [loop] for (uint bounce = 0u; bounce < maxDepth; ++ bounce) {
    int iid, tri; float2 bc; bool front; float hitT;
    bool meshHit = swTraceAccepted(ro, rd, 1.0e-4, 1.0e30, iid, tri, bc, front, hitT);
    float segmentT = meshHit ? hitT : 1.0e30;
    int splat = - 1;
    if (! inSubsurface && gsChunkCount() > 0u)
      segmentT = traceCyclesSplats(ro, rd, segmentT, seed ^ bounce, splat);

    float3 lightEmission;
    float lightT;
    int lightIndex;
    bool lightHit = bounce > 0u && previousDelta && ! lambertVertex &&
        ! inSubsurface && swPtDeltaAreaLight(ro, rd, segmentT, previousLightMask,
                                           lightEmission, lightT, lightIndex);
    if (! lightHit && bounce > 0u && ! previousDelta && ! lambertVertex &&
        ! inSubsurface && mediumDepth == 0 && previousEligiblePower > 0.0 &&
        previousBsdfPdf > 0.0 &&
        swPtDeltaAreaLight(ro, rd, segmentT, previousLightMask, lightEmission,
                           lightT, lightIndex) && lightIndex >= 0) {



      uint hl = uint(lightIndex);
      float area = lightRows[hl * 20u + 5u].w;
      float cosE = max(- dot(rd, normalize(lightRows[hl * 20u + 2u].xyz)), 1.0e-6);
      float selectPdf = swPtLum(lightRows[hl * 20u + 3u].rgb) * max(area, 1.0) /
                        previousEligiblePower;
      float lightPdf = selectPdf * lightT * lightT / (max(area, 1.0e-7) * cosE);
      result += throughput * lightEmission * swPtPower(previousBsdfPdf, lightPdf);
    }
    if (! inSubsurface && mediumDepth > 0 && (lightHit || meshHit || splat >= 0)) {
      float distance = lightHit ? lightT : segmentT;
      float3 ms = mediumSigma[mediumDepth];
      float3 tr = exp(- ms * distance);
      float3 integral = float3(
          ms.x > 1.0e-6 ? (1.0 - tr.x) / ms.x : distance,
          ms.y > 1.0e-6 ? (1.0 - tr.y) / ms.y : distance,
          ms.z > 1.0e-6 ? (1.0 - tr.z) / ms.z : distance);
      result += throughput * mediumEmission[mediumDepth] * integral;
      throughput *= tr;
    }
    if (lightHit) {
      result += throughput * lightEmission;

      if (mediumDepth > 0) break;
    }
    if (splat >= 0) {
      result += throughput * cyclesSplatRadiance(splat, rd);
      break;
    }
    if (! meshHit) {
      if (! inSubsurface) {
        float envPdf = swPtEnvironmentPdf(rd);
        result += throughput * swPtEnvironment(rd, bounce == 0u) *
                  (previousDelta ? 1.0 : swPtPower(previousBsdfPdf, envPdf));
      }
      break;
    }
    swGeomPropTri = tri;
    swGeomPropBc = bc;
    if (! inSubsurface && transparentEvents < 16u) {
      int alphaMid = triMat[tri];
      float alphaMode = alphaMid >= 0
          ? matRows[ (alphaMid) * 3u + (1u)].z
          : (insts[iid].tint.a < 1.0 ? 2.0 : 0.0);
      if (alphaMode > 1.5) {
        float opacity = swOpacityAtHit(iid, tri, bc, alphaMode);
        float explicitTransmission = alphaMid >= 0
            ? clamp(lrtRows[ (alphaMid) * 20u + (2u)].w, 0.0, 1.0) : 0.0;
        float materialIor = alphaMid >= 0
            ? max(lrtRows[ (alphaMid) * 20u + (10u)].w, 1.0) : 1.0;
        float authoredOpacity = alphaMid >= 0
            ? (lrtRows[ (alphaMid) * 20u + (12u)].w > 0.5
                   ? lrtRows[ (alphaMid) * 20u + (9u)].w : matRows[ (alphaMid) * 3u + (0u)].a)
            : 1.0;
        bool dielectricBlend = explicitTransmission > 1.0e-4 ||
                               (materialIor > 1.01 &&
                                authoredOpacity < 0.999);
        if (! dielectricBlend && opacity < 1.0 && swRandom(seed) >= opacity) {
          ro += rd * (hitT + 1.0e-4);
          ++ transparentEvents;
          bounce = bounce == 0u ? 0xffffffffu : bounce - 1u;
          continue;
        }
      }
    }



    if (inSubsurface) {
      float3 act = float3((sigma > float3(0.0)));
      float wsum = dot(walkW, act);
      if (! (wsum > 0.0)) break;
      float up = swRandom(seed) * wsum, stk;
      if (act.x > 0.0 && up < walkW.x) stk = sigma.x;
      else {
        if (act.x > 0.0) up -= walkW.x;
        stk = (act.y > 0.0 && (up < walkW.y || act.z <= 0.0)) ? sigma.y : sigma.z;
      }
      float flight = - log(max(1.0e-7, 1.0 - swRandom(seed))) / max(stk, 1.0e-5);
      bool capped = flight < hitT && subsurfaceEvents >= maxSubsurfaceEvents;
      bool scatter = flight < hitT && ! capped;
      if (! capped) {
        float d = scatter ? flight : hitT;
        float3 e = exp(- sigma * d);
        if (scatter) e *= sigma;
        float den = dot(walkW * e, act) / wsum;
        if (! (den > 0.0)) break;
        float3 g = scatter ? scatterAlbedo * e : e;
        walkW = lerp(walkW, walkW * g / den, act);
      }
      if (scatter) {
        ro += rd * flight; rd = swPtHg(rd, scatterG, seed);
        ++ subsurfaceEvents; -- bounce; continue;
      }
      throughput *= lerp(walkColor, walkW, act);
      inSubsurface = false;
      if (! meshHit) break;
      {


        SwPtSurface sx; swResolvePtSurface(iid, tri, bc, front, - rd, sx);
        float3 no = dot(sx.ng, rd) > 0.0 ? sx.ng : - sx.ng;
        sx.p = ro + rd * hitT;
        result += throughput * swPtLambertDirect(sx, no, no, iid, seed);
        lambertVertex = true;
        ro = sx.p + no * 1.0e-4; rd = swPtCosine(no, seed);
      }
      continue;
    }
    SwPtSurface s; swResolvePtSurface(iid, tri, bc, front, - rd, s);
    result += throughput * s.emission;
    bool dielectricDelta = s.transmission > 0.999 && s.metallic < 0.001 &&
                           s.roughness <= 0.021 && s.coatWeight <= 0.0;
    bool neeMisPending = false; float3 neeMisDir; float neeMisLightPdf = 0.0;
    float3 neeMisC = float3(0.0);
    previousEligiblePower = 0.0;
    if (! dielectricDelta) {
      bool allowDefer = bounce + 1u < maxDepth && mediumDepth == 0;
      float3 direct = swPtSampleDirectMis(s, iid, - rd, seed, allowDefer, neeMisPending,
                                        neeMisDir, neeMisLightPdf,
                                        previousEligiblePower);
      if (neeMisPending) neeMisC = throughput * direct;
      else result += throughput * direct;
    }
    lambertVertex = false;
    previousLightMask = insts[iid].directLightMask;
    float fr = (s.ior - 1.0) / (s.ior + 1.0);
    float3 f0 = lerp(s.specularColor * (fr * fr * s.specularWeight), s.base, s.metallic);
    f0 = swApplyThinFilm(f0, max(dot(s.n, - rd), 0.0), s.thinFilmWeight,
                         s.thinFilmThickness, s.thinFilmIor);
    float3 diffuseC = s.base * (1.0 - s.metallic) * (1.0 - s.transmission) *
                    (1.0 - s.subsurface);
    float3 sheenC = s.sheenColor * s.sheenWeight * (1.0 - s.metallic) *
                  (1.0 - s.transmission);
    float3 interfaceTransmission = s.transmissionDepth > 0.0
        ? float3(1.0) : s.transmissionColor;
    float3 transmissionC = interfaceTransmission * s.transmission *
                         (1.0 - s.metallic);
    bool boundaryExiting =
        (mediumDepth > 0 && mediumInstance[mediumDepth] == iid) ||
        (! front && mediumDepth == 0);
    float interfaceEtaI = boundaryExiting && mediumDepth == 0
        ? s.ior : mediumIor[mediumDepth];
    float interfaceEtaT = boundaryExiting
        ? mediumIor[max(mediumDepth - 1, 0)] : s.ior;
    float interfaceFr = swPtFresnelDielectric(
        max(dot(s.n, - rd), 0.0), interfaceEtaI, interfaceEtaT);
    float3 interfaceF = clamp(f0 * (interfaceFr / max(fr * fr, 1.0e-6)),
                            float3(0.0), float3(1.0));
    transmissionC *= float3(1.0) - interfaceF;
    float entry = (subsurfaceEvents < maxSubsurfaceEvents ? s.subsurface : 0.0) *
                  (1.0 - s.metallic) * (1.0 - s.transmission);

    float3 subsurfaceC =
        (float3(1.0) - swPtFresnelOpenPbr(max(dot(s.n, - rd), 0.0), f0, s)) * entry;
    float cr = (s.coatIor - 1.0) / (s.coatIor + 1.0);
    float3 coatF0 = s.coatColor * cr * cr;
    float3 coatC = coatF0 * s.coatWeight;
    float wd = swPtLum(diffuseC) + swPtLum(sheenC);
    float wt = swPtLum(transmissionC), ws = swPtLum(subsurfaceC);
    float wg = swPtLum(dielectricDelta ? interfaceF : f0);
    float wc = swPtLum(coatC);
    float sum = wd + wt + ws + wg + wc;
    if (sum <= 1.0e-7) { if (neeMisPending) result += neeMisC; break; }
    float pd = wd / sum, pg = dielectricDelta ? 0.0 : wg / sum, pcg = wc / sum;
    if (neeMisPending) {

      float bsdfPdf = 0.0;
      swPtEvaluateReflection(s, - rd, neeMisDir, diffuseC, f0, sheenC, coatF0,
                             pd, pg, pcg, bsdfPdf);
      result += neeMisC * swPtPower(neeMisLightPdf, bsdfPdf);
    }
    float envPdf = 0.0;
    float3 envDir = swPtSampleEnvironment(seed, envPdf);
    float envNl = max(dot(s.n, envDir), 0.0);
    if (! dielectricDelta && envNl > 0.0 && dot(s.ng, envDir) > 0.0) {
      float bsdfPdf;
      float3 f = swPtEvaluateReflection(s, - rd, envDir, diffuseC, f0, sheenC,
                                      coatF0, pd, pg, pcg, bsdfPdf);
      float3 envVisibility = swPtVisibility(s, envDir, 1.0e30,
                                           32u, 1 << 6);
      if (max(max(envVisibility.r, envVisibility.g), envVisibility.b) >
          1.0e-4) {
        result += throughput * f * envNl * swPtEnvironment(envDir, false) *
                  envVisibility * (swPtPower(envPdf, bsdfPdf) / envPdf);
      }
    }
    float xi = swRandom(seed) * sum;
    float3 nextDir = float3(0.0), weight = float3(0.0);
    bool reflectionSample = false;
    if ( (xi -= wt) < 0.0) {
      float prob = wt / sum;
      if (heroChannel < 0 && s.dispersion > 0.0 && s.dispersionAbbe > 0.0) {
        heroChannel = min(int(swRandom(seed) * 3.0), 2);
        transmissionC *= heroChannel == 0 ? float3(3.0, 0.0, 0.0)
                       : heroChannel == 1 ? float3(0.0, 3.0, 0.0)
                                          : float3(0.0, 0.0, 3.0);
      }
      float materialIor = swPtSpectralIor(
          s.ior, s.dispersionAbbe, s.dispersion,
          heroChannel < 0 ? 1 : heroChannel);
      float incidentIor = boundaryExiting && mediumDepth == 0
          ? materialIor : mediumIor[mediumDepth];
      float transmittedIor = boundaryExiting
          ? mediumIor[max(mediumDepth - 1, 0)] : materialIor;
      float eta = incidentIor / transmittedIor;
      if (s.thinWalled) eta = 1.0;
      nextDir = s.thinWalled ? rd : refract(rd, s.n, eta);
      bool tir = dot(nextDir, nextDir) < 1.0e-8;
      if (tir) nextDir = reflect(rd, s.n);
      weight = transmissionC / max(prob, 1.0e-6);
      if (! tir && ! s.thinWalled) {
        if (! boundaryExiting && mediumDepth < 7) {
          ++ mediumDepth; mediumIor[mediumDepth] = materialIor;
          float3 extinction = s.volumeDensity *
              max(float3(0.0), float3(1.0) - s.volumeAlbedo);
          if (s.transmissionDepth > 0.0) {
            float depth = s.transmissionDepth;
            float3 muT = - log(clamp(s.transmissionColor, float3(1.0e-6),
                                  float3(1.0))) / depth;
            float3 muS = max(s.transmissionScatter, float3(0.0)) / depth;
            float3 muA = muT - muS;
            float minA = min(muA.x, min(muA.y, muA.z));
            if (minA < 0.0) muA -= float3(minA);
            extinction += muA + muS;
          }
          mediumSigma[mediumDepth] = extinction;
          mediumEmission[mediumDepth] = s.volumeEmission;
          mediumInstance[mediumDepth] = iid;
        } else if (boundaryExiting && mediumDepth > 0) {
          int matched = mediumDepth;
          for (int level = mediumDepth; level > 0; -- level)
            if (mediumInstance[level] == iid) { matched = level; break; }
          mediumDepth = matched - 1;
        }
      }
      previousDelta = true;
    } else if ( (xi -= ws) < 0.0) {
      float prob = ws / sum;
      weight = subsurfaceC / max(prob, 1.0e-6);
      scatterG = clamp(s.subsurfaceAnisotropy +
                           0.5 * s.subsurfaceScatterAnisotropy,
                       - 0.95, 0.95);
      float3 color = clamp(s.subsurfaceColor, float3(0.0), float3(0.999999));
      float3 similarity = float3(4.09712) + float3(4.20863) * color -
          sqrt(float3(9.59217) + float3(41.6808) * color +
               float3(17.7126) * color * color);
      float3 similarity2 = similarity * similarity;
      scatterAlbedo = clamp( (float3(1.0) - similarity2) /
          max(float3(1.0) - scatterG * similarity2, float3(1.0e-6)),
          float3(0.0), float3(0.999999));
      float rmax = max(s.subsurfaceRadius.x,
                       max(s.subsurfaceRadius.y, s.subsurfaceRadius.z));
      bool3 walked = bool3(s.subsurfaceRadius.x > 1.0e-7 && s.subsurfaceRadius.x > 1.0e-4 * rmax,
                           s.subsurfaceRadius.y > 1.0e-7 && s.subsurfaceRadius.y > 1.0e-4 * rmax,
                           s.subsurfaceRadius.z > 1.0e-7 && s.subsurfaceRadius.z > 1.0e-4 * rmax);
      sigma = lerp(float3(0.0), float3(1.0) / max(s.subsurfaceRadius, float3(1.0e-30)), float3(walked));
      walkW = float3(1.0); walkColor = s.subsurfaceColor;
      throughput *= weight; previousDelta = true; ++ subsurfaceEvents;
      {


        float3 act = float3(walked);
        float nact = act.x + act.y + act.z, qd = (3.0 - nact) / 3.0;
        if (qd > 0.0 && swRandom(seed) < qd) {
          throughput *= (float3(1.0) - act) * s.subsurfaceColor / qd;
          result += throughput * swPtLambertDirect(s, s.n, s.ng, iid, seed);
          lambertVertex = true;
          ro = s.p + s.ng * 1.0e-4; rd = swPtCosine(s.n, seed);
          continue;
        }
        throughput *= act / (1.0 - qd);
      }

      ro = s.p - s.ng * 1.0e-5; rd = swPtCosine(- s.n, seed);
      if (dot(rd, s.ng) >= 0.0) rd = swPtCosine(- s.ng, seed);
      inSubsurface = true; continue;
    } else if ( (xi -= wc) < 0.0) {
      float pdf;
      nextDir = swPtSampleGgx(s.coatN, - rd, s.coatRoughness,
                              s.coatAnisotropy, s.coatRotation, seed, pdf);
      float nl = max(dot(s.coatN, nextDir), 0.0);
      if (nl <= 0.0 || pdf <= 1.0e-8) break;
      reflectionSample = true; previousDelta = false;
    } else if ( (xi -= wg) < 0.0) {
      if (dielectricDelta) {
        nextDir = reflect(rd, s.n);
        weight = interfaceF / max(wg / sum, 1.0e-6);
        previousDelta = true;
      } else {
        float pdf;
        nextDir = swPtSampleGgx(s.n, - rd, s.roughness, s.anisotropy,
                                s.anisotropyRotation, seed, pdf);
        float nl = max(dot(s.n, nextDir), 0.0);
        if (nl <= 0.0 || pdf <= 1.0e-8) break;
        reflectionSample = true; previousDelta = false;
      }
    } else {
      nextDir = swPtCosine(s.n, seed);
      reflectionSample = true; previousDelta = false;
    }
    if (reflectionSample) {
      if (dot(s.ng, nextDir) <= 0.0) break;
      float pdf;
      float3 reflection = swPtEvaluateReflection(
          s, - rd, nextDir, diffuseC, f0, sheenC, coatF0,
          pd, pg, pcg, pdf);
      float nl = max(dot(s.n, nextDir), 0.0);
      if (pdf <= 1.0e-8 || nl <= 0.0) break;
      weight = reflection * (nl / pdf);
      previousBsdfPdf = pdf;
    } else previousBsdfPdf = 0.0;
    throughput *= max(weight, float3(0.0));
    if (any(isnan(throughput)) || any(isinf(throughput)) ||
        max(throughput.x, max(throughput.y, throughput.z)) < 1.0e-5) break;
    if (bounce + 1u >= rrDepth) {
      float survive = clamp(max(throughput.x,
                                max(throughput.y, throughput.z)), 0.05, 0.95);
      if (swRandom(seed) > survive) break;
      throughput /= survive;
    }
    ro = s.p + s.ng * sign(dot(s.ng, nextDir)) * 1.0e-4; rd = nextDir;
  }
  return max(result, float3(0.0));
}



[shader("compute")]
[numthreads(8, 8, 1)]
void main(uint3 gl_GlobalInvocationID : SV_DispatchThreadID) {
  int2 px = int2(gl_GlobalInvocationID.xy);
  int2 size = imageSizeOf(outImg);
  if (px.x >= size.x || px.y >= size.y) return;

  float3 origin, dir;
  swRayForPixel(px, size, origin, dir);















  uint gsSeed = swHash(uint(px.x) + uint(px.y) * uint(size.x) + pc.sampleIndex * 26699u);
  g_gsTime = float(gsSeed >> 8) / 16777216.0;
  if ( (pc.accumEnabled & 2u) != 0u) {
    float center = float( (pc.accumEnabled >> 2u) & 32767u) / 32767.0;
    float width = float(pc.accumEnabled >> 17u) / 32767.0;
    g_gsTime = clamp(center + width * (g_gsTime - 0.5), 0.0, 1.0);
  }
  float3 bgc = srgbToLinear(pc.clearColor.rgb);
  bgc = swDomeBackground(dir, bgc, true);
  float3 outc = bgc;


  {
    uint seed = swHash(uint(max(px.x, 0)) * 1973u ^
                       uint(max(px.y, 0)) * 9277u ^
                       (pc.sampleIndex + 1u) * 26699u ^
                       ( (pc.pathParams >> 16u) & 0x7fu));
    uint depth = max(pc.pathParams & 0xffu, 1u);
    uint rrDepth = min( (pc.pathParams >> 8u) & 0xffu, depth);
    uint sssEvents = max( (pc.pathParams >> 23u) & 0xffu, 1u);
    outc = swProductionPath(origin, dir, seed, depth, rrDepth, sssEvents);
    if ( (pc.accumEnabled & 1u) != 0u) {
      float4 sum = accumImg[px];
      sum.rgb = pc.sampleIndex == 0u ? outc : sum.rgb + outc;
      sum.a = 1.0;
      accumImg[px] = sum;
      outc = sum.rgb / float(pc.sampleIndex + 1u);
    }
    outImg[px] = float4(linearToSrgb(outc), 1.0);
    return;
  }






































































































































































































































































































































































































































































































































































































































































































































































}

