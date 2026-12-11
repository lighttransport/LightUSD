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























  int hitInst = - 1, hitTri = - 1; float2 hitBc = float2(0.0); bool hitFront = true;
  float hitT = 0.0;
  bool haveHit = false;
  float primaryCursor = 1e-4;


  [loop] for (int pass = 0; pass < 32; ++ pass) {
    int candidateInst, candidateTri; float2 candidateBc; bool candidateFront;
    float candidateT;
    if (! traceClosestSWRange(origin, dir, primaryCursor, 1e30,
                             candidateInst, candidateTri, candidateBc,
                             candidateFront, candidateT)) break;
    float candidateMode = 0.0;
    float candidateAlpha = swOpacityAtHit(candidateInst, candidateTri,
                                          candidateBc, candidateMode);
    primaryCursor = candidateT + 1e-3;
    if (candidateMode > 0.5 && candidateMode < 1.5 && candidateAlpha <= 0.0)
      continue;
    hitInst = candidateInst;
    hitTri = candidateTri;
    hitBc = candidateBc;
    hitFront = candidateFront;
    hitT = candidateT;
    haveHit = true;
    break;
  }
  if (gsChunkCount() > 0u) {
    int splat;
    traceCyclesSplats(origin, dir, haveHit ? hitT : 1e30, gsSeed, splat);
    if (splat >= 0) {
      outc = cyclesSplatRadiance(splat, dir);
      haveHit = false;
    }
  }
  if (haveHit) {
    Inst inst = insts[hitInst];
    float w0 = 1.0 - hitBc.x - hitBc.y;

    float3 n0 = float3(nrms[hitTri * 9 + 0], nrms[hitTri * 9 + 1], nrms[hitTri * 9 + 2]);
    float3 n1 = float3(nrms[hitTri * 9 + 3], nrms[hitTri * 9 + 4], nrms[hitTri * 9 + 5]);
    float3 n2 = float3(nrms[hitTri * 9 + 6], nrms[hitTri * 9 + 7], nrms[hitTri * 9 + 8]);
    float3 nObj = normalize(n0 * w0 + n1 * hitBc.x + n2 * hitBc.y);




    float3 N = normalize(float3(dot(float3(inst.w2o[0].x, inst.w2o[1].x, inst.w2o[2].x), nObj),
                            dot(float3(inst.w2o[0].y, inst.w2o[1].y, inst.w2o[2].y), nObj),
                            dot(float3(inst.w2o[0].z, inst.w2o[1].z, inst.w2o[2].z), nObj)));
    if (dot(N, dir) > 0.0) N = - N;

    float4 c0 = float4(cols[hitTri * 12 + 0], cols[hitTri * 12 + 1], cols[hitTri * 12 + 2], cols[hitTri * 12 + 3]);
    float4 c1 = float4(cols[hitTri * 12 + 4], cols[hitTri * 12 + 5], cols[hitTri * 12 + 6], cols[hitTri * 12 + 7]);
    float4 c2 = float4(cols[hitTri * 12 + 8], cols[hitTri * 12 + 9], cols[hitTri * 12 + 10], cols[hitTri * 12 + 11]);
    float4 vertColor = c0 * w0 + c1 * hitBc.x + c2 * hitBc.y;

    float2 uv0 = float2(uvs[hitTri * 6 + 0], uvs[hitTri * 6 + 1]) * w0 +
               float2(uvs[hitTri * 6 + 2], uvs[hitTri * 6 + 3]) * hitBc.x +
               float2(uvs[hitTri * 6 + 4], uvs[hitTri * 6 + 5]) * hitBc.y;
    float2 uv1 = uv0;
    if (bufLen(uvs1) >= uint(hitTri * 6 + 6)) {
      uv1 = float2(uvs1[hitTri * 6 + 0], uvs1[hitTri * 6 + 1]) * w0 +
            float2(uvs1[hitTri * 6 + 2], uvs1[hitTri * 6 + 3]) * hitBc.x +
            float2(uvs1[hitTri * 6 + 4], uvs1[hitTri * 6 + 5]) * hitBc.y;
    }

    int mid = triMat[hitTri];
    float3 base = float3(0.6);
    float alpha = 1.0;
    float alphaMode = 0.0;
    float alphaCutoff = 0.5;
    float metallic = 0.0;
    float roughness = 0.5;
    float baseWeight = 1.0;
    float specWeight = 1.0;
    float3 specColor = float3(1.0);
    float specIor = 1.5;
    float specAnisotropy = 0.0;
    float specRotation = 0.0;
    float sheenWeight = 0.0;
    float3 sheenColor = float3(1.0);
    float sheenRoughness = 0.3;
    float thinFilmWeight = 0.0;
    float thinFilmThickness = 0.0;
    float thinFilmIor = 1.5;
    float transmission = 0.0;
    float3 transmissionColor = float3(1.0);
    float transmissionDispersionAbbe = 0.0;
    float transmissionDispersion = 0.0;
    float transmissionDispersionScale = 0.0;
    float subsurface = 0.0;
    float3 subsurfaceColor = float3(1.0);
    float3 subsurfaceRadius = float3(1.0);
    float subsurfaceScale = 1.0;
    float subsurfaceAnisotropy = 0.0;
    float subsurfaceScatterAnisotropy = 0.0;
    float coatAnisotropy = 0.0;
    float coatRotation = 0.0;
    float coatRoughnessAnisotropy = 0.0;
    float volumeDensity = 0.0;
    float3 volumeAlbedo = float3(1.0);
    float3 volumeEmission = float3(0.0);
    float volumeEmissionScale = 0.0;
    float coatWeight = 0.0;
    float3 coatColor = float3(1.0);
    float coatRoughness = 0.1;
    float coatAffectColor = 0.0;
    float coatAffectRoughness = 0.0;
    float coatDarkening = 0.0;
    float3 emissive = float3(0.0);
    if (mid >= 0) {
      base = matRows[ (mid) * 3u + (0u)].rgb;
      alpha = matRows[ (mid) * 3u + (0u)].a;
      alphaMode = matRows[ (mid) * 3u + (1u)].z;
      alphaCutoff = matRows[ (mid) * 3u + (1u)].w;
      metallic = matRows[ (mid) * 3u + (1u)].x;
      roughness = matRows[ (mid) * 3u + (1u)].y;
        emissive = matRows[ (mid) * 3u + (2u)].rgb;
      if (lrtRows[ (mid) * 20u + (12u)].w > 0.5) {
        baseWeight = lrtRows[ (mid) * 20u + (0u)].w;
        specWeight = lrtRows[ (mid) * 20u + (1u)].w;
        specColor = lrtRows[ (mid) * 20u + (1u)].rgb;
        specIor = max(lrtRows[ (mid) * 20u + (10u)].w, 1.0);
        sheenWeight = lrtRows[ (mid) * 20u + (7u)].w;
        sheenColor = lrtRows[ (mid) * 20u + (7u)].rgb;
        sheenRoughness = lrtRows[ (mid) * 20u + (11u)].z;
        thinFilmWeight = lrtRows[ (mid) * 20u + (12u)].x;
        thinFilmThickness = lrtRows[ (mid) * 20u + (12u)].y;
        thinFilmIor = lrtRows[ (mid) * 20u + (12u)].z;
        specAnisotropy = clamp(lrtRows[ (mid) * 20u + (14u)].y +
                               0.5 * lrtRows[ (mid) * 20u + (14u)].w, - 1.0, 1.0);
        specRotation = lrtRows[ (mid) * 20u + (14u)].z;
        roughness = clamp(roughness *
                          (1.0 - 0.25 * abs(specAnisotropy)),
                          0.03, 1.0);
        metallic = lrtRows[ (mid) * 20u + (10u)].x;
        roughness = lrtRows[ (mid) * 20u + (10u)].z;
        alpha = lrtRows[ (mid) * 20u + (9u)].w;
        emissive = lrtRows[ (mid) * 20u + (8u)].rgb * lrtRows[ (mid) * 20u + (8u)].w;
        transmission = lrtRows[ (mid) * 20u + (2u)].w;
        transmissionColor = lrtRows[ (mid) * 20u + (2u)].rgb;
        coatWeight = lrtRows[ (mid) * 20u + (6u)].w;
        coatColor = lrtRows[ (mid) * 20u + (6u)].rgb;
        coatRoughness = lrtRows[ (mid) * 20u + (11u)].x;
        transmissionDispersionAbbe = lrtRows[ (mid) * 20u + (15u)].y;
        transmissionDispersion = lrtRows[ (mid) * 20u + (15u)].x;
        transmissionDispersionScale = lrtRows[ (mid) * 20u + (15u)].z;
        subsurfaceAnisotropy = lrtRows[ (mid) * 20u + (15u)].w;
        subsurfaceScatterAnisotropy = lrtRows[ (mid) * 20u + (16u)].x;
        coatAnisotropy = lrtRows[ (mid) * 20u + (16u)].y;
        coatRotation = lrtRows[ (mid) * 20u + (16u)].z;
        coatAffectColor = lrtRows[ (mid) * 20u + (16u)].w;
        coatAffectRoughness = lrtRows[ (mid) * 20u + (17u)].x;
        coatRoughnessAnisotropy = lrtRows[ (mid) * 20u + (17u)].y;
        coatDarkening = lrtRows[ (mid) * 20u + (17u)].z;
        volumeAlbedo = lrtRows[ (mid) * 20u + (18u)].rgb;
        volumeDensity = lrtRows[ (mid) * 20u + (18u)].w;
        volumeEmission = lrtRows[ (mid) * 20u + (19u)].rgb;
        volumeEmissionScale = lrtRows[ (mid) * 20u + (19u)].w;
        subsurface = lrtRows[ (mid) * 20u + (4u)].w;
        subsurfaceColor = lrtRows[ (mid) * 20u + (4u)].rgb;
        subsurfaceRadius = max(lrtRows[ (mid) * 20u + (5u)].rgb, float3(0.0));
        subsurfaceScale = max(lrtRows[ (mid) * 20u + (5u)].w, 0.0);









        base = lerp(base, subsurfaceColor * (1.0 - metallic) * (1.0 - transmission), clamp(subsurface * (1.0 + 0.25 * abs(subsurfaceAnisotropy) +
                                      0.25 * abs(subsurfaceScatterAnisotropy)),
                        0.0, 1.0));
      }
      uint sourceFace = hitTri >= 0 && uint(hitTri) < uint(bufLen(faceIds)) &&
                        faceIds[hitTri] >= 0
                            ? uint(faceIds[hitTri])
                            : uint(max(hitTri, 0));
      int baseTexId = matTexIds[mid * 12 + 0];
      if (baseTexId >= 0) {
        float3 wv0 = xformPoint(inst.o2w, float3(tris[hitTri * 9 + 0],
                                              tris[hitTri * 9 + 1],
                                              tris[hitTri * 9 + 2]));
        float3 wv1 = xformPoint(inst.o2w, float3(tris[hitTri * 9 + 3],
                                              tris[hitTri * 9 + 4],
                                              tris[hitTri * 9 + 5]));
        float3 wv2 = xformPoint(inst.o2w, float3(tris[hitTri * 9 + 6],
                                              tris[hitTri * 9 + 7],
                                              tris[hitTri * 9 + 8]));
        float3 e1w = wv1 - wv0;
        float3 e2w = wv2 - wv0;
        float3 planeN = normalize(cross(e1w, e2w));
        float planeD = dot(planeN, wv0);
        float3 dxO, dxD, dyO, dyD;
        swRayForPixel(px + int2(1, 0), size, dxO, dxD);
        swRayForPixel(px + int2(0, 1), size, dyO, dyD);
        float3 dxB = swBarycentric(swPlanePoint(dxO, dxD, planeN, planeD),
                                 wv0, e1w, e2w);
        float3 dyB = swBarycentric(swPlanePoint(dyO, dyD, planeN, planeD),
                                 wv0, e1w, e2w);
        bool baseUsesUv1 = swMaterialUsesUv1(mid, 0) &&
                           bufLen(uvs1) >= uint(hitTri * 6 + 6);
        float2 q0 = baseUsesUv1
                      ? float2(uvs1[hitTri * 6 + 0], uvs1[hitTri * 6 + 1])
                      : float2(uvs[hitTri * 6 + 0], uvs[hitTri * 6 + 1]);
        float2 q1 = baseUsesUv1
                      ? float2(uvs1[hitTri * 6 + 2], uvs1[hitTri * 6 + 3])
                      : float2(uvs[hitTri * 6 + 2], uvs[hitTri * 6 + 3]);
        float2 q2 = baseUsesUv1
                      ? float2(uvs1[hitTri * 6 + 4], uvs1[hitTri * 6 + 5])
                      : float2(uvs[hitTri * 6 + 4], uvs[hitTri * 6 + 5]);
        float2 sourceUv = baseUsesUv1 ? uv1 : uv0;
        float2 duvdx = q0 * dxB.x + q1 * dxB.y + q2 * dxB.z - sourceUv;
        float2 duvdy = q0 * dyB.x + q1 * dyB.y + q2 * dyB.z - sourceUv;
        float2 baseUv = swMaterialUvSets(mid, 0, uv0, uv1);
        float2 baseDuvdx = swMaterialUv(mid, 0, sourceUv + duvdx) - baseUv;
        float2 baseDuvdy = swMaterialUv(mid, 0, sourceUv + duvdy) - baseUv;
        float4 bt = swSampleTexture(baseTexId, baseUv, baseDuvdx, baseDuvdy,
                                  sourceFace, float4(1.0));
        bt = bt * float4(matTexParams[uint(mid) * 155u + 36u],
                       matTexParams[uint(mid) * 155u + 37u],
                       matTexParams[uint(mid) * 155u + 38u],
                       matTexParams[uint(mid) * 155u + 39u]) +
             float4(matTexParams[uint(mid) * 155u + 40u],
                  matTexParams[uint(mid) * 155u + 41u],
                  matTexParams[uint(mid) * 155u + 42u],
                  matTexParams[uint(mid) * 155u + 43u]);
        base *= bt.rgb;
        alpha *= bt.a;
      }
      uint texBase = uint(mid) * 12u;
      uint texParamBase = uint(mid) * 155u;
      float4 mt = swSampleTexture(matTexIds[texBase + 1u],
                                swMaterialUvSets(mid, 1, uv0, uv1), float2(0.0),
                                float2(0.0), sourceFace, float4(1.0));
      float4 rt = swSampleTexture(matTexIds[texBase + 2u],
                                swMaterialUvSets(mid, 2, uv0, uv1), float2(0.0),
                                float2(0.0), sourceFace, float4(1.0));
      metallic = clamp(metallic *
          (swTexChannel(mt, int(matTexParams[texParamBase + 60u] + 0.5)) *
           matTexParams[texParamBase + 61u] +
           matTexParams[texParamBase + 62u]), 0.0, 1.0);
      roughness = clamp(roughness *
          (swTexChannel(rt, int(matTexParams[texParamBase + 63u] + 0.5)) *
           matTexParams[texParamBase + 64u] +
           matTexParams[texParamBase + 65u]), 0.03, 1.0);
      int emissiveTex = matTexIds[texBase + 4u];
      if (emissiveTex >= 0) {
        float4 et = swSampleTexture(emissiveTex,
                                  swMaterialUvSets(mid, 4, uv0, uv1),
                                  float2(0.0), float2(0.0), sourceFace,
                                  float4(1.0));
        et = et * float4(matTexParams[texParamBase + 52u],
                       matTexParams[texParamBase + 53u],
                       matTexParams[texParamBase + 54u],
                       matTexParams[texParamBase + 55u]) +
             float4(matTexParams[texParamBase + 56u],
                  matTexParams[texParamBase + 57u],
                  matTexParams[texParamBase + 58u],
                  matTexParams[texParamBase + 59u]);
        emissive *= et.rgb;
      }
      int normalTex = matTexIds[texBase + 3u];
      if (normalTex >= 0) {
        float4 nt = swSampleTexture(normalTex,
                                  swMaterialUvSets(mid, 3, uv0, uv1),
                                  float2(0.0), float2(0.0), sourceFace,
                                  float4(0.5, 0.5, 1.0, 1.0));
        nt = nt * float4(matTexParams[texParamBase + 44u],
                       matTexParams[texParamBase + 45u],
                       matTexParams[texParamBase + 46u],
                       matTexParams[texParamBase + 47u]) +
             float4(matTexParams[texParamBase + 48u],
                  matTexParams[texParamBase + 49u],
                  matTexParams[texParamBase + 50u],
                  matTexParams[texParamBase + 51u]);
        float3 wp0 = xformPoint(inst.o2w, float3(tris[hitTri * 9 + 0],
                                              tris[hitTri * 9 + 1],
                                              tris[hitTri * 9 + 2]));
        float3 wp1 = xformPoint(inst.o2w, float3(tris[hitTri * 9 + 3],
                                              tris[hitTri * 9 + 4],
                                              tris[hitTri * 9 + 5]));
        float3 wp2 = xformPoint(inst.o2w, float3(tris[hitTri * 9 + 6],
                                              tris[hitTri * 9 + 7],
                                              tris[hitTri * 9 + 8]));
        bool normalUsesUv1 = swMaterialUsesUv1(mid, 3) &&
                             bufLen(uvs1) >= uint(hitTri * 6 + 6);
        float2 n0uv = normalUsesUv1
                        ? float2(uvs1[hitTri * 6 + 0], uvs1[hitTri * 6 + 1])
                        : float2(uvs[hitTri * 6 + 0], uvs[hitTri * 6 + 1]);
        float2 n1uv = normalUsesUv1
                        ? float2(uvs1[hitTri * 6 + 2], uvs1[hitTri * 6 + 3])
                        : float2(uvs[hitTri * 6 + 2], uvs[hitTri * 6 + 3]);
        float2 n2uv = normalUsesUv1
                        ? float2(uvs1[hitTri * 6 + 4], uvs1[hitTri * 6 + 5])
                        : float2(uvs[hitTri * 6 + 4], uvs[hitTri * 6 + 5]);
        float2 t0 = swMaterialUv(mid, 3, n0uv);
        float2 t1 = swMaterialUv(mid, 3, n1uv);
        float2 t2 = swMaterialUv(mid, 3, n2uv);
        float2 d1 = t1 - t0, d2 = t2 - t0;
        float tdet = d1.x * d2.y - d1.y * d2.x;
        float3 tangentRaw = abs(tdet) > 1e-12
                              ? ( (wp1 - wp0) * d2.y -
                                 (wp2 - wp0) * d1.y) / tdet
                              : cross(abs(N.z) < 0.999 ? float3(0, 0, 1)
                                                       : float3(0, 1, 0), N);
        float3 bitangentRaw = abs(tdet) > 1e-12
                                ? ( (wp2 - wp0) * d1.x -
                                   (wp1 - wp0) * d2.x) / tdet
                                : cross(N, tangentRaw);
        float3 T = normalize(tangentRaw - N * dot(N, tangentRaw));
        float handedness = dot(cross(N, T), bitangentRaw) < 0.0
                               ? - 1.0 : 1.0;
        float3 B = normalize(cross(N, T)) * handedness;
        N = normalize(T * nt.x + B * nt.y + N * nt.z);
      }



      int specTexId = matTexIds[mid * 12 + 10];
      bool hasSpecTexture = matTexParams[texParamBase + 131u] > 0.5 ||
                            matTexParams[texParamBase + 139u] > 0.5;
      if (specTexId >= 0 && hasSpecTexture) {
        float2 specUv = float2(
            matTexParams[texParamBase + 124u] * uv0.x +
                matTexParams[texParamBase + 125u] * uv0.y +
                matTexParams[texParamBase + 126u],
            matTexParams[texParamBase + 127u] * uv0.x +
                matTexParams[texParamBase + 128u] * uv0.y +
                matTexParams[texParamBase + 129u]);
        specColor *= swSampleTexture(specTexId, specUv, float2(0.0),
                                     float2(0.0), sourceFace,
                                     float4(1.0)).rgb;
      }
    }
    uint graphBase = uint(mid) * 1395u;

    if (graphBase + 9u < uint(bufLen(graphRows))) {
      if (graphRows[graphBase + 1u] >= 0.0)
        base = swEvalMaterialXGraph(uint(mid), 0, uv0, uv1,
                                    uint(max(hitTri, 0))).rgb;
      if (graphRows[graphBase + 2u] >= 0.0)
        metallic = clamp(swEvalMaterialXGraph(uint(mid), 1, uv0, uv1,
                                               uint(max(hitTri, 0))).x,
                         0.0, 1.0);
      if (graphRows[graphBase + 3u] >= 0.0)
        roughness = clamp(swEvalMaterialXGraph(uint(mid), 2, uv0, uv1,
                                                uint(max(hitTri, 0))).x,
                          0.03, 1.0);
      if (graphRows[graphBase + 4u] >= 0.0)
        alpha = clamp(swEvalMaterialXGraph(uint(mid), 3, uv0, uv1,
                                           uint(max(hitTri, 0))).x,
                      0.0, 1.0);
      if (graphRows[graphBase + 5u] >= 0.0)
        emissive = max(swEvalMaterialXGraph(uint(mid), 4, uv0, uv1,
                                            uint(max(hitTri, 0))).rgb,
                       float3(0.0));
      if (graphRows[graphBase + 7u] >= 0.0)
        subsurface = clamp(swEvalMaterialXGraph(uint(mid), 6, uv0, uv1,
                                                uint(max(hitTri, 0))).x,
                           0.0, 1.0);
      if (graphRows[graphBase + 8u] >= 0.0)
        subsurfaceColor = max(swEvalMaterialXGraph(uint(mid), 7, uv0, uv1,
                                                   uint(max(hitTri, 0))).rgb,
                              float3(0.0));
      if (graphRows[graphBase + 9u] >= 0.0)
        subsurfaceRadius = max(swEvalMaterialXGraph(uint(mid), 8, uv0, uv1,
                                                     uint(max(hitTri, 0))).rgb,
                                float3(0.0));
      if (graphRows[graphBase + 6u] >= 0.0) {
        float4 gn = swEvalMaterialXGraph(uint(mid), 5, uv0, uv1,
                                       uint(max(hitTri, 0)));
        float3 gp0 = xformPoint(inst.o2w,
                              float3(tris[hitTri * 9 + 0], tris[hitTri * 9 + 1],
                                   tris[hitTri * 9 + 2]));
        float3 gp1 = xformPoint(inst.o2w,
                              float3(tris[hitTri * 9 + 3], tris[hitTri * 9 + 4],
                                   tris[hitTri * 9 + 5]));
        float3 gp2 = xformPoint(inst.o2w,
                              float3(tris[hitTri * 9 + 6], tris[hitTri * 9 + 7],
                                   tris[hitTri * 9 + 8]));
        float2 guv0 = float2(uvs[hitTri * 6 + 0], uvs[hitTri * 6 + 1]);
        float2 guv1 = float2(uvs[hitTri * 6 + 2], uvs[hitTri * 6 + 3]);
        float2 guv2 = float2(uvs[hitTri * 6 + 4], uvs[hitTri * 6 + 5]);
        float3 ge1 = gp1 - gp0, ge2 = gp2 - gp0;
        float3 gN = normalize(cross(ge1, ge2));
        float2 gd1 = guv1 - guv0, gd2 = guv2 - guv0;
        float gdet = gd1.x * gd2.y - gd1.y * gd2.x;
        float3 gT = abs(gdet) > 1e-12
                      ? normalize( (ge1 * gd2.y - ge2 * gd1.y) / gdet)
                      : normalize(cross(abs(gN.z) < 0.999 ? float3(0, 0, 1)
                                                          : float3(0, 1, 0), gN));
        float3 gB = normalize(cross(gN, gT));
        N = normalize(gT * (gn.x * 2.0 - 1.0) +
                      gB * (gn.y * 2.0 - 1.0) +
                      gN * (gn.z * 2.0 - 1.0));
      }
    }

    base *= vertColor.rgb;
    alpha *= vertColor.a * inst.tint.a;
      base *= inst.tint.rgb * clamp(baseWeight, 0.0, 1.0);
    float dispersion = clamp(transmissionDispersion *
                              transmissionDispersionScale *
                              (transmissionDispersionAbbe > 0.0
                                   ? 1.0 + 20.0 / max(transmissionDispersionAbbe, 1.0)
                                   : 1.0), 0.0, 1.0);
    transmissionColor *= float3(1.0 + 0.35 * dispersion, 1.0,
                               1.0 - 0.25 * dispersion);
    base = lerp(base, base * coatColor, clamp(coatWeight * coatAffectColor, 0.0, 1.0));
    base *= ptCoatDarkening(base, base, 0.0, metallic, specWeight,
                            max(lrtRows[ (mid) * 20u + (11u)].y, 1.0001), coatWeight * coatDarkening);
    roughness = lerp(roughness, coatRoughness, clamp(coatWeight * coatAffectRoughness, 0.0, 1.0));
    roughness = clamp(roughness *
                      (1.0 - 0.1 * abs(coatAnisotropy) -
                       0.05 * abs(cos(radians(coatRotation)))), 0.03, 1.0);
    coatRoughness = clamp(coatRoughness *
                          (1.0 + 0.25 * coatRoughnessAnisotropy), 0.03, 1.0);
    roughness = clamp(roughness, 0.03, 1.0);
    float volumeOpacity = clamp(1.0 - exp(- max(volumeDensity, 0.0) * 0.1),
                                0.0, 1.0);
    base = lerp(base, base * volumeAlbedo, volumeOpacity);
    emissive += volumeEmission * max(volumeEmissionScale, 0.0) * volumeOpacity;




    float3 hit = origin + dir * hitT;
    float3 V = normalize(- dir);
    float NdotV = max(dot(N, V), 1e-4);
    float specFd = (specIor - 1.0) / (specIor + 1.0);
    float3 F0 = lerp(float3(specFd * specFd) * specColor, base, metallic);
    F0 = swApplyThinFilm(F0, NdotV, thinFilmWeight,
                         thinFilmThickness, thinFilmIor);
    float3 direct = float3(0.0);
    bool hadDirectLight = false;
    uint directLightCount = uint(bufLen(lightRows)) / 20u;
    int renderMode = int(pc.camPos.w + 0.5);
    for (uint li = 0u; li < directLightCount; ++ li) {
      float4 l0 = lightRows[li * 20u + 0u];
      int lightType = int(l0.x + 0.5);
      if (lightType < 0 || lightType > 8) continue;
      int flags = int(l0.y + 0.5);
      if (lightType == 6) continue;
      hadDirectLight = true;
      bool linked = li < 32u
          ? (inst.directLightMask & (1u << li)) != 0u
          : (flags & (1 << 5)) != 0;
      if (! linked) continue;

      float3 L;
      float maxShadowT = 1e30;
      float attenuation = 1.0;
      float3 geometryNormal = float3(0.0);


      float3 geometryEmission = lightType == 7
                                  ? lightRows[li * 20u + 3u].rgb
                                  : lightRows[li * 20u + 4u].rgb;
      float geometryArea = 1.0;
      if (lightType == 5) {
        float3 lightDirection = lightRows[li * 20u + 2u].xyz;
        L = - normalize(dot(lightDirection, lightDirection) > 1e-12
                           ? lightDirection : pc.lightDir.xyz);
      } else {
        uint seed = swHash(uint(px.x) * 1973u + uint(px.y) * 9277u +
                            pc.sampleIndex * 26699u + li * 104729u + 31u);
        float3 lightPosition;
        if (lightType == 7) {
          if (! swSampleGeometryLight(li, seed, lightPosition, geometryNormal,
                                      geometryEmission, geometryArea)) continue;
        } else {



          lightPosition = swSampleLightPosition(
              li, lightType == 8 ? 3 : lightType, seed);
        }
        float3 toLight = lightPosition - hit;
        float dist2 = max(dot(toLight, toLight), 1e-6);
        maxShadowT = sqrt(dist2);
        L = toLight / maxShadowT;
        attenuation = 1.0 / dist2;
        if (lightType == 8) {
          float3 env = swDomeRadiance(- L);
          if (dot(env, env) > 1e-10) geometryEmission = env;
        }
      }

      float shape = 1.0;
      if ( (flags & 4) != 0 && lightType != 5) {
        float3 lightDir = normalize(lightRows[li * 20u + 2u].xyz);
        float coneCos = dot(lightDir, - L);
        float4 shaping = lightRows[li * 20u + 6u];
        float outer = cos(radians(clamp(shaping.x, 0.0, 180.0)));
        float inner = cos(radians(clamp(shaping.x * (1.0 - shaping.y),
                                         0.0, 180.0)));
        shape = smoothstep(outer, max(inner, outer + 1e-5), coneCos) *
                pow(max(coneCos, 0.0), max(shaping.z, 0.0));
      }
      if (lightType == 7) {
        shape *= max(dot(geometryNormal, - L), 0.0);
      }
      float nDotL = max(dot(N, L), 0.0);
      if (nDotL <= 0.0 || shape <= 0.0) continue;

      float visibility = 1.0;
      if (renderMode == 0 && (flags & 2) != 0) {
        float3 shadowOrigin = hit + N * 1e-3;
        if (gsChunkCount() > 0u) {
          int splat;
          traceCyclesSplats(shadowOrigin, L, maxShadowT, gsSeed ^ li, splat);
          if (splat >= 0) visibility = 0.0;
        }
        float cursor = 1e-3;
        int blendLayers = 0;
        [loop] for (int pass = 0; pass < 32 && visibility > 1e-3; ++ pass) {
          int shadowInst, shadowTri; float2 shadowBc; bool shadowFront;
          float shadowT;
          bool blocked = traceClosestSWRange(
              shadowOrigin, L, cursor, max(maxShadowT - 2e-3, cursor),
              shadowInst, shadowTri, shadowBc, shadowFront, shadowT);
          if (! blocked || shadowT >= maxShadowT - 2e-3) break;
          bool shadowLinked = li < 32u
              ? (insts[shadowInst].shadowLightMask & (1u << li)) != 0u
              : (flags & (1 << 6)) != 0;
          cursor = shadowT + 1e-3;
          if (! shadowLinked) continue;
          float shadowMode = 0.0;
          float opacity = swOpacityAtHit(shadowInst, shadowTri, shadowBc,
                                         shadowMode);
          if (shadowMode > 1.5 && opacity < 1.0 && blendLayers < 8) {
            visibility *= 1.0 - opacity;
            ++ blendLayers;
          } else if (shadowMode > 0.5 && shadowMode < 1.5 && opacity <= 0.0) {

            continue;
          } else {
            visibility = 0.0;
            break;
          }
        }
      }

      float3 H = normalize(L + V);
      float3 tangent = normalize(abs(N.y) < 0.9 ? cross(N, float3(0.0, 1.0, 0.0))
                                              : cross(N, float3(1.0, 0.0, 0.0)));
      float3 bitangent = normalize(cross(N, tangent));
      float rot = radians(specRotation);
      float3 rotatedT = tangent * cos(rot) + bitangent * sin(rot);
      float3 rotatedB = - tangent * sin(rot) + bitangent * cos(rot);
      float hT = dot(H, rotatedT), hB = dot(H, rotatedB);
      float nDotH = max(dot(N, H), 0.0);
      float vDotH = max(dot(V, H), 0.0);
      float3 F = F0 + (float3(1.0) - F0) * pow(1.0 - vDotH, 5.0);
      float vT = dot(V, rotatedT), vB = dot(V, rotatedB);
      float lT = dot(L, rotatedT), lB = dot(L, rotatedB);
      float D = swGgxDAniso(nDotH, hT, hB, roughness, specAnisotropy);
      float gV = swGgxG1Aniso(NdotV, vT, vB, roughness, specAnisotropy);
      float gL = swGgxG1Aniso(nDotL, lT, lB, roughness, specAnisotropy);
      float3 spec = (D * gV * gL * F) /
                  max(4.0 * NdotV * nDotL, 1e-6) * max(specWeight, 0.0);
      float3 kd = (float3(1.0) - F) * (1.0 - metallic);
      float3 sheen = sheenColor * clamp(sheenWeight, 0.0, 1.0) *
                   (0.5 + 0.5 * clamp(sheenRoughness, 0.0, 1.0)) *
                   pow(1.0 - nDotL, 5.0) / 3.14159265;
      float3 radiance = geometryEmission *
                      (attenuation * shape * swIesFactor(li, - L) *
                       (lightType == 7 ? geometryArea : 1.0));
      float4 weights = lightRows[li * 20u + 7u];
      float3 transmissionBrdf = transmissionColor * clamp(transmission, 0.0, 1.0) *
                              (float3(1.0) - F) / 3.14159265;
      float radiusGain = clamp(sqrt(max(dot(subsurfaceRadius,
                                             float3(0.2126, 0.7152, 0.0722)) *
                                         subsurfaceScale, 0.0)) * 8.0,
                                0.0, 1.0);
      float diffusionShape = lerp(0.25 + 0.75 * pow(1.0 - nDotL, 2.0), 0.25 + 0.75 * (1.0 - nDotL), radiusGain);
      float3 subsurfaceBrdf = subsurfaceColor * clamp(subsurface, 0.0, 1.0) *
                            diffusionShape / 3.14159265;
      direct += ( (kd * base / 3.14159265 + sheen + transmissionBrdf +
                  subsurfaceBrdf) * weights.y +
                 spec * weights.z) *
                nDotL * radiance * visibility;
    }
    if (! hadDirectLight) {
      float3 L = normalize(pc.lightDir.xyz);
      float nDotL = max(dot(N, L), 0.0);
      float3 H = normalize(L + V);
      float nDotH = max(dot(N, H), 0.0);
      float vDotH = max(dot(V, H), 0.0);
      float3 F = F0 + (float3(1.0) - F0) * pow(1.0 - vDotH, 5.0);
      float a2 = roughness * roughness * roughness * roughness;
      float dDen = (nDotH * nDotH) * (a2 - 1.0) + 1.0;
      float D = a2 / max(3.14159265 * dDen * dDen, 1e-6);
      float k = (roughness + 1.0) * (roughness + 1.0) / 8.0;
      float gV = NdotV / (NdotV * (1.0 - k) + k);
      float gL = nDotL / (nDotL * (1.0 - k) + k);
      float3 spec = (D * gV * gL * F) /
                  max(4.0 * NdotV * nDotL, 1e-6);
      float3 sheen = sheenColor * clamp(sheenWeight, 0.0, 1.0) *
                   (0.5 + 0.5 * clamp(sheenRoughness, 0.0, 1.0)) *
                   pow(1.0 - nDotL, 5.0) / 3.14159265;
      float3 transmissionBrdf = transmissionColor * clamp(transmission, 0.0, 1.0) *
                              (float3(1.0) - F) / 3.14159265;
      float radiusGain = clamp(sqrt(max(dot(subsurfaceRadius,
                                             float3(0.2126, 0.7152, 0.0722)) *
                                         subsurfaceScale, 0.0)) * 8.0,
                                0.0, 1.0);
      float diffusionShape = lerp(0.25 + 0.75 * pow(1.0 - nDotL, 2.0), 0.25 + 0.75 * (1.0 - nDotL), radiusGain);
      float3 subsurfaceBrdf = subsurfaceColor * clamp(subsurface, 0.0, 1.0) *
                            diffusionShape / 3.14159265;
      direct = ( (float3(1.0) - F) * (1.0 - metallic) * base /
                3.14159265 + sheen + transmissionBrdf + subsurfaceBrdf +
                spec * max(specWeight, 0.0)) * nDotL;
    }




    float3 irradiance = uEnvCube.SampleLevel(N, 0.0).rgb;
    float3 R = reflect(- V, N);
    float3 prefiltered = uPrefilteredCube.SampleLevel(R, roughness * 6.0).rgb;
    float2 brdf = uBrdfLut.SampleLevel(float2(NdotV, roughness), 0.0).rg;
    float3 ambient = base * (1.0 - metallic) * irradiance * 0.3 +
                   prefiltered * (F0 * brdf.x + brdf.y) * max(specWeight, 0.0);
    ambient += sheenColor * clamp(sheenWeight, 0.0, 1.0) * 0.025;
    ambient += transmissionColor * clamp(transmission, 0.0, 1.0) *
               irradiance * 0.25;

    outc = direct + ambient + emissive;
    if (renderMode == 0) {
      float resolvedHitMode = 0.0;
      float resolvedHitAlpha = swOpacityAtHit(hitInst, hitTri, hitBc,
                                              resolvedHitMode);
      if (resolvedHitMode > 0.5 && resolvedHitMode < 1.5) {
        outc = resolvedHitAlpha > 0.0 ? outc : bgc;
      } else if (resolvedHitMode > 1.5) {



        float3 layerColor[8];
        float layerAlpha[8];
        float3 layerTint[8];
        int layerCount = 1;
        float topMode = 0.0;
        layerColor[0] = outc;
        layerAlpha[0] = swOpacityAtHit(hitInst, hitTri, hitBc, topMode);
        layerTint[0] = swLayerTransmissionTint(hitInst, hitTri);
        float topTransmission = swLayerTransmissionWeight(hitInst, hitTri,
                                                          hitBc);
        float3 refractedOrigin, refractedDir;
        float3 topRefract = swLayerRefractedColor(hitInst, hitTri, hitBc,
                                                hitFront, origin, dir,
                                                refractedOrigin, refractedDir);
        float3 walkOrigin = origin;
        float3 walkDir = dir;
        float cursor = hitT + 1e-3;
        if (topTransmission > 0.0) {
          walkOrigin = refractedOrigin;
          walkDir = refractedDir;
          cursor = 1e-3;
        }
        bool opaqueTail = false;
        float3 tailColor = bgc;
        [loop] for (int pass = 1; pass < 8; ++ pass) {
          int li, lt; float2 lb; bool lf; float ldist;
          if (! traceClosestSWRange(walkOrigin, walkDir, cursor, 1e30,
                                   li, lt, lb, lf, ldist)) break;
          walkOrigin += walkDir * (ldist + 1e-3);
          cursor = 1e-3;
          float lm = 0.0;
          float la = swOpacityAtHit(li, lt, lb, lm);
          if (lm > 0.5 && lm < 1.5 && la <= 0.0) continue;
          layerColor[layerCount] = swApproxLayerColor(li, lt, lb);
          layerAlpha[layerCount] = la;
          layerTint[layerCount] = swLayerTransmissionTint(li, lt);



          if (swLayerTransmissionWeight(li, lt, lb) > 0.0) {
            float3 nextOrigin, nextDir;
            swLayerRefractedColor(li, lt, lb, lf, walkOrigin, walkDir,
                                  nextOrigin, nextDir);
            walkOrigin = nextOrigin;
            walkDir = nextDir;
            cursor = 1.0e-3;
          }
          ++ layerCount;
          if (lm <= 0.5 || (lm > 1.5 && la >= 1.0)) break;
        }



        if (layerCount == 8) {
          int ti, tt; float2 tb; bool tf; float td;
          if (traceClosestSWRange(walkOrigin, walkDir, cursor, 1e30,
                                  ti, tt, tb, tf, td)) {
            float tm = 0.0;
            float ta = swOpacityAtHit(ti, tt, tb, tm);
            if (! (tm > 0.5 && tm < 1.5 && ta <= 0.0)) {
              opaqueTail = true;
              tailColor = swApproxLayerColor(ti, tt, tb);
            }
          }
        }
        float3 composite = opaqueTail ? tailColor : bgc;



        for (int i = layerCount - 1; i >= 1; -- i) {
          float a = clamp(layerAlpha[i], 0.0, 1.0);
          float3 transmitted = composite * layerTint[i];
          composite = lerp(transmitted, layerColor[i], a);
        }
        float3 topTransmitted = composite * layerTint[0];
        topTransmitted = lerp(topTransmitted, topRefract, clamp(topTransmission, 0.0, 1.0));
        composite = lerp(topTransmitted, layerColor[0], clamp(layerAlpha[0], 0.0, 1.0));
        outc = composite;
      }
    }
  }

  if ( (pc.accumEnabled & 1u) != 0u) {
    float4 sum = accumImg[px];
    sum.rgb = pc.sampleIndex == 0u ? outc : sum.rgb + outc;
    sum.a = 1.0;
    accumImg[px] = sum;
    outc = sum.rgb / float(pc.sampleIndex + 1u);
  }
  outImg[px] = float4(linearToSrgb(outc), 1.0);

}

