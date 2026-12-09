// SPDX-License-Identifier: Apache-2.0
//
/// @file episode.hh
/// @brief Episode / trajectory playback: a rollout table written as USD time samples over a robot stage.
///
/// Input is a CSV table (`time` in seconds, then one column per channel), the shape that qpos/ctrl arrays from MuJoCo,
/// LeRobot or HDF5 exports reduce to. Channels name prims of the composed stage (the prim name when unique, or the full
/// path):
///
///   `NAME`            joint position of a revolute / prismatic joint -> `state:angular|linear:physics:position`
///                     (PhysicsJointStateAPI; revolute values are converted from radians to degrees unless
///                     `angles_in_degrees`)
///   `target:NAME`     drive target -> `drive:angular|linear:physics:targetPosition` (PhysicsDriveAPI)
///   `NAME.tx|ty|tz`   position of a rigid body (floating base) -> `xformOp:translate`
///   `NAME.qw|qx|qy|qz` orientation of a rigid body -> `xformOp:orient`
///
/// The result is an override layer to sublayer over the asset. Time codes are `seconds * fps`, with `timeCodesPerSecond`
/// and the start/end time codes in the layer metadata, so a player plays it at real speed. USD rescales sublayer time to the root layer's timeCodesPerSecond, so give the
/// root layer (or stage) the same `timeCodesPerSecond` as the episode.
/// A body that gets pose channels has its `xformOpOrder` replaced by [translate, orient] (its authored transform ops are
/// dropped by the override).
#pragma once

#include <string>
#include <vector>

namespace lightusd {
class Stage;

namespace tydra {

struct EpisodeOptions {
  double fps = 30.0;
  bool angles_in_degrees = false;  ///< CSV revolute values are degrees already
};

struct EpisodeResult {
  std::string layer;
  size_t frames = 0;
  size_t channels = 0;
  double start_time_code = 0, end_time_code = 0;
  std::vector<std::string> warnings;
};

bool BuildEpisodeLayer(const Stage& stage, const std::string& csv, const EpisodeOptions& options, EpisodeResult* out, std::string* err);

}  // namespace tydra
}  // namespace lightusd
