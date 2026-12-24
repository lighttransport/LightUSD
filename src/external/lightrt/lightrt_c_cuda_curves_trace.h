/*
 * lightrt_c_cuda_curves_trace.h: tracing the trees of lightrt_c_cuda_curves.cu.
 * Also compiled by NVRTC (lusdview --moving-curves), so no other includes.
 * With LRT_CUDA_CURVE_SPHERES a segment without length is a ball.
 * With LRT_CUDA_CURVE_CLIP and cv_view::clip only the parts of the curves show
 * whose value lies in [clip_lo, clip_hi]; a cut end is round.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef LIGHTRT_C_CUDA_CURVES_TRACE_H
#define LIGHTRT_C_CUDA_CURVES_TRACE_H

#include "lightrt_c_cuda_rlc.h"

#ifndef LRT_CUDA_CURVE_REJECT
#define LRT_CUDA_CURVE_REJECT 1 /* 0: every leaf entry runs the full test */
#endif
#ifndef LRT_CUDA_LEAF_BIT
#define LRT_CUDA_LEAF_BIT 0x80000000u
#define LRT_CUDA_NO_HIT 0xFFFFFFFFu
#define LRT_CUDA_INVD_MAX 1e18f
#endif
#define CV_STACK 96

/* nodes: 8 per lrt_bvh4_node; leaves: 4 point indices per block; start: one bit
 * per point, set at the first of a strand; rank: strands before every 512th. */
struct cv_view {
    const float4 *nodes;
    const uint32_t *leaves;
    const float4 *pts;
    const uint32_t *start, *rank;
    uint32_t npts, root;
    const float *clip; /* one value per point: NaN hides, infinity always shows; or null */
    float clip_lo, clip_hi;
};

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

#ifdef LRT_CUDA_CURVE_CLIP
/* The part [u0, u1] of the segment at point i that shows; false: none. */
__device__ __forceinline__ bool cv_visible(const cv_view &v, uint32_t i, float *u0, float *u1) {
    const float a = v.clip[i], b = v.clip[i + 1u];
    const uint32_t A = __float_as_uint(a) & 0x7FFFFFFFu, B = __float_as_uint(b) & 0x7FFFFFFFu;
    *u0 = 0.0f;
    *u1 = 1.0f;
    if (A > 0x7F800000u || B > 0x7F800000u) return false;
    if (A == 0x7F800000u) return true;
    const float lo = fminf(a, b), hi = fmaxf(a, b);
    if (lo >= v.clip_lo && hi <= v.clip_hi) return true;
    if (hi <= v.clip_lo || lo >= v.clip_hi) return false; /* so a < b or a > b */
    const float s = (v.clip_lo - a) / (b - a), e = (v.clip_hi - a) / (b - a);
    *u0 = fmaxf(fminf(s, e), 0.0f);
    *u1 = fminf(fmaxf(s, e), 1.0f);
    return *u0 <= *u1;
}
__device__ __forceinline__ float4 cv_lerp(const float4 &a, const float4 &b, float u) {
    return make_float4(a.x + u * (b.x - a.x), a.y + u * (b.y - a.y), a.z + u * (b.z - a.z), a.w + u * (b.w - a.w));
}
#endif

/* The segment that begins at point i; rcp_dd = 1 / dot(d, d). */
__device__ __forceinline__ bool cv_segment(const cv_view &v, uint32_t i, const float3 &o, const float3 &d,
                                           float rcp_dd, float tmin, float best_t, float *t, float *u) {
#ifdef LRT_CUDA_CURVE_CLIP
    float u0 = 0.0f, u1 = 1.0f;
    if (v.clip && !cv_visible(v, i, &u0, &u1)) return false;
    float4 a = v.pts[i], b = v.pts[i + 1u];
    {
        const float4 whole = a;
        if (u0 > 0.0f) a = cv_lerp(whole, b, u0);
        if (u1 < 1.0f) b = cv_lerp(whole, b, u1);
    }
#else
    const float4 a = v.pts[i], b = v.pts[i + 1u];
#endif
#ifdef LRT_CUDA_CURVE_SPHERES
    if (a.x == b.x && a.y == b.y && a.z == b.z) { /* no length: a ball */
        const float3 A = make_float3(a.x - o.x, a.y - o.y, a.z - o.z);
        const float m = (A.x * d.x + A.y * d.y + A.z * d.z) * rcp_dd;
        const float3 C = make_float3(A.x - m * d.x, A.y - m * d.y, A.z - m * d.z);
        const float q = a.w * a.w - (C.x * C.x + C.y * C.y + C.z * C.z);
        if (!(q >= 0.0f)) return false;
        const float h = sqrtf(q * rcp_dd);
        *t = m - h >= tmin ? m - h : m + h;
#ifdef LRT_CUDA_CURVE_CLIP
        *u = u0;
#else
        *u = 0.0f;
#endif
        return *t >= tmin && *t < best_t;
    }
#endif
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
        if (C.x * C.x + C.y * C.y + C.z * C.z > r * r) return false;
    }
#endif
    const float none[3] = {HIP_INF_F, HIP_INF_F, HIP_INF_F};
    const float p0[3] = {a.x, a.y, a.z}, p1[3] = {b.x, b.y, b.z};
    float pL[3] = {none[0], none[1], none[2]}, pR[3] = {none[0], none[1], none[2]};
    float rL = 0.0f, rR = 0.0f;
    bool left = !cv_starts(v, i), right = i + 2u < v.npts && !cv_starts(v, i + 2u);
#ifdef LRT_CUDA_CURVE_CLIP
    if (v.clip) { /* a cut end, or one whose neighbour is cut, is round */
        float s = 0.0f, e = 1.0f;
        left = left && u0 == 0.0f && cv_visible(v, i - 1u, &s, &e) && s == 0.0f && e == 1.0f;
        right = right && u1 == 1.0f && cv_visible(v, i + 1u, &s, &e) && s == 0.0f && e == 1.0f;
    }
#endif
    if (left) {
        const float4 q = v.pts[i - 1u];
        pL[0] = q.x; pL[1] = q.y; pL[2] = q.z; rL = q.w;
    }
    if (right) {
        const float4 q = v.pts[i + 2u];
        pR[0] = q.x; pR[1] = q.y; pR[2] = q.z; rR = q.w;
    }
    if (!hp_rlc_one(o.x, o.y, o.z, d.x, d.y, d.z, p0, a.w, p1, b.w, pL, rL, pR, rR, tmin, best_t, t, u))
        return false;
#ifdef LRT_CUDA_CURVE_CLIP
    *u = u0 + *u * (u1 - u0);
#endif
    return true;
}

/* The outward normal at p, a hit at u of the segment that begins at point i. */
__device__ __forceinline__ float3 cv_normal(const cv_view &v, uint32_t i, float u, const float3 &p) {
    const float4 a = v.pts[i], b = v.pts[i + 1u];
    const float3 n = make_float3(p.x - a.x - u * (b.x - a.x), p.y - a.y - u * (b.y - a.y),
                                 p.z - a.z - u * (b.z - a.z));
    const float l = 1.0f / fmaxf(sqrtf(n.x * n.x + n.y * n.y + n.z * n.z), 1e-20f);
    return make_float3(n.x * l, n.y * l, n.z * l);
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
    const float rcp_dd = 1.0f / (d.x * d.x + d.y * d.y + d.z * d.z);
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
                float t, u;
                if (cv_segment(v, i, o, d, rcp_dd, tmin, best_t, &t, &u)) {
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

#endif /* LIGHTRT_C_CUDA_CURVES_TRACE_H */
