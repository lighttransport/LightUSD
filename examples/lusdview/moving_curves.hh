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

// Threads beyond one per this many points gained nothing (measured at 1M points).
constexpr size_t kPosePointsPerThread = 131072;

// One strand, or neighbouring points of a Points carrier as balls (each stored
// twice: a segment without length).
struct MovingCurveRun {
  uint32_t carrier;  // index into MovingCurveLayout::carriers
  uint32_t first;    // element of the carrier's points
  uint32_t count;    // elements
  uint32_t curve;    // which curve of the carrier
  uint32_t at;       // first point in the packed array
};

// Constant while the scene lives; the positions are packed for every pose.
struct MovingCurveLayout {
  struct Carrier {
    uint32_t index;  // of DrawScene::points or curves
    uint32_t elements;
    bool balls;
  };
  std::vector<Carrier> carriers;
  std::vector<MovingCurveRun> runs;
  uint32_t pointCount{0};
  std::vector<uint32_t> startBits;  // one bit per point: the first of a strand
  std::vector<uint32_t> ranks;      // strands begun before every 512th point
  float box[6]{};                   // the poses it can hold without a new scene build
  uint32_t segmentCount{0};
  bool empty() const { return segmentCount == 0; }
};

bool SceneHasMovingCurves(const DrawScene& scene);

// Packs world positions and radii (4 floats per point, layout.pointCount points)
// of the pose in `scene`, and their bounds. Returns false when a value is not
// finite or the carriers are not those of the layout.
bool PackMovingPoints(const DrawScene& scene, const MovingCurveLayout& layout,
                      float* points, float bounds[6]);

// The layout and proxy mesh (DrawMeshCPU::movingSegments) of the current pose.
bool BuildMovingCurves(const DrawScene& scene, uint32_t purposeVisibleMask,
                       MovingCurveLayout* layout, DrawMeshCPU* proxy);

}  // namespace lusdview
