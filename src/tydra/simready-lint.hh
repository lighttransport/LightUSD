// SPDX-License-Identifier: Apache-2.0
//
/// @file simready-lint.hh
/// @brief Sim-readiness linter for robot / articulated USD Physics assets.
///
/// Beyond schema validity (src/validation/*): is the composed stage something a
/// physics engine can run without surprises? The lint reads authored values only,
/// never simulates, and reports every finding under a stable `simready.*` rule id
/// with a severity and a prim path, plus a 0..100 score.
///
/// Rules (see doc/simready-lint.md for the rationale of each):
///   simready.stage.upAxis / .metersPerUnit / .kilogramsPerUnit   stage units declared
///   simready.scene.missing                                       bodies but no PhysicsScene
///   simready.body.noCollider                                     dynamic body without a collider
///   simready.mass.invalid / .missing / .density / .ratio         mass authored, plausible, balanced
///   simready.inertia.invalid / .missing                          positive definite, triangle inequality
///   simready.joint.bodies / .limits                              joint wiring and limits
///   simready.drive.gains / simready.control.none                 drives carry gains; something actuates
///   simready.articulation.root / .loop                           one root per tree, no kinematic loops
///   simready.collision.dynamicMesh / .heavyMesh / .scale         triangle meshes, their weight, round-shape scale
///   simready.collision.adjacent                                  overlapping jointed bodies are filtered
///   simready.material.default                                    colliders without a physics material
///   simready.affordance.invalid / .missing                       (check_affordances) annotation errors; light bodies without a grasp
#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace lightusd {
class Stage;

namespace tydra {

enum class LintSeverity { Error, Warning, Info };

const char* LintSeverityName(LintSeverity s);

struct SimReadyIssue {
  std::string rule;
  LintSeverity severity = LintSeverity::Warning;
  std::string path;
  std::string message;
};

struct SimReadyOptions {
  /// Mass / collider volume outside [min, max] kg/m^3 is reported (hollow links are legitimate, so keep it wide).
  double min_density = 5.0;
  double max_density = 30000.0;
  /// Mass ratio between two jointed bodies above this is reported (ill-conditioned articulation).
  double max_mass_ratio = 1000.0;
  /// Triangle count above which a collision mesh is reported.
  size_t max_collider_triangles = 5000;
  /// Report jointed bodies whose colliders overlap and are not filtered.
  bool check_adjacent_overlap = true;
  /// Validate affordance annotations (simready.affordance.invalid) and report light dynamic bodies that carry no grasp
  /// (simready.affordance.missing). Off by default: most assets are not annotated.
  bool check_affordances = false;
  /// Bodies at or below this authored mass (kg) are expected to be graspable.
  double max_graspable_mass = 2.0;
};

struct SimReadyReport {
  std::vector<SimReadyIssue> issues;
  size_t bodies = 0, joints = 0, colliders = 0, articulations = 0;
  size_t errors = 0, warnings = 0, infos = 0;
  /// 100 minus weighted findings, clamped to [0, 100]. Per rule: 20 per error (at most 40), 4 per warning (at most 12),
  /// 0.5 per info (at most 2), so one noisy rule cannot zero the score.
  int score = 100;
};

/// Lint a composed stage. Returns false (with *err) only when the stage cannot be read at all.
bool LintSimReady(const Stage& stage, const SimReadyOptions& options, SimReadyReport* out, std::string* err);

}  // namespace tydra
}  // namespace lightusd
