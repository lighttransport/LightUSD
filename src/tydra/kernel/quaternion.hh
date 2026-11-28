// SPDX-License-Identifier: Apache-2.0
// Pure quaternion primitives shared by DQS skinning and verification.
#pragma once

#include <cmath>

namespace lightusd { namespace tydra { namespace kernel {

inline double QuatDot4(const double a[4], const double b[4]) noexcept {
  return a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3];
}

// DQS pivot sign alignment: q and -q encode the same rotation, so flip q when
// it points away from the pivot's real quaternion.
inline bool QuatNeedsSignFlip(const double q[4], const double pivot[4]) noexcept {
  return QuatDot4(q, pivot) < 0.0;
}

// Hamilton product (w, x, y, z).
inline void QuatMul(const double a[4], const double b[4], double o[4]) noexcept {
  o[0] = a[0] * b[0] - a[1] * b[1] - a[2] * b[2] - a[3] * b[3];
  o[1] = a[0] * b[1] + a[1] * b[0] + a[2] * b[3] - a[3] * b[2];
  o[2] = a[0] * b[2] - a[1] * b[3] + a[2] * b[0] + a[3] * b[1];
  o[3] = a[0] * b[3] + a[1] * b[2] - a[2] * b[1] + a[3] * b[0];
}

inline void QuatConj(const double q[4], double o[4]) noexcept {
  o[0] = q[0]; o[1] = -q[1]; o[2] = -q[2]; o[3] = -q[3];
}

// Translation encoded in a dual quaternion: 2 * (dual * conj(real)).imaginary.
inline void DualQuatTranslation(const double real[4], const double dual[4],
                                double t[3]) noexcept {
  double c[4], p[4];
  QuatConj(real, c);
  QuatMul(dual, c, p);
  t[0] = 2.0 * p[1]; t[1] = 2.0 * p[2]; t[2] = 2.0 * p[3];
}

// Rotate point `p` by unit quaternion `q` (`q p q*`); q and -q agree.
inline void QuatRotate(const double q[4], const double p[3], double o[3]) noexcept {
  const double v[4] = {0.0, p[0], p[1], p[2]};
  const double conj[4] = {q[0], -q[1], -q[2], -q[3]};
  double t[4], r[4];
  QuatMul(q, v, t);
  QuatMul(t, conj, r);
  o[0] = r[1]; o[1] = r[2]; o[2] = r[3];
}

// Normalize to unit length. False for a zero/non-finite quaternion.
inline bool QuatNormalize(double q[4]) noexcept {
  const double n2 = QuatDot4(q, q);
  if (!(n2 > 0.0) || !std::isfinite(n2)) return false;
  const double inv = 1.0 / std::sqrt(n2);
  for (int i = 0; i < 4; ++i) q[i] *= inv;
  return true;
}

}}} // namespace lightusd::tydra::kernel
