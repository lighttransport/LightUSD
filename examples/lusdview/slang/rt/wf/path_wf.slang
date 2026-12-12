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
//   6 sort     scatters the shade queue into per-material buckets so surface
//              and shade waves mostly evaluate one material
//   5 shadow   shadow rays shade deferred (up to 3 per path: surface NEE,
//              environment NEE, Lambert tail); adds weight * visibility to
//              the path result, or to accumImg if shade finished the path
// Path control (wfCtl): 0 finished, 1 trace, 2 after-trace + main surface,
// 3 walk exit, 4 walking. A finished path adds its result to accumImg.
// Walk compaction: the trace kernel queues walking paths; each walk dispatch
// reads queue[i % 3], re-queues unfinished walks into queue[(i + 1) % 3] and
// zeroes counter (i + 2) % 3, so lanes stay busy instead of idling in a wave
// beside one long walk. Counters: [0..2] walk queue sizes, [3..4] live paths
// seen by the trace kernel (round parity; the host stops when a round has
// none), [5..6] probe.
// Path queues: every kernel but init reads a compacted queue (thread pixel
// index -> queue entry), so threads past the queue end exit at once instead of
// idling beside live lanes. Producers append with one atomic per wave
// (wfAppend), keeping neighbouring pixels together. Slots in wfQueue (and
// their counters): 3/4 trace queue by round parity (8/9), 5 shade (10),
// 6 shadow (11), 7 shade sorted by bucket (counts [12..27], cursors
// [28..43]). Resets: trace kernel zeroes next round's trace counter, surface
// zeroes shadow, shadow zeroes shade and the bucket counters.
#define LUSDVIEW_SW_MATERIALX 1
#define LUSDVIEW_SW_PATH_ONLY 1
#define LUSDVIEW_SW_NO_MAIN 1
#define LUSDVIEW_SW_WF 1
#if WF_KERNEL == 3
#define LUSDVIEW_SW_WF_DEFER_SHADOW 1
#endif
#if !defined(WF_NO_SSS_GUIDE)
#define LUSDVIEW_SW_SSS_GUIDE 1  // PtState layout for every wavefront kernel; runtime switch in walk
#endif
#include "../vk/swbvh_path_shared.slang"

[[vk::binding(40, 0)]] RWStructuredBuffer<PtState> wfPaths : register(u2);
[[vk::binding(41, 0)]] RWStructuredBuffer<SwPtSurface> wfSurf : register(u3);
[[vk::binding(42, 0)]] RWStructuredBuffer<uint> wfCtl : register(u4);
[[vk::binding(43, 0)]] RWStructuredBuffer<uint> wfQueue : register(u5);     // 8 x paths
[[vk::binding(44, 0)]] RWStructuredBuffer<uint> wfCounters : register(u6);  // 64 uints
[[vk::binding(45, 0)]] RWStructuredBuffer<WfShadowReq> wfShadow : register(u7);  // 3 x paths
[[vk::binding(46, 0)]] RWStructuredBuffer<uint> wfShadowMask : register(u8);
// b1 (root constants): x = round (trace/shade) or walk iteration; y = walk
// steps | round parity << 30 | last walk dispatch << 31.
cbuffer WfStep : register(b1) { uint wfStepIndex; uint wfStepCount; };

static const uint WF_DONE = 0u, WF_TRACE = 1u, WF_SHADE = 2u, WF_WALKEXIT = 3u,
                  WF_WALK = 4u;

// Probe (off by default): WF_PROBE_WAVES=k counts, for kernel k, waves with
// at least one live lane (wfCounters[5]) and live lanes (wfCounters[6]).
void wfProbeWaves(uint k) {
#if defined(WF_PROBE_WAVES)
  if (k != uint(WF_PROBE_WAVES)) return;
  if (WaveIsFirstLane()) InterlockedAdd(wfCounters[5], 1u);
  InterlockedAdd(wfCounters[6], 1u);
#endif
}

static const uint WF_Q_TRACE = 3u, WF_Q_SHADE = 5u, WF_Q_SHADOW = 6u;
static const uint WF_C_TRACE = 8u, WF_C_SHADE = 10u, WF_C_SHADOW = 11u;

// Appends value to queue `slot` (counter `counter`): one atomic per wave, lane
// order kept. Call from the lanes that append (any divergence).
void wfAppend(uint counter, uint slot, uint total, uint value) {
  uint n = WaveActiveCountBits(true);
  uint off = WavePrefixCountBits(true);
  uint at = 0u;
  if (WaveIsFirstLane()) InterlockedAdd(wfCounters[counter], n, at);
  at = WaveReadLaneFirst(at);
  wfQueue[slot * total + at + off] = value;
}

// Probe (off by default): WF_PROBE_MIX=k (2 surface, 3 shade) counts waves
// (wfCounters[5]), waves mixing materials ([6]) and waves mixing walk exits
// with ordinary hits ([7]).
void wfProbeMix(uint k, int matKey, uint ctl) {
#if defined(WF_PROBE_MIX)
  if (k != uint(WF_PROBE_MIX)) return;
  bool sameMat = WaveActiveAllEqual(matKey);
  bool sameCtl = WaveActiveAllEqual(ctl);
  if (WaveIsFirstLane()) {
    InterlockedAdd(wfCounters[5], 1u);
    if (!sameMat) InterlockedAdd(wfCounters[6], 1u);
    if (!sameCtl) InterlockedAdd(wfCounters[7], 1u);
  }
#endif
}

void wfEnqueueWalk(uint slot, uint idx, uint total) { wfAppend(slot, slot, total, idx); }

// Shade-queue buckets: material % 14, walk exits (14), misses (15).
// WF_NO_SORT=1 (experiment) puts every path in bucket 0.
static const uint WF_Q_SORTED = 7u, WF_C_BCOUNT = 12u, WF_C_BCUR = 28u, WF_BUCKETS = 16u;
uint wfShadeBucket(uint ctl, bool meshHit, int tri) {
#if defined(WF_NO_SORT)
  return 0u;
#else
  if (ctl == WF_WALKEXIT) return 14u;
  if (!meshHit) return 15u;
  return uint(max(triMat[tri], 0)) % 14u;
#endif
}

// Adds 1 per lane to wfCounters[counterBase + key] with one atomic per
// (wave, key); returns the lane's slot (atomic base + rank among the wave's
// lanes with the same key, in lane order).
uint wfAppendKeyed(uint counterBase, uint key) {
  uint result = 0u;
  [loop] for (;;) {
    uint k0 = WaveReadLaneFirst(key);
    if (key == k0) {
      uint n = WaveActiveCountBits(true);
      uint off = WavePrefixCountBits(true);
      uint at = 0u;
      if (WaveIsFirstLane()) InterlockedAdd(wfCounters[counterBase + k0], n, at);
      result = WaveReadLaneFirst(at) + off;
      break;
    }
  }
  return result;
}

// A path enters the shade queue: unsorted entry + its bucket's count.
void wfEnqueueShade(uint idx, uint total, uint bucket) {
  wfAppend(WF_C_SHADE, WF_Q_SHADE, total, idx);
  wfAppendKeyed(WF_C_BCOUNT, bucket);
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
  int2 size = imageSizeOf(accumImg);
  uint total = uint(size.x) * uint(size.y);
#if WF_KERNEL == 0
  int2 px = int2(gid.xy);
  if (px.x >= size.x || px.y >= size.y) return;
  uint idx = uint(px.y) * uint(size.x) + uint(px.x);
  float3 origin, dir;
  swRayForPixel(px, size, origin, dir);
  uint seed = swHash(uint(max(px.x, 0)) * 1973u ^ uint(max(px.y, 0)) * 9277u ^
                     (pc.sampleIndex + 1u) * 26699u ^ ((pc.pathParams >> 16u) & 0x7fu));
  PtState st;
  ptInit(st, origin, dir, seed);
  wfPaths[idx] = st;
  wfCtl[idx] = WF_TRACE;
  wfQueue[WF_Q_TRACE * total + idx] = idx;  // round 0 traces every pixel, in order
  if (idx < 64u) wfCounters[idx] = idx == WF_C_TRACE ? total : 0u;
#else
  // Queue index = the thread's pixel index (8x8 screen tiles). On the RX 570
  // this beats a linear group * 64 + lane mapping: once a queue is short it
  // spreads the entries over more waves (CUs) instead of packing a few full
  // waves, and the walk is latency-bound (doc/d3d12-slang-plan.md).
  if (int(gid.x) >= size.x || int(gid.y) >= size.y) return;
  uint lin = gid.y * uint(size.x) + gid.x;
#if WF_KERNEL == 1
  uint par = wfStepIndex & 1u;
  if (lin == 0u) wfCounters[WF_C_TRACE + (par ^ 1u)] = 0u;  // next round's trace queue
  uint count = wfCounters[WF_C_TRACE + par];
  if (lin == 0u) wfCounters[3u + par] = count;              // live paths (host)
  if (lin >= count) return;
  uint idx = wfQueue[(WF_Q_TRACE + par) * total + lin];
  int2 px = int2(int(idx % uint(size.x)), int(idx / uint(size.x)));
  uint ctl = wfCtl[idx];
  if (ctl != WF_TRACE && ctl != WF_WALK) return;
  wfProbeWaves(1u);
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
  wfEnqueueShade(idx, total, wfShadeBucket(WF_SHADE, hit, h.tri));
#elif WF_KERNEL == 2
  if (lin == 0u) wfCounters[WF_C_SHADOW] = 0u;  // shadow kernel of the last round is done
  if (lin >= wfCounters[WF_C_SHADE]) return;
  uint idx = wfQueue[WF_Q_SORTED * total + lin];
  uint ctl = wfCtl[idx];
  if (ctl != WF_SHADE && ctl != WF_WALKEXIT) return;
  PtState st = wfPaths[idx];
  if (!st.meshHit) return;
  wfProbeWaves(2u);
  wfProbeMix(2u, triMat[st.tri], ctl);
  swGeomPropTri = st.tri; swGeomPropBc = st.bc;
  SwPtSurface s;
  swResolvePtSurface(st.iid, st.tri, st.bc, st.front, -st.rd, s);
  wfSurf[idx] = s;
#elif WF_KERNEL == 3
  if (lin == 0u) {  // fresh walk queues for the next round
    wfCounters[0] = 0u; wfCounters[1] = 0u; wfCounters[2] = 0u;
  }
  if (lin >= wfCounters[WF_C_SHADE]) return;
  uint idx = wfQueue[WF_Q_SORTED * total + lin];
  int2 px = int2(int(idx % uint(size.x)), int(idx / uint(size.x)));
  uint ctl = wfCtl[idx];
  if (ctl != WF_SHADE && ctl != WF_WALKEXIT) return;
  wfProbeWaves(3u);
  PtState st = wfPaths[idx];
  wfProbeMix(3u, st.meshHit ? triMat[st.tri] : -2, ctl);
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
    if (mask != 0u) wfAppend(WF_C_SHADOW, WF_Q_SHADOW, total, idx);
  }
  if (act == PT_BREAK) { wfFinish(px, idx, st); return; }
  ++st.bounce;  // PT_CONTINUE (bounce pre-decremented) or PT_NEXT
  if (st.bounce >= maxDepth) { wfFinish(px, idx, st); return; }
  wfPaths[idx] = st;
  wfCtl[idx] = WF_TRACE;
  uint par = (wfStepIndex & 1u) ^ 1u;
  wfAppend(WF_C_TRACE + par, WF_Q_TRACE + par, total, idx);
#elif WF_KERNEL == 5
  if (lin == 0u) {  // sort, surface and shade are done
    wfCounters[WF_C_SHADE] = 0u;
    [unroll] for (uint b = 0u; b < 2u * WF_BUCKETS; ++b) wfCounters[WF_C_BCOUNT + b] = 0u;
  }
  if (lin >= wfCounters[WF_C_SHADOW]) return;
  uint idx = wfQueue[WF_Q_SHADOW * total + lin];
  int2 px = int2(int(idx % uint(size.x)), int(idx / uint(size.x)));
  uint mask = wfShadowMask[idx];
  if (mask == 0u) return;
  wfProbeWaves(5u);
  wfShadowMask[idx] = 0u;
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
#elif WF_KERNEL == 6
  if (lin >= wfCounters[WF_C_SHADE]) return;
  uint idx = wfQueue[WF_Q_SHADE * total + lin];
  uint b = wfShadeBucket(wfCtl[idx], wfPaths[idx].meshHit, wfPaths[idx].tri);
  uint base = 0u;
  [loop] for (uint j = 0u; j < b; ++j) base += wfCounters[WF_C_BCOUNT + j];
  wfQueue[WF_Q_SORTED * total + base + wfAppendKeyed(WF_C_BCUR, b)] = idx;
#elif WF_KERNEL == 4
  uint inSlot = wfStepIndex % 3u, outSlot = (wfStepIndex + 1u) % 3u;
  uint steps = wfStepCount & 0x1fffffffu;
#if defined(LUSDVIEW_SW_SSS_GUIDE)
  g_sssGuide = ((wfStepCount >> 29u) & 1u) != 0u;  // LUSDVIEW_SSS_GUIDE=1
#endif
  bool lastDispatch = (wfStepCount >> 31u) != 0u;
  uint nextPar = ((wfStepCount >> 30u) & 1u) ^ 1u;
  if (lin == 0u) wfCounters[(wfStepIndex + 2u) % 3u] = 0u;
  if (lin >= wfCounters[inSlot]) return;
  wfProbeWaves(4u);
  uint p = wfQueue[inSlot * total + lin];
  int2 ppx = int2(int(p % uint(size.x)), int(p / uint(size.x)));
  PtState st = wfPaths[p];
  uint maxSss = wfMaxSss();
  [loop] for (uint step = 0u; step < steps; ++step) {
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
      wfPaths[p] = st; wfCtl[p] = WF_WALKEXIT;
      wfEnqueueShade(p, total, wfShadeBucket(WF_WALKEXIT, st.meshHit, st.tri));
      return;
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
  // After the round's last walk dispatch the trace kernel re-queues it.
  if (lastDispatch) wfAppend(WF_C_TRACE + nextPar, WF_Q_TRACE + nextPar, total, p);
  else wfEnqueueWalk(outSlot, p, total);
#endif
#endif
}
