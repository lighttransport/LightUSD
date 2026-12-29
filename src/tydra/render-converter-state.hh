// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "render-converter-config.hh"
#include "render-data-diagnostics.hh"
#if defined(LIGHTUSD_ENABLE_THREAD)
#include "tsa-mutex.hh"
#endif

namespace lightusd {
namespace tydra {

#if defined(LIGHTUSD_ENABLE_THREAD)
using ConverterStateMutex = ::lightusd::Mutex;
using ConverterStateLock = ::lightusd::MutexLockGuard;
#else
// The converter is fully serial when threading is disabled. Keep its state
// lock ABI-free in that configuration so no mutex/thread implementation is
// pulled into single-threaded or WASM builds.
struct ConverterStateMutex {};
struct ConverterStateLock {
  explicit ConverterStateLock(ConverterStateMutex&) {}
};
#endif

// Shared by all phases of a conversion, including parallel workers.
class ConversionState {
 protected:
  explicit ConversionState(const ConverterConfig& config) : config_(config) {}
  /// Cumulative per-operation memory guard for expensive phases. Chunked
  /// geometry has an additional exact per-conversion allocation budget.
  bool BudgetWouldExceed(size_t estimate, const char* phase);
  /// True when `bytes` of memory that is freed again before returning does not
  /// fit next to the accounted bytes. Neither charges nor latches the budget.
  bool ScratchWouldExceed(size_t bytes);
  /// max_resident_bytes, tightened by max_in_flight_bytes when that is set.
  size_t OperationByteLimit() const;
  void ResetOperationState();
  size_t budget_accounted_bytes_ = 0;
  bool budget_exceeded_ = false;

  ConverterConfig config_;
  std::string last_error_;
  std::vector<std::string> warnings_;
  std::vector<ConversionDiagnostic> conversion_diagnostics_;
  // Guards last_error_, warnings_ and the BudgetWouldExceed bookkeeping
  // (budget_*_ below) for the parallel per-record conversion phases (meshes
  // today; see the mesh-conversion loop in Convert()). No-op cost on the
  // serial phases that still call SetLastError()/AddWarning()/
  // BudgetWouldExceed() from the main thread only.
  mutable ConverterStateMutex state_mu_;
  void AddWarning(std::string msg);
  void AddConversionWarning(const std::string& path, std::string msg,
                            ConversionDisposition disposition =
                                ConversionDisposition::Approximated);
  void SetLastError(std::string msg);
};

size_t SaturatingAdd(size_t a, size_t b);
size_t SaturatingMul(size_t a, size_t b);
bool WouldOverflowSizeMul(size_t a, size_t b);
}  // namespace tydra
}  // namespace lightusd
