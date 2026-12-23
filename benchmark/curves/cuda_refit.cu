// SPDX-License-Identifier: Apache-2.0
// Moving curves on CUDA: refit against rebuild, and the frame that follows.
//
//   nvcc -O3 -std=c++17 -I../../src/external/lightrt cuda_refit.cu \
//     ../../src/external/lightrt/lightrt_c_cuda{,_curves}.cu lightrt_c_tri.o -o cuda_refit
//   cuda_refit [strands 20000] [points per strand 51] [out.ppm]
//
// Checks hits against the CPU scene of the same points. Times are the least and
// the median of several frames, as the GPU may be shared.
#include <cuda_runtime.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <vector>

#include "lightrt_c_cuda.h"
#include "lightrt_c_tri.h"

static double Now() {
  return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
static void Print(const char *what, std::vector<double> t) {
  std::sort(t.begin(), t.end());
  std::printf("  %-34s min %7.2f  median %7.2f ms\n", what, t.front(), t[t.size() / 2]);
}

int main(int argc, char **argv) {
  const uint32_t strands = argc > 1 ? std::atoi(argv[1]) : 20000, k = argc > 2 ? std::atoi(argv[2]) : 51;
  const uint32_t n = strands * k;
  std::mt19937 rng(1);
  std::uniform_real_distribution<float> U(0.0f, 1.0f);
  // Chains of 0.8 steps that wander through a box of 100, as a polymer melt.
  std::vector<float> rest(n * 3), xyz(n * 3), radius(n, 0.1f);
  std::vector<uint32_t> first(strands), count(strands, k);
  for (uint32_t s = 0; s < strands; ++s) {
    float x[3], d[3];
    for (int a = 0; a < 3; ++a) x[a] = U(rng) * 100, d[a] = U(rng) - 0.5f;
    first[s] = s * k;
    for (uint32_t i = 0; i < k; ++i) {
      float l = 0;
      for (int a = 0; a < 3; ++a) d[a] += 0.35f * (U(rng) - 0.5f), l += d[a] * d[a];
      for (int a = 0; a < 3; ++a) {
        if ((x[a] < 0 && d[a] < 0) || (x[a] > 100 && d[a] > 0)) d[a] = -d[a];
        rest[(s * k + i) * 3 + a] = x[a] += d[a] * 0.8f / std::sqrt(l);
      }
    }
  }
  float *points = nullptr;
  if (cudaHostAlloc((void **)&points, size_t(n) * 16, cudaHostAllocDefault) != cudaSuccess) return 1;
  auto pose = [&](float f) {  // slow bending plus a drift of whole chains
    for (uint32_t i = 0; i < n; ++i) {
      const uint32_t s = i / k;
      for (int a = 0; a < 3; ++a) {
        const float v = rest[i * 3 + a] + 0.25f * f * std::sin(0.9f * s + 2.1f * a) +
                        0.6f * std::sin(0.07f * f + 0.12f * (i % k) + s + a);
        xyz[i * 3 + a] = points[i * 4 + a] = v;
      }
      points[i * 4 + 3] = radius[i];
    }
  };
  lrt_hair_strands h = {};
  h.points = xyz.data(); h.npoints = n; h.radius = radius.data();
  h.strand_first = first.data(); h.strand_count = count.data(); h.nstrands = strands;
  lrt_tri_build_options o = {};
  o.layout = LRT_TRI_LAYOUT_BVH4;
  o.num_threads = 8;
  lrt_result err;
  lrt_cuda_engine *e = lrt_cuda_engine_create(nullptr, &err);
  if (!e) { std::printf("SKIP: no CUDA device\n"); return 77; }
  std::printf("%s, %u strands, %u segments\n", lrt_cuda_engine_device_name(e), strands, strands * (k - 1));
  auto build = [&]() { return lrt_roundcurve_shared_scene_build(&h, &o, &err); };
  pose(0);
  const std::vector<float> built = xyz;
  double t = Now();
  lrt_tri_scene *cpu = build();
  std::printf("  CPU build, 8 threads: %.0f ms\n", Now() - t);
  lrt_cuda_curves *moving = cpu ? lrt_cuda_curves_upload(e, cpu, &err) : nullptr;
  if (!moving) { std::printf("upload failed: %s\n", lrt_cuda_engine_last_error(e)); return 1; }
  std::printf("  device memory %.1f MiB (%.1f bytes per segment)\n", lrt_cuda_curves_memory(moving) / 1048576.0,
              double(lrt_cuda_curves_memory(moving)) / (strands * (k - 1)));

  const uint32_t nr = 200000;
  std::vector<lrt_ray> rays(nr);
  std::vector<lrt_hit> hits(nr);
  for (auto &r : rays) {
    float l = 0;
    for (int a = 0; a < 3; ++a) r.org[a] = U(rng) * 160 - 30, r.dir[a] = U(rng) * 100 - r.org[a], l += r.dir[a] * r.dir[a];
    for (int a = 0; a < 3; ++a) r.dir[a] /= std::sqrt(l);
    r.tmin = 1e-3f;
    r.tmax = 1e9f;
  }
  const float eye[3] = {50, 50, 190};
  const uint32_t w = 1920, hgt = 1080;
  std::vector<uint32_t> img(size_t(w) * hgt);
  int bad = 0;
  for (int f : {0, 1, 2, 4, 8}) {
    pose(float(f));
    double moved = 0;
    for (uint32_t i = 0; i < n; ++i) {
      double d2 = 0;
      for (int a = 0; a < 3; ++a) d2 += (xyz[i * 3 + a] - built[i * 3 + a]) * (xyz[i * 3 + a] - built[i * 3 + a]);
      moved += std::sqrt(d2) / n;
    }
    std::vector<double> refit, primary, shadow, whole;
    for (int rep = 0; rep < 5; ++rep) {
      t = Now();
      if (lrt_cuda_curves_refit(e, moving, points, n, 0, &err) || lrt_cuda_curves_wait(e, &err)) return 1;
      refit.push_back(Now() - t);
      t = Now();
      if (lrt_cuda_curves_frame(e, moving, eye, 0.42f, w, hgt, 0, nullptr, &err)) return 1;
      primary.push_back(Now() - t);
      t = Now();
      if (lrt_cuda_curves_frame(e, moving, eye, 0.42f, w, hgt, 1, nullptr, &err)) return 1;
      shadow.push_back(Now() - t);
      t = Now();
      if (lrt_cuda_curves_refit(e, moving, points, n, 0, &err) ||
          lrt_cuda_curves_frame(e, moving, eye, 0.42f, w, hgt, 1, nullptr, &err)) return 1;
      whole.push_back(Now() - t);
    }
    lrt_tri_scene_free(cpu);
    cpu = build();
    lrt_cuda_curves *fresh = lrt_cuda_curves_upload(e, cpu, &err);
    if (!fresh) return 1;
    std::vector<double> rebuilt;
    for (int rep = 0; rep < 5; ++rep) {
      t = Now();
      if (lrt_cuda_curves_frame(e, fresh, eye, 0.42f, w, hgt, 1, nullptr, &err)) return 1;
      rebuilt.push_back(Now() - t);
    }
    lrt_cuda_curves_free(e, fresh);
    std::printf("pose %d, points moved %.2f segment lengths since the build\n", f, moved / 0.8);
    std::fflush(stdout);
    Print("point upload + refit", refit);
    Print("1080p primary", primary);
    Print("1080p primary + shadow", shadow);
    Print("  the same, tree rebuilt", rebuilt);
    Print("refit + primary + shadow", whole);
    const int got = lrt_cuda_curves_trace(e, moving, rays.data(), nr, hits.data(), &err);
    int cpu_hits = 0, miss = 0, other = 0;
    float worst = 0;
    for (uint32_t i = 0; i < nr; ++i) {
      lrt_hit c;
      const int a = lrt_tri_intersect1(cpu, &rays[i], &c), b = hits[i].prim_id != 0xFFFFFFFFu;
      cpu_hits += a;
      if (a != b) ++miss;
      else if (a) {
        other += c.prim_id != hits[i].prim_id;
        worst = std::max(worst, std::fabs(c.t - hits[i].t));
      }
    }
    std::printf("  check: %d CPU hits, %d GPU, %d disagree, %d other segment, largest dt %g\n", cpu_hits, got, miss, other, worst);
    bad |= miss > int(nr / 20000);  // grazing rays
  }
  if (argc > 3) {
    if (lrt_cuda_curves_frame(e, moving, eye, 0.42f, w, hgt, 1, img.data(), &err)) return 1;
    if (FILE *fp = std::fopen(argv[3], "wb")) {
      std::fprintf(fp, "P6\n%u %u\n255\n", w, hgt);
      for (uint32_t p : img) std::fwrite(&p, 1, 3, fp);
      std::fclose(fp);
    }
  }
  lrt_tri_scene_free(cpu);
  lrt_cuda_curves_free(e, moving);
  lrt_cuda_engine_destroy(e);
  std::puts(bad ? "FAIL: hits differ" : "ok");
  return bad;
}
