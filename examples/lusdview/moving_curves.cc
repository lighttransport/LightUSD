// SPDX-License-Identifier: Apache-2.0
#include "moving_curves.hh"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <mutex>

#include "skinning.hh"  // DeformParallelFor

namespace lusdview {
namespace {

bool Visible(const std::string& purpose, uint32_t mask) {
  return ((mask >> PurposeId(purpose)) & 1u) != 0u;
}

// The arrays of a carrier.
struct Source {
  const float* world;
  const std::vector<float>*points, *widths, *colors, *opacities;
  int materialId;
  const CurveScalars* scalars;
};

Source SourceOf(const DrawScene& scene, const MovingCurveLayout::Carrier& c) {
  if (c.balls) {
    const DrawPointsCPU& p = scene.points[c.index];
    return {p.world, &p.points, &p.widths, &p.colors, &p.opacities, p.materialId, &p.scalars};
  }
  const DrawCurvesCPU& p = scene.curves[c.index];
  return {p.world, &p.points, &p.widths, &p.colors, &p.opacities, p.materialId, &p.scalars};
}

// Carriers and runs of the visible moving carriers.
void CollectRuns(const DrawScene& scene, uint32_t mask, MovingCurveLayout* out) {
  constexpr size_t kLimit = 0x08000000u;  // points a tree can hold
  constexpr uint32_t kBalls = 1024;       // per run, to share the packing out
  size_t at = 0;
  for (size_t c = 0; c < scene.curves.size(); ++c) {
    const DrawCurvesCPU& src = scene.curves[c];
    if (src.motion != CarrierMotion::Round || !Visible(src.purpose, mask)) continue;
    const size_t elements = src.points.size() / 3;
    if (elements >= kLimit) { at = kLimit; break; }
    const uint32_t carrier = static_cast<uint32_t>(out->carriers.size());
    out->carriers.push_back({static_cast<uint32_t>(c), static_cast<uint32_t>(elements), false});
    size_t first = 0;
    for (size_t k = 0; k < src.vertexCounts.size() && at < kLimit; ++k) {
      const size_t n = src.vertexCounts[k];
      if (first + n > elements) break;
      if (n >= 2) {
        out->runs.push_back({carrier, static_cast<uint32_t>(first), static_cast<uint32_t>(n),
                             static_cast<uint32_t>(k), static_cast<uint32_t>(at)});
        at += n;
      }
      first += n;
    }
  }
  for (size_t c = 0; c < scene.points.size() && at < kLimit; ++c) {
    const DrawPointsCPU& src = scene.points[c];
    if (src.motion != CarrierMotion::Round || !Visible(src.purpose, mask)) continue;
    const size_t elements = src.points.size() / 3;
    if (elements >= kLimit) { at = kLimit; break; }
    const uint32_t carrier = static_cast<uint32_t>(out->carriers.size());
    out->carriers.push_back({static_cast<uint32_t>(c), static_cast<uint32_t>(elements), true});
    for (uint32_t i = 0; i < elements && at < kLimit; i += kBalls) {
      const uint32_t n = std::min(kBalls, static_cast<uint32_t>(elements) - i);
      out->runs.push_back({carrier, i, n, 0, static_cast<uint32_t>(at)});
      at += size_t(n) * 2;
    }
  }
  if (at == 2) {  // a tree needs two segments
    out->runs.push_back(out->runs[0]);
    out->runs.back().at = 2;
    at = 4;
  }
  if (at >= kLimit) at = 0;
  out->pointCount = static_cast<uint32_t>(at);
}

// Not negative, at most 65504.
uint16_t Half(float f) {
  f = f > 0.0f ? std::min(f, 65504.0f) : 0.0f;
  if (f < 6.103515625e-5f) return static_cast<uint16_t>(std::lround(f * 16777216.0f));
  uint32_t bits;
  std::memcpy(&bits, &f, 4);
  return static_cast<uint16_t>(((bits + 0x1000u) >> 13) - (112u << 10));
}

float FromHalf(uint16_t h) {  // of Half
  if (h < 0x400u) return float(h) / 16777216.0f;
  const uint32_t bits = (uint32_t(h) + (112u << 10)) << 13;
  float f;
  std::memcpy(&f, &bits, 4);
  return f;
}

// Element of a constant, per-point or per-curve array of `values` items.
size_t Pick(size_t values, size_t elements, size_t element, size_t curve) {
  if (values == elements) return element;
  return curve < values && values > 1 ? curve : 0;
}

}  // namespace

const char* const kCurveColormapNames[kCurveColormaps] = {"viridis", "plasma", "turbo", "coolwarm", "gray"};

void FillCurveColormap(int colormap, float* rgbx) {
  // sRGB, evenly spaced (sampled from matplotlib's maps).
  static const uint32_t kMaps[kCurveColormaps][17] = {
      {0x440154, 0x48186a, 0x472d7b, 0x424086, 0x3b528b, 0x33638d, 0x2c728e, 0x26828e, 0x21918c,
       0x1fa088, 0x28ae80, 0x3fbc73, 0x5ec962, 0x84d44b, 0xaddc30, 0xd8e219, 0xfde725},
      {0x0d0887, 0x310597, 0x4c02a1, 0x6600a7, 0x7e03a8, 0x9511a1, 0xaa2395, 0xbc3587, 0xcc4778,
       0xda5a6a, 0xe66c5c, 0xf0804e, 0xf89540, 0xfdac33, 0xfdc527, 0xf8df25, 0xf0f921},
      {0x30123b, 0x4040a2, 0x466be3, 0x4294ff, 0x28bceb, 0x18ddc2, 0x32f298, 0x6dfe62, 0xa4fc3c,
       0xcdec34, 0xeecf3a, 0xfdac34, 0xfb7e21, 0xeb500e, 0xd02f05, 0xa91601, 0x7a0403},
      {0x3b4cc0, 0x4e68d8, 0x6282ea, 0x779af7, 0x8db0fe, 0xa3c2fe, 0xb9d0f9, 0xccd9ed, 0xdddcdc,
       0xecd3c5, 0xf5c4ac, 0xf7b093, 0xf4987a, 0xeb7d62, 0xdd5f4b, 0xca3b37, 0xb40426},
      {0x000000, 0x101010, 0x202020, 0x303030, 0x404040, 0x505050, 0x606060, 0x707070, 0x808080,
       0x8f8f8f, 0x9f9f9f, 0xafafaf, 0xbfbfbf, 0xcfcfcf, 0xdfdfdf, 0xefefef, 0xffffff}};
  const uint32_t* map = kMaps[std::min(std::max(colormap, 0), kCurveColormaps - 1)];
  for (int i = 0; i < kCurveColormapSize; ++i, rgbx += 4) {
    const float x = 16.0f * float(i) / float(kCurveColormapSize - 1);
    const int k = std::min(static_cast<int>(x), 15);
    for (int a = 0; a < 3; ++a) {
      const int shift = 16 - 8 * a;
      const float c0 = float((map[k] >> shift) & 255u), c1 = float((map[k + 1] >> shift) & 255u);
      const float v = (c0 + (c1 - c0) * (x - float(k))) / 255.0f;
      rgbx[a] = v <= 0.04045f ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f);
    }
    rgbx[3] = 0.0f;
  }
}

void PackCurveScalars(const DrawScene& scene, const MovingCurveLayout& layout, bool clip,
                      std::vector<float>* values, float range[2]) {
  constexpr float kMax = std::numeric_limits<float>::max();
  const auto of = [&](const MovingCurveLayout::Carrier& c) -> const std::vector<float>& {
    const CurveScalars& s = *SourceOf(scene, c).scalars;
    return clip ? s.clip : s.color;
  };
  values->clear();
  range[0] = 0.0f;
  range[1] = 1.0f;
  if (std::none_of(layout.carriers.begin(), layout.carriers.end(),
                   [&](const MovingCurveLayout::Carrier& c) { return !of(c).empty(); }))
    return;
  values->assign(layout.pointCount, std::numeric_limits<float>::infinity());
  float lo = kMax, hi = -kMax;
  for (const MovingCurveRun& run : layout.runs) {
    const MovingCurveLayout::Carrier& carrier = layout.carriers[run.carrier];
    const std::vector<float>& from = of(carrier);
    if (from.empty()) continue;
    float* o = values->data() + run.at;
    for (uint32_t i = 0; i < run.count; ++i) {
      const size_t e = size_t(run.first) + i;
      float v = from[Pick(from.size(), carrier.elements, e, carrier.balls ? e : run.curve)];
      if (!std::isnan(v)) {
        v = std::min(std::max(v, -kMax), kMax);
        if (std::fabs(v) < kMax) {
          lo = std::min(lo, v);
          hi = std::max(hi, v);
        }
      }
      for (int k = 0; k < (carrier.balls ? 2 : 1); ++k) *o++ = v;
    }
  }
  if (lo <= hi) {
    range[0] = lo;
    range[1] = hi;
  }
}

bool SceneHasMovingCurves(const DrawScene& scene) {
  for (const DrawCurvesCPU& c : scene.curves)
    if (c.motion != CarrierMotion::None && !c.scalars.still) return true;
  for (const DrawPointsCPU& p : scene.points)
    if (p.motion != CarrierMotion::None && !p.scalars.still) return true;
  return false;
}

bool PackMovingPoints(const DrawScene& scene, const MovingCurveLayout& layout,
                      float* points, float bounds[6]) {
  struct Prepared { Source src; float scale; };
  std::vector<Prepared> carriers;
  for (const MovingCurveLayout::Carrier& c : layout.carriers) {
    if (c.index >= (c.balls ? scene.points.size() : scene.curves.size())) return false;
    const Source src = SourceOf(scene, c);
    if (src.points->size() / 3 != c.elements) return false;
    const float* m = src.world;
    const float det = m[0] * (m[5] * m[10] - m[6] * m[9]) - m[4] * (m[1] * m[10] - m[2] * m[9]) +
                      m[8] * (m[1] * m[6] - m[2] * m[5]);
    carriers.push_back({src, std::cbrt(std::fabs(det))});
  }
  for (int a = 0; a < 3; ++a) {
    bounds[a] = std::numeric_limits<float>::max();
    bounds[3 + a] = -std::numeric_limits<float>::max();
  }
  bool finite = true;
  std::mutex merge;
  auto pack = [&](size_t begin, size_t end) {
    float lo[3], hi[3], bad = 0.0f;
    std::fill(lo, lo + 3, std::numeric_limits<float>::max());
    std::fill(hi, hi + 3, -std::numeric_limits<float>::max());
    const auto from = [&](size_t point) {
      return std::lower_bound(layout.runs.begin(), layout.runs.end(), point,
                              [](const MovingCurveRun& r, size_t at) { return r.at < at; });
    };
    const auto last = from(end);
    for (auto it = from(begin); it != last; ++it) {
      const MovingCurveRun& run = *it;
      const Prepared& c = carriers[run.carrier];
      const bool balls = layout.carriers[run.carrier].balls;
      const size_t elements = layout.carriers[run.carrier].elements;
      const float* m = c.src.world;
      const float* p = c.src.points->data() + size_t(run.first) * 3;
      const float* widths = c.src.widths->data();
      const size_t widthCount = c.src.widths->size();
      float* o = points + size_t(run.at) * 4;
      for (uint32_t i = 0; i < run.count; ++i, p += 3) {
        const size_t e = size_t(run.first) + i;
        const float w = widthCount ? widths[Pick(widthCount, elements, e, balls ? e : run.curve)] : 1.0f;
        const float radius = std::max(1.0e-6f, 0.5f * std::fabs(w) * c.scale);
        float q[3];
        for (int a = 0; a < 3; ++a) {
          q[a] = m[a] * p[0] + m[4 + a] * p[1] + m[8 + a] * p[2] + m[12 + a];
          lo[a] = std::min(lo[a], q[a] - radius);
          hi[a] = std::max(hi[a], q[a] + radius);
          bad += (q[a] - q[a]) + (radius - radius);  // NaN once a value is not finite
        }
        for (int k = 0; k < (balls ? 2 : 1); ++k, o += 4) {
          o[0] = q[0]; o[1] = q[1]; o[2] = q[2]; o[3] = radius;
        }
      }
    }
    const std::lock_guard<std::mutex> lock(merge);
    finite = finite && bad == 0.0f;
    for (int a = 0; a < 3; ++a) {
      bounds[a] = std::min(bounds[a], lo[a]);
      bounds[3 + a] = std::max(bounds[3 + a], hi[a]);
    }
  };
  // A thread packs the runs that begin in its range of points.
  DeformParallelFor(layout.pointCount, kPosePointsPerThread, pack);
  return finite;
}

namespace {

void CountStrands(MovingCurveLayout* layout) {
  layout->ranks.assign((size_t(layout->pointCount) + 511) / 512, 0u);
  uint32_t strands = 0;
  for (size_t w = 0; w < layout->startBits.size(); ++w) {
    if (w % 16 == 0) layout->ranks[w / 16] = strands;
    for (uint32_t b = layout->startBits[w]; b; b &= b - 1) ++strands;
  }
}

// Whether v lies within step of the line from a to b at u. No data (NaN) and no
// values (infinity) only go with their own kind.
bool NearLine(float a, float b, float v, float u, float step) {
  if (std::fabs(v - (a + u * (b - a))) <= step) return true;
  return (std::isnan(a) && std::isnan(b) && std::isnan(v)) || (std::isinf(a) && a == b && a == v);
}

}  // namespace

void SimplifyCurves(const CurveSource& full, const CurveView& view, CurveSource* out) {
  const MovingCurveLayout& from = full.layout;
  const std::vector<MovingCurveRun>& runs = from.runs;
  MovingCurveLayout& to = out->layout;
  to.carriers = from.carriers;
  std::copy(from.box, from.box + 6, to.box);
  std::copy(full.bounds, full.bounds + 6, out->bounds);
  to.still = from.still;
  to.runs = runs;
  // The record of each run: they follow each other with the carriers.
  std::vector<int32_t> colorOffset(runs.size());
  for (size_t r = 0, k = 0; r < runs.size(); ++r) {
    if (r && runs[r].carrier != runs[r - 1].carrier) ++k;
    colorOffset[r] = from.records[k].colorOffset;
  }

  std::vector<uint8_t> keep(from.pointCount, 0);
  // A 40th of the room is for the grid: cells of a 64th move a point by up to 0.014 of
  // it and its radius by 0.008. Coarser cells cost more segments than their smaller
  // tree saves.
  const auto room = [&](float distance) {
    return view.base + view.perDistance * std::max(distance - view.margin, 0.0f);
  };
  const auto fits = [&](size_t a, size_t n, int32_t colors) {  // the line a, a + n for the points between
    const float* p = &full.points[a * 4];
    const float* q = p + n * 4;
    const float d[3] = {q[0] - p[0], q[1] - p[1], q[2] - p[2]};
    const float dd = d[0] * d[0] + d[1] * d[1] + d[2] * d[2];
    float last = 0.0f;
    for (size_t i = 1; i < n; ++i) {
      const float* m = p + i * 4;
      const float e[3] = {m[0] - p[0], m[1] - p[1], m[2] - p[2]};
      const float u = dd > 0.0f ? (e[0] * d[0] + e[1] * d[1] + e[2] * d[2]) / dd : 0.0f;
      if (!(u >= last && u <= 1.0f)) return false;  // it turns back
      last = u;
      float off = 0.0f, far = 0.0f;
      for (int c = 0; c < 3; ++c) {
        off += (e[c] - u * d[c]) * (e[c] - u * d[c]);
        far += (m[c] - view.eye[c]) * (m[c] - view.eye[c]);
      }
      if (std::sqrt(off) + std::fabs(m[3] - (p[3] + u * (q[3] - p[3]))) > 0.975f * room(std::sqrt(far))) return false;
      for (int k = 0; k < 2; ++k)
        if (!full.values[k].empty() &&
            !NearLine(full.values[k][a], full.values[k][a + n], full.values[k][a + i], u, view.valueStep[k]))
          return false;
      if (colors != MovingCurveLayout::kOneColor) {
        const uint16_t* c = &from.colors[size_t(int64_t(a) + colors) * 4];
        for (int k = 0; k < 4; ++k)
          if (!NearLine(FromHalf(c[k]), FromHalf(c[n * 4 + size_t(k)]), FromHalf(c[i * 4 + size_t(k)]), u, 1.0f / 256.0f))
            return false;
      }
    }
    return true;
  };
  const auto runsFrom = [&](size_t point) {
    return size_t(std::lower_bound(runs.begin(), runs.end(), point,
                                   [](const MovingCurveRun& r, size_t at) { return r.at < at; }) - runs.begin());
  };
  DeformParallelFor(from.pointCount, kPosePointsPerThread, [&](size_t begin, size_t end) {
    for (size_t r = runsFrom(begin), stop = runsFrom(end); r < stop; ++r) {
      const MovingCurveRun& run = runs[r];
      if (from.carriers[run.carrier].balls) {
        std::fill_n(&keep[run.at], size_t(run.count) * 2, uint8_t{1});
        continue;
      }
      const size_t last = size_t(run.at) + run.count - 1;
      uint32_t kept = 1;
      size_t a = run.at;
      keep[a] = 1;
      while (a < last) {  // the longest line found by doubling, then halving
        size_t good = 1, bad = 2;
        while (a + bad <= last && fits(a, bad, colorOffset[r])) {
          good = bad;
          bad *= 2;
        }
        bad = std::min(bad, last - a + 1);
        while (bad - good > 1) {
          const size_t mid = good + (bad - good) / 2;
          (fits(a, mid, colorOffset[r]) ? good : bad) = mid;
        }
        a += good;
        keep[a] = 1;
        ++kept;
      }
      to.runs[r].count = kept;
    }
  });

  to.records.clear();
  size_t at = 0, colors = 0;
  uint32_t segment = 0;
  for (size_t r = 0; r < runs.size(); ++r) {
    MovingCurveRun& run = to.runs[r];
    const bool balls = from.carriers[run.carrier].balls;
    run.at = static_cast<uint32_t>(at);
    if (r == 0 || run.carrier != runs[r - 1].carrier)
      to.records.push_back({segment, colorOffset[r] == MovingCurveLayout::kOneColor
                                         ? MovingCurveLayout::kOneColor
                                         : static_cast<int32_t>(int64_t(colors) - int64_t(at))});
    const size_t n = size_t(run.count) * (balls ? 2 : 1);
    at += n;
    if (colorOffset[r] != MovingCurveLayout::kOneColor) colors += n;
    segment += balls ? run.count : run.count - 1;
  }
  to.pointCount = static_cast<uint32_t>(at);
  to.segmentCount = segment;
  to.startBits.assign((at + 31) / 32, 0u);
  for (const MovingCurveRun& run : to.runs) {
    const bool balls = from.carriers[run.carrier].balls;
    for (uint32_t i = 0; i < (balls ? run.count : 1u); ++i) {
      const size_t p = size_t(run.at) + size_t(i) * 2;
      to.startBits[p >> 5] |= 1u << (p & 31u);
    }
  }
  CountStrands(&to);

  out->points.resize(at * 4);
  to.colors.resize(colors * 4);
  for (int k = 0; k < 2; ++k) out->values[k].resize(full.values[k].empty() ? 0 : at);
  std::vector<int64_t> newColors(runs.size());
  for (size_t r = 0, k = 0; r < runs.size(); ++r) {
    if (r && runs[r].carrier != runs[r - 1].carrier) ++k;
    newColors[r] = to.records[k].colorOffset;
  }
  const auto eyeTo = [&](const float* p, const float* q) {  // the nearest point of a segment
    float dd = 0.0f, ed = 0.0f, far = 0.0f;
    for (int c = 0; c < 3; ++c) {
      dd += (q[c] - p[c]) * (q[c] - p[c]);
      ed += (view.eye[c] - p[c]) * (q[c] - p[c]);
    }
    const float u = dd > 0.0f ? std::min(std::max(ed / dd, 0.0f), 1.0f) : 0.0f;
    for (int c = 0; c < 3; ++c) {
      const float e = p[c] + u * (q[c] - p[c]) - view.eye[c];
      far += e * e;
    }
    return std::sqrt(far);
  };
  DeformParallelFor(from.pointCount, kPosePointsPerThread, [&](size_t begin, size_t end) {
    for (size_t r = runsFrom(begin), stop = runsFrom(end); r < stop; ++r) {
      size_t o = to.runs[r].at;
      const size_t n = size_t(runs[r].count) * (from.carriers[runs[r].carrier].balls ? 2 : 1);
      for (size_t i = runs[r].at; i < runs[r].at + n; ++i) {
        if (!keep[i]) continue;
        std::copy_n(&full.points[i * 4], 4, &out->points[o * 4]);
        for (int k = 0; k < 2; ++k)
          if (!full.values[k].empty()) out->values[k][o] = full.values[k][i];
        if (colorOffset[r] != MovingCurveLayout::kOneColor)
          std::copy_n(&from.colors[size_t(int64_t(i) + colorOffset[r]) * 4], 4,
                      &to.colors[size_t(int64_t(o) + newColors[r]) * 4]);
        ++o;
      }
      if (!view.grid) continue;
      // A point counts for all of its two segments.
      const bool balls = from.carriers[runs[r].carrier].balls;
      float before = std::numeric_limits<float>::max();
      for (size_t i = to.runs[r].at; i < o; ++i) {
        float* p = &out->points[i * 4];
        const float after = i + 1 < o && !(balls && (i - to.runs[r].at) % 2) ? eyeTo(p, p + 4)
                                                                             : std::numeric_limits<float>::max();
        // The two points of a ball are the same, and stay so.
        const float cell = room(balls ? eyeTo(p, p) : std::min(before, after)) / 64.0f;
        before = after;
        if (!(cell > 0.0f) || !std::isfinite(cell)) continue;
        const int e = std::ilogb(cell);
        for (int c = 0; c < 4; ++c) {
          const float x = std::ldexp(std::nearbyint(std::ldexp(p[c], -e)), e);
          if (std::isfinite(x) && (c < 3 || x > 0.0f)) p[c] = x;
        }
      }
    }
  });
}

bool BuildMovingCurves(const DrawScene& scene, uint32_t mask, MovingCurveLayout* layout,
                       DrawMeshCPU* mesh) {
  *layout = MovingCurveLayout{};
  CollectRuns(scene, mask, layout);
  const size_t n = layout->pointCount;
  std::vector<float> pts(n * 4);
  float box[6];
  if (!n || !PackMovingPoints(scene, *layout, pts.data(), box)) {
    *layout = MovingCurveLayout{};
    return false;
  }
  layout->startBits.assign((n + 31) / 32, 0u);
  // Room to move: a pose outside this box needs a new scene build.
  const float room = 0.25f * std::max({box[3] - box[0], box[4] - box[1], box[5] - box[2]});
  for (int a = 0; a < 3; ++a) {
    layout->box[a] = box[a] - room;
    layout->box[3 + a] = box[3 + a] + room;
  }

  *mesh = DrawMeshCPU{};
  mesh->name = "moving curves";
  for (int i = 0; i < 16; ++i) mesh->world[i] = mesh->skinGeomBind[i] = (i % 5 == 0) ? 1.0f : 0.0f;
  mesh->doubleSided = true;
  size_t strands = 0;
  for (const MovingCurveRun& run : layout->runs)
    strands += layout->carriers[run.carrier].balls ? run.count : 1;
  const size_t nseg = n - strands;
  uint32_t segment = 0, carrierOfRecord = 0;
  for (const MovingCurveRun& run : layout->runs) {
    const MovingCurveLayout::Carrier& carrier = layout->carriers[run.carrier];
    const Source src = SourceOf(scene, carrier);
    const auto color = [&](size_t e, float rgba[4]) {
      const size_t curve = carrier.balls ? e : run.curve;
      const size_t c = Pick(src.colors->size() / 3, carrier.elements, e, curve) * 3;
      for (int a = 0; a < 3; ++a)
        rgba[a] = src.colors->size() >= 3 ? std::max(0.0f, (*src.colors)[c + a]) : 0.5f;
      rgba[3] = src.opacities->empty()
                    ? 1.0f
                    : (*src.opacities)[Pick(src.opacities->size(), carrier.elements, e, curve)];
    };
    if (layout->records.empty() || carrierOfRecord != run.carrier) {
      carrierOfRecord = run.carrier;
      const bool varies = src.colors->size() > 3 || src.opacities->size() > 1;
      layout->records.push_back(
          {segment, varies ? static_cast<int32_t>(int64_t(layout->colors.size() / 4) - int64_t(run.at))
                           : MovingCurveLayout::kOneColor});
      float rgba[4];
      color(run.first, rgba);
      DrawSubmesh sub;
      sub.indexOffset = static_cast<uint32_t>(mesh->indices.size());
      sub.indexCount = 3;
      sub.materialId = src.materialId;
      mesh->submeshes.push_back(sub);
      const float* p = &pts[size_t(run.at) * 4];
      for (int v = 0; v < 3; ++v) {
        DrawVertex dv{};
        dv.px = p[0]; dv.py = p[1]; dv.pz = p[2];
        dv.nz = 1.0f;
        mesh->vertices.push_back(dv);
        mesh->vertexColors.insert(mesh->vertexColors.end(), rgba, rgba + 3);
        mesh->vertexAlpha.push_back(rgba[3]);
        mesh->indices.push_back(static_cast<uint32_t>(mesh->indices.size()));
      }
    }
    if (layout->records.back().colorOffset != MovingCurveLayout::kOneColor)
      for (uint32_t i = 0; i < run.count; ++i) {
        float rgba[4];
        color(size_t(run.first) + i, rgba);
        for (int k = 0; k < (carrier.balls ? 2 : 1); ++k)
          for (float v : rgba) layout->colors.push_back(Half(v));
      }
    // Segment i of the run runs from point `from` on.
    const uint32_t segments = carrier.balls ? run.count : run.count - 1;
    segment += segments;
    for (uint32_t i = 0; i < (carrier.balls ? segments : 1u); ++i) {
      const size_t from = size_t(run.at) + size_t(i) * 2;
      layout->startBits[from >> 5] |= 1u << (from & 31u);
    }
  }
  layout->still = !SceneHasMovingCurves(scene);
  CountStrands(layout);
  layout->segmentCount = static_cast<uint32_t>(nseg);
  mesh->movingSegments = layout->segmentCount;
  std::copy(layout->box, layout->box + 6, mesh->movingBox);
  return true;
}

}  // namespace lusdview
