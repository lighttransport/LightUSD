// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <atomic>

namespace lightusd {

// Value accessors return empty views on decode failure. Keep the failure
// separately so a consumer can distinguish this from authored empty data.
// Each participating worker installs the same operation-local accumulator.
class OperationFailures {
 public:
  enum Kind : unsigned { Decode = 1, CrateBudget = 2, Allocation = 4 };

  static void Record(Kind kind) {
    if (current_) current_->flags_.fetch_or(kind, std::memory_order_relaxed);
  }
  bool Has(Kind kind) const {
    return (flags_.load(std::memory_order_relaxed) & kind) != 0;
  }

  class Scope {
   public:
    explicit Scope(OperationFailures& failures) : previous_(current_) {
      current_ = &failures;
    }
    ~Scope() { current_ = previous_; }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;
   private:
    OperationFailures* previous_;
  };

 private:
  static inline thread_local OperationFailures* current_ = nullptr;
  std::atomic<unsigned> flags_{0};
};

}  // namespace lightusd
