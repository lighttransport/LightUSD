// SPDX-License-Identifier: Apache-2.0
#include "primvar.hh"

#include <limits>

namespace lightusd { namespace tydra { namespace kernel {

PrimvarInterpolation ParsePrimvarInterpolation(const std::string& token) noexcept {
  if (token == "constant") return PrimvarInterpolation::Constant;
  if (token == "uniform") return PrimvarInterpolation::Uniform;
  if (token == "faceVarying") return PrimvarInterpolation::FaceVarying;
  if (token == "varying") return PrimvarInterpolation::Varying;
  return PrimvarInterpolation::Vertex;
}

PrimvarInterpolation ResolvePrimvarInterpolation(
    bool interpolation_authored, const std::string& token, size_t element_count,
    const PrimvarDomains& domains) noexcept {
  if (!interpolation_authored && element_count > 1) {
    if (element_count == domains.points) return PrimvarInterpolation::Vertex;
    if (element_count == domains.corners) return PrimvarInterpolation::FaceVarying;
    if (element_count == domains.faces) return PrimvarInterpolation::Uniform;
  }
  return ParsePrimvarInterpolation(token);
}

size_t ExpectedPrimvarElementCount(PrimvarInterpolation interp,
                                   const PrimvarDomains& domains) noexcept {
  switch (interp) {
    case PrimvarInterpolation::Constant: return kPrimvarConstantElements;
    case PrimvarInterpolation::Uniform: return domains.faces;
    case PrimvarInterpolation::FaceVarying: return domains.corners;
    case PrimvarInterpolation::Vertex:
    case PrimvarInterpolation::Varying:
    default: return domains.points;
  }
}

bool ValidatePrimvarElementCount(size_t element_count,
                                 PrimvarInterpolation interp,
                                 const PrimvarDomains& domains) noexcept {
  return element_count == ExpectedPrimvarElementCount(interp, domains);
}

bool ExpandIndexedPrimvar(const float* data, size_t data_count, size_t stride,
                          const int32_t* indices, size_t index_count,
                          std::vector<float>* out) {
  if (!out) return false;
  out->clear();
  if (!data && data_count != 0) return false;
  if (!indices && index_count != 0) return false;
  if (stride == 0) return false;
  if (data_count % stride != 0) return false;
  const size_t elems = data_count / stride;
  if (index_count > (std::numeric_limits<size_t>::max)() / stride) return false;
  for (size_t i = 0; i < index_count; ++i) {
    const int32_t raw = indices[i];
    if (raw < 0 || static_cast<size_t>(raw) >= elems) { out->clear(); return false; }
  }
  out->reserve(index_count * stride);
  for (size_t i = 0; i < index_count; ++i) {
    const float* src = data + static_cast<size_t>(indices[i]) * stride;
    out->insert(out->end(), src, src + stride);
  }
  return true;
}

}}} // namespace lightusd::tydra::kernel
