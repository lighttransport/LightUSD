// lusdview RT kernel (Slang) - BVH / instance records shared by every backend.
// Layouts match rt_bvh.hh Node and rt_scene_build.hh Inst (scalar packing:
// float3 = 12 bytes). Matrices are explicit float4 rows: no Slang/GLSL
// matrix-convention ambiguity (see slang.cmake's note on -matrix-layout).
module bvh;

public struct Node
{
    public float3 bmin;
    public float3 bmax;
    public int left;
    public int right;
    public int count;
};

public struct Inst
{
    public float4 w2o[3];  // world->object, row-major 3x4
    public float4 o2w[3];  // object->world, row-major 3x4
    public float4 tint;
    public int blasRoot;
    public int instId;
    public uint directLightMask;
    public uint shadowLightMask;
};

public float3 xformPoint(float4 m[3], float3 p)
{
    return float3(dot(m[0].xyz, p) + m[0].w, dot(m[1].xyz, p) + m[1].w, dot(m[2].xyz, p) + m[2].w);
}

public float3 xformDir(float4 m[3], float3 d)
{
    return float3(dot(m[0].xyz, d), dot(m[1].xyz, d), dot(m[2].xyz, d));
}

public bool boxHit(float3 bmin, float3 bmax, float3 o, float3 inv, float best)
{
    float3 a = (bmin - o) * inv;
    float3 b = (bmax - o) * inv;
    float3 lo = min(a, b), hi = max(a, b);
    return max(max(lo.x, lo.y), max(lo.z, 0.0)) <= min(min(min(hi.x, hi.y), hi.z) * 1.0000004, best);
}

// Watertight ray/triangle test (Woop, Benthin and Wald 2013); a, b, c are the
// vertices relative to the ray origin. Port of raytrace_swbvh.comp's triHitSW.
public bool triHitSW(float3 a, float3 b, float3 c, float3 d, out float t, out float u, out float v)
{
    t = 0.0; u = 0.0; v = 0.0;
    float3 ad = abs(d);
    if (ad.x > ad.y && ad.x > ad.z) { a = a.yzx; b = b.yzx; c = c.yzx; d = d.yzx; }
    else if (ad.y > ad.z) { a = a.zxy; b = b.zxy; c = c.zxy; d = d.zxy; }
    precise float iz = 1.0 / d.z;
    precise float2 s = d.xy * iz;
    precise float2 pa = a.xy - s * a.z;
    precise float2 pb = b.xy - s * b.z;
    precise float2 pc = c.xy - s * c.z;
    precise float3 p = float3(pc.x * pb.y, pa.x * pc.y, pb.x * pa.y);
    precise float3 q = float3(pc.y * pb.x, pa.y * pc.x, pb.y * pa.x);
    if (!(all(p >= q) || all(p <= q))) return false;
    float3 w = p - q;
    float det = w.x + w.y + w.z;
    if (det == 0.0) return false;
    w /= det;
    t = (w.x * a.z + w.y * b.z + w.z * c.z) * iz;
    u = clamp(w.y, 0.0, 1.0);
    v = clamp(w.z, 0.0, 1.0);
    return true;
}

public struct Hit
{
    public int inst;
    public int tri;
    public float2 bc;
    public bool front;
    public float t;
};

// Two-level closest-hit traversal over a merged tagged stack (inst < 0 = TLAS
// node in world space, else BLAS node of that instance in object space).
// Port of raytrace_swbvh.comp traceClosestSWRange; scene access is through
// the ISceneGeometry interface so each backend binds its own buffers.
public interface ISceneGeometry
{
    uint tlasNodeCount();
    Node tlasNode(int i);
    Node blasNode(int i);
    Inst inst(int i);
    float3 triVertex(int tri, int k);
};

public bool traceClosest<S : ISceneGeometry>(S scene, float3 o, float3 d, float minT, float maxT,
                                             out Hit hit)
{
    hit.inst = -1; hit.tri = -1; hit.bc = float2(0.0); hit.front = true; hit.t = maxT;
    if (scene.tlasNodeCount() == 0u) return false;
    float3 invD = 1.0 / d;
    int stackNode[64];
    int stackInst[64];
    int sp = 0;
    stackNode[sp] = 0; stackInst[sp] = -1; sp++;
    [loop]
    while (sp > 0)
    {
        sp--;
        int nodeIdx = stackNode[sp];
        int instIdx = stackInst[sp];
        if (instIdx < 0)
        {
            Node n = scene.tlasNode(nodeIdx);
            if (!boxHit(n.bmin, n.bmax, o, invD, hit.t)) continue;
            if (n.count > 0)
            {
                [loop]
                for (int j = 0; j < n.count; ++j)
                {
                    int ii = n.left + j;
                    if (sp >= 64) break;
                    stackNode[sp] = scene.inst(ii).blasRoot;
                    stackInst[sp] = ii;
                    sp++;
                }
            }
            else if (sp + 2 <= 64)
            {
                stackNode[sp] = n.left; stackInst[sp] = -1; sp++;
                stackNode[sp] = n.right; stackInst[sp] = -1; sp++;
            }
        }
        else
        {
            Inst inst = scene.inst(instIdx);
            float3 oo = xformPoint(inst.w2o, o);
            float3 od = xformDir(inst.w2o, d);
            float odLen = length(od);
            float3 oInv = 1.0 / od;
            Node n = scene.blasNode(nodeIdx);
            float bestObj = hit.t * odLen;
            if (!boxHit(n.bmin, n.bmax, oo, oInv, bestObj)) continue;
            if (n.count > 0)
            {
                [loop]
                for (int j = 0; j < n.count; ++j)
                {
                    int tri = n.left + j;
                    float3 v0 = scene.triVertex(tri, 0);
                    float3 v1 = scene.triVertex(tri, 1);
                    float3 v2 = scene.triVertex(tri, 2);
                    float tObj, u, v;
                    if (!triHitSW(v0 - oo, v1 - oo, v2 - oo, od, tObj, u, v)) continue;
                    if (tObj < minT * odLen || tObj >= bestObj) continue;
                    bestObj = tObj;
                    hit.t = tObj / max(odLen, 1e-12);
                    hit.inst = instIdx;
                    hit.tri = tri;
                    hit.bc = float2(u, v);
                    hit.front = dot(od, cross(v1 - v0, v2 - v0)) < 0.0;
                }
            }
            else if (sp + 2 <= 64)
            {
                stackNode[sp] = n.left; stackInst[sp] = instIdx; sp++;
                stackNode[sp] = n.right; stackInst[sp] = instIdx; sp++;
            }
        }
    }
    return hit.inst >= 0;
}

public float3 swPlanePoint(float3 ro, float3 rd, float3 n, float planeD) {
  float denom = dot(n, rd);
  float t = abs(denom) > 1e-7 ? (planeD - dot(n, ro)) / denom : 0.0;
  return ro + rd * t;
}

public float3 swBarycentric(float3 p, float3 v0, float3 e1, float3 e2) {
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
