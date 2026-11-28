// SPDX-License-Identifier: Apache-2.0
// Pure total scalar interpolation primitives.
#pragma once

namespace lightusd { namespace tydra { namespace kernel {

// Linear interpolation. Endpoint-exact by construction: t=0 -> a, t=1 -> b
// (up to ordinary float evaluation of `a * (1 - t) + b * t`).
inline float LerpScalar(float a, float b, float t) noexcept {
  return a * (1.0f - t) + b * t;
}

}}} // namespace lightusd::tydra::kernel
