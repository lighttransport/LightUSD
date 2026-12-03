// SPDX-License-Identifier: Apache-2.0
//
/// @file affordance.hh
/// @brief Affordance annotations (grasp poses, handles, articulated-part roles) and their validation.
///
/// A prim carries one or more multi-apply `LusdAffordanceAPI:<name>` instances. Attributes live in the
/// `affordance:<name>:` namespace:
///   type             token   grasp | handle | push | open | press | support   (required)
///   pose             matrix4d  frame in the prim's local space; +Z is the approach direction (toward the part), +X the
///                              closing axis of a parallel gripper, origin the grasp center
///   width            float   opening span along +X in meters (required for grasp)
///   approachDistance float   standoff along -Z the gripper starts from (default 0.1)
///   quality          float   0..1
///   joint            rel     the revolute / prismatic joint this affordance operates (required for open and press)
///   label            token   human readable name
/// The pose is stored in the prim's frame, so it follows the part. Nothing here is engine specific.
///
/// Validation rules (ids are stable): affordance.type, .pose, .width, .quality, .joint (structural, errors or warnings
/// as documented in doc/affordance.md) and, with geometry checks on, affordance.approach, .support and .span, which cast
/// rays against the stage with the sensor ray caster: the approach ray must reach the owning body (every type), a
/// support surface must face up, and for grasp / handle the span closing along +-X must match `width` within a
/// tolerance.
#pragma once

#include <string>
#include <vector>

namespace lightusd {
class Stage;

namespace tydra {

struct Affordance {
  std::string prim;  ///< prim path carrying the schema instance
  std::string name;  ///< instance name
  std::string type;
  double pose[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
  bool has_pose = false;
  double width = 0;
  bool has_width = false;
  double approach_distance = 0.1;
  double quality = -1;  ///< -1 = not authored
  std::string joint;
  std::string label;
  std::string owner_body;  ///< nearest rigid-body ancestor (or the prim itself), empty when none
};

struct AffordanceIssue {
  std::string rule;
  bool error = false;
  std::string path;
  std::string message;
};

struct AffordanceOptions {
  bool geometry = true;        ///< ray-cast checks (approach, span)
  double width_tolerance = 0.1;  ///< relative
  double time = 0;
};

struct AffordanceReport {
  std::vector<Affordance> affordances;
  std::vector<AffordanceIssue> issues;
  size_t errors = 0, warnings = 0;
};

/// Every affordance instance of the composed stage, in path order.
void ListAffordances(const Stage& stage, std::vector<Affordance>* out);

/// List and validate. Returns false (with *err) only when the stage cannot be read for casting.
bool ValidateAffordances(const Stage& stage, const AffordanceOptions& options, AffordanceReport* out, std::string* err);

/// Recover affordances from sites written by the MJCF exporter and imported again: MjcSiteAPI prims named
/// `aff_<type>__<name>`; the site transform is the pose, a radius above 1 mm is half the width. Joint, quality, approach
/// distance and label are not carried by a site.
void AffordancesFromSites(const Stage& stage, std::vector<Affordance>* out);

/// An override layer authoring the given affordances (prims must exist in the stage the layer is sublayered over).
std::string AffordancesToUsda(const std::vector<Affordance>& affordances);

}  // namespace tydra
}  // namespace lightusd
