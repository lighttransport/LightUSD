// SPDX-License-Identifier: Apache-2.0
//
/// @file domain-randomize.hh
/// @brief Seeded domain randomization of physics parameters as override sublayers.
///
/// Reads the authored values of a composed stage (rigid body / shape mass and inertia, physics material friction and
/// restitution, drive stiffness and damping, scene gravity) and, for each requested sample, draws a multiplicative
/// factor per parameter and emits a compact `over` layer that sublayers on top of the asset.
///
/// Deterministic: every factor is a hash of (seed, sample index, prim path, parameter group), so the same spec gives
/// the same layers on any platform and adding or removing an unrelated prim does not change the draws of the others.
/// Values that are not authored on the base stage are never invented (nothing to scale), and a zero stays zero.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace lightusd {
class Stage;

namespace tydra {

/// Multiplicative range [lo, hi] applied to the authored value; `enabled` false leaves the parameter alone.
struct RandomizeRange {
  bool enabled = false;
  double lo = 1.0;
  double hi = 1.0;
  /// Draw uniformly in log space (use for ranges spanning an order of magnitude).
  bool log_uniform = false;
};

struct RandomizeSpec {
  uint64_t seed = 0;
  size_t count = 1;
  /// physics:mass, physics:density and the authored inertia of a body share one factor, so the body stays consistent.
  RandomizeRange mass;
  /// physics:dynamicFriction and physics:staticFriction of one material share a factor (static >= dynamic is kept).
  RandomizeRange friction;
  /// physics:restitution, clamped to [0, 1].
  RandomizeRange restitution;
  /// drive:<axis>:physics:damping / stiffness (and maxForce when `force` is set) of every PhysicsDriveAPI instance.
  RandomizeRange damping;
  RandomizeRange stiffness;
  RandomizeRange force;
  /// physics:gravityMagnitude of every PhysicsScene.
  RandomizeRange gravity;
  /// `inputs:intensity` of every light.
  RandomizeRange light;
  /// Constant `inputs:diffuseColor` of every UsdPreviewSurface-style Shader, one independent factor per channel,
  /// clamped to [0, 1] (appearance / texture tint randomization; textured inputs are left alone).
  RandomizeRange color;
  /// Candidate asset paths for base-color textures: each sample picks one for every image node feeding a
  /// `diffuseColor` / `baseColor` / `base_color` input. Written into the override layer verbatim, so relative paths
  /// resolve against that layer. Other maps (normal, roughness, ...) are left alone.
  std::vector<std::string> textures;
};

/// One randomized scalar: the prim, the attribute and the value authored in the base stage.
struct RandomizedParameter {
  std::string path;
  std::string attribute;  ///< a color channel is listed as `inputs:diffuseColor.r`, `.g`, `.b`
  std::string group;  ///< "mass", "friction", "restitution", "damping", "stiffness", "force", "gravity", "light", "color", "texture"
  double base = 0;    ///< a texture column holds the index into RandomizeSpec::textures; its base is -1 (the authored file)
};

struct RandomizeResult {
  /// One column per randomized scalar, in a stable order (sorted by prim path, then attribute).
  std::vector<RandomizedParameter> parameters;
  /// values[sample][column]: the absolute value written for that sample.
  std::vector<std::vector<double>> values;
  /// One override layer (usda text) per sample.
  std::vector<std::string> layers;
  std::vector<std::string> warnings;
};

/// Returns false (with *err) when the spec is invalid or the stage cannot be read.
bool RandomizePhysics(const Stage& stage, const RandomizeSpec& spec, RandomizeResult* out, std::string* err);

}  // namespace tydra
}  // namespace lightusd
