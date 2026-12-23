// SPDX-License-Identifier: Apache-2.0
#include "moving_curves.hh"

#include <algorithm>
#include <cmath>
#include <limits>
#include <thread>

namespace lusdview {
namespace {

// One strand of the shared tree; CollectStrands gives their order.
struct Strand {
  const float* world;
  const std::vector<float>* points;
  const std::vector<float>* widths;
  const std::vector<float>* colors;
  const std::vector<float>* opacities;
  size_t first, count;  // elements of `points`
  size_t curve;         // which curve of the carrier
  bool ball;            // one point, stored twice
  int materialId;
  size_t stored() const { return ball ? 2 : count; }
};

bool Visible(const std::string& purpose, uint32_t mask) {
  return ((mask >> PurposeId(purpose)) & 1u) != 0u;
}

std::vector<Strand> CollectStrands(const DrawScene& scene, uint32_t mask) {
  std::vector<Strand> out;
  for (const DrawCurvesCPU& c : scene.curves) {
    if (c.motion != CarrierMotion::Round || !Visible(c.purpose, mask)) continue;
    size_t first = 0;
    for (size_t k = 0; k < c.vertexCounts.size(); ++k) {
      const size_t n = c.vertexCounts[k];
      if (first + n > c.points.size() / 3) break;
      if (n >= 2)
        out.push_back({c.world, &c.points, &c.widths, &c.colors, &c.opacities, first, n, k, false,
                       c.materialId});
      first += n;
    }
  }
  for (const DrawPointsCPU& p : scene.points) {
    if (p.motion != CarrierMotion::Round || !Visible(p.purpose, mask)) continue;
    for (size_t i = 0; i < p.points.size() / 3; ++i)
      out.push_back({p.world, &p.points, &p.widths, &p.colors, &p.opacities, i, 1, i, true,
                     p.materialId});
  }
  if (out.size() == 1 && out[0].stored() == 2) out.push_back(out[0]);  // a tree needs two segments
  return out;
}

// Element of a constant, per-point or per-curve array.
size_t Pick(size_t values, const Strand& s, size_t i) {
  if (values == s.points->size() / 3) return s.first + i;
  return s.curve < values && values > 1 ? s.curve : 0;
}

}  // namespace

bool SceneHasMovingCurves(const DrawScene& scene) {
  for (const DrawCurvesCPU& c : scene.curves)
    if (c.motion != CarrierMotion::None) return true;
  for (const DrawPointsCPU& p : scene.points)
    if (p.motion != CarrierMotion::None) return true;
  return false;
}

bool PackMovingPoints(const DrawScene& scene, uint32_t mask, std::vector<float>* points,
                      float bounds[6], const MovingCurveLayout* expected) {
  const std::vector<Strand> strands = CollectStrands(scene, mask);
  std::vector<size_t> at(strands.size() + 1, 0);
  for (size_t s = 0; s < strands.size(); ++s) at[s + 1] = at[s] + strands[s].stored();
  if (strands.empty() || at.back() >= 0x08000000u) return false;
  if (expected) {  // same number of strands, each beginning where one began
    if (at.back() != expected->pointCount ||
        strands.size() != expected->pointCount - expected->segmentCount)
      return false;
    for (size_t s = 0; s < strands.size(); ++s)
      if (!((expected->startBits[at[s] >> 5] >> (at[s] & 31u)) & 1u)) return false;
  }
  points->resize(at.back() * 4);
  const size_t jobs = std::min<size_t>(
      {8, std::max(1u, std::thread::hardware_concurrency()), at.back() / 65536 + 1});
  std::vector<float> boxes(jobs * 6);
  auto pack = [&](size_t job) {
    float* b = &boxes[job * 6];
    std::fill(b, b + 3, std::numeric_limits<float>::max());
    std::fill(b + 3, b + 6, -std::numeric_limits<float>::max());
    const float* world = nullptr;
    float scale = 1.0f;
    for (size_t s = strands.size() * job / jobs; s < strands.size() * (job + 1) / jobs; ++s) {
      const Strand& t = strands[s];
      const float* m = t.world;
      if (m != world) {
        world = m;
        const float det = m[0] * (m[5] * m[10] - m[6] * m[9]) - m[4] * (m[1] * m[10] - m[2] * m[9]) +
                          m[8] * (m[1] * m[6] - m[2] * m[5]);
        scale = std::cbrt(std::fabs(det));
      }
      for (size_t i = 0; i < t.stored(); ++i) {
        const size_t e = t.ball ? 0 : i;
        const float* p = &(*t.points)[(t.first + e) * 3];
        const float w = t.widths->empty() ? 1.0f : (*t.widths)[Pick(t.widths->size(), t, e)];
        float* o = &(*points)[(at[s] + i) * 4];
        o[3] = std::max(1.0e-6f, 0.5f * std::fabs(w) * scale);
        for (int a = 0; a < 3; ++a) {
          o[a] = m[a] * p[0] + m[4 + a] * p[1] + m[8 + a] * p[2] + m[12 + a];
          b[a] = std::min(b[a], o[a] - o[3]);
          b[3 + a] = std::max(b[3 + a], o[a] + o[3]);
          if (!std::isfinite(o[a]) || !std::isfinite(o[3])) b[0] = std::numeric_limits<float>::quiet_NaN();
        }
      }
    }
  };
  std::vector<std::thread> workers;
  for (size_t j = 1; j < jobs; ++j) workers.emplace_back(pack, j);
  pack(0);
  for (std::thread& w : workers) w.join();
  bool finite = true;
  for (int a = 0; a < 3; ++a) {
    bounds[a] = std::numeric_limits<float>::max();
    bounds[3 + a] = -std::numeric_limits<float>::max();
    for (size_t j = 0; j < jobs; ++j) {
      finite = finite && !std::isnan(boxes[j * 6]);
      bounds[a] = std::min(bounds[a], boxes[j * 6 + a]);
      bounds[3 + a] = std::max(bounds[3 + a], boxes[j * 6 + 3 + a]);
    }
  }
  return finite;
}

bool BuildMovingCurves(const DrawScene& scene, uint32_t mask, MovingCurveLayout* layout,
                       DrawMeshCPU* mesh) {
  *layout = MovingCurveLayout{};
  std::vector<float> pts;
  float box[6];
  if (!PackMovingPoints(scene, mask, &pts, box)) return false;
  const size_t n = pts.size() / 4;
  layout->pointCount = static_cast<uint32_t>(n);
  layout->startBits.assign((n + 31) / 32, 0u);
  layout->ranks.assign((n + 511) / 512, 0u);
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
  const std::vector<Strand> strands = CollectStrands(scene, mask);
  const size_t nseg = n - strands.size();
  mesh->vertices.reserve(nseg * 3);
  mesh->indices.reserve(nseg * 3);
  mesh->vertexColors.reserve(nseg * 9);
  mesh->vertexAlpha.reserve(nseg * 3);
  size_t at = 0;
  for (const Strand& s : strands) {
    if (mesh->submeshes.empty() || mesh->submeshes.back().materialId != s.materialId) {
      DrawSubmesh sub;
      sub.indexOffset = static_cast<uint32_t>(mesh->indices.size());
      sub.materialId = s.materialId;
      mesh->submeshes.push_back(sub);
    }
    layout->startBits[at >> 5] |= 1u << (at & 31u);
    for (size_t i = 0; i + 1 < s.stored(); ++i) {
      // A hit at u reads the triangle with the weights (1 - u, 0, u).
      for (int v = 0; v < 3; ++v) {
        const size_t e = s.ball || v < 2 ? i : i + 1;
        const float* p = &pts[(at + (v < 2 ? i : i + 1)) * 4];
        DrawVertex dv{};
        dv.px = p[0]; dv.py = p[1]; dv.pz = p[2];
        dv.nz = 1.0f;
        mesh->vertices.push_back(dv);
        const size_t c = Pick(s.colors->size() / 3, s, e) * 3;
        for (int a = 0; a < 3; ++a)
          mesh->vertexColors.push_back(s.colors->size() >= 3 ? std::max(0.0f, (*s.colors)[c + a]) : 0.5f);
        mesh->vertexAlpha.push_back(
            s.opacities->empty() ? 1.0f : (*s.opacities)[Pick(s.opacities->size(), s, e)]);
        mesh->indices.push_back(static_cast<uint32_t>(mesh->indices.size()));
      }
      mesh->submeshes.back().indexCount += 3;
    }
    at += s.stored();
  }
  uint32_t strandsSoFar = 0;
  for (size_t w = 0; w < layout->startBits.size(); ++w) {
    if (w % 16 == 0) layout->ranks[w / 16] = strandsSoFar;
    for (uint32_t b = layout->startBits[w]; b; b &= b - 1) ++strandsSoFar;
  }
  layout->segmentCount = static_cast<uint32_t>(nseg);
  mesh->movingSegments = layout->segmentCount;
  std::copy(layout->box, layout->box + 6, mesh->movingBox);
  return true;
}

}  // namespace lusdview
