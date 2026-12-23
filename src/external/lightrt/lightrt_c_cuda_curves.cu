/*
 * lightrt_c_cuda_curves.cu: moving round curves on CUDA (lrt_cuda_curves_* of
 * lightrt_c_cuda.h). They start from a CPU-built shared-point scene; a refit
 * changes its points and boxes, a rebuild also its tree.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <cuda_runtime.h>
#include <cub/device/device_radix_sort.cuh>
#include <cub/device/device_reduce.cuh>

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "lightrt_c_cuda.h"
#include "lightrt_c_cuda_rlc.h"

extern "C" void *lrt_cuda_engine_stream_(const lrt_cuda_engine *e);
extern "C" void lrt_cuda_engine_fail_(lrt_cuda_engine *e, const char *what, int cuda_error);

#define LRT_CUDA_LEAF_BIT 0x80000000u
#define LRT_CUDA_NO_HIT 0xFFFFFFFFu
#define LRT_CUDA_INVD_MAX 1e18f

static cudaStream_t cv_stream(const lrt_cuda_engine *e) {
    return (cudaStream_t)lrt_cuda_engine_stream_(e);
}

#ifndef LRT_CUDA_CURVE_REJECT
#define LRT_CUDA_CURVE_REJECT 1 /* 0: every leaf entry runs the full test */
#endif
#ifndef LRT_CUDA_CURVE_BY_AREA
#define LRT_CUDA_CURVE_BY_AREA 1 /* 0: rebuilds pair clusters in Morton order only */
#endif
#define CV_STACK 96

struct lrt_cuda_curves {
    float4 *d_nodes;   /* 8 per node: lrt_bvh4_node */
    uint32_t *d_leaves; /* 4 point indices per block */
    float4 *d_pts;
    uint32_t *d_start, *d_rank;
    uint32_t *d_order; /* nodes by depth; NULL: they are stored that way */
    uint32_t *level_first; /* host, nlevels + 1 */
    uint32_t *d_rgba; /* scratch, grown on demand */
    void *d_rays, *d_hits;
    size_t cap_rgba, cap_rays, cap_hits;
    uint32_t nlevels, node_count, npts, root;
    uint32_t nsegs, node_cap, block_cap;
    size_t mem_bytes, static_bytes; /* all; what a rebuild keeps */
    /* rebuild only */
    uint32_t *b_segs, *b_ids[2], *b_sizes, *b_clusters, *b_parents, *b_src;
    uint64_t *b_keys[2];
    struct cv_bin *b_bins;
    struct cv_box *b_box;
    struct cv_counts *b_counts;
    void *b_temp;
    size_t temp_bytes;
};

struct cv_view {
    const float4 *nodes;
    const uint32_t *leaves;
    const float4 *pts;
    const uint32_t *start, *rank;
    uint32_t npts, root;
};
static cv_view cv_make_view(const lrt_cuda_curves *c) {
    cv_view v = {c->d_nodes, c->d_leaves, c->d_pts, c->d_start, c->d_rank, c->npts, c->root};
    return v;
}

__device__ __forceinline__ bool cv_starts(const cv_view &v, uint32_t i) {
    return (v.start[i >> 5] >> (i & 31u)) & 1u;
}
/* The segment id of the segment that begins at point i (tri_shared_prim). */
__device__ __forceinline__ uint32_t cv_prim(const cv_view &v, uint32_t i) {
    uint32_t n = v.rank[i >> 9];
    for (uint32_t w = (i >> 9) * 16u; w < i >> 5; w++) n += __popc(v.start[w]);
    n += __popc(v.start[i >> 5] & (0xFFFFFFFFu >> (31u - (i & 31u))));
    return i + 1u - n;
}

/* The boxes of the nodes of one depth; deeper ones are done. */
__global__ void k_cv_refit(float4 *__restrict__ nodes, const uint32_t *__restrict__ leaves,
                           const float4 *__restrict__ pts, const uint32_t *__restrict__ order,
                           uint32_t first, uint32_t count) {
    const uint32_t k = blockIdx.x * blockDim.x + threadIdx.x;
    if (k >= count) return;
    float4 *nd = nodes + (size_t)(order ? order[first + k] : first + k) * 8u;
    const uint32_t *child = (const uint32_t *)(nd + 6);
    const uint32_t nch = ((const uint32_t *)(nd + 7))[0];
    float b[6][4];
    for (uint32_t i = 0; i < 4u; i++) {
        float3 lo = make_float3(HIP_INF_F, HIP_INF_F, HIP_INF_F);
        float3 hi = make_float3(-HIP_INF_F, -HIP_INF_F, -HIP_INF_F);
        if (i < nch) {
            const uint32_t ref = child[i];
            if (ref & LRT_CUDA_LEAF_BIT) {
                const uint32_t *l = leaves + (size_t)((ref & 0x7FFFFFFFu) >> 4) * 4u;
                for (uint32_t j = 0; j < (ref & 0xFu) * 4u; j++) {
                    if (l[j] == LRT_CUDA_NO_HIT) continue;
                    for (uint32_t e = 0; e < 2u; e++) {
                        const float4 p = pts[l[j] + e];
                        const float r = fabsf(p.w);
                        lo.x = fminf(lo.x, __fsub_rd(p.x, r)); hi.x = fmaxf(hi.x, __fadd_ru(p.x, r));
                        lo.y = fminf(lo.y, __fsub_rd(p.y, r)); hi.y = fmaxf(hi.y, __fadd_ru(p.y, r));
                        lo.z = fminf(lo.z, __fsub_rd(p.z, r)); hi.z = fmaxf(hi.z, __fadd_ru(p.z, r));
                    }
                }
            } else {
                const float4 *c = nodes + (size_t)ref * 8u;
                /* unused slots hold an empty box */
                const float4 a0 = c[0], a1 = c[1], a2 = c[2], a3 = c[3], a4 = c[4], a5 = c[5];
                lo.x = fminf(fminf(a0.x, a0.y), fminf(a0.z, a0.w));
                lo.y = fminf(fminf(a1.x, a1.y), fminf(a1.z, a1.w));
                lo.z = fminf(fminf(a2.x, a2.y), fminf(a2.z, a2.w));
                hi.x = fmaxf(fmaxf(a3.x, a3.y), fmaxf(a3.z, a3.w));
                hi.y = fmaxf(fmaxf(a4.x, a4.y), fmaxf(a4.z, a4.w));
                hi.z = fmaxf(fmaxf(a5.x, a5.y), fmaxf(a5.z, a5.w));
            }
        }
        b[0][i] = lo.x; b[1][i] = lo.y; b[2][i] = lo.z;
        b[3][i] = hi.x; b[4][i] = hi.y; b[5][i] = hi.z;
    }
    for (int a = 0; a < 6; a++) nd[a] = make_float4(b[a][0], b[a][1], b[a][2], b[a][3]);
}

/* ---- Building the tree on the device --------------------------------------
 * Segments sorted along a Morton curve, clustered bottom up by surface area
 * (H-PLOC: Benthin et al. 2024, "H-PLOC: Hierarchical Parallel Locally-Ordered
 * Clustering"), then collapsed level by level to the 4-wide nodes above. */
#define CV_MORTON_BITS 14 /* per axis */
#define CV_LEVELS (CV_STACK / 3)
#define CV_NONE 0xFFFFFFFFu
#define CV_RADIUS 8 /* neighbours searched on each side */
#define CV_KEEP 16u /* clusters a finished range may leave */

struct cv_bin { /* binary node; ids below nsegs are leaves */
    float3 lo;
    uint32_t left; /* leaf: its point */
    float3 hi;
    uint32_t right;
};
struct cv_counts {
    uint32_t level[CV_LEVELS + 1]; /* wide nodes of each depth */
    uint32_t blocks, bins;
};
struct cv_box {
    float3 lo, hi;
};
struct cv_point_box {
    __host__ __device__ cv_box operator()(const float4 &p) const {
        const float3 v = make_float3(p.x, p.y, p.z);
        return cv_box{v, v};
    }
};
struct cv_union {
    __host__ __device__ cv_box operator()(const cv_box &a, const cv_box &b) const {
        return cv_box{make_float3(fminf(a.lo.x, b.lo.x), fminf(a.lo.y, b.lo.y), fminf(a.lo.z, b.lo.z)),
                      make_float3(fmaxf(a.hi.x, b.hi.x), fmaxf(a.hi.y, b.hi.y), fmaxf(a.hi.z, b.hi.z))};
    }
};
__device__ __forceinline__ float cv_area(const float3 &lo, const float3 &hi) {
    const float x = hi.x - lo.x, y = hi.y - lo.y, z = hi.z - lo.z;
    return x * y + y * z + z * x;
}

/* segs[segment id] = its first point */
__global__ void k_cv_segments(cv_view v, uint32_t *__restrict__ segs) {
    const uint32_t i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i + 1u >= v.npts || cv_starts(v, i + 1u)) return;
    segs[cv_prim(v, i)] = i;
}

__device__ __forceinline__ uint64_t cv_spread(uint32_t x) { /* two zero bits after each bit */
    uint64_t v = x & 0x1FFFFFu;
    v = (v | v << 32) & 0x1F00000000FFFFull;
    v = (v | v << 16) & 0x1F0000FF0000FFull;
    v = (v | v << 8) & 0x100F00F00F00F00Full;
    v = (v | v << 4) & 0x10C30C30C30C30C3ull;
    return (v | v << 2) & 0x1249249249249249ull;
}
__global__ void k_cv_keys(const float4 *__restrict__ pts, const uint32_t *__restrict__ segs,
                          const cv_box *__restrict__ box, uint64_t *__restrict__ keys,
                          uint32_t *__restrict__ ids, uint32_t n) {
    const uint32_t i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= n) return;
    const cv_box b = *box;
    /* One scale for all axes: cells are cubes, as the clusters should be. */
    const float ext = fmaxf(fmaxf(b.hi.x - b.lo.x, b.hi.y - b.lo.y), b.hi.z - b.lo.z);
    const float top = (float)((1 << CV_MORTON_BITS) - 1), s = ext > 0.0f ? top / ext : 0.0f;
    const float4 p = pts[segs[i]], q = pts[segs[i] + 1u];
    const float x = (0.5f * p.x + 0.5f * q.x - b.lo.x) * s, y = (0.5f * p.y + 0.5f * q.y - b.lo.y) * s,
                z = (0.5f * p.z + 0.5f * q.z - b.lo.z) * s;
    keys[i] = cv_spread((uint32_t)fminf(fmaxf(x, 0.0f), top)) << 2 |
              cv_spread((uint32_t)fminf(fmaxf(y, 0.0f), top)) << 1 |
              cv_spread((uint32_t)fminf(fmaxf(z, 0.0f), top));
    ids[i] = segs[i];
}

__global__ void k_cv_leaves(const float4 *__restrict__ pts, const uint32_t *__restrict__ ids,
                            cv_bin *__restrict__ bins, uint32_t *__restrict__ sizes,
                            uint32_t *__restrict__ clusters, uint32_t *__restrict__ parents,
                            uint32_t n) {
    const uint32_t i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= n) return;
    const float4 p = pts[ids[i]], q = pts[ids[i] + 1u];
    const float r = fabsf(p.w), t = fabsf(q.w);
    cv_bin b;
    b.lo = make_float3(fminf(__fsub_rd(p.x, r), __fsub_rd(q.x, t)), fminf(__fsub_rd(p.y, r), __fsub_rd(q.y, t)),
                       fminf(__fsub_rd(p.z, r), __fsub_rd(q.z, t)));
    b.hi = make_float3(fmaxf(__fadd_ru(p.x, r), __fadd_ru(q.x, t)), fmaxf(__fadd_ru(p.y, r), __fadd_ru(q.y, t)),
                       fmaxf(__fadd_ru(p.z, r), __fadd_ru(q.z, t)));
    b.left = ids[i];
    b.right = CV_NONE;
    bins[i] = b;
    sizes[i] = 1u;
    clusters[i] = i;
    parents[i] = CV_NONE;
}

/* How far apart sorted neighbours a and a + 1 are; equal keys go by position. */
__device__ __forceinline__ uint64_t cv_delta(const uint64_t *keys, uint32_t a) {
    const uint64_t k = keys[a] ^ keys[a + 1u];
    return k ? k + (1ull << 32) : (uint64_t)(a ^ (a + 1u));
}
template <class T>
__device__ __forceinline__ T cv_shfl(T v, uint32_t lane) {
    return __shfl_sync(0xFFFFFFFFu, v, (int)(lane & 31u));
}
__device__ __forceinline__ float3 cv_shfl3(const float3 &v, uint32_t lane) {
    return make_float3(cv_shfl(v.x, lane), cv_shfl(v.y, lane), cv_shfl(v.z, lane));
}

/* The clusters of [L, split) and [split, R], merged by the whole warp until
 * `keep` are left. Other warps wrote them: volatile reads skip the L1 cache. */
__device__ void cv_merge(cv_bin *bins, uint32_t *sizes, uint32_t *clusters, cv_counts *counts,
                         uint32_t n, uint32_t L, uint32_t R, uint32_t split, uint32_t keep, bool by_area) {
    const uint32_t lane = threadIdx.x & 31u;
    const uint32_t at = lane < CV_KEEP ? L + lane : split + lane - CV_KEEP;
    uint32_t id = CV_NONE;
    if (at < (lane < CV_KEEP ? split : R + 1u)) id = *(volatile uint32_t *)&clusters[at];
    const uint32_t have = __ballot_sync(0xFFFFFFFFu, id != CV_NONE);
    const uint32_t from_left = __popc(have & 0xFFFFu);
    uint32_t num = __popc(have);
    id = cv_shfl(id, lane < from_left ? lane : lane - from_left + CV_KEEP);
    float3 lo = make_float3(0, 0, 0), hi = lo;
    uint32_t size = 0;
    if (lane < num) {
        const volatile cv_bin *b = &bins[id];
        lo.x = b->lo.x; lo.y = b->lo.y; lo.z = b->lo.z;
        hi.x = b->hi.x; hi.y = b->hi.y; hi.z = b->hi.z;
        size = *(volatile uint32_t *)&sizes[id];
    }
    while (num > keep) {
        /* Pairs ordered by area, then lanes 0-1, 2-3, ... first: the least one is
         * always mutual, and with equal areas half of the clusters pair up. */
        uint64_t best = ~0ull;
        for (uint32_t r = 1; r <= CV_RADIUS; r++) {
            const float3 l2 = cv_shfl3(lo, lane + r), h2 = cv_shfl3(hi, lane + r);
            uint64_t key = ~0ull;
            if (lane + r < num) {
                const float a = cv_area(make_float3(fminf(lo.x, l2.x), fminf(lo.y, l2.y), fminf(lo.z, l2.z)),
                                        make_float3(fmaxf(hi.x, h2.x), fmaxf(hi.y, h2.y), fmaxf(hi.z, h2.z)));
                key = (uint64_t)(by_area ? __float_as_uint(a) : 0u) << 32 | (lane ^ (lane + r)) << 16 |
                      lane << 8 | (lane + r);
            }
            const uint64_t below = cv_shfl(key, lane - r);
            if (key < best) best = key;
            if (lane >= r && below < best) best = below;
        }
        const uint32_t a = (uint32_t)(best >> 8) & 31u, b = (uint32_t)best & 31u;
        const uint32_t other = a == lane ? b : a;
        const uint64_t others_best = cv_shfl(best, other);
        const bool pair = lane < num && others_best == best;
        const uint32_t id2 = cv_shfl(id, other), size2 = cv_shfl(size, other);
        const float3 l2 = cv_shfl3(lo, other), h2 = cv_shfl3(hi, other);
        const uint32_t made = __ballot_sync(0xFFFFFFFFu, pair && lane < other);
        uint32_t base = 0;
        if (lane == 0) base = atomicAdd(&counts->bins, (uint32_t)__popc(made));
        base = cv_shfl(base, 0);
        if (pair && lane < other) {
            cv_bin m;
            m.lo = lo = make_float3(fminf(lo.x, l2.x), fminf(lo.y, l2.y), fminf(lo.z, l2.z));
            m.hi = hi = make_float3(fmaxf(hi.x, h2.x), fmaxf(hi.y, h2.y), fmaxf(hi.z, h2.z));
            m.left = id;
            m.right = id2;
            id = n + base + (uint32_t)__popc(made & ((1u << lane) - 1u));
            size += size2;
            bins[id] = m;
            sizes[id] = size;
        }
        uint32_t kept = __ballot_sync(0xFFFFFFFFu, lane < num && !(pair && lane > other));
        num = __popc(kept);
        for (uint32_t i = 0; i < lane && kept; i++) kept &= kept - 1u;
        const uint32_t src = kept ? (uint32_t)__ffs(kept) - 1u : 0u;
        id = cv_shfl(id, src);
        size = cv_shfl(size, src);
        lo = cv_shfl3(lo, src);
        hi = cv_shfl3(hi, src);
    }
    if (L + lane <= R) *(volatile uint32_t *)&clusters[L + lane] = lane < num ? id : CV_NONE;
    __threadfence();
}

__global__ void k_cv_cluster(const uint64_t *__restrict__ keys, cv_bin *bins, uint32_t *sizes,
                             uint32_t *clusters, uint32_t *parents, cv_counts *counts, uint32_t n,
                             bool by_area) {
    uint32_t L = blockIdx.x * blockDim.x + threadIdx.x, R = L, split = 0;
    bool active = L < n;
    while (__ballot_sync(0xFFFFFFFFu, active)) {
        if (active) {
            /* Whoever comes second to a split goes on with both sides. */
            uint32_t prev;
            if (L == 0u || (R != n - 1u && cv_delta(keys, R) < cv_delta(keys, L - 1u))) {
                prev = atomicExch(&parents[R], L);
                if (prev != CV_NONE) { split = R + 1u; R = prev; }
            } else {
                prev = atomicExch(&parents[L - 1u], R);
                if (prev != CV_NONE) { split = L; L = prev; }
            }
            active = prev != CV_NONE;
        }
        const bool whole = active && R - L + 1u == n;
        uint32_t todo = __ballot_sync(0xFFFFFFFFu, whole || (active && R - L + 1u > CV_KEEP));
        while (todo) {
            const uint32_t l = (uint32_t)__ffs(todo) - 1u;
            todo &= todo - 1u;
            const uint32_t keep = cv_shfl(whole ? 1u : CV_KEEP, l);
            cv_merge(bins, sizes, clusters, counts, n, cv_shfl(L, l), cv_shfl(R, l),
                     cv_shfl(split, l), keep, by_area);
        }
        if (whole) active = false;
    }
}

/* The last cluster made is the root. */
__global__ void k_cv_root(uint32_t *src, cv_counts *counts, uint32_t root) {
    src[0] = root;
    counts->level[0] = 1u;
}

/* The wide nodes of one depth; src[wide node] = its binary node. */
__global__ void k_cv_collapse(const cv_bin *__restrict__ bins, const uint32_t *__restrict__ sizes,
                              uint32_t *__restrict__ src, float4 *__restrict__ nodes,
                              uint32_t *__restrict__ leaves, cv_counts *counts, uint32_t level,
                              uint32_t n, uint32_t node_cap, uint32_t block_cap) {
    const uint32_t k = blockIdx.x * blockDim.x + threadIdx.x;
    const uint32_t here = counts->level[level];
    if (k >= here) return;
    uint32_t first = 0;
    for (uint32_t l = 0; l < level; l++) first += counts->level[l];
    if (first + k >= node_cap) return;
    const cv_bin top = bins[src[first + k]];
    uint32_t ch[4] = {top.left, top.right, 0u, 0u}, nch = 2;
    while (nch < 4u) { /* open the largest */
        float most = -1.0f;
        uint32_t which = 0;
        for (uint32_t i = 0; i < nch; i++) {
            const float a = cv_area(bins[ch[i]].lo, bins[ch[i]].hi);
            if (sizes[ch[i]] > 4u && a > most) { most = a; which = i; }
        }
        if (most < 0.0f) break;
        const uint32_t open = ch[which];
        ch[which] = bins[open].left;
        ch[nch++] = bins[open].right;
    }
    float b[6][4];
    uint32_t ref[4] = {0u, 0u, 0u, 0u};
    for (uint32_t i = 0; i < 4u; i++) {
        for (int a = 0; a < 6; a++) b[a][i] = a < 3 ? HIP_INF_F : -HIP_INF_F;
        if (i >= nch) continue;
        const cv_bin c = bins[ch[i]];
        b[0][i] = c.lo.x; b[1][i] = c.lo.y; b[2][i] = c.lo.z;
        b[3][i] = c.hi.x; b[4][i] = c.hi.y; b[5][i] = c.hi.z;
        if (sizes[ch[i]] > 4u) {
            ref[i] = first + here + atomicAdd(&counts->level[level + 1u], 1u);
            if (ref[i] < node_cap) src[ref[i]] = ch[i];
            continue;
        }
        const uint32_t block = atomicAdd(&counts->blocks, 1u);
        ref[i] = LRT_CUDA_LEAF_BIT | block << 4 | 1u;
        if (block >= block_cap) continue;
        uint32_t todo[4] = {ch[i], 0u, 0u, 0u}, nt = 1, m = 0;
        while (nt) {
            const uint32_t x = todo[--nt];
            if (x < n) {
                leaves[(size_t)block * 4u + m++] = bins[x].left;
            } else {
                todo[nt++] = bins[x].right;
                todo[nt++] = bins[x].left;
            }
        }
        for (; m < 4u; m++) leaves[(size_t)block * 4u + m] = LRT_CUDA_NO_HIT;
    }
    float4 *nd = nodes + (size_t)(first + k) * 8u;
    for (int a = 0; a < 6; a++) nd[a] = make_float4(b[a][0], b[a][1], b[a][2], b[a][3]);
    nd[6] = make_float4(__uint_as_float(ref[0]), __uint_as_float(ref[1]), __uint_as_float(ref[2]),
                        __uint_as_float(ref[3]));
    nd[7] = make_float4(__uint_as_float(nch), 0.0f, 0.0f, 0.0f);
}

/* Closest hit (ANY: some hit). d need not be normalized. */
template <bool ANY>
__device__ bool cv_trace(const cv_view &v, const float3 o, const float3 d, float tmin, float &best_t,
                         float &best_u, uint32_t &best_point) {
    float inv[3] = {1.0f / d.x, 1.0f / d.y, 1.0f / d.z};
    const float dd[3] = {d.x, d.y, d.z};
    for (int k = 0; k < 3; k++)
        if (!(fabsf(inv[k]) <= LRT_CUDA_INVD_MAX))
            inv[k] = dd[k] < 0.0f ? -LRT_CUDA_INVD_MAX : LRT_CUDA_INVD_MAX;
#if LRT_CUDA_CURVE_REJECT
    const float rcp_dd = 1.0f / (d.x * d.x + d.y * d.y + d.z * d.z);
#endif
    uint32_t stack[CV_STACK];
    float near_t[CV_STACK];
    int sp = 0;
    uint32_t ref = v.root;
    best_point = LRT_CUDA_NO_HIT;
    for (;;) {
        if (ref & LRT_CUDA_LEAF_BIT) {
            const uint32_t *l = v.leaves + (size_t)((ref & 0x7FFFFFFFu) >> 4) * 4u;
            const uint32_t n = (ref & 0xFu) * 4u;
            for (uint32_t j = 0; j < n; j++) {
                const uint32_t i = l[j];
                if (i == LRT_CUDA_NO_HIT) break; /* padding is at the end */
                const float4 a = v.pts[i], b = v.pts[i + 1u];
#if LRT_CUDA_CURVE_REJECT
                /* Both ends seen along the ray: the ray misses when the origin is
                 * further from their connection than the larger radius. */
                {
                    const float3 A = make_float3(a.x - o.x, a.y - o.y, a.z - o.z);
                    const float3 B = make_float3(b.x - o.x, b.y - o.y, b.z - o.z);
                    const float ta = (A.x * d.x + A.y * d.y + A.z * d.z) * rcp_dd;
                    const float tb = (B.x * d.x + B.y * d.y + B.z * d.z) * rcp_dd;
                    const float3 P = make_float3(A.x - ta * d.x, A.y - ta * d.y, A.z - ta * d.z);
                    const float3 Q = make_float3(B.x - tb * d.x, B.y - tb * d.y, B.z - tb * d.z);
                    const float3 E = make_float3(Q.x - P.x, Q.y - P.y, Q.z - P.z);
                    const float ee = E.x * E.x + E.y * E.y + E.z * E.z;
                    const float pe = -(P.x * E.x + P.y * E.y + P.z * E.z);
                    const float s = ee > 0.0f ? fminf(fmaxf(pe / ee, 0.0f), 1.0f) : 0.0f;
                    const float3 C = make_float3(P.x + s * E.x, P.y + s * E.y, P.z + s * E.z);
                    const float r = 1.001f * fmaxf(a.w, b.w) +
                                    4e-6f * (fabsf(A.x) + fabsf(A.y) + fabsf(A.z) + fabsf(B.x) +
                                             fabsf(B.y) + fabsf(B.z));
                    if (C.x * C.x + C.y * C.y + C.z * C.z > r * r) continue;
                }
#endif
                const float none[3] = {HIP_INF_F, HIP_INF_F, HIP_INF_F};
                const float p0[3] = {a.x, a.y, a.z}, p1[3] = {b.x, b.y, b.z};
                float pL[3] = {none[0], none[1], none[2]}, pR[3] = {none[0], none[1], none[2]};
                float rL = 0.0f, rR = 0.0f;
                if (!cv_starts(v, i)) {
                    const float4 q = v.pts[i - 1u];
                    pL[0] = q.x; pL[1] = q.y; pL[2] = q.z; rL = q.w;
                }
                if (i + 2u < v.npts && !cv_starts(v, i + 2u)) {
                    const float4 q = v.pts[i + 2u];
                    pR[0] = q.x; pR[1] = q.y; pR[2] = q.z; rR = q.w;
                }
                float t, u;
                if (hp_rlc_one(o.x, o.y, o.z, d.x, d.y, d.z, p0, a.w, p1, b.w, pL, rL, pR, rR, tmin,
                               best_t, &t, &u)) {
                    best_t = t;
                    best_u = u;
                    best_point = i;
                    if (ANY) return true;
                }
            }
        } else {
            const float4 *nd = v.nodes + (size_t)ref * 8u;
            const float4 lx = nd[0], ly = nd[1], lz = nd[2], hx = nd[3], hy = nd[4], hz = nd[5];
            const float4 cf = nd[6];
            const float *LX = &lx.x, *LY = &ly.x, *LZ = &lz.x, *HX = &hx.x, *HY = &hy.x, *HZ = &hz.x,
                        *CF = &cf.x;
            uint32_t hit[4];
            float tn[4];
            int nh = 0;
            for (int i = 0; i < 4; i++) {
                const uint32_t c = __float_as_uint(CF[i]);
                if (!c) break; /* node 0 is the root, so this slot is unused */
                const float ax = (LX[i] - o.x) * inv[0], bx = (HX[i] - o.x) * inv[0];
                const float ay = (LY[i] - o.y) * inv[1], by = (HY[i] - o.y) * inv[1];
                const float az = (LZ[i] - o.z) * inv[2], bz = (HZ[i] - o.z) * inv[2];
                const float t0 = fmaxf(fmaxf(fminf(ax, bx), fminf(ay, by)), fmaxf(fminf(az, bz), tmin));
                const float t1 = fminf(fminf(fmaxf(ax, bx), fmaxf(ay, by)), fminf(fmaxf(az, bz), best_t));
                if (t0 > t1 * 1.000002f) continue;
                int j = nh++;
                for (; j > 0 && tn[j - 1] < t0; j--) { /* farthest first */
                    tn[j] = tn[j - 1];
                    hit[j] = hit[j - 1];
                }
                tn[j] = t0;
                hit[j] = c;
            }
            if (nh) {
                for (int i = 0; i + 1 < nh; i++) {
                    stack[sp] = hit[i];
                    near_t[sp++] = tn[i];
                }
                ref = hit[nh - 1];
                continue;
            }
        }
        do {
            if (!sp) return best_point != LRT_CUDA_NO_HIT;
            ref = stack[--sp];
        } while (near_t[sp] >= best_t);
    }
}

__global__ void k_cv_trace(cv_view v, const lrt_ray *__restrict__ rays, lrt_hit *__restrict__ hits,
                           uint32_t n) {
    const uint32_t i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= n) return;
    const lrt_ray r = rays[i];
    lrt_hit h;
    memset(&h, 0, sizeof(h));
    h.prim_id = LRT_CUDA_NO_HIT;
    float t = r.tmax, u = 0.0f;
    uint32_t p;
    if (cv_trace<false>(v, make_float3(r.org[0], r.org[1], r.org[2]),
                        make_float3(r.dir[0], r.dir[1], r.dir[2]), r.tmin, t, u, p)) {
        h.t = t;
        h.u = u;
        h.prim_id = cv_prim(v, p);
    }
    hits[i] = h;
}

__global__ void k_cv_frame(cv_view v, float3 eye, float half, uint32_t w, uint32_t h, int shadow,
                           uint32_t *__restrict__ rgba) {
    const uint32_t x = blockIdx.x * 8u + threadIdx.x, y = blockIdx.y * 8u + threadIdx.y;
    if (x >= w || y >= h) return;
    float3 d = make_float3(((float)x + 0.5f - 0.5f * (float)w) * 2.0f * half / (float)h,
                           (0.5f * (float)h - (float)y - 0.5f) * 2.0f * half / (float)h, -1.0f);
    const float il = 1.0f / sqrtf(d.x * d.x + d.y * d.y + 1.0f);
    d = make_float3(d.x * il, d.y * il, d.z * il);
    float t = 1e30f, u = 0.0f, shade = 0.0f;
    uint32_t p, out = 0xFF000000u;
    if (cv_trace<false>(v, eye, d, 0.0f, t, u, p)) {
        const float4 a = v.pts[p], b = v.pts[p + 1u];
        const float3 q = make_float3(eye.x + t * d.x, eye.y + t * d.y, eye.z + t * d.z);
        float3 n = make_float3(q.x - a.x - u * (b.x - a.x), q.y - a.y - u * (b.y - a.y),
                               q.z - a.z - u * (b.z - a.z));
        const float nl = 1.0f / fmaxf(sqrtf(n.x * n.x + n.y * n.y + n.z * n.z), 1e-20f);
        n = make_float3(n.x * nl, n.y * nl, n.z * nl);
        const float3 l = make_float3(0.4264f, 0.6396f, 0.6396f);
        shade = fmaxf(n.x * l.x + n.y * l.y + n.z * l.z, 0.0f);
        if (shadow && shade > 0.0f) {
            const float e = 0.02f * fmaxf(a.w, b.w) + 1e-5f * t;
            float ts = 1e30f, us;
            uint32_t ps;
            if (cv_trace<true>(v, make_float3(q.x + n.x * e, q.y + n.y * e, q.z + n.z * e), l, 0.0f,
                               ts, us, ps))
                shade = 0.0f;
        }
        const uint32_t g = (uint32_t)(255.0f * sqrtf(0.05f + 0.95f * shade));
        out |= g | g << 8 | g << 16;
    }
    rgba[(size_t)y * w + x] = out;
}

static void cv_free(void *p) {
    if (p) cudaFree(p);
}
static int cv_grow(void **buf, size_t *cap, size_t need) {
    if (*cap >= need) return 1;
    cv_free(*buf);
    *buf = NULL;
    *cap = 0;
    if (cudaMalloc(buf, need) != cudaSuccess) return 0;
    *cap = need;
    return 1;
}
static int cv_fail(lrt_cuda_engine *e, const char *what, cudaError_t hr, lrt_result *err,
                   lrt_result code) {
    lrt_cuda_engine_fail_(e, what, (int)hr);
    if (err) *err = code;
    return -1;
}

static void cv_build_free(lrt_cuda_curves *c) {
    cv_free(c->b_segs);
    cv_free(c->b_keys[0]); cv_free(c->b_keys[1]);
    cv_free(c->b_ids[0]); cv_free(c->b_ids[1]);
    cv_free(c->b_bins);
    cv_free(c->b_sizes);
    cv_free(c->b_clusters);
    cv_free(c->b_parents);
    cv_free(c->b_src);
    cv_free(c->b_box);
    cv_free(c->b_counts);
    cv_free(c->b_temp);
    c->b_segs = NULL; /* the mark of a complete set */
    c->b_keys[0] = c->b_keys[1] = NULL;
    c->b_ids[0] = c->b_ids[1] = NULL;
    c->b_bins = NULL;
    c->b_sizes = c->b_clusters = c->b_parents = c->b_src = NULL;
    c->b_box = NULL;
    c->b_counts = NULL;
    c->b_temp = NULL;
}

extern "C" void lrt_cuda_curves_free(lrt_cuda_engine *e, lrt_cuda_curves *c) {
    if (!c) return;
    if (e) cudaStreamSynchronize(cv_stream(e));
    cv_free(c->d_nodes);
    cv_free(c->d_leaves);
    cv_free(c->d_pts);
    cv_free(c->d_start);
    cv_free(c->d_rank);
    cv_free(c->d_order);
    cv_build_free(c);
    cv_free(c->d_rgba);
    cv_free(c->d_rays);
    cv_free(c->d_hits);
    free(c->level_first);
    free(c);
}

extern "C" size_t lrt_cuda_curves_memory(const lrt_cuda_curves *c) { return c ? c->mem_bytes : 0; }

extern "C" lrt_cuda_curves *lrt_cuda_curves_upload(lrt_cuda_engine *e, const lrt_tri_scene *s,
                                                   lrt_result *err) {
    const float *pts = NULL;
    const uint32_t *start = NULL, *rank = NULL;
    const void *nodes = NULL, *blocks = NULL;
    uint32_t npts = 0, nc = 0, ns = 0, bc = 0, bs = 0, root = 0, layout = 0;
    if (err) *err = LRT_RESULT_INVALID_ARGUMENT;
    if (!e || lrt_tri_curve_shared_data(s, &pts, &start, &rank, &npts)) return NULL;
    lrt_tri_scene_raw(s, &nodes, &nc, &ns, &blocks, &bc, &bs, &root, &layout, NULL, NULL);
    lrt_tri_stats st;
    lrt_tri_scene_stats(s, &st);
    if (layout != 4u || ns != 128u || bs != 16u || (nc && root != 0u) ||
        3u * (st.max_depth + 1u) > CV_STACK) {
        lrt_cuda_engine_fail_(e, "curve tree not usable on the device", cudaErrorInvalidValue);
        return NULL;
    }
    lrt_cuda_curves *c = (lrt_cuda_curves *)calloc(1, sizeof(*c));
    uint32_t *order = (uint32_t *)malloc(((size_t)nc + 1u) * sizeof(uint32_t));
    if (c) c->level_first = (uint32_t *)calloc((size_t)nc + 2u, sizeof(uint32_t));
    if (!c || !order || !c->level_first) {
        free(order);
        lrt_cuda_curves_free(e, c);
        if (err) *err = LRT_RESULT_OUT_OF_MEMORY;
        return NULL;
    }
    /* Breadth first: a level is the children of the level before it. */
    uint32_t done = 0, filled = nc ? 1u : 0u;
    order[0] = 0u;
    while (done < filled) {
        const uint32_t end = filled;
        c->level_first[c->nlevels++] = done;
        for (; done < end; done++) {
            const uint32_t *w = (const uint32_t *)nodes + (size_t)order[done] * 32u;
            for (uint32_t i = 0; i < w[28]; i++)
                if (!(w[24 + i] & LRT_CUDA_LEAF_BIT) && filled < nc) order[filled++] = w[24 + i];
        }
    }
    c->level_first[c->nlevels] = filled;
    c->node_count = nc;
    c->npts = npts;
    uint32_t strands = 0;
    for (uint32_t i = 0; i < npts; i++) strands += (start[i >> 5] >> (i & 31u)) & 1u;
    c->nsegs = npts - strands;
    c->root = root;
    struct { void **to; const void *from; size_t n; } copy[6] = {
        {(void **)&c->d_nodes, nodes, (size_t)nc * 128u},
        {(void **)&c->d_leaves, blocks, (size_t)bc * 16u},
        {(void **)&c->d_pts, pts, (size_t)npts * 16u},
        {(void **)&c->d_start, start, ((size_t)npts + 31u) / 32u * 4u},
        {(void **)&c->d_rank, rank, ((size_t)npts + 511u) / 512u * 4u},
        {(void **)&c->d_order, order, (size_t)nc * 4u}};
    cudaError_t hr = cudaSuccess;
    for (int i = 0; i < 6 && hr == cudaSuccess; i++) {
        if (!copy[i].n) continue;
        hr = cudaMalloc(copy[i].to, copy[i].n);
        if (hr == cudaSuccess) hr = cudaMemcpy(*copy[i].to, copy[i].from, copy[i].n, cudaMemcpyHostToDevice);
        c->mem_bytes += copy[i].n;
        if (i >= 2 && i <= 4) c->static_bytes += copy[i].n;
    }
    free(order);
    if (hr != cudaSuccess) {
        cv_fail(e, "curves upload", hr, err, LRT_RESULT_OUT_OF_MEMORY);
        lrt_cuda_curves_free(e, c);
        return NULL;
    }
    if (err) *err = LRT_RESULT_OK;
    return c;
}

extern "C" int lrt_cuda_curves_wait(lrt_cuda_engine *e, lrt_result *err) {
    const cudaError_t hr = cudaStreamSynchronize(cv_stream(e));
    if (hr != cudaSuccess) return cv_fail(e, "curves wait", hr, err, LRT_RESULT_NOT_BUILT);
    if (err) *err = LRT_RESULT_OK;
    return 0;
}

extern "C" int lrt_cuda_curves_refit(lrt_cuda_engine *e, lrt_cuda_curves *c, const float *points,
                                     uint32_t npoints, int on_device, lrt_result *err) {
    if (!e || !c || !points || npoints != c->npts) {
        if (err) *err = LRT_RESULT_INVALID_ARGUMENT;
        return -1;
    }
    cudaError_t hr = cudaMemcpyAsync(c->d_pts, points, (size_t)npoints * 16u,
                                     on_device ? cudaMemcpyDeviceToDevice : cudaMemcpyHostToDevice,
                                     cv_stream(e));
    for (uint32_t l = c->nlevels; l-- > 0 && hr == cudaSuccess;) {
        const uint32_t first = c->level_first[l], n = c->level_first[l + 1u] - first;
        k_cv_refit<<<(n + 127u) / 128u, 128, 0, cv_stream(e)>>>(c->d_nodes, c->d_leaves, c->d_pts,
                                                             c->d_order, first, n);
        hr = cudaGetLastError();
    }
    if (hr != cudaSuccess) return cv_fail(e, "curves refit", hr, err, LRT_RESULT_NOT_BUILT);
    if (err) *err = LRT_RESULT_OK;
    return 0;
}

/* Everything a rebuild needs, and room for its largest tree. */
static cudaError_t cv_build_alloc(lrt_cuda_curves *c, cudaStream_t stream) {
    const size_t n = c->nsegs;
    const uint32_t node_cap = c->nsegs / 4u + 16u, block_cap = c->nsegs / 2u + 16u;
    float4 *nodes = NULL;
    uint32_t *leaves = NULL, *segs = NULL, *level_first = NULL;
    size_t reduce = 0, sort = 0, total = 0;
    cub::DoubleBuffer<uint64_t> keys;
    cub::DoubleBuffer<uint32_t> ids;
    cudaError_t hr = cub::DeviceReduce::TransformReduce(NULL, reduce, c->d_pts, (cv_box *)NULL, (int)c->npts,
                                                        cv_union(), cv_point_box(), cv_box(), stream);
    if (hr == cudaSuccess)
        hr = cub::DeviceRadixSort::SortPairs(NULL, sort, keys, ids, (int)n, 0, 3 * CV_MORTON_BITS, stream);
    c->temp_bytes = reduce > sort ? reduce : sort;
    struct { void **to; size_t bytes; } want[15] = {
        {(void **)&c->b_keys[0], n * 8u}, {(void **)&c->b_keys[1], n * 8u},
        {(void **)&c->b_ids[0], n * 4u}, {(void **)&c->b_ids[1], n * 4u},
        {(void **)&c->b_bins, 2u * n * sizeof(cv_bin)}, {(void **)&c->b_sizes, 2u * n * 4u},
        {(void **)&c->b_clusters, n * 4u}, {(void **)&c->b_parents, n * 4u},
        {(void **)&c->b_src, (size_t)node_cap * 4u}, {(void **)&c->b_box, sizeof(cv_box)},
        {(void **)&c->b_counts, sizeof(cv_counts)}, {&c->b_temp, c->temp_bytes},
        {(void **)&nodes, (size_t)node_cap * 128u}, {(void **)&leaves, (size_t)block_cap * 16u},
        {(void **)&segs, n * 4u}};
    for (int i = 0; i < 15 && hr == cudaSuccess; i++) {
        hr = cudaMalloc(want[i].to, want[i].bytes);
        total += want[i].bytes;
    }
    level_first = (uint32_t *)malloc((CV_LEVELS + 1u) * sizeof(uint32_t));
    if (hr == cudaSuccess && !level_first) hr = cudaErrorMemoryAllocation;
    if (hr == cudaSuccess) hr = cudaStreamSynchronize(stream); /* the old tree may be in use */
    if (hr != cudaSuccess) {
        cv_free(nodes);
        cv_free(leaves);
        cv_free(segs);
        free(level_first);
        cv_build_free(c);
        return hr;
    }
    k_cv_segments<<<(c->npts + 127u) / 128u, 128, 0, stream>>>(cv_make_view(c), segs);
    cv_free(c->d_nodes);
    cv_free(c->d_leaves);
    cv_free(c->d_order);
    free(c->level_first);
    c->d_nodes = nodes;
    c->d_leaves = leaves;
    c->d_order = NULL;
    c->level_first = level_first;
    c->b_segs = segs;
    c->node_cap = node_cap;
    c->block_cap = block_cap;
    c->mem_bytes = c->static_bytes + total;
    return cudaGetLastError();
}

extern "C" int lrt_cuda_curves_rebuild(lrt_cuda_engine *e, lrt_cuda_curves *c, const float *points,
                                       uint32_t npoints, int on_device, lrt_result *err) {
    if (!e || !c || !points || npoints != c->npts) {
        if (err) *err = LRT_RESULT_INVALID_ARGUMENT;
        return -1;
    }
    if (c->nsegs <= 4u) { /* one leaf: nothing to rebuild */
        if (lrt_cuda_curves_refit(e, c, points, npoints, on_device, err)) return -1;
        return lrt_cuda_curves_wait(e, err);
    }
    const cudaStream_t stream = cv_stream(e);
    const uint32_t n = c->nsegs, groups = (n + 127u) / 128u;
    cudaError_t hr = cudaSuccess;
    if (!c->b_segs) hr = cv_build_alloc(c, stream);
    if (hr != cudaSuccess) return cv_fail(e, "curves rebuild", hr, err, LRT_RESULT_OUT_OF_MEMORY);
    hr = cudaMemcpyAsync(c->d_pts, points, (size_t)npoints * 16u,
                         on_device ? cudaMemcpyDeviceToDevice : cudaMemcpyHostToDevice, stream);
    size_t temp = c->temp_bytes;
    cv_box none;
    none.lo = make_float3(HIP_INF_F, HIP_INF_F, HIP_INF_F);
    none.hi = make_float3(-HIP_INF_F, -HIP_INF_F, -HIP_INF_F);
    if (hr == cudaSuccess)
        hr = cub::DeviceReduce::TransformReduce(c->b_temp, temp, c->d_pts, c->b_box, (int)npoints, cv_union(),
                                                cv_point_box(), none, stream);
    cub::DoubleBuffer<uint64_t> keys(c->b_keys[0], c->b_keys[1]);
    cub::DoubleBuffer<uint32_t> ids(c->b_ids[0], c->b_ids[1]);
    if (hr == cudaSuccess) {
        k_cv_keys<<<groups, 128, 0, stream>>>(c->d_pts, c->b_segs, c->b_box, keys.Current(), ids.Current(), n);
        temp = c->temp_bytes;
        hr = cub::DeviceRadixSort::SortPairs(c->b_temp, temp, keys, ids, (int)n, 0, 3 * CV_MORTON_BITS, stream);
    }
    /* Clusters by area can make a tree that is too deep for the traversal stack,
     * for instance along a line; pairs in Morton order hardly can. */
    for (int by_area = LRT_CUDA_CURVE_BY_AREA; by_area >= 0; by_area--) {
        if (hr == cudaSuccess) hr = cudaMemsetAsync(c->b_counts, 0, sizeof(cv_counts), stream);
        if (hr == cudaSuccess) {
            k_cv_leaves<<<groups, 128, 0, stream>>>(c->d_pts, ids.Current(), c->b_bins, c->b_sizes, c->b_clusters,
                                                    c->b_parents, n);
            k_cv_cluster<<<groups, 128, 0, stream>>>(keys.Current(), c->b_bins, c->b_sizes, c->b_clusters,
                                                     c->b_parents, c->b_counts, n, by_area != 0);
            k_cv_root<<<1, 1, 0, stream>>>(c->b_src, c->b_counts, 2u * n - 2u);
            hr = cudaGetLastError();
        }
        /* The host does not know the node counts yet: enough threads for any. */
        for (uint32_t l = 0; l < CV_LEVELS && hr == cudaSuccess; l++) {
            const uint32_t most = l < 14u && (1u << 2u * l) < c->node_cap ? 1u << 2u * l : c->node_cap;
            k_cv_collapse<<<(most + 127u) / 128u, 128, 0, stream>>>(c->b_bins, c->b_sizes, c->b_src, c->d_nodes,
                                                                    c->d_leaves, c->b_counts, l, n, c->node_cap,
                                                                    c->block_cap);
            hr = cudaGetLastError();
        }
        cv_counts got;
        if (hr == cudaSuccess) hr = cudaMemcpyAsync(&got, c->b_counts, sizeof(got), cudaMemcpyDeviceToHost, stream);
        if (hr == cudaSuccess) hr = cudaStreamSynchronize(stream);
        if (hr != cudaSuccess) return cv_fail(e, "curves rebuild", hr, err, LRT_RESULT_NOT_BUILT);
        uint32_t total = 0;
        c->nlevels = 0;
        for (uint32_t l = 0; l < CV_LEVELS && got.level[l]; l++) {
            c->level_first[c->nlevels++] = total;
            total += got.level[l];
        }
        c->level_first[c->nlevels] = total;
        c->node_count = total;
        c->root = 0u;
        if (!got.level[CV_LEVELS] && total <= c->node_cap && got.blocks <= c->block_cap && got.bins == n - 1u) {
            if (err) *err = LRT_RESULT_OK;
            return 0;
        }
    }
    c->nlevels = 0; /* a refit must not follow references out of the buffers */
    return cv_fail(e, "curves rebuild: tree does not fit", cudaErrorInvalidValue, err, LRT_RESULT_BUILD_LIMIT);
}

extern "C" int lrt_cuda_curves_trace(lrt_cuda_engine *e, lrt_cuda_curves *c, const lrt_ray *rays,
                                     uint32_t n, lrt_hit *out, lrt_result *err) {
    if (!e || !c || !rays || !out || !n) {
        if (err) *err = LRT_RESULT_INVALID_ARGUMENT;
        return -1;
    }
    if (!cv_grow(&c->d_rays, &c->cap_rays, (size_t)n * sizeof(lrt_ray)) ||
        !cv_grow(&c->d_hits, &c->cap_hits, (size_t)n * sizeof(lrt_hit)))
        return cv_fail(e, "curves trace", cudaErrorMemoryAllocation, err, LRT_RESULT_OUT_OF_MEMORY);
    cudaError_t hr = cudaMemcpyAsync(c->d_rays, rays, (size_t)n * sizeof(lrt_ray),
                                     cudaMemcpyHostToDevice, cv_stream(e));
    if (hr == cudaSuccess) {
        k_cv_trace<<<(n + 63u) / 64u, 64, 0, cv_stream(e)>>>(cv_make_view(c), (const lrt_ray *)c->d_rays,
                                                          (lrt_hit *)c->d_hits, n);
        hr = cudaGetLastError();
    }
    if (hr == cudaSuccess)
        hr = cudaMemcpyAsync(out, c->d_hits, (size_t)n * sizeof(lrt_hit), cudaMemcpyDeviceToHost,
                             cv_stream(e));
    if (hr == cudaSuccess) hr = cudaStreamSynchronize(cv_stream(e));
    if (hr != cudaSuccess) return cv_fail(e, "curves trace", hr, err, LRT_RESULT_NOT_BUILT);
    int hits = 0;
    for (uint32_t i = 0; i < n; i++) hits += out[i].prim_id != LRT_CUDA_NO_HIT;
    if (err) *err = LRT_RESULT_OK;
    return hits;
}

extern "C" int lrt_cuda_curves_frame(lrt_cuda_engine *e, lrt_cuda_curves *c, const float eye[3],
                                     float half_height, uint32_t width, uint32_t height, int shadow,
                                     uint32_t *rgba, lrt_result *err) {
    if (!e || !c || !eye || !width || !height) {
        if (err) *err = LRT_RESULT_INVALID_ARGUMENT;
        return -1;
    }
    const size_t bytes = (size_t)width * height * 4u;
    if (!cv_grow((void **)&c->d_rgba, &c->cap_rgba, bytes))
        return cv_fail(e, "curves frame", cudaErrorMemoryAllocation, err, LRT_RESULT_OUT_OF_MEMORY);
    k_cv_frame<<<dim3((width + 7u) / 8u, (height + 7u) / 8u), dim3(8, 8), 0, cv_stream(e)>>>(
        cv_make_view(c), make_float3(eye[0], eye[1], eye[2]), half_height, width, height, shadow,
        c->d_rgba);
    cudaError_t hr = cudaGetLastError();
    if (hr == cudaSuccess && rgba)
        hr = cudaMemcpyAsync(rgba, c->d_rgba, bytes, cudaMemcpyDeviceToHost, cv_stream(e));
    if (hr == cudaSuccess) hr = cudaStreamSynchronize(cv_stream(e));
    if (hr != cudaSuccess) return cv_fail(e, "curves frame", hr, err, LRT_RESULT_NOT_BUILT);
    if (err) *err = LRT_RESULT_OK;
    return 0;
}
