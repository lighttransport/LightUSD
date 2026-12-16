// SPDX-License-Identifier: Apache-2.0
//
/// @file mass-properties.hh
/// @brief Mass, center of mass and inertia of rigid bodies from their collider shapes.
///
/// Fills the gaps the sim-readiness lint reports (`simready.mass.missing`, `simready.inertia.missing`): for every
/// PhysicsRigidBodyAPI body it integrates the collider shapes (sphere, cube, capsule, cylinder analytically; closed
/// meshes by exact polyhedron integration), combines them with the parallel-axis theorem, diagonalizes the inertia
/// tensor and returns `physics:mass`, `physics:centerOfMass`, `physics:diagonalInertia` and `physics:principalAxes`.
///
/// Density per shape: authored `physics:mass` on the shape (density = mass / volume), else authored
/// `physics:density` on the shape (0 means the shape contributes nothing, as the MJCF importer authors it), else
/// `physics:density` on the body, else the default.
///
/// Following UsdPhysics 26.11, a collider with `physics:collisionEnabled = false` carries no mass, and a body with
/// `physics:rigidBodyEnabled = false` gets no mass properties: its colliders belong to the nearest enabled body above. Values already authored on the body are kept unless `overwrite`;
/// an authored mass without inertia keeps the mass and distributes it over the shapes.
#pragma once

#include <string>
#include <vector>

namespace lightusd {
class Stage;

namespace tydra {

struct MassPropertiesOptions {
  double default_density = 1000.0;  // kg/m^3
  bool overwrite = false;           // recompute bodies that already have mass and inertia
  /// Count every shape under the body, not only enabled PhysicsCollisionAPI colliders (MuJoCo computes inertia from
  /// all geoms). A disabled collider's own mass and density are still ignored.
  bool all_shapes = false;
};

struct BodyMassProperties {
  std::string path;
  std::string name;  // displayName when present, else the prim name
  double mass = 0, volume = 0;
  double com[3] = {0, 0, 0};
  double diagonal_inertia[3] = {0, 0, 0};
  double principal_axes[4] = {1, 0, 0, 0};  // w, x, y, z
  /// Which attributes the override layer writes.
  bool write_mass = false, write_com = false, write_inertia = false;
  size_t shapes = 0;
  /// A mesh is not watertight: its volume integral depends on the reference point, so the values are approximate.
  bool approximate = false;
};

struct MassPropertiesResult {
  std::vector<BodyMassProperties> bodies;
  std::vector<std::string> warnings;
};

bool ComputeMassProperties(const Stage& stage, const MassPropertiesOptions& options, MassPropertiesResult* out,
                           std::string* err);

/// An override layer (`over` prims) that authors the computed attributes, to be sublayered over the asset.
std::string MassPropertiesToUsda(const MassPropertiesResult& result);

}  // namespace tydra
}  // namespace lightusd
