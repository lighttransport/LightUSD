/* vk/shaders/ribbon_kernel.glsl on the Vulkan device against
 * lightrt_ribbon_kernel.h on the CPU: hit, t, u, v and normal on the same rays.
 * Argument: a SPIR-V file of tests/ribbon_vk_test.comp to run instead of the
 * checked-in one. Exit status 77 without a device. */
#include "lightrt_c_vk.c"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "lightrt_ribbon_kernel.h"
#include "ribbon_vk_test.spv.h"

enum { PER = 32768, NC = 10, IN = 28, OUT = 8 };
static const char *const kName[NC] = {"tube", "tube straight", "tube nearly straight", "tube along axis",
                                      "tube from surface", "tube tapered", "tube tight bend",
                                      "strip", "strip straight", "strip edge-on"};
/* Rays per class whose result may differ beyond the tolerance: rounding decides
 * them (silhouettes, thresholds). */
static const int kAllow[NC] = {4, 2, 2, 60, 2, 4, 6, 2, 2, 30};

static uint32_t g_s = 88172645u;
static double rnd(void) { g_s ^= g_s << 13; g_s ^= g_s >> 17; g_s ^= g_s << 5; return (g_s >> 8) / 16777216.0; }
static double rr(double a, double b) { return a + (b - a) * rnd(); }
static double lg(double a, double b) { return pow(10, rr(a, b)); }

static void make(int c, float *b) {
  const double sc = rnd() < .5 ? 1 : lg(-4, 3);
  double p[3][3], n[3], q[3], l, r0 = rr(.01, .1), r1 = r0 * rr(.7, 1.3);
  double bend = c == 1 || c == 8 ? 0 : c == 2 ? lg(-9, -2) : c == 6 ? 1 : .25;
  if (c == 5) r1 = r0 * rr(0, 3);
  if (c == 1 && rnd() < .5) r1 = r0;
  for (int a = 0; a < 3; ++a) {
    p[0][a] = rr(-.2, .2) - .5 * (a == 0);
    p[2][a] = rr(-.2, .2) + .5 * (a == 0);
    p[1][a] = .5 * (p[0][a] + p[2][a]) + rr(-1, 1) * bend;
  }
  double u = rr(-.02, 1.02), C[3], T[3], d[3], o[3];
  for (int a = 0; a < 3; ++a) {
    double c1 = 2 * (p[1][a] - p[0][a]), c2 = p[0][a] - 2 * p[1][a] + p[2][a];
    C[a] = p[0][a] + (c1 + c2 * u) * u;
    T[a] = c1 + 2 * c2 * u;
  }
  do { for (int a = 0; a < 3; ++a) q[a] = rr(-1, 1); l = sqrt(q[0]*q[0] + q[1]*q[1] + q[2]*q[2]); } while (l > 1 || l < .1);
  for (int a = 0; a < 3; ++a) q[a] /= l;
  /* n: a unit normal of the axis */
  double tq = T[0]*q[0] + T[1]*q[1] + T[2]*q[2], tt = T[0]*T[0] + T[1]*T[1] + T[2]*T[2];
  for (int a = 0; a < 3; ++a) n[a] = q[a] - tq / tt * T[a];
  l = sqrt(n[0]*n[0] + n[1]*n[1] + n[2]*n[2]);
  for (int a = 0; a < 3; ++a) n[a] /= l;
  double w[3] = {T[1]*n[2]-T[2]*n[1], T[2]*n[0]-T[0]*n[2], T[0]*n[1]-T[1]*n[0]};
  l = sqrt(w[0]*w[0] + w[1]*w[1] + w[2]*w[2]);
  double len = rnd() < .5 ? 1 : rr(.3, 3), dist = rnd() < .3 ? lg(0, 3) : 2, ru = r0 + u * (r1 - r0);
  if (c == 3) {
    double k = lg(-5, -.5), tl = sqrt(tt), sg = rnd() < .5 ? -1 : 1;
    for (int a = 0; a < 3; ++a) d[a] = sg * T[a] / tl + k * q[a];
    for (int a = 0; a < 3; ++a) o[a] = C[a] + rr(-.6, .6) * ru - d[a] * dist;
  } else if (c == 4) {
    double k = 1 + rr(-1e-3, 1e-3);
    for (int a = 0; a < 3; ++a) { d[a] = q[a]; o[a] = C[a] + n[a] * ru * k; }
    if (rnd() < .5) for (int a = 0; a < 3; ++a) d[a] = -n[a] + .3 * q[a];
  } else {
    double e = c == 9 ? lg(-7, -1) : 1;
    for (int a = 0; a < 3; ++a) d[a] = c == 9 ? w[a] / l + e * n[a] : q[a];
    for (int a = 0; a < 3; ++a) o[a] = C[a] + rr(-1, 1) * 1.05 * ru - d[a] * dist;
  }
  float mag = 0;
  for (int a = 0; a < 3; ++a) {
    b[a] = (float)(p[0][a] * sc); b[3 + a] = (float)(p[1][a] * sc); b[6 + a] = (float)(p[2][a] * sc);
    b[11 + a] = (float)(w[a] / l * r0 * sc); b[14 + a] = (float)((w[a] / l + rr(-.3, .3)) * r1 * sc);
    b[17 + a] = (float)(o[a] * sc); b[20 + a] = (float)(d[a] * len);
  }
  b[9] = (float)(r0 * sc); b[10] = (float)(r1 * sc);
  for (int k = 0; k < 9; ++k) mag = fmaxf(mag, fabsf(b[k]));
  for (int k = 17; k < 20; ++k) mag = fmaxf(mag, fabsf(b[k]));
  b[25] = mag;
  float dl = sqrtf(lrt_rib_dot(b + 20, b + 20));
  b[23] = rnd() < .5 ? 0 : lrt_ribbon_tmin(mag, dl);
  b[24] = rnd() < .8 ? 1e30f : (float)(rr(.5, 1.5) * dist * sc / len);
  b[26] = c >= 7;
}

static void cpu(const float *b, float *o) {
  float t, u = 0, v = 0, n[3] = {0, 0, 0};
  const float *org = b + 17, *dir = b + 20;
  if (b[26] == 0) {
    t = lrt_ribbon_tube_hit(b, b + 3, b + 6, b[9], b[10], org, dir, b[23], b[24], &u);
    float P[3];
    for (int a = 0; a < 3; ++a) P[a] = org[a] + t * dir[a];
    if (t > 0) lrt_ribbon_tube_normal(b, b + 3, b + 6, b[9], b[10], P, u, n);
  } else {
    t = lrt_ribbon_strip_hit(b, b + 3, b + 6, b + 11, b + 14, org, dir, b[23], b[24], &u, &v);
    if (t > 0) lrt_ribbon_strip_normal(b, b + 3, b + 6, b + 11, b + 14, dir, u, n);
  }
  o[0] = t; o[1] = u; o[2] = v; o[3] = n[0]; o[4] = n[1]; o[5] = n[2];
  o[6] = lrt_ribbon_tmin(b[25], sqrtf(lrt_rib_dot(dir, dir)));
}

int main(int argc, char **argv) {
  const uint32_t *code = ribbon_vk_test_spv;
  size_t size = sizeof ribbon_vk_test_spv;
  if (argc > 1) {
    static uint32_t buf[1 << 16];
    FILE *f = fopen(argv[1], "rb");
    size = f ? fread(buf, 1, sizeof buf, f) : 0;
    if (f) fclose(f);
    if (size < 20 || size == sizeof buf) { printf("FAIL: cannot read %s\n", argv[1]); return 1; }
    code = buf;
  }
  lrt_vk_engine_options opt;
  memset(&opt, 0, sizeof opt);
  opt.device_index = -1;
  opt.prefer_discrete = 1;
  lrt_result err = LRT_RESULT_OK;
  lrt_vk_engine *e = lrt_vk_engine_create(&opt, &err);
  if (!e) { puts("no Vulkan device, skipped"); return 77; }
  printf("device: %s\n", lrt_vk_engine_device_name(e));

  const int n = PER * NC;
  float *in = calloc((size_t)n * IN, 4), *out = calloc((size_t)n * OUT, 4);
  for (int i = 0; i < n; ++i) make(i / PER, in + (size_t)i * IN);
  static vk_pipeline pipe;
  const VkDescriptorType types[2] = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER};
  vk_buffer bufs[2];
  memset(bufs, 0, sizeof bufs);
  VkDescriptorPool pool = VK_NULL_HANDLE;
  VkDescriptorSet set;
  const uint32_t push[4] = {(uint32_t)n, 0, 0, 0};
  if (!vk_pipeline_build(e, code, size, 2, types, 16, NULL, &pipe) ||
      !vk_buffer_create(e, (VkDeviceSize)n * IN * 4, &bufs[0]) ||
      !vk_buffer_create(e, (VkDeviceSize)n * OUT * 4, &bufs[1]) ||
      !vk_buffer_write(e, &bufs[0], in, (size_t)n * IN * 4) ||
      !vk_descriptors_bind(e, pipe.dsl, bufs, 2, &pool, &set) ||
      !vk_dispatch(e, &pipe, set, push, 16, ((uint32_t)n + 63) / 64) ||
      !vk_buffer_read(e, &bufs[1], out, (size_t)n * OUT * 4)) {
    puts("FAIL: Vulkan dispatch");
    return 1;
  }
  int fail = 0;
  for (int c = 0; c < NC; ++c) {
    int hits = 0, miss = 0, bt = 0, bu = 0, bn = 0, bm = 0;
    for (int i = c * PER; i < (c + 1) * PER; ++i) {
      const float *b = in + (size_t)i * IN, *g = out + (size_t)i * OUT;
      float r[OUT] = {0};
      cpu(b, r);
      if (fabsf(g[6] - r[6]) > 1e-5f * r[6]) bm++;
      if ((g[0] > 0) != (r[0] > 0)) { miss++; continue; }
      if (!(r[0] > 0)) continue;
      hits++;
      const float len = sqrtf(lrt_rib_dot(b + 20, b + 20)), rad = fmaxf(b[9], b[10]);
      /* t: 1% of the radius plus the precision of a float at this distance */
      if (fabsf(g[0] - r[0]) * len > 1e-2f * rad + 1e-6f * b[25]) { bt++; continue; }
      if (fabsf(g[1] - r[1]) > 1e-3f || fabsf(g[2] - r[2]) > 1e-2f) bu++;
      else if (lrt_rib_dot(g + 3, r + 3) < 0.9998f) bn++;
    }
    const int bad = miss + bt + bu + bn;
    printf("%-21s %6d hits; differ: hit/miss %d, t %d, u/v %d, normal %d, tmin %d (allowed %d)\n",
           kName[c], hits, miss, bt, bu, bn, bm, kAllow[c]);
    if (bad > kAllow[c] || bm || hits < PER / 20) fail = 1;
  }
  lrt_vk_engine_destroy(e);
  puts(fail ? "lightrt_ribbon_vk: FAILED" : "lightrt_ribbon_vk: all tests passed");
  return fail;
}
