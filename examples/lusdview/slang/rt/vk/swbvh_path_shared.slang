// GENERATED once from raytrace_swbvh.comp (path variant) by
// slang/tools/glsl_to_slang.py, then maintained as native Slang.
import rt.core.bsdf_openpbr;
import rt.core.rng;
import rt.core.math;
import rt.core.color;
import rt.core.surface;
import rt.core.bsdf_eval;
import rt.core.texture;
import rt.core.env;
import rt.core.bvh;
import rt.core.sampling;

// Packed MaterialX graph layout: mirrors LIGHTUSD_GPU_GRAPH_* in
// examples/common/render-material/gpu_material_abi.h (check_gpu_material_abi.py).
static const uint GRAPH_FLOATS = 1395u;
static const uint GRAPH_HEADER = 51u;
static const uint GRAPH_NODE = 21u;
static const int GRAPH_NODES = 64;
static const int GRAPH_OUTPUTS = 49;

#define LUSDVIEW_RT_PTEXTURE_IMAGE_CAP 256







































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

uint gsChunkCount() { return uint(bufLen(gsC)) / 2u; }
uint gsKeyCount() { return max(asuint(gsF[3]), 1u); }




static float g_gsTime = 0.5;
#if defined(LUSDVIEW_SW_STATS)
// Probe builds only: 1 = subsurface walk steps, 2 = BVH traversals per path.
static uint g_swStat = 0u;
#endif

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
    // UDIM tile row: floor(1 - v) for flipped texcoords (isUdim 1), floor(v)
    // for USD's v (isUdim 2). See luUdimTile.
    const bool usdRows = td.isUdim == 2;
    int2 tile = int2(int(floor(uv.x)), int(floor(usdRows ? uv.y : 1.0 - uv.y)));
    int lut = tile.x + tile.y * 10;
    if (tile.x < 0 || tile.x > 9 || lut < 0 || lut >= 100) return missing;
    int tileId = td.udimLayer[lut];
    if (tileId < 0 || tileId >= int(bufLen(texDescs))) return missing;
    td = texDescs[tileId];
    uv = float2(uv.x - float(tile.x), usdRows ? uv.y - float(tile.y) : uv.y + float(tile.y));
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
    // UDIM tile row: floor(1 - v) for flipped texcoords (isUdim 1), floor(v)
    // for USD's v (isUdim 2). See luUdimTile.
    const bool usdRows = td.isUdim == 2;
    int2 tile = int2(int(floor(uv.x)), int(floor(usdRows ? uv.y : 1.0 - uv.y)));
    int lut = tile.x + tile.y * 10;
    if (tile.x < 0 || tile.x > 9 || lut < 0 || lut >= 100) return missing;
    int tileId = td.udimLayer[lut];
    if (tileId < 0 || tileId >= int(bufLen(texDescs))) return missing;
    td = texDescs[tileId];
    uv = float2(uv.x - float(tile.x), usdRows ? uv.y - float(tile.y) : uv.y + float(tile.y));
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




// Evaluate every node of material mid's graph into v[]; returns the node
// count (0: no graph). Route outputs are then read from v[] (one evaluation
// serves all routes, as Cycles' SVM evaluates a shader once).
int swEvalMaterialXGraphNodes(uint mid, float2 uv0, float2 uv1, uint face, out float4 v[GRAPH_NODES]) {
#if LUSDVIEW_SW_MATERIALX
  const uint STRIDE = GRAPH_FLOATS;
  uint base = mid * STRIDE;
  if (base + GRAPH_HEADER >= uint(bufLen(graphRows))) {
    [loop] for (int z = 0; z < GRAPH_NODES; ++z) v[z] = float4(0.0);
    return 0;
  }
  int count = int(clamp(graphRows[base], 0.0, float(GRAPH_NODES)));

  [loop] for (int i = 0; i < count; ++ i) {
      uint p = base + GRAPH_HEADER + uint(i) * GRAPH_NODE;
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
      else if (op == 44) v[i] = float4(av.x, bv.x, cv.x, 1.0);  // combine
      else if (op == 45) v[i] = float4(av[clamp(int(floor(bv.x + 0.5)), 0, 3)]);  // extract
      else if (op == 46) v[i] = av;  // convert
      else if (op == 69) {
        // rotate2d: counterclockwise by amount degrees (the CUDA/HIP kernel's
        // convention; place2d compensates for the flipped V).
        float r = radians(bv.x);
        v[i] = float4(av.x * cos(r) - av.y * sin(r), av.x * sin(r) + av.y * cos(r), av.zw);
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
  return count;
#else
  [loop] for (int z = 0; z < GRAPH_NODES; ++z) v[z] = float4(0.0);
  return 0;
#endif
}

float4 swEvalMaterialXGraph(uint mid, int route, float2 uv0, float2 uv1, uint face) {
#if LUSDVIEW_SW_MATERIALX
  uint base = mid * GRAPH_FLOATS;
  if (route < 0 || route >= GRAPH_OUTPUTS ||
      base + 1u + uint(route) >= uint(bufLen(graphRows))) return float4(0.0);
  int count = int(clamp(graphRows[base], 0.0, float(GRAPH_NODES)));
  int wanted = int(graphRows[base + 1u + uint(route)]);
  if (count <= 0 || wanted < 0 || wanted >= count) return float4(0.0);
  float4 v[GRAPH_NODES];
  swEvalMaterialXGraphNodes(mid, uv0, uv1, face, v);
  return v[wanted];
#else
  return float4(0.0);
#endif
}

// Evaluate several graph routes through ONE interpreter call site. DXIL
// inlines every call, so the 40 per-input calls left 40 copies of the
// interpreter (2.6 MB DXIL the RX 570 D3D12 driver could not compile).
// vals[k] stays 0 for routes the material does not drive.
static const int kSwGraphMaxRoutes = 24;
void swEvalGraphRoutes(uint mid, int routes[kSwGraphMaxRoutes], int count,
                       float2 uv0, float2 uv1, uint face,
                       out float4 vals[kSwGraphMaxRoutes]) {
  uint gb = mid * GRAPH_FLOATS;
  uint len = uint(bufLen(graphRows));
  bool any = false;
  [loop] for (int k = 0; k < kSwGraphMaxRoutes; ++k) {
    vals[k] = float4(0.0);
    if (k >= count) continue;
    uint row = gb + uint(routes[k]) + 1u;
    if (routes[k] >= 0 && routes[k] < GRAPH_OUTPUTS && row < len && graphRows[row] >= 0.0) any = true;
  }
  if (!any) return;
  // One graph evaluation for all routes (each used to re-run the graph).
  float4 v[GRAPH_NODES];
  int nodes = swEvalMaterialXGraphNodes(mid, uv0, uv1, face, v);
  [loop] for (int k = 0; k < kSwGraphMaxRoutes; ++k) {
    if (k >= count || routes[k] < 0 || routes[k] >= 49) continue;
    uint row = gb + uint(routes[k]) + 1u;
    if (row >= len || graphRows[row] < 0.0) continue;
    int wanted = int(graphRows[row]);
    if (wanted >= 0 && wanted < nodes) vals[k] = v[wanted];
  }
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
  uint graphBase = uint(mid) * GRAPH_FLOATS;

#if LUSDVIEW_SW_MATERIALX
  if (graphBase + 4u < uint(bufLen(graphRows)) &&
      graphRows[graphBase + 4u] >= 0.0) {
    alpha = clamp(swEvalMaterialXGraph(uint(mid), 3,
                                       uv, uv, uint(max(tri, 0))).x, 0.0, 1.0);
  }
#endif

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
    uint gb = uint(mid) * GRAPH_FLOATS;

#if LUSDVIEW_SW_MATERIALX
    int sRoutes[kSwGraphMaxRoutes] = {0, 1, 2, 4, 6, 7, 8, 0};
    float4 sv[kSwGraphMaxRoutes];
    swEvalGraphRoutes(uint(mid), sRoutes, 7, uv, uv, uint(max(tri, 0)), sv);
    if (gb + 9u < uint(bufLen(graphRows))) {
      if (graphRows[gb + 1u] >= 0.0)
        base = sv[0].rgb;
    }
#endif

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

#if LUSDVIEW_SW_MATERIALX
    if (gb + 9u < uint(bufLen(graphRows))) {
      if (graphRows[gb + 2u] >= 0.0)
        metallic = clamp(sv[1].x, 0.0, 1.0);
      if (graphRows[gb + 3u] >= 0.0)
        roughness = clamp(sv[2].x, 0.03, 1.0);
      if (graphRows[gb + 5u] >= 0.0)
        emission = max(sv[3].rgb,
                       float3(0.0));
      if (graphRows[gb + 7u] >= 0.0)
        subsurface = clamp(sv[4].x,
                           0.0, 1.0);
      if (graphRows[gb + 8u] >= 0.0)
        subsurfaceColor = max(sv[5].rgb,
                               float3(0.0));
      if (graphRows[gb + 9u] >= 0.0)
        subsurfaceRadius = max(sv[6].rgb,
                               float3(0.0));
    }
#endif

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

#if defined(LUSDVIEW_SW_WF)
// Wavefront kernels: every traversal (shadow rays included) uses the
// groupshared-stack ordered traversal; the kernel sets g_wfLane.
#include "../wf/wf_trace.slangh"
static uint g_wfLane = 0u;
bool traceClosestSWRange(float3 o, float3 d, float minT, float maxT,
                         out int hitInst, out int hitTri, out float2 hitBc,
                         out bool hitFront, out float hitT) {
  Hit h;
  bool any = wfTraceClosest(g_wfLane, o, d, minT, maxT, h);
  hitInst = h.inst; hitTri = h.tri; hitBc = h.bc; hitFront = h.front; hitT = h.t;
  return any;
}
#else
bool traceClosestSWRange(float3 o, float3 d, float minT, float maxT,
                         out int hitInst, out int hitTri, out float2 hitBc,
                         out bool hitFront, out float hitT) {
#if defined(LUSDVIEW_SW_STATS)
#if LUSDVIEW_SW_STATS == 2
  ++g_swStat;
#endif
#endif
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
#endif  // LUSDVIEW_SW_WF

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
  uint gb = uint(mid) * GRAPH_FLOATS, sourceFace = uint(max(faceIds[tri], 0));

#if LUSDVIEW_SW_MATERIALX
  int gRoutes[kSwGraphMaxRoutes] = {0, 1, 2, 4, 44, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 26, 48, 5, 47, 0};
  float4 gv[kSwGraphMaxRoutes];
  swEvalGraphRoutes(uint(mid), gRoutes, 23, uv0, uv1, sourceFace, gv);
#endif
#if LUSDVIEW_SW_MATERIALX
  if (gb + uint(GRAPH_OUTPUTS) < uint(bufLen(graphRows))) {
    if (graphRows[gb + 1u] >= 0.0)
      s.base = max(gv[0].rgb,
                   float3(0.0));
    if (graphRows[gb + 2u] >= 0.0)
      s.metallic = clamp(gv[1].x, 0.0, 1.0);
    if (graphRows[gb + 3u] >= 0.0)
      s.roughness = clamp(gv[2].x, 0.02, 1.0);
    bool graphEmissionColor = graphRows[gb + 5u] >= 0.0;
    bool graphEmissionLuminance = graphRows[gb + 45u] >= 0.0;
    if (graphEmissionColor || graphEmissionLuminance) {
      float4 emission = lrtRows[ (uint(mid)) * 20u + (8u)];
      if (graphEmissionColor)
        emission.rgb = gv[3].rgb;
      if (graphEmissionLuminance)
        emission.w = gv[4].x;
      s.emission = max(emission.rgb, float3(0.0)) * max(emission.w, 0.0);
    }
    if (graphRows[gb + 7u] >= 0.0)
      s.subsurface = clamp(gv[5].x, 0.0, 1.0);
    if (graphRows[gb + 8u] >= 0.0)
      s.subsurfaceColor = max(gv[6].rgb, float3(0.0));
    if (graphRows[gb + 9u] >= 0.0)
      s.subsurfaceRadius = max(
          gv[7].rgb *
              max(lrtRows[ (uint(mid)) * 20u + (5u)].w, 0.0),
          float3(0.0));
    if (graphRows[gb + 10u] >= 0.0)
      s.specularWeight = clamp(gv[8].x, 0.0, 1.0);
    if (graphRows[gb + 11u] >= 0.0)
      s.specularColor = max(gv[9].rgb, float3(0.0));
    if (graphRows[gb + 12u] >= 0.0)
      s.transmission = clamp(gv[10].x, 0.0, 1.0);
    if (graphRows[gb + 13u] >= 0.0)
      s.transmissionColor = max(gv[11].rgb,
                                float3(0.0));
    if (graphRows[gb + 14u] >= 0.0)
      s.coatWeight = clamp(gv[12].x, 0.0, 1.0);
    if (graphRows[gb + 15u] >= 0.0)
      s.coatColor = max(gv[13].rgb, float3(0.0));
    if (graphRows[gb + 16u] >= 0.0)
      s.coatRoughness = clamp(gv[14].x, 0.02, 1.0);
    if (graphRows[gb + 17u] >= 0.0)
      s.sheenWeight = clamp(gv[15].x, 0.0, 1.0);
    if (graphRows[gb + 18u] >= 0.0)
      s.sheenColor = max(gv[16].rgb, float3(0.0));
    if (graphRows[gb + 19u] >= 0.0)
      s.sheenRoughness = clamp(gv[17].x, 0.02, 1.0);
    if (graphRows[gb + 20u] >= 0.0)
      s.ior = max(gv[18].x, 1.0001);
    if (graphRows[gb + 27u] >= 0.0)
      s.subsurfaceAnisotropy = clamp(
          gv[19].x,
          - 0.95, 0.95);
    if (graphRows[gb + 49u] >= 0.0)
      s.subsurfaceScatterAnisotropy = clamp(
          gv[20].x,
          - 0.95, 0.95);
  }
#endif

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

#if LUSDVIEW_SW_MATERIALX
  if (gb + 6u < uint(bufLen(graphRows)) && graphRows[gb + 6u] >= 0.0) {
    int normalNode = int(graphRows[gb + 6u]);
    uint normalOffset = gb + GRAPH_HEADER + uint(normalNode) * GRAPH_NODE;
    tangentNormal = gv[21].xyz;
    if (normalNode < int(graphRows[gb]) && int(graphRows[normalOffset]) == 3)
      tangentNormal = tangentNormal * 2.0 - 1.0;
    hasNormal = true;
  }
#endif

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

#if LUSDVIEW_SW_MATERIALX
    if (gb + uint(GRAPH_OUTPUTS) < uint(bufLen(graphRows)) && graphRows[gb + 48u] >= 0.0)
      coatDarkening = clamp(gv[22].x,
                            0.0, 1.0);
#endif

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

float3 swPtEnvironment(float3 d, bool cameraRay) {
  return swDomeBackground(d, srgbToLinear(pc.clearColor.rgb), cameraRay);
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

// Deferred shadow rays (wavefront shade kernel, LUSDVIEW_SW_WF_DEFER_SHADOW):
// light-sampling contributions are linear in visibility, so shade records the
// shadow ray and the unoccluded contribution, and a separate lean kernel
// traces it and adds weight * visibility. Slots: 0 surface NEE, 1 environment
// NEE, 2 Lambert-tail NEE. Without the define every hook is a no-op and
// contributions go straight into st.result (megakernel unchanged).
struct WfShadowReq {
  float3 p; float3 n; float3 ng; float3 dir; float3 weight;
  float maxT; uint lightIndex; int flags;
};
#if defined(LUSDVIEW_SW_WF_DEFER_SHADOW)
static WfShadowReq g_wfShadow[3];
static uint g_wfShadowMask;  // bit k: slot k recorded a shadow ray
static uint g_wfShadowSlot;
#endif
void ptShadowSlot(uint slot) {
#if defined(LUSDVIEW_SW_WF_DEFER_SHADOW)
  g_wfShadowSlot = slot;
#endif
}
// Add a light-sampling contribution of slot `slot` (visibility not applied
// when that slot deferred its shadow ray).
void ptAddDirect(inout float3 result, float3 c, uint slot) {
#if defined(LUSDVIEW_SW_WF_DEFER_SHADOW)
  if ((g_wfShadowMask & (1u << slot)) != 0u) { g_wfShadow[slot].weight += c; return; }
#endif
  result += c;
}

float3 swPtVisibility(SwPtSurface s, float3 direction, float maxT,
                    uint lightIndex, int flags) {
#if defined(LUSDVIEW_SW_WF_DEFER_SHADOW)
  {
    uint k = g_wfShadowSlot;
    g_wfShadow[k].p = s.p; g_wfShadow[k].n = s.n; g_wfShadow[k].ng = s.ng;
    g_wfShadow[k].dir = direction; g_wfShadow[k].maxT = maxT;
    g_wfShadow[k].lightIndex = lightIndex; g_wfShadow[k].flags = flags;
    g_wfShadow[k].weight = float3(0.0);
    g_wfShadowMask |= 1u << k;
    return float3(1.0);
  }
#endif
#if defined(WF_PROBE_NO_SHADOW)
  return float3(1.0);  // timing probe only: shadow rays always unoccluded
#endif
  if (gsChunkCount() > 0u) {
    int splat;
    traceCyclesSplats(s.p + s.n * 1e-4, direction, maxT,
                      swHash(pc.sampleIndex ^ lightIndex), splat);
    if (splat >= 0) return float3(0.0);
  }
#if defined(LUSDVIEW_SW_WF)
  // Any-hit pre-pass (exact): no hit -> visible; a light-linked hit that
  // blocks whatever else lies on the segment -> occluded. Only a hit that may
  // pass light (cutout, blend, unlinked) needs the ordered loop below.
  {
    Hit h;
    if (! wfTraceAny(g_wfLane, s.p + s.ng * 1.0e-4, direction, 1.0e-4, maxT, h))
      return float3(1.0);
    bool linked = lightIndex < 32u
        ? (insts[h.inst].shadowLightMask & (1u << lightIndex)) != 0u
        : (flags & (1 << 6)) != 0;
    if (linked) {
      float mode = 0.0;
      float alpha = swOpacityAtHit(h.inst, h.tri, h.bc, mode);
      if (mode < 0.5 || (mode < 1.5 && alpha > 0.0) || (mode > 1.5 && lightIndex == 32u))
        return float3(0.0);
    }
  }
#endif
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

// ---- Path integrator as resumable steps (shared by the Vulkan megakernel
// and the wavefront kernels). One loop iteration of swProductionPath is:
//   ptBeforeTrace -> trace -> ptAfterTrace -> [surface] -> ptAfterSurface*.
// The walk's channel/flight draws come before the trace (the trace consumes
// no random numbers, so the sequence is unchanged); a wavefront walk can then
// bound its traversal by the flight distance.
static const int PT_CONTINUE = 0;          // next iteration, bounce unchanged net
static const int PT_BREAK = 1;             // path finished
static const int PT_SURFACE_MAIN = 2;      // resolve surface, then ptAfterSurfaceMain
static const int PT_SURFACE_WALKEXIT = 3;  // resolve surface, then ptAfterSurfaceWalkExit
static const int PT_NEXT = 4;              // iteration done (++bounce)
static const int PT_LAMBERT_EXIT = 5;      // ptLambertTail at the walk's exit
static const int PT_LAMBERT_SSS = 6;       // ptLambertTail at a subsurface entry

struct PtState {
  float3 ro; float3 rd; float3 result; float3 throughput;
  uint seed; uint bounce;
  bool inSubsurface; bool previousDelta; bool lambertVertex;
  uint previousLightMask;
  float3 sigma; float3 scatterAlbedo; float3 walkW; float3 walkColor;
  float scatterG; float previousBsdfPdf; float previousEligiblePower;
  uint subsurfaceEvents; uint transparentEvents;
  float mediumIor[8]; float3 mediumSigma[8]; float3 mediumEmission[8];
  int mediumInstance[8]; int mediumDepth; int heroChannel;
  float walkFlight;
  int iid; int tri; float2 bc; bool front; float hitT; bool meshHit;
#if defined(LUSDVIEW_SW_SSS_GUIDE)
  // Dwivedi-guided walk (see swSssGuide*): entry normal (outward), phase
  // density of the current segment's direction, technique | hero << 4
  // (-1: unguided segment, e.g. the first one after entering).
  float3 walkN; float walkPhase; int walkTech;
#endif
};

void ptInit(inout PtState st, float3 ro, float3 rd, uint seed) {
  st.ro = ro; st.rd = rd; st.seed = seed; st.bounce = 0u;
  st.result = float3(0.0); st.throughput = float3(1.0);
  st.inSubsurface = false; st.previousDelta = true;
  st.lambertVertex = false;
  st.previousLightMask = 0xffffffffu;
  st.sigma = float3(0.0); st.scatterAlbedo = float3(1.0);
  st.walkW = float3(1.0); st.walkColor = float3(1.0);
  st.scatterG = 0.0; st.previousBsdfPdf = 0.0; st.previousEligiblePower = 0.0;
  st.subsurfaceEvents = 0u;
  st.transparentEvents = 0u;
  st.mediumDepth = 0; st.heroChannel = - 1;
  for (int level = 0; level < 8; ++ level) {
    st.mediumIor[level] = 1.0; st.mediumSigma[level] = float3(0.0);
    st.mediumEmission[level] = float3(0.0); st.mediumInstance[level] = - 1;
  }
  st.walkFlight = 0.0;
  st.iid = - 1; st.tri = - 1; st.bc = float2(0.0); st.front = true;
  st.hitT = 1.0e30; st.meshHit = false;
#if defined(LUSDVIEW_SW_SSS_GUIDE)
  st.walkN = float3(0.0, 0.0, 1.0); st.walkPhase = 0.0; st.walkTech = - 1;
#endif
}

#if defined(LUSDVIEW_SW_SSS_GUIDE)
// Dwivedi-guided subsurface walk (zero-variance theory; Krivanek & d'Eon
// 2014, Meng et al. 2016; the Cycles random walk, D9932). After each scatter
// the direction comes from a mixture: the phase function, or a Dwivedi lobe
// around the entry normal (toward the surface, or away from it), whose flight
// is stretched or shortened along the normal. The path weight divides by the
// full mixture density over channels and techniques, so it stays unbiased.
// Runtime switch: g_sssGuide (the walk kernel sets it).
static bool g_sssGuide = false;
static const float kSssGuideBackward = 0.1;  // share of guided samples pointing inward

float swSssGuideFraction(float g) { return 1.0 - max(0.5, pow(abs(g), 0.125)); }

// Dwivedi diffusion length v(alpha) (Meng et al. 2016, Eq. 67); > 1.
float3 swSssDiffusionLength(float3 a)
{
  a = clamp(a, float3(1.0e-4), float3(0.999999));
  return float3(1.0) / sqrt(max(float3(1.0) - pow(a, float3(2.44294) - 0.0215813 * a + 0.578637 / a),
                                float3(1.0e-12)));
}

float swSssHgPdf(float cosT, float g)
{
  float g2 = g * g;
  float den = max(1.0 + g2 - 2.0 * g * cosT, 1.0e-6);
  return (1.0 - g2) / (12.5663706 * den * sqrt(den));
}

// Guiding applies to this walk (every active channel has a finite v > 1).
bool swSssGuideOk(PtState st, float3 act, out float3 v)
{
  v = swSssDiffusionLength(st.scatterAlbedo);
  return g_sssGuide && swSssGuideFraction(st.scatterG) > 0.0 &&
         all((v > float3(1.0001)) || (act < float3(0.5)));
}
#endif

int ptBeforeTrace(inout PtState st) {
  if (st.inSubsurface) {
    float3 act = float3((st.sigma > float3(0.0)));
    float wsum = dot(st.walkW, act);
    if (! (wsum > 0.0)) return PT_BREAK;
    float stk;
#if defined(LUSDVIEW_SW_SSS_GUIDE)
    if (g_sssGuide && st.walkTech >= 0) {
      uint hero = uint(st.walkTech) >> 4u, tech = uint(st.walkTech) & 15u;
      float3 v = swSssDiffusionLength(st.scatterAlbedo);
      float vh = hero == 0u ? v.x : (hero == 1u ? v.y : v.z);
      float c = dot(st.rd, st.walkN);
      float stretch = tech == 1u ? 1.0 - c / vh : (tech == 2u ? 1.0 + c / vh : 1.0);
      stk = (hero == 0u ? st.sigma.x : (hero == 1u ? st.sigma.y : st.sigma.z)) * stretch;
    } else
#endif
    {
    float up = swRandom(st.seed) * wsum;
    if (act.x > 0.0 && up < st.walkW.x) stk = st.sigma.x;
    else {
      if (act.x > 0.0) up -= st.walkW.x;
      stk = (act.y > 0.0 && (up < st.walkW.y || act.z <= 0.0)) ? st.sigma.y : st.sigma.z;
    }
    }
    float flight = - log(max(1.0e-7, 1.0 - swRandom(st.seed))) / max(stk, 1.0e-5);
    st.walkFlight = flight;
  }
  return PT_CONTINUE;
}

int ptWalkStep(inout PtState st, uint maxSubsurfaceEvents) {
  float3 act = float3((st.sigma > float3(0.0)));
  float wsum = dot(st.walkW, act);
  if (! (wsum > 0.0)) return PT_BREAK;
  float flight = st.walkFlight;
  bool capped = flight < st.hitT && st.subsurfaceEvents >= maxSubsurfaceEvents;
  bool scatter = flight < st.hitT && ! capped;
  if (! capped) {
    float d = scatter ? flight : st.hitT;
    float3 e = exp(- st.sigma * d);
    if (scatter) e *= st.sigma;
    float den = dot(st.walkW * e, act) / wsum;
#if defined(LUSDVIEW_SW_SSS_GUIDE)
    float3 fe = e;  // f / phase for the guided estimator
    if (g_sssGuide && st.walkTech >= 0) {
      // Full density of this (direction, distance) over channels and techniques.
      float3 v = swSssDiffusionLength(st.scatterAlbedo);
      float3 lg = log((v + float3(1.0)) / (v - float3(1.0)));
      float c = dot(st.rd, st.walkN);
      float gf = swSssGuideFraction(st.scatterG);
      float3 sf = st.sigma * (float3(1.0) - c / v), sb = st.sigma * (float3(1.0) + c / v);
      float3 tf = exp(- sf * d), tb = exp(- sb * d);
      if (scatter) { tf *= sf; tb *= sb; }
      float3 df = float3(1.0) / ((v - c) * lg * 6.28318531);
      float3 db = float3(1.0) / ((v + c) * lg * 6.28318531);
      float3 pj = gf * ((1.0 - kSssGuideBackward) * df * tf + kSssGuideBackward * db * tb) +
                  (1.0 - gf) * st.walkPhase * e;
      den = dot(st.walkW * pj, act) / wsum;
      fe = st.walkPhase * e;
    }
    if (! (den > 0.0)) return PT_BREAK;
    float3 g = scatter ? st.scatterAlbedo * fe : fe;
#else
    if (! (den > 0.0)) return PT_BREAK;
    float3 g = scatter ? st.scatterAlbedo * e : e;
#endif
    st.walkW = lerp(st.walkW, st.walkW * g / den, act);
  }
  if (scatter) {
    st.ro += st.rd * flight;
#if defined(LUSDVIEW_SW_SSS_GUIDE)
    float3 gv;
    st.walkTech = - 1;
    if (st.subsurfaceEvents + 2u < maxSubsurfaceEvents && swSssGuideOk(st, act, gv)) {
      // Hero channel by walk weight; it samples both direction and flight.
      float up = swRandom(st.seed) * wsum;
      uint hero = 2u;
      if (act.x > 0.0 && up < st.walkW.x) hero = 0u;
      else {
        if (act.x > 0.0) up -= st.walkW.x;
        if (act.y > 0.0 && (up < st.walkW.y || act.z <= 0.0)) hero = 1u;
      }
      float gf = swSssGuideFraction(st.scatterG);
      float u = swRandom(st.seed);
      uint tech = u < gf * (1.0 - kSssGuideBackward) ? 1u : (u < gf ? 2u : 0u);
      float3 old = st.rd;
      if (tech == 0u) {
        st.rd = swPtHg(old, st.scatterG, st.seed);
      } else {
        float vh = hero == 0u ? gv.x : (hero == 1u ? gv.y : gv.z);
        float lh = log((vh + 1.0) / (vh - 1.0));
        float c = clamp(vh - (vh + 1.0) * exp(- swRandom(st.seed) * lh), - 1.0, 1.0);
        if (tech == 2u) c = - c;
        float s = sqrt(max(0.0, 1.0 - c * c)), phi = 6.28318531 * swRandom(st.seed);
        float3 t, b; swPtBasis(st.walkN, 0.0, t, b);
        st.rd = normalize(t * (s * cos(phi)) + b * (s * sin(phi)) + st.walkN * c);
      }
      st.walkPhase = swSssHgPdf(dot(old, st.rd), st.scatterG);
      st.walkTech = int(tech | (hero << 4u));
    } else
#endif
    st.rd = swPtHg(st.rd, st.scatterG, st.seed);
    ++ st.subsurfaceEvents; -- st.bounce;
#if defined(LUSDVIEW_SW_STATS)
#if LUSDVIEW_SW_STATS == 1
    ++g_swStat;
#endif
#endif
    return PT_CONTINUE;
  }
  st.throughput *= lerp(st.walkColor, st.walkW, act);
  st.inSubsurface = false;
  if (! st.meshHit) return PT_BREAK;
  return PT_SURFACE_WALKEXIT;
}

int ptAfterTrace(inout PtState st, uint maxDepth, uint maxSubsurfaceEvents) {
  float segmentT = st.meshHit ? st.hitT : 1.0e30;
  int splat = - 1;
  if (! st.inSubsurface && gsChunkCount() > 0u)
    segmentT = traceCyclesSplats(st.ro, st.rd, segmentT, st.seed ^ st.bounce, splat);

  float3 lightEmission;
  float lightT;
  int lightIndex;
  bool lightHit = st.bounce > 0u && st.previousDelta && ! st.lambertVertex &&
      ! st.inSubsurface && swPtDeltaAreaLight(st.ro, st.rd, segmentT, st.previousLightMask,
                                         lightEmission, lightT, lightIndex);
  if (! lightHit && st.bounce > 0u && ! st.previousDelta && ! st.lambertVertex &&
      ! st.inSubsurface && st.mediumDepth == 0 && st.previousEligiblePower > 0.0 &&
      st.previousBsdfPdf > 0.0 &&
      swPtDeltaAreaLight(st.ro, st.rd, segmentT, st.previousLightMask, lightEmission,
                         lightT, lightIndex) && lightIndex >= 0) {



    uint hl = uint(lightIndex);
    float area = lightRows[hl * 20u + 5u].w;
    float cosE = max(- dot(st.rd, normalize(lightRows[hl * 20u + 2u].xyz)), 1.0e-6);
    float selectPdf = swPtLum(lightRows[hl * 20u + 3u].rgb) * max(area, 1.0) /
                      st.previousEligiblePower;
    float lightPdf = selectPdf * lightT * lightT / (max(area, 1.0e-7) * cosE);
    st.result += st.throughput * lightEmission * swPtPower(st.previousBsdfPdf, lightPdf);
  }
  if (! st.inSubsurface && st.mediumDepth > 0 && (lightHit || st.meshHit || splat >= 0)) {
    float distance = lightHit ? lightT : segmentT;
    float3 ms = st.mediumSigma[st.mediumDepth];
    float3 tr = exp(- ms * distance);
    float3 integral = float3(
        ms.x > 1.0e-6 ? (1.0 - tr.x) / ms.x : distance,
        ms.y > 1.0e-6 ? (1.0 - tr.y) / ms.y : distance,
        ms.z > 1.0e-6 ? (1.0 - tr.z) / ms.z : distance);
    st.result += st.throughput * st.mediumEmission[st.mediumDepth] * integral;
    st.throughput *= tr;
  }
  if (lightHit) {
    st.result += st.throughput * lightEmission;

    if (st.mediumDepth > 0) return PT_BREAK;
  }
  if (splat >= 0) {
    st.result += st.throughput * cyclesSplatRadiance(splat, st.rd);
    return PT_BREAK;
  }
  if (! st.meshHit) {
    if (! st.inSubsurface) {
      float envPdf = swPtEnvironmentPdf(st.rd);
      st.result += st.throughput * swPtEnvironment(st.rd, st.bounce == 0u) *
                (st.previousDelta ? 1.0 : swPtPower(st.previousBsdfPdf, envPdf));
    }
    return PT_BREAK;
  }
  swGeomPropTri = st.tri;
  swGeomPropBc = st.bc;
  if (! st.inSubsurface && st.transparentEvents < 16u) {
    int alphaMid = triMat[st.tri];
    float alphaMode = alphaMid >= 0
        ? matRows[ (alphaMid) * 3u + (1u)].z
        : (insts[st.iid].tint.a < 1.0 ? 2.0 : 0.0);
    if (alphaMode > 1.5) {
      float opacity = swOpacityAtHit(st.iid, st.tri, st.bc, alphaMode);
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
      if (! dielectricBlend && opacity < 1.0 && swRandom(st.seed) >= opacity) {
        st.ro += st.rd * (st.hitT + 1.0e-4);
        ++ st.transparentEvents;
        st.bounce = st.bounce == 0u ? 0xffffffffu : st.bounce - 1u;
        return PT_CONTINUE;
      }
    }
  }


  if (st.inSubsurface) return ptWalkStep(st, maxSubsurfaceEvents);
  return PT_SURFACE_MAIN;
}

// Lambertian vertex: NEE on a white Lambert lobe, then a cosine bounce. The
// walk exit and the un-walked subsurface channels share it, so the NEE (light
// sampling + shadow traversal) is inlined once per kernel, not twice.
int ptLambertTail(inout PtState st, SwPtSurface s, bool walkExit) {
  float3 n = s.n, ng = s.ng, offset = s.ng;
  if (walkExit) {
    float3 no = dot(s.ng, st.rd) > 0.0 ? s.ng : - s.ng;
    s.p = st.ro + st.rd * st.hitT;
    n = no; ng = no; offset = no;
  }
  ptShadowSlot(2u);
  ptAddDirect(st.result, st.throughput * swPtLambertDirect(s, n, ng, st.iid, st.seed), 2u);
  st.lambertVertex = true;
  st.ro = s.p + offset * 1.0e-4; st.rd = swPtCosine(n, st.seed);
  return PT_NEXT;
}

int ptAfterSurfaceWalkExit(inout PtState st, SwPtSurface sx) {
  return PT_LAMBERT_EXIT;
}

int ptAfterSurfaceMain(inout PtState st, SwPtSurface s, uint maxDepth,
                       uint rrDepth, uint maxSubsurfaceEvents) {
  st.result += st.throughput * s.emission;
  bool dielectricDelta = s.transmission > 0.999 && s.metallic < 0.001 &&
                         s.roughness <= 0.021 && s.coatWeight <= 0.0;
  bool neeMisPending = false; float3 neeMisDir; float neeMisLightPdf = 0.0;
  float3 neeMisC = float3(0.0);
  st.previousEligiblePower = 0.0;
  if (! dielectricDelta) {
    bool allowDefer = st.bounce + 1u < maxDepth && st.mediumDepth == 0;
#if defined(WF_PROBE_NO_NEE)
    float3 direct = float3(0.0);  // timing probe only: no light sampling
#else
    ptShadowSlot(0u);
    float3 direct = swPtSampleDirectMis(s, st.iid, - st.rd, st.seed, allowDefer, neeMisPending,
                                      neeMisDir, neeMisLightPdf,
                                      st.previousEligiblePower);
#endif
    if (neeMisPending) neeMisC = st.throughput * direct;
    else ptAddDirect(st.result, st.throughput * direct, 0u);
  }
  st.lambertVertex = false;
  st.previousLightMask = insts[st.iid].directLightMask;
  float fr = (s.ior - 1.0) / (s.ior + 1.0);
  float3 f0 = lerp(s.specularColor * (fr * fr * s.specularWeight), s.base, s.metallic);
  f0 = swApplyThinFilm(f0, max(dot(s.n, - st.rd), 0.0), s.thinFilmWeight,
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
      (st.mediumDepth > 0 && st.mediumInstance[st.mediumDepth] == st.iid) ||
      (! st.front && st.mediumDepth == 0);
  float interfaceEtaI = boundaryExiting && st.mediumDepth == 0
      ? s.ior : st.mediumIor[st.mediumDepth];
  float interfaceEtaT = boundaryExiting
      ? st.mediumIor[max(st.mediumDepth - 1, 0)] : s.ior;
  float interfaceFr = swPtFresnelDielectric(
      max(dot(s.n, - st.rd), 0.0), interfaceEtaI, interfaceEtaT);
  float3 interfaceF = clamp(f0 * (interfaceFr / max(fr * fr, 1.0e-6)),
                          float3(0.0), float3(1.0));
  transmissionC *= float3(1.0) - interfaceF;
  float entry = (st.subsurfaceEvents < maxSubsurfaceEvents ? s.subsurface : 0.0) *
                (1.0 - s.metallic) * (1.0 - s.transmission);

  float3 subsurfaceC =
      (float3(1.0) - swPtFresnelOpenPbr(max(dot(s.n, - st.rd), 0.0), f0, s)) * entry;
  float cr = (s.coatIor - 1.0) / (s.coatIor + 1.0);
  float3 coatF0 = s.coatColor * cr * cr;
  float3 coatC = coatF0 * s.coatWeight;
  float wd = swPtLum(diffuseC) + swPtLum(sheenC);
  float wt = swPtLum(transmissionC), ws = swPtLum(subsurfaceC);
  float wg = swPtLum(dielectricDelta ? interfaceF : f0);
  float wc = swPtLum(coatC);
  float sum = wd + wt + ws + wg + wc;
  if (sum <= 1.0e-7) { if (neeMisPending) ptAddDirect(st.result, neeMisC, 0u); return PT_BREAK; }
  float pd = wd / sum, pg = dielectricDelta ? 0.0 : wg / sum, pcg = wc / sum;
  if (neeMisPending) {

    float bsdfPdf = 0.0;
    swPtEvaluateReflection(s, - st.rd, neeMisDir, diffuseC, f0, sheenC, coatF0,
                           pd, pg, pcg, bsdfPdf);
    ptAddDirect(st.result, neeMisC * swPtPower(neeMisLightPdf, bsdfPdf), 0u);
  }
  float envPdf = 0.0;
  float3 envDir = swPtSampleEnvironment(st.seed, envPdf);
  float envNl = max(dot(s.n, envDir), 0.0);
  if (! dielectricDelta && envNl > 0.0 && dot(s.ng, envDir) > 0.0) {
    float bsdfPdf;
    float3 f = swPtEvaluateReflection(s, - st.rd, envDir, diffuseC, f0, sheenC,
                                    coatF0, pd, pg, pcg, bsdfPdf);
    ptShadowSlot(1u);
    float3 envVisibility = swPtVisibility(s, envDir, 1.0e30,
                                         32u, 1 << 6);
    if (max(max(envVisibility.r, envVisibility.g), envVisibility.b) >
        1.0e-4) {
      ptAddDirect(st.result, st.throughput * f * envNl * swPtEnvironment(envDir, false) *
                envVisibility * (swPtPower(envPdf, bsdfPdf) / envPdf), 1u);
    }
  }
  float xi = swRandom(st.seed) * sum;
  float3 nextDir = float3(0.0), weight = float3(0.0);
  bool reflectionSample = false;
  if ( (xi -= wt) < 0.0) {
    float prob = wt / sum;
    if (st.heroChannel < 0 && s.dispersion > 0.0 && s.dispersionAbbe > 0.0) {
      st.heroChannel = min(int(swRandom(st.seed) * 3.0), 2);
      transmissionC *= st.heroChannel == 0 ? float3(3.0, 0.0, 0.0)
                     : st.heroChannel == 1 ? float3(0.0, 3.0, 0.0)
                                        : float3(0.0, 0.0, 3.0);
    }
    float materialIor = swPtSpectralIor(
        s.ior, s.dispersionAbbe, s.dispersion,
        st.heroChannel < 0 ? 1 : st.heroChannel);
    float incidentIor = boundaryExiting && st.mediumDepth == 0
        ? materialIor : st.mediumIor[st.mediumDepth];
    float transmittedIor = boundaryExiting
        ? st.mediumIor[max(st.mediumDepth - 1, 0)] : materialIor;
    float eta = incidentIor / transmittedIor;
    if (s.thinWalled) eta = 1.0;
    nextDir = s.thinWalled ? st.rd : refract(st.rd, s.n, eta);
    bool tir = dot(nextDir, nextDir) < 1.0e-8;
    if (tir) nextDir = reflect(st.rd, s.n);
    weight = transmissionC / max(prob, 1.0e-6);
    if (! tir && ! s.thinWalled) {
      if (! boundaryExiting && st.mediumDepth < 7) {
        ++ st.mediumDepth; st.mediumIor[st.mediumDepth] = materialIor;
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
        st.mediumSigma[st.mediumDepth] = extinction;
        st.mediumEmission[st.mediumDepth] = s.volumeEmission;
        st.mediumInstance[st.mediumDepth] = st.iid;
      } else if (boundaryExiting && st.mediumDepth > 0) {
        int matched = st.mediumDepth;
        for (int level = st.mediumDepth; level > 0; -- level)
          if (st.mediumInstance[level] == st.iid) { matched = level; break; }
        st.mediumDepth = matched - 1;
      }
    }
    st.previousDelta = true;
  } else if ( (xi -= ws) < 0.0) {
    float prob = ws / sum;
    weight = subsurfaceC / max(prob, 1.0e-6);
    // subsurface_anisotropy (standard_surface) and subsurface_scatter_anisotropy
    // (OpenPBR) are the same HG g; at most one is authored per material.
    st.scatterG = clamp(s.subsurfaceAnisotropy + s.subsurfaceScatterAnisotropy,
                     - 0.95, 0.95);
    float3 color = clamp(s.subsurfaceColor, float3(0.0), float3(0.999999));
    float3 similarity = float3(4.09712) + float3(4.20863) * color -
        sqrt(float3(9.59217) + float3(41.6808) * color +
             float3(17.7126) * color * color);
    float3 similarity2 = similarity * similarity;
    st.scatterAlbedo = clamp( (float3(1.0) - similarity2) /
        max(float3(1.0) - st.scatterG * similarity2, float3(1.0e-6)),
        float3(0.0), float3(0.999999));
    float rmax = max(s.subsurfaceRadius.x,
                     max(s.subsurfaceRadius.y, s.subsurfaceRadius.z));
    bool3 walked = bool3(s.subsurfaceRadius.x > 1.0e-7 && s.subsurfaceRadius.x > 1.0e-4 * rmax,
                         s.subsurfaceRadius.y > 1.0e-7 && s.subsurfaceRadius.y > 1.0e-4 * rmax,
                         s.subsurfaceRadius.z > 1.0e-7 && s.subsurfaceRadius.z > 1.0e-4 * rmax);
    st.sigma = lerp(float3(0.0), float3(1.0) / max(s.subsurfaceRadius, float3(1.0e-30)), float3(walked));
    st.walkW = float3(1.0); st.walkColor = s.subsurfaceColor;
    st.throughput *= weight; st.previousDelta = true; ++ st.subsurfaceEvents;
    {


      float3 act = float3(walked);
      float nact = act.x + act.y + act.z, qd = (3.0 - nact) / 3.0;
      if (qd > 0.0 && swRandom(st.seed) < qd) {
        st.throughput *= (float3(1.0) - act) * s.subsurfaceColor / qd;
        return PT_LAMBERT_SSS;
      }
      st.throughput *= act / (1.0 - qd);
    }

    st.ro = s.p - s.ng * 1.0e-5;
    st.rd = swPtSssEntryDir(s.n, s.ng, - st.rd, s.roughness, s.ior,
                            s.specularWeight, st.seed);
#if defined(LUSDVIEW_SW_SSS_GUIDE)
    st.walkN = dot(s.ng, st.rd) < 0.0 ? s.ng : - s.ng;  // outward at the entry
    st.walkTech = - 1; st.walkPhase = 0.0;
#endif
    st.inSubsurface = true; return PT_NEXT;
  } else if ( (xi -= wc) < 0.0) {
    float pdf;
    nextDir = swPtSampleGgx(s.coatN, - st.rd, s.coatRoughness,
                            s.coatAnisotropy, s.coatRotation, st.seed, pdf);
    float nl = max(dot(s.coatN, nextDir), 0.0);
    if (nl <= 0.0 || pdf <= 1.0e-8) return PT_BREAK;
    reflectionSample = true; st.previousDelta = false;
  } else if ( (xi -= wg) < 0.0) {
    if (dielectricDelta) {
      nextDir = reflect(st.rd, s.n);
      weight = interfaceF / max(wg / sum, 1.0e-6);
      st.previousDelta = true;
    } else {
      float pdf;
      nextDir = swPtSampleGgx(s.n, - st.rd, s.roughness, s.anisotropy,
                              s.anisotropyRotation, st.seed, pdf);
      float nl = max(dot(s.n, nextDir), 0.0);
      if (nl <= 0.0 || pdf <= 1.0e-8) return PT_BREAK;
      reflectionSample = true; st.previousDelta = false;
    }
  } else {
    nextDir = swPtCosine(s.n, st.seed);
    reflectionSample = true; st.previousDelta = false;
  }
  if (reflectionSample) {
    if (dot(s.ng, nextDir) <= 0.0) return PT_BREAK;
    float pdf;
    float3 reflection = swPtEvaluateReflection(
        s, - st.rd, nextDir, diffuseC, f0, sheenC, coatF0,
        pd, pg, pcg, pdf);
    float nl = max(dot(s.n, nextDir), 0.0);
    if (pdf <= 1.0e-8 || nl <= 0.0) return PT_BREAK;
    weight = reflection * (nl / pdf);
    st.previousBsdfPdf = pdf;
  } else st.previousBsdfPdf = 0.0;
  st.throughput *= max(weight, float3(0.0));
  if (any(isnan(st.throughput)) || any(isinf(st.throughput)) ||
      max(st.throughput.x, max(st.throughput.y, st.throughput.z)) < 1.0e-5) return PT_BREAK;
  if (st.bounce + 1u >= rrDepth) {
    float survive = clamp(max(st.throughput.x,
                              max(st.throughput.y, st.throughput.z)), 0.05, 0.95);
    if (swRandom(st.seed) > survive) return PT_BREAK;
    st.throughput /= survive;
  }
  st.ro = s.p + s.ng * sign(dot(s.ng, nextDir)) * 1.0e-4; st.rd = nextDir;
  return PT_NEXT;
}

float3 swProductionPath(float3 ro, float3 rd, uint seed, uint maxDepth,
                      uint rrDepth, uint maxSubsurfaceEvents) {
  PtState st;
  ptInit(st, ro, rd, seed);
  [loop] for (; st.bounce < maxDepth; ++ st.bounce) {
    if (ptBeforeTrace(st) == PT_BREAK) break;
    st.meshHit = swTraceAccepted(st.ro, st.rd, 1.0e-4, 1.0e30, st.iid, st.tri,
                                 st.bc, st.front, st.hitT);
    int act = ptAfterTrace(st, maxDepth, maxSubsurfaceEvents);
    if (act == PT_BREAK) break;
    if (act == PT_CONTINUE) continue;
    SwPtSurface s;
    swResolvePtSurface(st.iid, st.tri, st.bc, st.front, - st.rd, s);
    act = act == PT_SURFACE_WALKEXIT
        ? ptAfterSurfaceWalkExit(st, s)
        : ptAfterSurfaceMain(st, s, maxDepth, rrDepth, maxSubsurfaceEvents);
    if (act == PT_LAMBERT_EXIT || act == PT_LAMBERT_SSS)
      act = ptLambertTail(st, s, act == PT_LAMBERT_EXIT);
    if (act == PT_BREAK) break;
  }
  return max(st.result, float3(0.0));
}



#ifndef LUSDVIEW_SW_NO_MAIN  // wavefront kernels supply their own entry
#if defined(LUSDVIEW_SW_D3D12)
// D3D12 has no dispatch base: the host dispatches one band of rows per
// submission (GPU watchdog) and passes the band's first row here.
cbuffer SwBand : register(b1) { uint swBandY0; uint swBandX0; };
#endif

[shader("compute")]
[numthreads(8, 8, 1)]
void main(uint3 gl_GlobalInvocationID : SV_DispatchThreadID) {
  int2 px = int2(gl_GlobalInvocationID.xy);
#if defined(LUSDVIEW_SW_D3D12)
  px.y += int(swBandY0);
  px.x += int(swBandX0);
#endif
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
#if LUSDVIEW_SW_PATH_ONLY
  {
    uint seed = swHash(uint(max(px.x, 0)) * 1973u ^
                       uint(max(px.y, 0)) * 9277u ^
                       (pc.sampleIndex + 1u) * 26699u ^
                       ( (pc.pathParams >> 16u) & 0x7fu));
    uint depth = max(pc.pathParams & 0xffu, 1u);
    uint rrDepth = min( (pc.pathParams >> 8u) & 0xffu, depth);
    uint sssEvents = max( (pc.pathParams >> 23u) & 0xffu, 1u);
    outc = swProductionPath(origin, dir, seed, depth, rrDepth, sssEvents);
#if defined(LUSDVIEW_SW_STATS)
    outc = float3(float(g_swStat));
#endif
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
#else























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
#if LUSDVIEW_SW_MATERIALX
    uint graphBase = uint(mid) * GRAPH_FLOATS;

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
#endif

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
#endif
}
#endif  // LUSDVIEW_SW_NO_MAIN
