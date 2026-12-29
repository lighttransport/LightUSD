// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <cstdint>
#include <string>

namespace lightusd::tydra {
enum class ConversionDisposition : uint8_t {
  PreservedUnsupported,
  Approximated,
  Failed
};

struct ConversionDiagnostic {
  ConversionDisposition disposition = ConversionDisposition::Failed;
  std::string prim_path;
  std::string message;
};

}  // namespace lightusd::tydra
