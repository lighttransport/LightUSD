// SPDX-License-Identifier: Apache-2.0
#include "transform.hh"

#include <cmath>

namespace lightusd { namespace tydra { namespace kernel {

bool InvertMatrix4(const float in[16], float out[16]) noexcept {
  if (!in || !out) return false;
  float a[4][8];
  for (int i = 0; i < 4; ++i) {
    for (int j = 0; j < 4; ++j) a[i][j] = in[i * 4 + j];
    for (int j = 0; j < 4; ++j) a[i][4 + j] = (i == j) ? 1.0f : 0.0f;
  }
  for (int col = 0; col < 4; ++col) {
    int piv = col;
    float best = std::fabs(a[col][col]);
    for (int r = col + 1; r < 4; ++r) {
      const float v = std::fabs(a[r][col]);
      if (v > best) { best = v; piv = r; }
    }
    if (best == 0.0f) return false;
    if (piv != col) {
      for (int j = 0; j < 8; ++j) { const float t = a[col][j]; a[col][j] = a[piv][j]; a[piv][j] = t; }
    }
    const float inv = 1.0f / a[col][col];
    for (int j = 0; j < 8; ++j) a[col][j] *= inv;
    for (int r = 0; r < 4; ++r) {
      if (r == col) continue;
      const float f = a[r][col];
      if (f == 0.0f) continue;
      for (int j = 0; j < 8; ++j) a[r][j] -= f * a[col][j];
    }
  }
  for (int i = 0; i < 4; ++i)
    for (int j = 0; j < 4; ++j) out[i * 4 + j] = a[i][4 + j];
  return true;
}

float Determinant3x3(const float m[16]) noexcept {
  if (!m) return 0.0f;
  return m[0] * (m[5] * m[10] - m[9] * m[6]) -
         m[1] * (m[4] * m[10] - m[8] * m[6]) +
         m[2] * (m[4] * m[9] - m[8] * m[5]);
}

bool HasNegativeDeterminant(const float m[16]) noexcept {
  return Determinant3x3(m) < 0.0f;
}

void TransformPoint(const float m[16], float x, float y, float z,
                    float out[3]) noexcept {
  if (!m || !out) return;
  out[0] = x * m[0] + y * m[4] + z * m[8] + m[12];
  out[1] = x * m[1] + y * m[5] + z * m[9] + m[13];
  out[2] = x * m[2] + y * m[6] + z * m[10] + m[14];
}

void TransformDirectionNormalize(const float m[16], float x, float y, float z,
                                 float out[3]) noexcept {
  if (!m || !out) return;
  float dx = x * m[0] + y * m[4] + z * m[8];
  float dy = x * m[1] + y * m[5] + z * m[9];
  float dz = x * m[2] + y * m[6] + z * m[10];
  const float len = std::sqrt(dx * dx + dy * dy + dz * dz);
  if (len > 1.0e-8f) { dx /= len; dy /= len; dz /= len; }
  out[0] = dx; out[1] = dy; out[2] = dz;
}

void MultiplyMatrix4(const float a[16], const float b[16],
                     float out[16]) noexcept {
  if (!a || !b || !out) return;
  float r[16];
  for (int i = 0; i < 4; ++i) {
    for (int j = 0; j < 4; ++j) {
      r[i * 4 + j] = a[i * 4 + 0] * b[0 * 4 + j] +
                     a[i * 4 + 1] * b[1 * 4 + j] +
                     a[i * 4 + 2] * b[2 * 4 + j] +
                     a[i * 4 + 3] * b[3 * 4 + j];
    }
  }
  for (int i = 0; i < 16; ++i) out[i] = r[i];
}

}}} // namespace lightusd::tydra::kernel
