// SPDX-License-Identifier: Apache 2.0
// SimplifyCurves (--curve-lod): every point left out is checked against the line
// that replaces it, and every table of the new layout against the points.
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <random>

#include "moving_curves.hh"

using namespace lusdview;

namespace {

int failures = 0;
void Check(bool ok, const char* what) {
  if (ok) return;
  if (++failures <= 20) std::fprintf(stderr, "FAIL: %s\n", what);
}

constexpr float kNaN = std::numeric_limits<float>::quiet_NaN();

DrawScene MakeScene(int strands, int points) {
  std::mt19937 rng(7);
  std::uniform_real_distribution<float> u(0.0f, 1.0f);
  DrawScene scene;
  for (int c = 0; c < 4; ++c) {  // colours and values; one colour; colour per curve; values with gaps
    DrawCurvesCPU d;
    for (int i = 0; i < 16; ++i) d.world[i] = i % 5 == 0 ? 1.0f : 0.0f;
    d.motion = CarrierMotion::Round;
    d.scalars.still = true;
    for (int s = 0; s < strands; ++s) {
      const int n = s % 7 == 0 ? 2 : s % 11 == 0 ? 1 : points;
      d.vertexCounts.push_back(static_cast<uint32_t>(n));
      const float a = 6.0f * u(rng), f = 0.01f + 0.05f * u(rng), y = 4.0f * u(rng) - 2.0f, z = 4.0f * u(rng) - 2.0f;
      if (c == 2) d.colors.insert(d.colors.end(), {u(rng), u(rng), u(rng)});
      for (int i = 0; i < n; ++i) {
        const float t = float(i) * f, back = s % 5 == 0 && i % 40 > 30 ? -0.03f * float(i % 40 - 30) : 0.0f;
        d.points.insert(d.points.end(), {float(i) * 0.02f - 2.0f + back, y + 0.3f * std::sin(t + a), z + 0.2f * std::cos(2.0f * t)});
        d.widths.push_back(0.02f + 0.01f * std::sin(3.0f * t));
        if (c == 0) d.colors.insert(d.colors.end(), {0.5f + 0.5f * std::sin(t), 0.2f, 0.7f});
        if (c == 0 || c == 3) d.scalars.color.push_back(c == 3 && i / 20 % 3 == 1 ? kNaN : std::cos(t));
        if (c == 0) d.scalars.clip.push_back(float(i) * 0.1f);
      }
    }
    if (c == 1) d.colors = {0.3f, 0.4f, 0.5f};
    scene.curves.push_back(std::move(d));
  }
  DrawPointsCPU balls;
  for (int i = 0; i < 16; ++i) balls.world[i] = i % 5 == 0 ? 1.0f : 0.0f;
  balls.motion = CarrierMotion::Round;
  balls.scalars.still = true;
  for (int i = 0; i < 3000; ++i) {
    balls.points.insert(balls.points.end(), {u(rng), u(rng), u(rng)});
    balls.colors.insert(balls.colors.end(), {u(rng), u(rng), u(rng)});
  }
  balls.widths = {0.01f};
  scene.points.push_back(std::move(balls));
  return scene;
}

bool Same(float a, float b) { return std::memcmp(&a, &b, 4) == 0; }
int32_t ColorOf(const MovingCurveLayout& l, uint32_t carrier) { return l.records[carrier].colorOffset; }

void Compare(const CurveSource& full, CurveView v) {
  CurveSource got, rounded;
  SimplifyCurves(full, v, &rounded);
  v.grid = false;
  SimplifyCurves(full, v, &got);
  Check(got.layout.startBits == rounded.layout.startBits && got.points.size() == rounded.points.size(), "the grid drops points");
  size_t moved = 0;
  for (size_t p = 0; p < got.points.size() && got.points.size() == rounded.points.size(); p += 4) {
    double far = 0.0, by = 0.0;
    for (int c = 0; c < 3; ++c) {
      far += std::pow(double(got.points[p + c]) - v.eye[c], 2);
      by += std::pow(double(got.points[p + c]) - rounded.points[p + c], 2);
    }
    const double room = v.base + v.perDistance * std::max(std::sqrt(far) - v.margin, 0.0);
    Check(std::sqrt(by) + std::fabs(got.points[p + 3] - rounded.points[p + 3]) <= 0.025 * room + 1e-6, "moved too far to the grid");
    Check(rounded.points[p + 3] > 0.0f, "a radius became 0");
    moved += by > 0.0;
  }
  Check((moved > 0) == (v.base + v.perDistance > 0.0f), "the grid");
  std::printf("%u of %u segments\n", got.layout.segmentCount, full.layout.segmentCount);
  const MovingCurveLayout &a = full.layout, &b = got.layout;
  Check(a.runs.size() == b.runs.size() && a.records.size() == b.records.size() && b.still == a.still, "sizes");
  Check(got.points.size() == size_t(b.pointCount) * 4, "points");
  for (int k = 0; k < 2; ++k)
    Check(got.values[k].size() == (full.values[k].empty() ? 0 : size_t(b.pointCount)), "value count");
  size_t starts = 0, segments = 0, at = 0;
  for (size_t r = 0; r < a.runs.size() && !failures; ++r) {
    const MovingCurveRun &o = a.runs[r], &s = b.runs[r];
    const bool balls = a.carriers[o.carrier].balls;
    const size_t have = size_t(o.count) * (balls ? 2 : 1), kept = size_t(s.count) * (balls ? 2 : 1);
    Check(s.at == at && s.carrier == o.carrier && s.curve == o.curve && s.first == o.first, "run");
    Check(balls ? s.count == o.count : s.count >= 2 && s.count <= o.count, "count of a run");
    if (r == 0 || o.carrier != a.runs[r - 1].carrier)
      Check(b.records[o.carrier].firstSegment == segments, "first segment of a record");
    for (size_t i = 0; i < kept; ++i) {
      const size_t p = at + i;
      const bool start = (b.startBits[p >> 5] >> (p & 31u)) & 1u;
      Check(start == (balls ? i % 2 == 0 : i == 0), "start bits");
      if (p % 512 == 0) Check(b.ranks[p / 512] == starts, "ranks");
      starts += start;
    }
    segments += balls ? s.count : s.count - 1;
    // Walk the old points along the new ones, which are among them.
    size_t from = o.at, to = 0;
    const auto same = [&](size_t p, size_t q) {
      bool ok = std::memcmp(&full.points[p * 4], &got.points[q * 4], 16) == 0;
      for (int k = 0; k < 2; ++k) ok = ok && (full.values[k].empty() || Same(full.values[k][p], got.values[k][q]));
      const int32_t ca = ColorOf(a, o.carrier), cb = ColorOf(b, o.carrier);
      if ((ca == MovingCurveLayout::kOneColor) != (cb == MovingCurveLayout::kOneColor)) return false;
      if (ca != MovingCurveLayout::kOneColor)
        ok = ok && std::memcmp(&a.colors[size_t(int64_t(p) + ca) * 4], &b.colors[size_t(int64_t(q) + cb) * 4], 8) == 0;
      return ok;
    };
    Check(same(from, at), "first point");
    for (size_t i = 1; i < kept; ++i) {
      to = from + 1;
      while (to < o.at + have && !same(to, at + i)) ++to;
      Check(to < o.at + have, "a new point is none of the old ones, or out of order");
      if (failures) return;
      const float *p = &full.points[from * 4], *q = &full.points[to * 4];
      double d[3], dd = 0.0;
      for (int c = 0; c < 3; ++c) { d[c] = double(q[c]) - p[c]; dd += d[c] * d[c]; }
      double last = 0.0;
      for (size_t m = from + 1; m < to; ++m) {
        const float* x = &full.points[m * 4];
        double t = 0.0, off = 0.0, far = 0.0;
        for (int c = 0; c < 3; ++c) t += (double(x[c]) - p[c]) * d[c] / dd;
        Check(t >= last - 1e-4 && t <= 1.0001, "the strand turns back between two points");
        last = t;
        for (int c = 0; c < 3; ++c) {
          off += std::pow(double(x[c]) - p[c] - t * d[c], 2);
          far += std::pow(double(x[c]) - v.eye[c], 2);
        }
        const double room = v.base + v.perDistance * std::max(std::sqrt(far) - v.margin, 0.0);
        const float *gp = &rounded.points[(at + i - 1) * 4], *gq = gp + 4;
        double gd[3], gdd = 0.0, gt = 0.0, goff = 0.0;
        for (int c = 0; c < 3; ++c) { gd[c] = double(gq[c]) - gp[c]; gdd += gd[c] * gd[c]; gt += (double(x[c]) - gp[c]) * gd[c]; }
        gt = gdd > 0.0 ? std::min(std::max(gt / gdd, 0.0), 1.0) : 0.0;
        for (int c = 0; c < 3; ++c) goff += std::pow(double(x[c]) - gp[c] - gt * gd[c], 2);
        Check(std::sqrt(goff) + std::fabs(x[3] - (gp[3] + gt * (double(gq[3]) - gp[3]))) <= room * 1.01 + 1e-6, "too far away on the grid");
        Check(std::sqrt(off) + std::fabs(x[3] - (p[3] + t * (double(q[3]) - p[3]))) <= room * 1.001 + 1e-6, "too far away");
        for (int k = 0; k < 2; ++k) {
          if (full.values[k].empty()) continue;
          const float va = full.values[k][from], vb = full.values[k][to], vm = full.values[k][m];
          if (std::isfinite(va) && std::isfinite(vb) && std::isfinite(vm))
            Check(v.valueStep[k] > 1e30f || std::fabs(vm - (va + t * (vb - va))) <= v.valueStep[k] * 1.01 + 1e-5, "value");
          else
            Check(std::isnan(va) == std::isnan(vm) && std::isnan(vb) == std::isnan(vm) &&
                      std::isinf(va) == std::isinf(vm) && std::isinf(vb) == std::isinf(vm),
                  "values with and without data on one line");
        }
      }
      from = to;
    }
    if (!balls) Check(from == size_t(o.at) + have - 1, "last point");
    at += kept;
  }
  Check(at == b.pointCount && segments == b.segmentCount, "totals");
}

}  // namespace

int main() {
  const DrawScene scene = MakeScene(150, 400);
  CurveSource full;
  DrawMeshCPU proxy;
  Check(BuildMovingCurves(scene, ~0u, &full.layout, &proxy) && full.layout.still, "layout");
  if (failures) return 1;
  full.points.resize(size_t(full.layout.pointCount) * 4);
  Check(PackMovingPoints(scene, full.layout, full.points.data(), full.bounds), "points");
  float range[2];
  for (int k = 0; k < 2; ++k) PackCurveScalars(scene, full.layout, k == 1, &full.values[k], range);

  const float kAny = std::numeric_limits<float>::max();
  for (const float pixels : {0.0f, 0.0003f, 0.003f, 0.03f}) {
    CurveView v;
    v.eye[2] = 5.0f;
    v.perDistance = pixels;
    v.margin = 0.25f;
    v.valueStep[0] = pixels > 0.0f ? 0.01f : 0.0f;
    v.valueStep[1] = pixels > 0.0f ? kAny : 0.0f;
    Compare(full, v);
  }
  CurveView flat;  // orthographic: the same everywhere
  flat.base = 0.004f;
  flat.valueStep[0] = flat.valueStep[1] = 0.05f;
  Compare(full, flat);
  if (failures) return 1;
  std::puts("PASS");
  return 0;
}
