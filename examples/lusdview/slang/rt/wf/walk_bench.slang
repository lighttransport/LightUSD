// Phase-1 benchmark: subsurface random walk alone. Camera ray -> first hit;
// on a subsurface material, walk with sigma = 1/radius (same flight sampling
// as swProductionPath) until the walk exits or hits the event cap.
// Output rgb = (walk steps, BVH traversals, 1) per path, summed in accumImg.
import rt.core.bvh;
import rt.core.rng;
import rt.core.sampling;
import rt.wf.wf_bindings;
#include "wf_trace.slangh"

void rayForPixel(int2 px, int2 size, out float3 origin, out float3 dir)
{
    float seed = float(px.x * 1973 + px.y * 9277) + float(pc.sampleIndex) * 26699.0;
    float2 jitter = float2(frac(sin(seed) * 43758.5453), frac(sin(seed * 1.37) * 22578.1459)) - 0.5;
    float2 uv = (float2(px) + 0.5 + jitter) / float2(size);
    float2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
    float4 nearH = mulColumns(pc.invViewProj, float4(ndc, 0.0, 1.0));
    float4 farH = mulColumns(pc.invViewProj, float4(ndc, 1.0, 1.0));
    origin = nearH.xyz / nearH.w;
    dir = normalize(farH.xyz / farH.w - origin);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void main(uint3 gid : SV_DispatchThreadID, uint lane : SV_GroupIndex)
{
    int2 px = int2(gid.xy) + int2(int(wfTileX0), int(wfTileY0));
    uint w, h;
    outImg.GetDimensions(w, h);
    int2 size = int2(int(w), int(h));
    if (px.x >= size.x || px.y >= size.y) return;
    uint seed = swHash(uint(px.x) * 1973u ^ uint(px.y) * 9277u ^ (pc.sampleIndex + 1u) * 26699u);
    uint maxEvents = max((pc.pathParams >> 23u) & 0xffu, 1u);

    float3 ro, rd;
    rayForPixel(px, size, ro, rd);
    WfScene scene;
    Hit hit;
    uint steps = 0u, traversals = 1u;
    if (wfTraceClosest(lane, ro, rd, 1e-4, 1e30, hit))
    {
        int mid = triMat[hit.tri];
        float sss = mid >= 0 ? lrtRows[uint(mid) * 20u + 4u].w : 0.0;
        if (sss > 0.0)
        {
            float4 rr = lrtRows[uint(mid) * 20u + 5u];
            float3 sigma = 1.0 / max(rr.rgb * max(rr.w, 0.0), float3(1.0e-30));
            ro += rd * hit.t;
            [loop]
            for (uint e = 0u; e < 1024u; ++e)
            {
                ++traversals;
                // Flight first: the walk only needs a hit closer than the
                // sampled flight (same draws, same outcome as trace-first).
                uint c = min(uint(swRandom(seed) * 3.0), 2u);
                float stk = c == 0u ? sigma.x : (c == 1u ? sigma.y : sigma.z);
                float flight = -log(max(1.0e-7, 1.0 - swRandom(seed))) / max(stk, 1.0e-5);
#ifdef WF_BENCH_OLD_TRACE
                bool any = traceClosest(scene, ro, rd, 1e-4, 1e30, hit) && hit.t <= flight;
#else
                bool any = wfTraceClosest(lane, ro, rd, 1e-4, steps >= maxEvents ? 1e30 : flight, hit);
#endif
                if (any || steps >= maxEvents) break;
                ro += rd * flight;
                rd = swPtHg(rd, 0.0, seed);
                ++steps;
            }
        }
    }
#if defined(WF_STATS_NODES)
    float3 outc = float3(float(steps), float(g_wfNodes), float(g_wfTris));
#else
    float3 outc = float3(float(steps), float(traversals), 1.0);
#endif
    float4 sum = accumImg[px];
    sum.rgb = pc.sampleIndex == 0u ? outc : sum.rgb + outc;
    sum.a = 1.0;
    accumImg[px] = sum;
    outImg[px] = float4(saturate(float(steps) / 64.0), 0.0, 0.0, 1.0);
}
