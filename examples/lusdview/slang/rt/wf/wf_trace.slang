// Wavefront closest-hit traversal tuned for small kernels on AMD:
//  - the stack lives in groupshared memory (dynamically indexed local arrays
//    spill to scratch), one 32-bit entry per node: 2-bit kind + 30-bit index;
//  - ordered descent (near child first, far child pushed);
//  - the caller's maxT bounds the search (subsurface walks pass the sampled
//    flight distance, so short interior rays touch few nodes).
// Kinds: 0 TLAS node (world space), 1 instance (index = inst), 2 BLAS node of
// the current instance. BLAS entries always sit above the instance entry that
// produced them, so "current instance" is a register, not a stack field.
module wf_trace;
import rt.core.bvh;
import rt.wf.wf_bindings;

public static const uint kWfGroupThreads = 64u;
public static const uint kWfStack = 48u;
groupshared uint gWfStack[kWfGroupThreads * kWfStack];

float boxEnter(Node n, float3 o, float3 inv, float best)
{
    float3 a = (n.bmin - o) * inv;
    float3 b = (n.bmax - o) * inv;
    float3 lo = min(a, b), hi = max(a, b);
    float tn = max(max(lo.x, lo.y), max(lo.z, 0.0));
    float tf = min(min(hi.x, hi.y), min(hi.z, best));
    return tn <= tf ? tn : 1.0e38;
}

public bool wfTraceClosest(uint lane, float3 o, float3 d, float minT, float maxT, out Hit hit)
{
    hit.inst = -1; hit.tri = -1; hit.bc = float2(0.0); hit.front = true; hit.t = maxT;
    if (pc.tlasNodeCount == 0u) return false;
    uint base = lane * kWfStack;
    uint sp = 0u;
    float3 invD = 1.0 / d;
    int cur = -1;            // current instance
    float3 oo = o, od = d, oInv = invD;
    float odLen = 1.0;

    Node root = tlasNodes[0];
    if (boxEnter(root, o, invD, hit.t) > 1.0e37) return false;
    uint entry = 0u;         // kind 0, node 0
    [loop]
    for (uint guard = 0u; guard < 4096u; ++guard)
    {
        uint kind = entry >> 30u;
        int idx = int(entry & 0x3fffffffu);
        if (kind == 1u)
        {
            cur = idx;
            Inst inst = insts[cur];
            oo = xformPoint(inst.w2o, o);
            od = xformDir(inst.w2o, d);
            odLen = length(od);
            oInv = 1.0 / od;
            Node r = blasNodes[inst.blasRoot];
            if (boxEnter(r, oo, oInv, hit.t * odLen) < 1.0e37)
            {
                entry = (2u << 30u) | uint(inst.blasRoot);
                continue;
            }
        }
        else
        {
            bool blas = kind == 2u;
            Node n = blas ? blasNodes[idx] : tlasNodes[idx];
            float3 ro = blas ? oo : o;
            float3 ri = blas ? oInv : invD;
            float best = blas ? hit.t * odLen : hit.t;
            if (n.count > 0)
            {
                if (blas)
                {
                    [loop]
                    for (int j = 0; j < n.count; ++j)
                    {
                        int tri = n.left + j;
                        int b = tri * 9;
                        float3 v0 = float3(tris[b], tris[b + 1], tris[b + 2]);
                        float3 e1 = float3(tris[b + 3], tris[b + 4], tris[b + 5]) - v0;
                        float3 e2 = float3(tris[b + 6], tris[b + 7], tris[b + 8]) - v0;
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
                        float bestObj = hit.t * odLen;
                        if (tObj < minT * odLen || tObj >= bestObj) continue;
                        hit.t = tObj / max(odLen, 1e-12);
                        hit.inst = cur;
                        hit.tri = tri;
                        hit.bc = float2(u, v);
                        hit.front = det > 0.0;
                    }
                }
                else
                {
                    [loop]
                    for (int j = 0; j < n.count && sp < kWfStack; ++j)
                        gWfStack[base + sp++] = (1u << 30u) | uint(n.left + j);
                }
            }
            else
            {
                Node a = blas ? blasNodes[n.left] : tlasNodes[n.left];
                Node c = blas ? blasNodes[n.right] : tlasNodes[n.right];
                float ta = boxEnter(a, ro, ri, best);
                float tc = boxEnter(c, ro, ri, best);
                uint kb = blas ? (2u << 30u) : 0u;
                bool ha = ta < 1.0e37, hc = tc < 1.0e37;
                if (ha && hc)
                {
                    bool aFirst = ta <= tc;
                    if (sp < kWfStack)
                        gWfStack[base + sp++] = kb | uint(aFirst ? n.right : n.left);
                    entry = kb | uint(aFirst ? n.left : n.right);
                    continue;
                }
                if (ha || hc)
                {
                    entry = kb | uint(ha ? n.left : n.right);
                    continue;
                }
            }
        }
        if (sp == 0u) break;
        entry = gWfStack[base + --sp];
        // Leaving an instance: TLAS/instance entries below are world-space.
    }
    return hit.inst >= 0;
}
