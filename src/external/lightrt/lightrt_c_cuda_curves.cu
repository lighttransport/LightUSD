/*
 * lightrt_c_cuda_curves.cu: moving round curves on CUDA (lrt_cuda_curves_* of
 * lightrt_c_cuda.h). They start from a CPU-built shared-point scene; a refit
 * changes its points and boxes, a rebuild also its tree.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <cuda_runtime.h>

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "lightrt_c_cuda.h"
#include "lightrt_c_cuda_curves_build.h"

extern "C" void *lrt_cuda_engine_stream_(const lrt_cuda_engine *e);
extern "C" void lrt_cuda_engine_fail_(lrt_cuda_engine *e, const char *what, int cuda_error);

static cudaStream_t cv_stream(const lrt_cuda_engine *e) {
    return (cudaStream_t)lrt_cuda_engine_stream_(e);
}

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
    uint32_t nsegs;
    size_t mem_bytes, static_bytes; /* all; what a rebuild keeps */
    lrt_cv_build b; /* rebuild only: b.segs is set once its buffers exist */
};

static cv_view cv_make_view(const lrt_cuda_curves *c) {
    cv_view v = {c->d_nodes, c->d_leaves, c->d_pts, c->d_start, c->d_rank, c->npts, c->root};
    return v;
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
        const float3 n = cv_normal(v, p, u, q);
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

static const void *const cv_kernels[CV_KERNELS] = {
    (const void *)k_cv_refit, (const void *)k_cv_segments, (const void *)k_cv_bounds,
    (const void *)k_cv_bounds_all, (const void *)k_cv_keys, (const void *)k_cv_sort_count,
    (const void *)k_cv_sort_sums, (const void *)k_cv_sort_scan, (const void *)k_cv_sort_offsets,
    (const void *)k_cv_sort_scatter, (const void *)k_cv_leaves, (const void *)k_cv_cluster,
    (const void *)k_cv_root, (const void *)k_cv_collapse};
struct cv_launch {
    cudaStream_t stream;
    cudaError_t hr;
    bool operator()(int kernel, uint32_t blocks, uint32_t threads, void **args) {
        hr = cudaLaunchKernel(cv_kernels[kernel], dim3(blocks), dim3(threads), args, 0, stream);
        return hr == cudaSuccess;
    }
};

/* All but the points and the tree, which the scene owns. */
static void cv_build_free(lrt_cuda_curves *c) {
    void **to[LRT_CV_BUFFERS];
    size_t bytes[LRT_CV_BUFFERS];
    if (!c->b.segs) return;
    lrt_cv_plan(&c->b, c->npts, c->nsegs, to, bytes);
    for (int i = 0; i < LRT_CV_BUFFERS; i++)
        if (to[i] != &c->b.v.pts && to[i] != &c->b.v.nodes && to[i] != &c->b.v.leaves) cv_free(*to[i]);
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
    lrt_cv_build b;
    void **to[LRT_CV_BUFFERS];
    size_t bytes[LRT_CV_BUFFERS], total = 0;
    memset(&b, 0, sizeof(b));
    lrt_cv_plan(&b, c->npts, c->nsegs, to, bytes);
    uint32_t *level_first = (uint32_t *)malloc((CV_LEVELS + 1u) * sizeof(uint32_t));
    cudaError_t hr = level_first ? cudaSuccess : cudaErrorMemoryAllocation;
    for (int i = 0; i < LRT_CV_BUFFERS && hr == cudaSuccess; i++) {
        if (to[i] == &b.v.pts) continue;
        hr = cudaMalloc(to[i], bytes[i]);
        total += bytes[i];
    }
    if (hr == cudaSuccess) hr = cudaStreamSynchronize(stream); /* the old tree may be in use */
    if (hr != cudaSuccess) {
        for (int i = 0; i < LRT_CV_BUFFERS; i++) cv_free(*to[i]);
        free(level_first);
        return hr;
    }
    cv_free(c->d_nodes);
    cv_free(c->d_leaves);
    cv_free(c->d_order);
    free(c->level_first);
    c->d_nodes = (float4 *)b.v.nodes;
    c->d_leaves = (uint32_t *)b.v.leaves;
    c->d_order = NULL;
    c->level_first = level_first;
    b.v.pts = c->d_pts;
    b.v.start = c->d_start;
    b.v.rank = c->d_rank;
    b.v.npts = c->npts;
    c->b = b;
    c->mem_bytes = c->static_bytes + total;
    cv_launch launch = {stream, cudaSuccess};
    lrt_cv_launch_segments(b, launch);
    return launch.hr;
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
    cv_launch launch = {cv_stream(e), cudaSuccess};
    if (!c->b.segs) launch.hr = cv_build_alloc(c, launch.stream);
    if (launch.hr != cudaSuccess) return cv_fail(e, "curves rebuild", launch.hr, err, LRT_RESULT_OUT_OF_MEMORY);
    launch.hr = cudaMemcpyAsync(c->d_pts, points, (size_t)npoints * 16u,
                                on_device ? cudaMemcpyDeviceToDevice : cudaMemcpyHostToDevice, launch.stream);
    const int sorted = launch.hr == cudaSuccess ? lrt_cv_launch_sort(c->b, launch) : -1;
    /* Clusters by area can make a tree that is too deep for the traversal stack;
     * pairs in Morton order hardly can. */
    for (int by_area = LRT_CUDA_CURVE_BY_AREA; by_area >= 0; by_area--) {
        lrt_cv_counts got;
        if (launch.hr == cudaSuccess) launch.hr = cudaMemsetAsync(c->b.counts, 0, sizeof(got), launch.stream);
        if (launch.hr == cudaSuccess) lrt_cv_launch_tree(c->b, sorted, by_area != 0, launch);
        if (launch.hr == cudaSuccess)
            launch.hr = cudaMemcpyAsync(&got, c->b.counts, sizeof(got), cudaMemcpyDeviceToHost, launch.stream);
        if (launch.hr == cudaSuccess) launch.hr = cudaStreamSynchronize(launch.stream);
        if (launch.hr != cudaSuccess) return cv_fail(e, "curves rebuild", launch.hr, err, LRT_RESULT_NOT_BUILT);
        c->nlevels = 0; /* no refit of a tree that does not fit */
        if (!lrt_cv_tree_ok(c->b, got)) continue;
        uint32_t total = 0;
        for (uint32_t l = 0; l < CV_LEVELS && got.level[l]; l++) {
            c->level_first[c->nlevels++] = total;
            total += got.level[l];
        }
        c->level_first[c->nlevels] = total;
        c->node_count = total;
        c->root = 0u;
        if (err) *err = LRT_RESULT_OK;
        return 0;
    }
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
