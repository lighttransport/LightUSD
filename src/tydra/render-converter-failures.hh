// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "core/operation-failures.hh"
#include "operation-status.hh"
#include <string>

namespace lightusd::tydra {

// Check after workers join, before accepting a partial scene or committing
// streamed geometry. A rejected Crate charge also causes a decode failure.
inline bool ConversionFailed(const OperationFailures& failures,
                             OperationStatus& status, std::string& error) {
  if (failures.Has(OperationFailures::CrateBudget)) {
    status = OperationStatus::ResourceLimit;
    error = "USDC allocation budget exceeded while decoding a lazy array";
  } else if (failures.Has(OperationFailures::Allocation)) {
    status = OperationStatus::ResourceLimit;
    error = "render conversion exceeded its memory limit or failed to allocate geometry";
  } else if (failures.Has(OperationFailures::Decode)) {
    status = OperationStatus::InvalidData;
    error = "failed to decode a lazy array during render conversion";
  } else {
    return false;
  }
  return true;
}

}  // namespace lightusd::tydra
