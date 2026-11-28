// SPDX-License-Identifier: Apache-2.0
// Pure total primvar domain/interpolation + indexed expansion.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace lightusd { namespace tydra { namespace kernel {

enum class PrimvarInterpolation { Constant, Uniform, FaceVarying, Vertex, Varying };

struct PrimvarDomains {
  size_t points = 0;
  size_t faces = 0;
  size_t corners = 0;
};

constexpr size_t kPrimvarConstantElements = 1;

PrimvarInterpolation ParsePrimvarInterpolation(const std::string& token) noexcept;

// USD authored interpolation wins; unauthored arrays sized per-domain infer
// Vertex/FaceVarying/Uniform, otherwise the historical token default (Vertex).
PrimvarInterpolation ResolvePrimvarInterpolation(
    bool interpolation_authored, const std::string& token, size_t element_count,
    const PrimvarDomains& domains) noexcept;

size_t ExpectedPrimvarElementCount(PrimvarInterpolation interp,
                                   const PrimvarDomains& domains) noexcept;

bool ValidatePrimvarElementCount(size_t element_count,
                                 PrimvarInterpolation interp,
                                 const PrimvarDomains& domains) noexcept;

// Expand indexed -> direct: out[k*stride + c] = data[idx[k]*stride + c].
// Total: false on null/zero stride/out-of-range index/overflow; out is cleared.
bool ExpandIndexedPrimvar(const float* data, size_t data_count, size_t stride,
                          const int32_t* indices, size_t index_count,
                          std::vector<float>* out);

}}} // namespace lightusd::tydra::kernel
