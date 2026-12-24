// SPDX-License-Identifier: Apache-2.0
// lusdview --moving-curves: Points and round BasisCurves whose positions are
// time samples, traced as balls and round segments over a tree that the CUDA
// tracer rebuilds on the GPU for every pose (LightRT lightrt_c_cuda_curves_*.h).
//
// All such carriers of a scene share one tree. A curve is a strand of points,
// a point is a strand of two equal points (a segment without length: a ball).
// The scene builder sees one proxy mesh with a placeholder triangle per carrier,
// which carries colour, opacity and material, and one box around everything.
#pragma once

#include <cstdint>
#include <limits>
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
  bool still{false};  // no other pose will come
  // One per carrier: colour, opacity and material of its segments from
  // firstSegment on are those of the proxy's triangle with the record's number.
  // Colours that vary are in `colors` (4 half floats per point), at colorOffset
  // + the packed point; kOneColor: they do not.
  struct Record {
    uint32_t firstSegment;
    int32_t colorOffset;
  };
  static constexpr int32_t kOneColor = std::numeric_limits<int32_t>::min();
  std::vector<Record> records;
  std::vector<uint16_t> colors;
  bool empty() const { return segmentCount == 0; }
};

// How the scalars of the curves show (CurveScalars). Only launch parameters: a
// change takes effect in the next frame, with the same trees.
struct CurveDisplay {
  int colormap{0};
  bool haveRange{false};  // else the range of the data
  float range[2]{0.0f, 1.0f};
  bool clip{false};  // show what lies within clipRange
  float clipRange[2]{0.0f, 1.0f};
  float trail{0.0f};  // > 0: show values from (time code - trail) to the time code
  bool operator==(const CurveDisplay& o) const {
    return colormap == o.colormap && haveRange == o.haveRange && range[0] == o.range[0] &&
           range[1] == o.range[1] && clip == o.clip && clipRange[0] == o.clipRange[0] &&
           clipRange[1] == o.clipRange[1] && trail == o.trail;
  }
};
constexpr int kCurveColormaps = 5;
extern const char* const kCurveColormapNames[kCurveColormaps];
constexpr int kCurveColormapSize = 256;
// Linear rgb and a padding float for each entry.
void FillCurveColormap(int colormap, float* rgbx);

// One value per packed point; empty when no carrier has any. NaN: no data
// (grey, and hidden by a clip). Infinity: the carrier has no values at all and
// keeps its colour, unclipped. range: of the finite values.
void PackCurveScalars(const DrawScene& scene, const MovingCurveLayout& layout, bool clip,
                      std::vector<float>* values, float range[2]);

// Whether anything moves (still carriers do not).
bool SceneHasMovingCurves(const DrawScene& scene);

// Packs world positions and radii (4 floats per point, layout.pointCount points)
// of the pose in `scene`, and their bounds. Returns false when a value is not
// finite or the carriers are not those of the layout.
bool PackMovingPoints(const DrawScene& scene, const MovingCurveLayout& layout,
                      float* points, float bounds[6]);

// --curve-lod: curves that do not move, whole, in host memory. The GPU gets
// strands with fewer points, chosen for a view.
struct CurveSource {
  MovingCurveLayout layout;    // with its colors
  std::vector<float> points;   // 4 per point: position, radius
  std::vector<float> values[2];  // PackCurveScalars: colour, clip
  float bounds[6]{};
};
// How far the surface of a strand may move: at distance d from the eye by
// base + perDistance * max(d - margin, 0). As long as the eye stays within
// `margin` of `eye`, that is at most base + perDistance * d there too.
struct CurveView {
  float eye[3]{};
  float base{0.0f}, perDistance{0.0f}, margin{0.0f};
  float valueStep[2]{};  // and the values between the points
  // Round positions and radii to powers of two as far below that limit as makes
  // no difference: the driver compresses such swept spheres better.
  bool grid{true};
};
// The strands of `full` with the points left out that `view` does not need.
// Balls all stay. Records keep their numbers.
void SimplifyCurves(const CurveSource& full, const CurveView& view, CurveSource* out);

// The layout and proxy mesh (DrawMeshCPU::movingSegments) of the current pose.
bool BuildMovingCurves(const DrawScene& scene, uint32_t purposeVisibleMask,
                       MovingCurveLayout* layout, DrawMeshCPU* proxy);

}  // namespace lusdview
