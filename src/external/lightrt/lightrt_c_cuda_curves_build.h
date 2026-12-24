/*
 * lightrt_c_cuda_curves_build.h: the kernels that refit and build the trees of
 * lightrt_c_cuda_curves.cu, and the order in which the host runs them (the end of
 * the file; plain C++). Also compiled by NVRTC (lusdview --moving-curves).
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef LIGHTRT_C_CUDA_CURVES_BUILD_H
#define LIGHTRT_C_CUDA_CURVES_BUILD_H

#ifdef __CUDACC__
#include "lightrt_c_cuda_curves_trace.h"

#ifndef LRT_CUDA_CURVE_BY_AREA
#define LRT_CUDA_CURVE_BY_AREA 1 /* 0: rebuilds pair clusters in Morton order only */
#endif

/* The boxes of the nodes of one depth; deeper ones are done. */
extern "C" __global__ void k_cv_refit(float4 *__restrict__ nodes, const uint32_t *__restrict__ leaves,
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
#define CV_MORTON_BITS 13 /* per axis */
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
__device__ __forceinline__ void cv_grow_box(cv_box &b, const float3 &lo, const float3 &hi) {
    b.lo = make_float3(fminf(b.lo.x, lo.x), fminf(b.lo.y, lo.y), fminf(b.lo.z, lo.z));
    b.hi = make_float3(fmaxf(b.hi.x, hi.x), fmaxf(b.hi.y, hi.y), fmaxf(b.hi.z, hi.z));
}
__device__ __forceinline__ float cv_area(const float3 &lo, const float3 &hi) {
    const float x = hi.x - lo.x, y = hi.y - lo.y, z = hi.z - lo.z;
    return x * y + y * z + z * x;
}

/* The box of every CV_PART points, then of those boxes (one thread). */
#define CV_PART 4096u
extern "C" __global__ void k_cv_bounds(const float4 *__restrict__ pts, uint32_t n, cv_box *__restrict__ parts) {
    __shared__ cv_box own[128];
    const uint32_t t = threadIdx.x;
    cv_box b;
    b.lo = make_float3(HIP_INF_F, HIP_INF_F, HIP_INF_F);
    b.hi = make_float3(-HIP_INF_F, -HIP_INF_F, -HIP_INF_F);
    for (uint32_t i = blockIdx.x * CV_PART + t, e = (blockIdx.x + 1u) * CV_PART; i < e && i < n; i += 128u) {
        const float3 p = make_float3(pts[i].x, pts[i].y, pts[i].z);
        cv_grow_box(b, p, p);
    }
    own[t] = b;
    for (uint32_t half = 64u; half; half >>= 1) {
        __syncthreads();
        if (t < half) cv_grow_box(own[t], own[t + half].lo, own[t + half].hi);
    }
    if (t == 0u) parts[blockIdx.x] = own[0];
}
extern "C" __global__ void k_cv_bounds_all(const cv_box *__restrict__ parts, uint32_t n, cv_box *__restrict__ box) {
    cv_box b = parts[0];
    for (uint32_t i = 1; i < n; i++) cv_grow_box(b, parts[i].lo, parts[i].hi);
    *box = b;
}

/* ---- Radix sort, 8 bits a pass, stable. Each warp sorts CV_CHUNK keys: it counts
 * their digits into table[digit][chunk], whose prefix sums tell it where to put
 * them. (No CUB: NVRTC programs cannot count on its headers.) */
#define CV_CHUNK 2048u
#define CV_SCAN 1024u
extern "C" __global__ void k_cv_sort_count(const uint64_t *__restrict__ keys, uint32_t *__restrict__ table,
                                           uint32_t n, uint32_t chunks, uint32_t shift) {
    __shared__ uint32_t hist[4][256];
    const uint32_t lane = threadIdx.x & 31u, w = threadIdx.x >> 5, chunk = blockIdx.x * 4u + w;
    for (uint32_t i = lane; i < 256u; i += 32u) hist[w][i] = 0u;
    __syncwarp();
    for (uint32_t i = chunk * CV_CHUNK + lane, e = (chunk + 1u) * CV_CHUNK; i < e && i < n; i += 32u)
        atomicAdd(&hist[w][(uint32_t)(keys[i] >> shift) & 255u], 1u);
    __syncwarp();
    for (uint32_t i = lane; i < 256u; i += 32u) table[i * chunks + chunk] = hist[w][i];
}
extern "C" __global__ void k_cv_sort_sums(const uint32_t *__restrict__ table, uint32_t *__restrict__ sums) {
    __shared__ uint32_t sum;
    if (threadIdx.x == 0u) sum = 0u;
    __syncthreads();
    uint32_t s = 0;
    for (uint32_t i = threadIdx.x; i < CV_SCAN; i += 128u) s += table[blockIdx.x * CV_SCAN + i];
    atomicAdd(&sum, s);
    __syncthreads();
    if (threadIdx.x == 0u) sums[blockIdx.x] = sum;
}
extern "C" __global__ void k_cv_sort_scan(uint32_t *sums, uint32_t n) {
    for (uint32_t i = 0, s = 0; i < n; i++) {
        const uint32_t v = sums[i];
        sums[i] = s;
        s += v;
    }
}
extern "C" __global__ void k_cv_sort_offsets(uint32_t *__restrict__ table, const uint32_t *__restrict__ sums) {
    const uint32_t lane = threadIdx.x;
    uint32_t carry = sums[blockIdx.x];
    for (uint32_t i = blockIdx.x * CV_SCAN + lane, e = (blockIdx.x + 1u) * CV_SCAN; i < e; i += 32u) {
        const uint32_t v = table[i];
        uint32_t s = v;
        for (uint32_t d = 1; d < 32u; d *= 2u) {
            const uint32_t below = __shfl_up_sync(0xFFFFFFFFu, s, d);
            if (lane >= d) s += below;
        }
        table[i] = carry + s - v;
        carry += __shfl_sync(0xFFFFFFFFu, s, 31);
    }
}
extern "C" __global__ void k_cv_sort_scatter(const uint64_t *__restrict__ keys, const uint32_t *__restrict__ ids,
                                             uint64_t *__restrict__ keys_out, uint32_t *__restrict__ ids_out,
                                             const uint32_t *__restrict__ table, uint32_t n, uint32_t chunks,
                                             uint32_t shift) {
    __shared__ uint32_t next[4][256];
    const uint32_t lane = threadIdx.x & 31u, w = threadIdx.x >> 5, chunk = blockIdx.x * 4u + w;
    for (uint32_t i = lane; i < 256u; i += 32u) next[w][i] = table[i * chunks + chunk];
    __syncwarp();
    for (uint32_t r = 0; r < CV_CHUNK; r += 32u) {
        const uint32_t i = chunk * CV_CHUNK + r + lane;
        const uint64_t key = i < n ? keys[i] : 0u;
        const uint32_t digit = i < n ? (uint32_t)(key >> shift) & 255u : 256u;
        uint32_t same = 0xFFFFFFFFu;
        for (uint32_t b = 0; b < 9u; b++) {
            const bool on = (digit >> b) & 1u;
            const uint32_t with = __ballot_sync(0xFFFFFFFFu, on);
            same &= on ? with : ~with;
        }
        const uint32_t rank = __popc(same & ((1u << lane) - 1u));
        if (i < n) {
            const uint32_t at = next[w][digit] + rank;
            keys_out[at] = key;
            ids_out[at] = ids[i];
        }
        __syncwarp();
        if (i < n && rank == 0u) next[w][digit] += (uint32_t)__popc(same);
        __syncwarp();
    }
}

/* segs[segment id] = its first point */
extern "C" __global__ void k_cv_segments(cv_view v, uint32_t *__restrict__ segs) {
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
extern "C" __global__ void k_cv_keys(const float4 *__restrict__ pts, const uint32_t *__restrict__ segs,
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

extern "C" __global__ void k_cv_leaves(const float4 *__restrict__ pts, const uint32_t *__restrict__ ids,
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

extern "C" __global__ void k_cv_cluster(const uint64_t *__restrict__ keys, cv_bin *bins, uint32_t *sizes,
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
extern "C" __global__ void k_cv_root(uint32_t *src, cv_counts *counts, uint32_t root) {
    src[0] = root;
    counts->level[0] = 1u;
}

/* The wide nodes of one depth; src[wide node] = its binary node. */
extern "C" __global__ void k_cv_collapse(const cv_bin *__restrict__ bins, const uint32_t *__restrict__ sizes,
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
#endif /* __CUDACC__ */

#ifndef __CUDACC_RTC__
/* ---- Host side. Launch: bool operator()(int kernel, uint32_t blocks, uint32_t
 * threads, void **args). Device pointers are plain pointers here. */
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

#define LRT_CV_LEVELS 32u /* CV_LEVELS */

enum { CV_REFIT, CV_SEGMENTS, CV_BOUNDS, CV_BOUNDS_ALL, CV_KEYS, CV_SORT_COUNT, CV_SORT_SUMS, CV_SORT_SCAN,
       CV_SORT_OFFSETS, CV_SORT_SCATTER, CV_LEAVES, CV_CLUSTER, CV_ROOT, CV_COLLAPSE, CV_KERNELS };
#define LRT_CV_KERNEL_NAMES \
    "k_cv_refit", "k_cv_segments", "k_cv_bounds", "k_cv_bounds_all", "k_cv_keys", "k_cv_sort_count", \
    "k_cv_sort_sums", "k_cv_sort_scan", "k_cv_sort_offsets", "k_cv_sort_scatter", "k_cv_leaves", \
    "k_cv_cluster", "k_cv_root", "k_cv_collapse"

/* cv_view as the device sees it. */
struct lrt_cv_view {
    void *nodes, *leaves, *pts, *start, *rank;
    uint32_t npts, root;
    void *clip;
    float clip_lo, clip_hi;
};
struct lrt_cv_counts { /* cv_counts */
    uint32_t level[LRT_CV_LEVELS + 1u], blocks, bins;
};

struct lrt_cv_build {
    lrt_cv_view v; /* nodes and leaves are written */
    uint32_t nsegs, node_cap, block_cap, chunks;
    void *segs, *keys[2], *ids[2], *bins, *sizes, *clusters, *parents, *src, *box, *parts, *counts, *table, *sums;
};

static inline uint32_t lrt_cv_up(uint32_t n, uint32_t per) { return n / per + (n % per != 0u); }

/* The buffers of a build and their sizes in bytes; nodes, leaves and segs last. */
#define LRT_CV_BUFFERS 18
static inline void lrt_cv_plan(lrt_cv_build *b, uint32_t npts, uint32_t nsegs, void **to[LRT_CV_BUFFERS],
                               size_t bytes[LRT_CV_BUFFERS]) {
    const size_t n = nsegs;
    b->nsegs = nsegs;
    b->node_cap = nsegs / 4u + 16u;
    b->block_cap = nsegs / 2u + 16u;
    b->chunks = lrt_cv_up(lrt_cv_up(nsegs, 2048u), 4u) * 4u;
    int k = 0;
    const size_t table = (size_t)b->chunks * 256u;
#define LRT_CV_BUF(p, size) to[k] = (void **)&(p), bytes[k++] = (size)
    LRT_CV_BUF(b->keys[0], n * 8u); LRT_CV_BUF(b->keys[1], n * 8u);
    LRT_CV_BUF(b->ids[0], n * 4u); LRT_CV_BUF(b->ids[1], n * 4u);
    LRT_CV_BUF(b->bins, n * 64u); LRT_CV_BUF(b->sizes, n * 8u);
    LRT_CV_BUF(b->clusters, n * 4u); LRT_CV_BUF(b->parents, n * 4u);
    LRT_CV_BUF(b->src, (size_t)b->node_cap * 4u); LRT_CV_BUF(b->box, 24u);
    LRT_CV_BUF(b->parts, (size_t)lrt_cv_up(npts, 4096u) * 24u); LRT_CV_BUF(b->counts, sizeof(lrt_cv_counts));
    LRT_CV_BUF(b->table, table * 4u); LRT_CV_BUF(b->sums, (table / 1024u) * 4u);
    LRT_CV_BUF(b->v.pts, (size_t)npts * 16u);
    LRT_CV_BUF(b->v.nodes, (size_t)b->node_cap * 128u); LRT_CV_BUF(b->v.leaves, (size_t)b->block_cap * 16u);
    LRT_CV_BUF(b->segs, n * 4u);
#undef LRT_CV_BUF
}

template <class Launch, class... A>
static bool lrt_cv_run(Launch &launch, int kernel, uint32_t blocks, uint32_t threads, A... args) {
    void *p[] = {(void *)&args...};
    return launch(kernel, blocks, threads, p);
}

/* Once, before the first build. */
template <class Launch>
static bool lrt_cv_launch_segments(const lrt_cv_build &b, Launch &launch) {
    return lrt_cv_run(launch, CV_SEGMENTS, lrt_cv_up(b.v.npts, 128u), 128u, b.v, b.segs);
}

/* The segments in Morton order. Returns which of keys/ids holds them, or -1. */
template <class Launch>
static int lrt_cv_launch_sort(const lrt_cv_build &b, Launch &launch) {
    const uint32_t n = b.nsegs, parts = lrt_cv_up(b.v.npts, 4096u), groups = b.chunks / 4u;
    bool ok = lrt_cv_run(launch, CV_BOUNDS, parts, 128u, b.v.pts, b.v.npts, b.parts) &&
              lrt_cv_run(launch, CV_BOUNDS_ALL, 1u, 1u, b.parts, parts, b.box) &&
              lrt_cv_run(launch, CV_KEYS, lrt_cv_up(n, 128u), 128u, b.v.pts, b.segs, b.box, b.keys[0], b.ids[0], n);
    int at = 0;
    for (uint32_t shift = 0; ok && shift < 39u /* 3 * CV_MORTON_BITS */; shift += 8u, at ^= 1)
        ok = lrt_cv_run(launch, CV_SORT_COUNT, groups, 128u, b.keys[at], b.table, n, b.chunks, shift) &&
             lrt_cv_run(launch, CV_SORT_SUMS, groups, 128u, b.table, b.sums) &&
             lrt_cv_run(launch, CV_SORT_SCAN, 1u, 1u, b.sums, groups) &&
             lrt_cv_run(launch, CV_SORT_OFFSETS, groups, 32u, b.table, b.sums) &&
             lrt_cv_run(launch, CV_SORT_SCATTER, groups, 128u, b.keys[at], b.ids[at], b.keys[at ^ 1],
                        b.ids[at ^ 1], b.table, n, b.chunks, shift);
    return ok ? at : -1;
}

/* The tree over the sorted segments; `counts` must be zero before. */
template <class Launch>
static bool lrt_cv_launch_tree(const lrt_cv_build &b, int sorted, bool by_area, Launch &launch) {
    const uint32_t n = b.nsegs, groups = lrt_cv_up(n, 128u);
    bool ok = lrt_cv_run(launch, CV_LEAVES, groups, 128u, b.v.pts, b.ids[sorted], b.bins, b.sizes, b.clusters,
                         b.parents, n) &&
              lrt_cv_run(launch, CV_CLUSTER, groups, 128u, b.keys[sorted], b.bins, b.sizes, b.clusters,
                         b.parents, b.counts, n, by_area) &&
              lrt_cv_run(launch, CV_ROOT, 1u, 1u, b.src, b.counts, 2u * n - 2u);
    /* The host does not know the node counts yet: enough threads for any. */
    for (uint32_t l = 0; l < LRT_CV_LEVELS && ok; l++) {
        const uint32_t most = l < 14u && (1u << 2u * l) < b.node_cap ? 1u << 2u * l : b.node_cap;
        ok = lrt_cv_run(launch, CV_COLLAPSE, lrt_cv_up(most, 128u), 128u, b.bins, b.sizes, b.src, b.v.nodes,
                        b.v.leaves, b.counts, l, n, b.node_cap, b.block_cap);
    }
    return ok;
}

/* Whether the tree is whole and within its buffers and the traversal stack. */
static inline bool lrt_cv_tree_ok(const lrt_cv_build &b, const lrt_cv_counts &got) {
    size_t nodes = 0;
    for (uint32_t l = 0; l < LRT_CV_LEVELS; l++) nodes += got.level[l];
    return !got.level[LRT_CV_LEVELS] && nodes <= b.node_cap && got.blocks <= b.block_cap && got.bins == b.nsegs - 1u;
}
#endif /* !__CUDACC_RTC__ */

#endif /* LIGHTRT_C_CUDA_CURVES_BUILD_H */
