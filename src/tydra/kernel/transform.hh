// SPDX-License-Identifier: Apache-2.0
// Pure row-major 4x4 transform math (USD row-vector convention used by Tydra).
#pragma once

namespace lightusd { namespace tydra { namespace kernel {

// All matrices are row-major `float[16]`; translation lives in m[12..14]
// (row 3), matching Matrix4 / USD's row-vector convention.
bool InvertMatrix4(const float in[16], float out[16]) noexcept;

float Determinant3x3(const float m[16]) noexcept;
bool HasNegativeDeterminant(const float m[16]) noexcept;

void TransformPoint(const float m[16], float x, float y, float z,
                    float out[3]) noexcept;

// Rotates/normalizes a direction; zero-length stays zero.
void TransformDirectionNormalize(const float m[16], float x, float y, float z,
                                 float out[3]) noexcept;

// out = a * b (row-major, row-vector convention).
void MultiplyMatrix4(const float a[16], const float b[16],
                     float out[16]) noexcept;

}}} // namespace lightusd::tydra::kernel
