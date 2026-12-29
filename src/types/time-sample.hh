// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "value.hh"

namespace lightusd {
/// Time sample interpolation mode
/// Note: This is distinct from primvar Interpolation (Constant, Vertex, etc.)
enum class TimeInterpolation : uint8_t {
  Held = 0,   // Step function - use value from previous keyframe
  Linear = 1  // Linear interpolation between keyframes
};

/// Result of time sample lookup/interpolation
struct SampleResult {
  Value value;
  bool success = false;
  bool interpolated = false;  // True if value was interpolated, false if exact match
  // The governing sample is an authored value BLOCK (`None`): the attribute
  // has no value at this time, and resolution must STOP (the block is a real
  // opinion — weaker defaults/fallbacks do not shine through).
  bool blocked = false;
};

}  // namespace lightusd
