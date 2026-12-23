// SPDX-License-Identifier: Apache-2.0
// lusdview --moving-curves: Points and round BasisCurves whose positions are
// time samples, traced as balls and round segments over a tree that the CUDA
// tracer rebuilds on the GPU for every pose (LightRT lightrt_c_cuda_curves_*.h).
//
// All such carriers of a scene share one tree. A curve is a strand of points,
// a point is a strand of two equal points (a segment without length: a ball).
// The scene builder sees one proxy mesh with a placeholder triangle per segment,
// which carries colour, opacity and material, and one box around everything.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "render-material/gpu_scene.hh"

namespace lusdview {

// Constant while the scene lives; the positions are packed for every pose.
struct MovingCurveLayout {
  uint32_t pointCount{0};
  std::vector<uint32_t> startBits;  // one bit per point: the first of a strand
  std::vector<uint32_t> ranks;      // strands begun before every 512th point
  float box[6]{};                   // the poses it can hold without a new scene build
  uint32_t segmentCount{0};
  bool empty() const { return segmentCount == 0; }
};

bool SceneHasMovingCurves(const DrawScene& scene);

// World positions and radii (4 floats per point) of the visible moving carriers,
// and their bounds. Returns false when there are none, a value is not finite or
// the strands are not those of `expected`.
bool PackMovingPoints(const DrawScene& scene, uint32_t purposeVisibleMask,
                      std::vector<float>* points, float bounds[6],
                      const MovingCurveLayout* expected = nullptr);

// The layout and proxy mesh (DrawMeshCPU::movingSegments) of the current pose.
bool BuildMovingCurves(const DrawScene& scene, uint32_t purposeVisibleMask,
                       MovingCurveLayout* layout, DrawMeshCPU* proxy);

}  // namespace lusdview
