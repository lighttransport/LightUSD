// SPDX-License-Identifier: Apache-2.0
//
/// @file sensor-cast.hh
/// @brief Ground-truth sensor casting: camera AOVs, LiDAR scans and MuJoCo-style rangefinders on the CPU.
///
/// The scene is every visible Mesh (triangles, in a BVH; points at the requested time, with UsdSkel skinning applied
/// but not blend shapes) and analytic Sphere / Cube / Cylinder / Capsule of the composed stage, with prims whose purpose is `guide` or `proxy` or whose visibility is `invisible` left out. Rays are
/// cast in world space; analytic shapes are intersected in their own space so non-uniform scale stays exact.
///
/// Camera AOVs (`Camera` prim looking down -Z with +Y up; perspective: pinhole, horizontal FOV from focalLength and
/// horizontalAperture; orthographic: parallel rays over a view horizontalAperture/10 scene units wide; the vertical
/// extent follows the image aspect; aperture offsets shift the view and an authored clippingRange limits z-depth):
/// z-depth, ray range, world normal (facing the ray), instance id (1-based, 0 = background),
/// semantic id (from `semantics:labels:*` token arrays, inherited from ancestors, 0 = unlabeled or background) and
/// affordance id (the prim, or its nearest ancestor, carrying `LusdAffordanceAPI` instances; 0 = none) and
/// optical flow in pixels between two sample times (prim motion, mesh deformation and skinning plus camera motion;
/// background pixels are reported as 0).
///
/// LiDAR: sensor frame x forward, y left, z up; rays from a list of elevation angles and an azimuth sweep.
/// Rangefinder: MuJoCo convention, the ray starts at the site and goes along its +Z, the result is the distance or -1.
/// Noise: seeded gaussian on the range, dropout, and a cutoff that clips the absolute value like `mjSensor` cutoff.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace lightusd {
class Stage;

namespace tydra {

struct SensorHit {
  bool hit = false;
  double t = 0;           ///< distance along the (normalized) ray
  double point[3] = {0, 0, 0};
  double normal[3] = {0, 0, 0};  ///< unit, facing the ray origin
  int object = -1;
  int triangle = -1;     ///< mesh hits: triangle index and barycentric coordinates of the 2nd and 3rd vertex
  double u = 0, v = 0;
};

struct SensorObject {
  std::string path;
  std::string semantic;  ///< empty when unlabeled
  int semantic_id = 0;   ///< 1-based index into SensorScene::labels, 0 = unlabeled
  int affordance_id = 0; ///< 1-based index into SensorScene::affordance_prims: nearest prim (self or ancestor) with LusdAffordanceAPI
  int kind = 0;          ///< 0 mesh, 1 sphere, 2 cube, 3 cylinder, 4 capsule
  double world[16], inverse[16];
  double radius = 0, height = 0, size = 0;
  int axis = 2;
};

class SensorScene {
 public:
  /// Build from a composed stage at a time code. Returns false (with *err) when nothing castable is found.
  static bool Build(const Stage& stage, double time, SensorScene* out, std::string* err);

  /// Nearest hit with t in (tmin, tmax]. `dir` need not be normalized.
  bool Cast(const double origin[3], const double dir[3], double tmin, double tmax, SensorHit* hit) const;

  std::vector<SensorObject> objects;
  std::vector<std::string> labels;  ///< distinct semantic labels, id = index + 1
  std::vector<std::string> affordance_prims;  ///< distinct prims carrying affordances, id = index + 1
  size_t triangles() const { return tri_.size() / 9; }
  /// World position of a barycentric point of a triangle (see SensorHit).
  bool TrianglePoint(int triangle, double u, double v, double out[3]) const;
  /// Same triangles in the same order, belonging to the same objects (a prerequisite for optical flow).
  bool SameTopology(const SensorScene& other) const;

 private:
  struct Node {
    double lo[3], hi[3];
    int left = -1, right = -1;  // children, or first/count for leaves
    int first = 0, count = 0;
  };
  std::vector<double> tri_;       // 9 doubles per triangle (world space)
  std::vector<int> tri_object_;
  std::vector<int> order_;        // triangle order referenced by leaves
  std::vector<Node> nodes_;
  int BuildNode(std::vector<int>* ids, size_t a, size_t b);
};

struct SensorNoise {
  double sigma = 0;     ///< gaussian standard deviation added to the range
  double dropout = 0;   ///< probability of a missing return
  double cutoff = 0;    ///< > 0 clips the absolute value
  uint64_t seed = 0;
};

/// Apply noise to a range. `index` keys the draw so the result does not depend on call order. A negative input (no
/// hit) stays negative. Returns false for a dropped return.
bool ApplySensorNoise(const SensorNoise& noise, uint64_t index, double* range);

struct CameraImages {
  int width = 0, height = 0;
  std::vector<float> depth;      ///< z-depth, 0 where nothing was hit
  std::vector<float> range;      ///< distance along the ray, 0 where nothing was hit
  std::vector<float> normal;     ///< 3 per pixel, world space, 0 where nothing was hit
  std::vector<uint32_t> instance;
  std::vector<uint32_t> semantic;
  std::vector<uint32_t> affordance;           ///< id of the nearest affordance-carrying prim (see affordance_paths), 0 = none
  std::vector<std::string> affordance_paths;  ///< id = index + 1
  std::vector<float> flow;       ///< 2 per pixel (dx, dy) in pixels, only when a second time was given
};

struct CameraOptions {
  int width = 320, height = 240;
  double time = 0;
  bool with_flow = false;
  double time1 = 0;  ///< second time for optical flow
};

bool RenderCameraImages(const Stage& stage, const std::string& camera_path, const CameraOptions& options, CameraImages* out,
                        std::vector<std::string>* instance_paths, std::vector<std::string>* labels, std::string* err);

struct LidarSpec {
  std::vector<double> elevations_deg;  ///< one ring per entry
  double azimuth_min_deg = -180, azimuth_max_deg = 180;
  int azimuth_count = 360;
  double range_min = 0.05, range_max = 100;
  SensorNoise noise;
};

struct LidarPoint {
  float xyz[3];       ///< sensor frame
  float range;
  float intensity;    ///< cosine of the incidence angle
  int ring, column;
  int object;
};

bool LidarScan(const Stage& stage, const std::string& sensor_path, const LidarSpec& spec, double time, std::vector<LidarPoint>* points,
               std::vector<std::string>* object_paths, std::string* err);

/// World matrix (row-vector convention) of a prim at a time.
bool SensorFrame(const Stage& stage, const std::string& path, double time, double matrix16[16], std::string* err);

/// MuJoCo-style rangefinder: from the frame's origin along its +Z. Distance, or -1 for no hit; `cutoff` > 0 clips.
double RangefinderCast(const SensorScene& scene, const double frame16[16], double cutoff);

}  // namespace tydra
}  // namespace lightusd
