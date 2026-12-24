// SPDX-License-Identifier: Apache-2.0
// skin_compare SCENE MESH_PRIM REF TOL FRAME...
//
// Deformed points of MESH_PRIM in SCENE as LightUSD evaluates them (UsdSkel
// blend shapes, then Tydra EvaluateSkinnedPoints) against reference points
// of the same mesh at the same frames. REF is a text file with one line per
// frame, `FRAME COUNT x y z ...`: the FBX deformation as ufbx computed it
// (blend offsets, then normalized sum of weight * cluster geometry_to_world
// * vertex), recorded when FBX import moved from ufbx to usdFBX (see
// tests/obj-skel/*.ref). Point sets are compared by nearest neighbour in both
// directions, so the mesh may come from the FBX itself or from an OBJ whose
// skeleton/animation come from the FBX (skel_lib/skel_anim). Exits 1 when the
// largest distance at some frame exceeds TOL.
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include <map>
#include "load-usd.hh"
#include "stage/stage.hh"
#include "schema/usd-skel.hh"
#include "tydra/render-extract.hh"
#include "tydra/scene-access.hh"

namespace {
double MaxNearest(const std::vector<float>& a, const std::vector<float>& b) {
  double worst = 0;
  for (size_t i = 0; i + 2 < a.size(); i += 3) {
    double best = 1e300;
    for (size_t j = 0; j + 2 < b.size(); j += 3) {
      const double dx = a[i] - b[j], dy = a[i + 1] - b[j + 1], dz = a[i + 2] - b[j + 2];
      best = std::min(best, dx * dx + dy * dy + dz * dz);
    }
    worst = std::max(worst, std::sqrt(best));
  }
  return worst;
}
// UsdSkel blend shapes on `points` (UsdSkelBlendShapeQuery semantics): a
// shape's weight w is piecewise linear over (0, base), (w_i, in-between i),
// (1, full), extrapolated by the end segments. Weights come from the
// skeleton's SkelAnimation (matched by token). Returns false on bad data.
bool Morph(const lightusd::Stage& stage, const lightusd::UsdPrim& mesh, double time,
           std::vector<float>* points) {
  namespace n = lightusd;
  const auto shapes = n::tydra::GetBlendShapes(mesh);
  if (shapes.empty()) return true;
  n::UsdPrim skel;
  for (auto p = mesh; p.IsValid() && !skel.IsValid(); p = p.GetParent()) {
    const auto* t = p.GetRelationship("skel:skeleton");
    if (t && !t->empty()) skel = stage.GetPrimAtPath((*t)[0]);
  }
  if (!skel.IsValid()) return false;
  const auto* src = skel.GetRelationship("skel:animationSource");
  if (!src || src->empty()) return true;  // no weights: rest shape
  n::SkelAnimationData anim;
  if (!n::GetSkelAnimationDataAtTime(stage, stage.GetPrimAtPath((*src)[0]), &anim, time))
    return false;
  for (const auto& info : shapes) {
    size_t k = 0;
    while (k < anim.blendShapes.size() && anim.blendShapes[k] != info.name) ++k;
    if (k >= anim.blendShapes.size() || k >= anim.blendShapeWeights.size()) continue;
    const float w = anim.blendShapeWeights[k];
    n::BlendShapeData bs;
    if (!n::GetBlendShapeData(stage, stage.GetPrimAtPath(info.path), &bs)) return false;
    std::vector<std::pair<float, const std::vector<float>*>> knots;  // weight -> offsets
    const std::vector<float> zero(bs.offsets.size(), 0.0f);
    knots.push_back({0.0f, &zero});
    for (const auto& in : bs.inbetweens)
      if (in.has_weight && in.offsets.size() == bs.offsets.size()) knots.push_back({in.weight, &in.offsets});
    knots.push_back({1.0f, &bs.offsets});
    size_t seg = 0;  // segment [seg, seg+1] containing w (end segments extrapolate)
    while (seg + 2 < knots.size() && w > knots[seg + 1].first) ++seg;
    const float w0 = knots[seg].first, w1 = knots[seg + 1].first;
    const float u = w1 > w0 ? (w - w0) / (w1 - w0) : 0.0f;
    const size_t np = bs.offsets.size() / 3;
    for (size_t i = 0; i < np; ++i) {
      const size_t v = bs.hasPointIndices ? size_t(bs.pointIndices[i]) : i;
      if (3 * v + 2 >= points->size()) return false;
      for (int c = 0; c < 3; ++c) {
        const float a = (*knots[seg].second)[3 * i + c], b = (*knots[seg + 1].second)[3 * i + c];
        (*points)[3 * v + c] += a + u * (b - a);
      }
    }
  }
  return true;
}

// Blend shapes, then skinning (unskinned meshes keep the morphed points).
bool Deform(const lightusd::Stage& stage, const lightusd::UsdPrim& mesh, double time,
            const lightusd::tydra::ValueArrayRead<float>& points, std::vector<float>* out,
            std::string* err) {
  std::vector<float> morphed(points.begin(), points.end());
  if (!Morph(stage, mesh, time, &morphed)) {
    *err = "invalid blend shapes";
    return false;
  }
  if (!mesh.GetPropertyValue("primvars:skel:jointIndices")) {
    *out = std::move(morphed);
    return true;
  }
  lightusd::tydra::ValueArrayRead<float> m;
  m.view.data = morphed.data();
  m.view.size = morphed.size();
  return lightusd::tydra::EvaluateSkinnedPoints(stage, mesh, time, m, out, err);
}
}  // namespace

// --dump SCENE TIME: `<prim path> <float count> x y z ...` per skinned mesh, the
// native dump of tools/view_control/skinning_compare.py (pxr UsdSkel.Cache).
static int Dump(const char* scene, double time) {
  lightusd::Stage stage;
  std::string warn, err;
  if (!lightusd::LoadUSDComposed(scene, &stage, &warn, &err)) {
    std::fprintf(stderr, "load failed: %s\n", err.c_str());
    return 1;
  }
  std::vector<lightusd::UsdPrim> todo = stage.GetRootPrims();
  while (!todo.empty()) {
    lightusd::UsdPrim prim = todo.back();
    todo.pop_back();
    for (const auto& c : prim.GetChildren()) todo.push_back(c);
    if (prim.GetTypeName() != "Mesh") continue;
    if (!prim.GetPropertyValue("primvars:skel:jointIndices") &&
        !prim.GetPropertyValue("skel:blendShapes"))
      continue;  // not deformed
    lightusd::tydra::ValueArrayRead<float> points;
    if (!lightusd::tydra::ReadFloatArray(prim, "points", time, &points)) continue;
    std::vector<float> got;
    if (!Deform(stage, prim, time, points, &got, &err)) {
      std::fprintf(stderr, "skinning failed: %s\n", err.c_str());
      return 1;
    }
    if (got.empty()) continue;  // not skinned
    std::printf("%s %zu", prim.GetPath().str().c_str(), got.size());
    for (float v : got) std::printf(" %.9g", v);
    std::printf("\n");
  }
  return 0;
}

int main(int argc, char** argv) {
  if (argc == 4 && std::string(argv[1]) == "--dump") return Dump(argv[2], std::atof(argv[3]));
  if (argc < 6) {
    std::fprintf(stderr, "usage: skin_compare SCENE MESH_PRIM REF|- TOL FRAME...\n");
    return 2;
  }
  const double tol = std::atof(argv[4]);
  lightusd::Stage stage;
  std::string warn, err;
  if (!lightusd::LoadUSDComposed(argv[1], &stage, &warn, &err)) {
    std::fprintf(stderr, "load failed: %s\n", err.c_str());
    return 1;
  }
  lightusd::UsdPrim mesh = stage.GetPrimAtPath(argv[2]);
  if (!mesh.IsValid()) {
    std::fprintf(stderr, "no prim %s\n", argv[2]);
    return 1;
  }
  // REF "-": no reference animation; the skeleton's rest pose must leave the
  // mesh at its bind points (a self-consistent inline skeleton).
  const bool rest_mode = std::string(argv[3]) == "-";
  std::map<double, std::vector<float>> reference;
  if (!rest_mode) {
    // Two formats: "<frame> <count> <values...>" (.ref, recorded FBX reference)
    // and "<frame> <x y z ...>" (.txt, Blender-evaluated glTF reference).
    const std::string ref_path = argv[3];
    const bool counted =
        !(ref_path.size() > 4 && ref_path.compare(ref_path.size() - 4, 4, ".txt") == 0);
    std::ifstream f(ref_path);
    std::string line;
    while (std::getline(f, line)) {
      std::istringstream ls(line);
      double frame = 0;
      if (!(ls >> frame)) continue;
      std::vector<float>& v = reference[frame];
      if (!counted) {
        for (float x; ls >> x;) v.push_back(x);
        continue;
      }
      size_t count = 0;
      if (!(ls >> count)) continue;
      v.resize(count);
      for (size_t i = 0; i < count; ++i) ls >> v[i];
      if (!ls) {
        std::fprintf(stderr, "bad reference line for frame %g\n", frame);
        return 1;
      }
    }
    if (reference.empty()) {
      std::fprintf(stderr, "cannot read reference %s\n", argv[3]);
      return 1;
    }
  }
  int fails = 0;
  for (int a = 5; a < argc; ++a) {
    const double frame = std::atof(argv[a]);
    lightusd::tydra::ValueArrayRead<float> points;
    if (!lightusd::tydra::ReadFloatArray(mesh, "points", frame, &points)) {
      std::fprintf(stderr, "no points\n");
      return 1;
    }
    std::vector<float> got;
    if (!Deform(stage, mesh, frame, points, &got, &err) || got.empty()) {
      std::fprintf(stderr, "LightUSD skinning failed: %s\n", err.c_str());
      return 1;
    }
    std::vector<float> want;
    if (rest_mode) {
      want.assign(points.begin(), points.end());
    } else {
      auto it = reference.find(frame);
      if (it == reference.end()) {
        std::fprintf(stderr, "no reference for frame %g\n", frame);
        return 1;
      }
      want = it->second;
    }
    if (std::getenv("SKIN_COMPARE_DEBUG"))
      for (size_t i = 0; i < 4 * 3 && i + 2 < got.size(); i += 3)
        std::printf("  [%zu] lightusd (%g %g %g) reference (%g %g %g) bind (%g %g %g)\n", i / 3, got[i],
                    got[i + 1], got[i + 2], want[i], want[i + 1], want[i + 2], points[i],
                    points[i + 1], points[i + 2]);
    const double d = std::max(MaxNearest(got, want), MaxNearest(want, got));
    // point counts may differ (the OBJ import may split vertices per face)
    const bool ok = d <= tol;
    std::printf("%s frame %g: %zu/%zu points, max distance %.2e\n", ok ? "ok  " : "FAIL", frame,
                got.size() / 3, want.size() / 3, d);
    fails += !ok;
  }
  return fails ? 1 : 0;
}
