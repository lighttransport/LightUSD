// Wavefront compute path tracer (D3D12 first). The megakernel's integrator
// (swbvh_path_shared.slang, PtState steps) split into small kernels that the
// AMD D3D12 driver compiles optimized in seconds. Build one kernel per
// WF_KERNEL value:
//   0 init     camera ray, ptInit
//   1 trace    closest hit (wf_trace: groupshared stack, ordered) and the whole
//              subsurface walk (flight-bounded traversal, ptWalkStep)
//   2 surface  swResolvePtSurface (MaterialX graph + textures) -> wfSurf
//   3 shade    ptAfterTrace + ptAfterSurfaceMain/WalkExit (NEE, BSDF, RR)
//   4 walk     a few subsurface-walk steps for each queued walking path
//   5 shadow   shadow rays shade deferred (up to 3 per path: surface NEE,
//              environment NEE, Lambert tail); adds weight * visibility to
//              the path result, or to accumImg if shade finished the path
// Path control (wfCtl): 0 finished, 1 trace, 2 after-trace + main surface,
// 3 walk exit, 4 walking. A finished path adds its result to accumImg.
// Walk compaction: the trace kernel queues walking paths; each walk dispatch
// reads queue[i % 3], re-queues unfinished walks into queue[(i + 1) % 3] and
// zeroes counter (i + 2) % 3, so lanes stay busy instead of idling in a wave
// beside one long walk. Counters: [0..2] queue sizes, [3..4] live paths seen
// by the trace kernel (round parity; the host stops when a round has none).
#define LUSDVIEW_SW_MATERIALX 1
#define LUSDVIEW_SW_PATH_ONLY 1
#define LUSDVIEW_SW_NO_MAIN 1
#define LUSDVIEW_SW_WF 1
#if WF_KERNEL == 3
#define LUSDVIEW_SW_WF_DEFER_SHADOW 1
#endif
#include "../vk/swbvh_path_shared.slang"

[[vk::binding(40, 0)]] RWStructuredBuffer<PtState> wfPaths : register(u2);
[[vk::binding(41, 0)]] RWStructuredBuffer<SwPtSurface> wfSurf : register(u3);
[[vk::binding(42, 0)]] RWStructuredBuffer<uint> wfCtl : register(u4);
[[vk::binding(43, 0)]] RWStructuredBuffer<uint> wfQueue : register(u5);     // 3 x paths
[[vk::binding(44, 0)]] RWStructuredBuffer<uint> wfCounters : register(u6);  // 8 uints
[[vk::binding(45, 0)]] RWStructuredBuffer<WfShadowReq> wfShadow : register(u7);  // 3 x paths
[[vk::binding(46, 0)]] RWStructuredBuffer<uint> wfShadowMask : register(u8);
// b1 (root constants): x = round (trace/shade) or walk iteration, y = steps.
cbuffer WfStep : register(b1) { uint wfStepIndex; uint wfStepCount; };

static const uint WF_DONE = 0u, WF_TRACE = 1u, WF_SHADE = 2u, WF_WALKEXIT = 3u,
                  WF_WALK = 4u;

void wfEnqueueWalk(uint slot, uint idx, uint total) {
  uint at;
  InterlockedAdd(wfCounters[slot], 1u, at);
  wfQueue[slot * total + at] = idx;
}

uint wfMaxDepth() { return max(pc.pathParams & 0xffu, 1u); }
uint wfRrDepth() { return min((pc.pathParams >> 8u) & 0xffu, wfMaxDepth()); }
uint wfMaxSss() { return max((pc.pathParams >> 23u) & 0xffu, 1u); }

void wfFinish(int2 px, uint idx, PtState st) {
  float3 c = max(st.result, float3(0.0));
  float4 sum = accumImg[px];
  sum.rgb = pc.sampleIndex == 0u ? c : sum.rgb + c;
  sum.a = 1.0;
  accumImg[px] = sum;
  wfCtl[idx] = WF_DONE;
}

// Closest hit honouring alpha-mask cutouts (swTraceAccepted semantics).
bool wfTraceAccepted(uint lane, float3 o, float3 d, float maxT, out Hit h) {
  float cursor = 1.0e-4;
  [loop] for (int pass = 0; pass < 32; ++pass) {
    if (!wfTraceClosest(lane, o, d, cursor, maxT, h)) return false;
#if defined(WF_NO_ALPHA_MASK)
    return true;  // host: no alpha-mask material in the scene
#endif
    float mode = 0.0;
    float alpha = swOpacityAtHit(h.inst, h.tri, h.bc, mode);
    if (!(mode > 0.5 && mode < 1.5 && alpha <= 0.0)) return true;
    cursor = h.t + 1.0e-4;
  }
  return false;
}

[shader("compute")]
[numthreads(8, 8, 1)]
void main(uint3 gid : SV_DispatchThreadID, uint lane : SV_GroupIndex) {
  g_wfLane = lane;
  int2 px = int2(gid.xy);
  int2 size = imageSizeOf(accumImg);
  if (px.x >= size.x || px.y >= size.y) return;
  uint idx = uint(px.y) * uint(size.x) + uint(px.x);
#if WF_KERNEL == 0
  float3 origin, dir;
  swRayForPixel(px, size, origin, dir);
  uint seed = swHash(uint(max(px.x, 0)) * 1973u ^ uint(max(px.y, 0)) * 9277u ^
                     (pc.sampleIndex + 1u) * 26699u ^ ((pc.pathParams >> 16u) & 0x7fu));
  PtState st;
  ptInit(st, origin, dir, seed);
  wfPaths[idx] = st;
  wfCtl[idx] = WF_TRACE;
  if (idx < 8u) wfCounters[idx] = 0u;
#elif WF_KERNEL == 1
  uint ctl = wfCtl[idx];
  if (ctl != WF_TRACE && ctl != WF_WALK) return;
  uint total = uint(size.x) * uint(size.y);
  InterlockedAdd(wfCounters[3u + (wfStepIndex & 1u)], 1u);
  PtState st = wfPaths[idx];
  if (st.inSubsurface) {
    if (ctl == WF_TRACE && st.bounce >= wfMaxDepth()) { wfFinish(px, idx, st); return; }
    wfCtl[idx] = WF_WALK;
    wfEnqueueWalk(0u, idx, total);
    return;
  }
  if (st.bounce >= wfMaxDepth()) { wfFinish(px, idx, st); return; }
  if (ptBeforeTrace(st) == PT_BREAK) { wfFinish(px, idx, st); return; }
  Hit h;
  bool hit = wfTraceAccepted(lane, st.ro, st.rd, 1.0e30, h);
  st.meshHit = hit;
  st.iid = h.inst; st.tri = h.tri; st.bc = h.bc; st.front = h.front;
  st.hitT = hit ? h.t : 1.0e30;
  wfPaths[idx] = st;
  wfCtl[idx] = WF_SHADE;
#elif WF_KERNEL == 2
  uint ctl = wfCtl[idx];
  if (ctl != WF_SHADE && ctl != WF_WALKEXIT) return;
  PtState st = wfPaths[idx];
  if (!st.meshHit) return;
  swGeomPropTri = st.tri; swGeomPropBc = st.bc;
  SwPtSurface s;
  swResolvePtSurface(st.iid, st.tri, st.bc, st.front, -st.rd, s);
  wfSurf[idx] = s;
#elif WF_KERNEL == 3
  if (idx == 0u) {  // fresh walk queues and live count for the next round
    // (before any early return: thread 0 always runs this)
    wfCounters[0] = 0u; wfCounters[1] = 0u; wfCounters[2] = 0u;
    wfCounters[3u + ((wfStepIndex + 1u) & 1u)] = 0u;
  }
  uint ctl = wfCtl[idx];
  if (ctl != WF_SHADE && ctl != WF_WALKEXIT) return;
  PtState st = wfPaths[idx];
  uint maxDepth = wfMaxDepth(), rrDepth = wfRrDepth(), maxSss = wfMaxSss();
  swGeomPropTri = st.tri; swGeomPropBc = st.bc;
  SwPtSurface surf = wfSurf[idx];
  g_wfShadowMask = 0u;
  int act;
  if (ctl == WF_WALKEXIT) {
    act = ptAfterSurfaceWalkExit(st, surf);
  } else {
    act = ptAfterTrace(st, maxDepth, maxSss);
    if (act == PT_SURFACE_MAIN)
      act = ptAfterSurfaceMain(st, surf, maxDepth, rrDepth, maxSss);
  }
  if (act == PT_LAMBERT_EXIT || act == PT_LAMBERT_SSS)
    act = ptLambertTail(st, surf, act == PT_LAMBERT_EXIT);
  {
    uint total = uint(size.x) * uint(size.y);
    uint mask = 0u;
    [unroll] for (uint k = 0u; k < 3u; ++k) {
      // A slot whose weight stayed zero needs no ray.
      if ((g_wfShadowMask & (1u << k)) == 0u) continue;
      float3 w = g_wfShadow[k].weight;
      if (max(max(w.r, w.g), w.b) <= 0.0) continue;
      wfShadow[k * total + idx] = g_wfShadow[k];
      mask |= 1u << k;
    }
    wfShadowMask[idx] = mask;
  }
  if (act == PT_BREAK) { wfFinish(px, idx, st); return; }
  ++st.bounce;  // PT_CONTINUE (bounce pre-decremented) or PT_NEXT
  if (st.bounce >= maxDepth) { wfFinish(px, idx, st); return; }
  wfPaths[idx] = st;
  wfCtl[idx] = WF_TRACE;
#elif WF_KERNEL == 5
  uint mask = wfShadowMask[idx];
  if (mask == 0u) return;
  wfShadowMask[idx] = 0u;
  uint total = uint(size.x) * uint(size.y);
  float3 add = float3(0.0);
  [loop] for (uint k = 0u; k < 3u; ++k) {
    if ((mask & (1u << k)) == 0u) continue;
    WfShadowReq r = wfShadow[k * total + idx];
    SwPtSurface s;
    s.p = r.p; s.n = r.n; s.ng = r.ng;
    float3 vis = swPtVisibility(s, r.dir, r.maxT, r.lightIndex, r.flags);
    if (max(max(vis.r, vis.g), vis.b) >= 1.0e-4) add += r.weight * vis;
  }
  if (wfCtl[idx] == WF_DONE) {
    float4 sum = accumImg[px];  // shade already finished (and stored) the path
    sum.rgb += max(add, float3(0.0));
    accumImg[px] = sum;
  } else {
    wfPaths[idx].result += add;
  }
#elif WF_KERNEL == 4
  uint total = uint(size.x) * uint(size.y);
  uint inSlot = wfStepIndex % 3u, outSlot = (wfStepIndex + 1u) % 3u;
  if (idx == 0u) wfCounters[(wfStepIndex + 2u) % 3u] = 0u;
  if (idx >= wfCounters[inSlot]) return;
  uint p = wfQueue[inSlot * total + idx];
  int2 ppx = int2(int(p % uint(size.x)), int(p / uint(size.x)));
  PtState st = wfPaths[p];
  uint maxSss = wfMaxSss();
  [loop] for (uint step = 0u; step < wfStepCount; ++step) {
    if (ptBeforeTrace(st) == PT_BREAK) { wfFinish(ppx, p, st); return; }
    // A walk only needs a hit nearer than its sampled flight; past the event
    // cap the megakernel exits at the next surface, so search unbounded.
    float maxT = st.subsurfaceEvents < maxSss ? st.walkFlight : 1.0e30;
    Hit h;
    bool hit = wfTraceAccepted(lane, st.ro, st.rd, maxT, h);
    st.meshHit = hit;
    st.iid = h.inst; st.tri = h.tri; st.bc = h.bc; st.front = h.front;
    st.hitT = hit ? h.t : 1.0e30;
    // Unbounded miss: the walk left the mesh (megakernel breaks). A bounded
    // miss means the flight ends inside the medium: scatter.
    if (!hit && maxT >= 1.0e30) { wfFinish(ppx, p, st); return; }
    int act = ptWalkStep(st, maxSss);
    if (act == PT_BREAK) { wfFinish(ppx, p, st); return; }
    if (act != PT_CONTINUE) {  // walk exit: surface + shade this round
      wfPaths[p] = st; wfCtl[p] = WF_WALKEXIT; return;
    }
    ++st.bounce;  // undo ptWalkStep's pre-decrement (net: walk steps are free)
  }
  // Still walking: store only what a scatter step changes (a whole PtState
  // store is 436 bytes per walker per dispatch). walkFlight and the hit
  // fields are recomputed by the next step; bounce is unchanged net.
  wfPaths[p].ro = st.ro;
  wfPaths[p].rd = st.rd;
  wfPaths[p].seed = st.seed;
  wfPaths[p].walkW = st.walkW;
  wfPaths[p].subsurfaceEvents = st.subsurfaceEvents;
  wfEnqueueWalk(outSlot, p, total);
#endif
}
