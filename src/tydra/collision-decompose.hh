// SPDX-License-Identifier: Apache-2.0
//
/// @file collision-decompose.hh
/// @brief Approximate convex decomposition of mesh colliders, written as sidecar convex-part meshes.
///
/// Most robot meshes arrive with a single convex-hull collider, which fills in every concavity (a mug becomes a
/// solid, a gripper's inner face disappears). For each PhysicsCollisionAPI Mesh this pass cuts the mesh with planes
/// until every part's convex hull hugs the part's own surface, then emits one convex Mesh child per part.
///
/// Concavity of a part = the largest distance from its convex hull surface to the part's surface, divided by the
/// bounding-box diagonal of the whole mesh. Hull faces that lie on a cut plane are ignored (they are the cut, not the
/// shape). The part with the worst concavity is split first, at the median of its triangles along its longest
/// axis, until every part is under the threshold or `max_parts` is reached. Parts overlap by design. Each hull is built
/// from a bounded set of extreme points, refined until every vertex of the part is within 2e-4 of the mesh diagonal of it; when about 1000 points are not
/// enough (large smooth surfaces) the hull is grown about its centroid (at most 5%) to cover the rest.
#pragma once

#include <string>
#include <vector>

namespace lightusd {
class Stage;

namespace tydra {

struct DecomposeOptions {
  double concavity = 0.02;     ///< stop splitting when hull-to-surface distance / bbox diagonal is below this
  size_t max_parts = 16;       ///< per mesh
  size_t min_triangles = 8;    ///< a part with fewer triangles is not split further
  /// Also process meshes whose `physics:approximation` is `convexHull` (the importers' default); otherwise only meshes
  /// with `convexDecomposition` or no approximation are processed.
  bool include_hull = false;
};

struct ConvexPart {
  std::vector<float> points;     ///< xyz per vertex, in the mesh's local space
  std::vector<int> triangles;    ///< 3 indices per face, outward counter-clockwise
  double volume = 0;
  double concavity = 0;
};

struct MeshDecomposition {
  std::string path;
  size_t input_triangles = 0;
  double hull_concavity = 0;     ///< concavity of the single convex hull of the whole mesh
  double final_concavity = 0;    ///< worst concavity among the parts
  double hull_volume = 0;        ///< volume of the single hull
  std::vector<ConvexPart> parts;
};

struct DecomposeResult {
  std::vector<MeshDecomposition> meshes;
  std::vector<std::string> warnings;
};

/// Decompose one triangle soup (3 floats per point, polygon faces allowed). Exposed for tests and bindings.
bool DecomposeMesh(const std::vector<float>& points, const std::vector<int>& face_counts, const std::vector<int>& face_indices,
                   const DecomposeOptions& options, MeshDecomposition* out, std::string* err);

bool DecomposeColliders(const Stage& stage, const DecomposeOptions& options, DecomposeResult* out, std::string* err);

/// An override layer: a mesh with several parts gets `physics:collisionEnabled = false` plus one convexHull Mesh child
/// per part (hidden with purpose "guide"); a mesh that is already convex gets `physics:approximation = "convexHull"`.
std::string DecompositionToUsda(const DecomposeResult& result);

}  // namespace tydra
}  // namespace lightusd
