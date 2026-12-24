// SPDX-License-Identifier: Apache-2.0
// Moving curves on CUDA: refit and rebuild on the GPU against a CPU rebuild, and the frame that follows.
//
//   nvcc -O3 -std=c++17 -I../../src/external/lightrt cuda_refit.cu \
//     ../../src/external/lightrt/lightrt_c_cuda{,_curves}.cu lightrt_c_tri.o -o cuda_refit
//   cuda_refit check      small and degenerate scenes, hits only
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
#include <cstring>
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

// Rebuild from a moved pose, against the CPU: few segments, uneven strands, many
// segments in one place, one line, points without length, far from the origin.
static int Check() {
  lrt_result err;
  lrt_cuda_engine *e = lrt_cuda_engine_create(nullptr, &err);
  if (!e) { std::printf("SKIP: no CUDA device\n"); return 77; }
  std::mt19937 rng(7);
  std::uniform_real_distribution<float> U(0.0f, 1.0f);
  int bad = 0, scenes = 0;
  const char *kinds[] = {"random", "one place", "line", "zero length", "far", "one strand far away"};
  for (int kind = 0; kind < 6; ++kind)
    for (uint32_t segs : {1u, 2u, 4u, 5u, 6u, 9u, 16u, 17u, 31u, 33u, 64u, 127u, 129u, 1000u, 20011u}) {
      std::vector<float> xyz, radius;
      std::vector<uint32_t> first, count;
      for (uint32_t left = segs; left;) {
        const uint32_t m = std::min(left, 1u + uint32_t(U(rng) * 9));
        float x[3] = {U(rng) * 10, U(rng) * 10, U(rng) * 10};
        first.push_back(uint32_t(radius.size()));
        count.push_back(m + 1);
        for (uint32_t i = 0; i <= m; ++i) {
          for (int a = 0; a < 3; ++a) {
            if (kind == 1) x[a] = 5 + 0.5f * float(i % 2);
            else if (kind == 2) x[a] = a ? 5.0f : 10.0f * radius.size() / (2 * segs + 1);
            else if (kind != 3) x[a] += U(rng) - 0.5f;
            xyz.push_back(x[a] + (kind == 4 ? 1e4f : 0) + (kind == 5 && first.size() == 1 ? 1e4f : 0));
          }
          radius.push_back(0.05f + 0.1f * U(rng));
        }
        left -= m;
      }
      const uint32_t n = uint32_t(radius.size());
      std::vector<float> start = xyz;  // an unrelated first pose
      for (float &v : start) v = U(rng) * 10;
      lrt_hair_strands h = {};
      h.npoints = n; h.radius = radius.data(); h.nstrands = uint32_t(first.size());
      h.strand_first = first.data(); h.strand_count = count.data();
      lrt_tri_build_options o = {};
      o.layout = LRT_TRI_LAYOUT_BVH4;
      h.points = start.data();
      lrt_tri_scene *was = lrt_roundcurve_shared_scene_build(&h, &o, &err);
      h.points = xyz.data();
      lrt_tri_scene *now = lrt_roundcurve_shared_scene_build(&h, &o, &err);
      lrt_cuda_curves *c = was ? lrt_cuda_curves_upload(e, was, &err) : nullptr;
      const float *points = nullptr;
      int wrong = !now || !c || lrt_tri_curve_shared_data(now, &points, nullptr, nullptr, nullptr);
      const uint32_t nr = 4000;
      std::vector<lrt_ray> rays(nr);
      std::vector<lrt_hit> hits(nr);
      for (auto &ray : rays) {
        const uint32_t to = std::min(uint32_t(U(rng) * n), n - 1);
        for (int a = 0; a < 3; ++a) {
          const float d = U(rng) - 0.5f;
          ray.org[a] = xyz[to * 3 + a] - 20 * d + 0.2f * (U(rng) - 0.5f);
          ray.dir[a] = d;
        }
        ray.tmin = 0; ray.tmax = 1e9f;
      }
      // Twice with a refit in between: the buffers are reused.
      for (int pass = 0; pass < 3 && !wrong; ++pass) {
        wrong = pass == 1 ? lrt_cuda_curves_refit(e, c, points, n, 0, &err) || lrt_cuda_curves_wait(e, &err)
                          : lrt_cuda_curves_rebuild(e, c, points, n, 0, &err);
        if (wrong) std::printf("%s\n", lrt_cuda_engine_last_error(e));
        else wrong = lrt_cuda_curves_trace(e, c, rays.data(), nr, hits.data(), &err) < 0;
        int miss = 0, hit = 0;
        for (uint32_t i = 0; i < nr && !wrong; ++i) {
          lrt_hit want;
          const int a = lrt_tri_intersect1(now, &rays[i], &want);
          hit += a;
          miss += a != (hits[i].prim_id != 0xFFFFFFFFu) || (a && std::fabs(want.t - hits[i].t) > 1e-3f * want.t + 1e-2f);
        }
        if (miss > 4 || wrong) std::printf("%s, %u segments, pass %d: %d of %d differ\n", kinds[kind], segs, pass, miss, hit), wrong = 1;
      }
      bad += wrong;
      ++scenes;
      lrt_cuda_curves_free(e, c);
      lrt_tri_scene_free(was);
      lrt_tri_scene_free(now);
    }
  lrt_cuda_engine_destroy(e);
  std::printf("%d of %d scenes ok\n", scenes - bad, scenes);
  return bad != 0;
}

int main(int argc, char **argv) {
  if (argc > 1 && !std::strcmp(argv[1], "check")) return Check();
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
  lrt_cuda_curves *renewed = moving ? lrt_cuda_curves_upload(e, cpu, &err) : nullptr;
  if (!renewed) { std::printf("upload failed: %s\n", lrt_cuda_engine_last_error(e)); return 1; }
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
    std::vector<double> rebuild, renewed_frame, refit, primary, shadow, whole;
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
    for (int rep = 0; rep < 5; ++rep) {
      t = Now();
      if (lrt_cuda_curves_rebuild(e, renewed, points, n, 0, &err)) {
        std::printf("rebuild failed: %s\n", lrt_cuda_engine_last_error(e));
        return 1;
      }
      rebuild.push_back(Now() - t);
      t = Now();
      if (lrt_cuda_curves_frame(e, renewed, eye, 0.42f, w, hgt, 1, nullptr, &err)) return 1;
      renewed_frame.push_back(Now() - t);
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
    Print("  the same, tree rebuilt on CPU", rebuilt);
    Print("  the same, tree rebuilt on GPU", renewed_frame);
    Print("point upload + GPU rebuild", rebuild);
    Print("refit + primary + shadow", whole);
    for (lrt_cuda_curves *c : {moving, renewed}) {
    const int got = lrt_cuda_curves_trace(e, c, rays.data(), nr, hits.data(), &err);
    int cpu_hits = 0, miss = 0, other = 0;
    float worst = 0;
    for (uint32_t i = 0; i < nr; ++i) {
      lrt_hit want;
      const int a = lrt_tri_intersect1(cpu, &rays[i], &want), b = hits[i].prim_id != 0xFFFFFFFFu;
      cpu_hits += a;
      if (a != b) ++miss;
      else if (a) {
        other += want.prim_id != hits[i].prim_id;
        worst = std::max(worst, std::fabs(want.t - hits[i].t));
      }
    }
    std::printf("  check, %s: %d CPU hits, %d GPU, %d disagree, %d other segment, largest dt %g\n", c == moving ? "refitted" : "rebuilt", cpu_hits, got, miss, other, worst);
    bad |= miss > int(nr / 20000);  // grazing rays
    }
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
  std::printf("device memory with rebuild buffers: %.1f MiB\n", lrt_cuda_curves_memory(renewed) / 1048576.0);
  lrt_cuda_curves_free(e, moving);
  lrt_cuda_curves_free(e, renewed);
  lrt_cuda_engine_destroy(e);
  std::puts(bad ? "FAIL: hits differ" : "ok");
  return bad;
}
