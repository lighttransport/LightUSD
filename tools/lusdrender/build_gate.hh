// SPDX-License-Identifier: Apache-2.0
// Copyright 2026-Present Light Transport Entertainment Inc.
//
// Admits builds that run at the same time under one memory limit.
#pragma once

#include <condition_variable>
#include <cstddef>
#include <mutex>

namespace lusdr {

// Each build asks for the bytes it will allocate. A build that fits only
// without the others waits for them; it is refused if it does not fit alone, so
// the outcome is that of building one at a time.
class BuildGate {
 public:
  // Holds the reservation; false = refused.
  class Slot {
   public:
    Slot() = default;
    Slot(BuildGate *gate, size_t bytes) : gate_(gate), bytes_(bytes) {}
    Slot(Slot &&o) noexcept : gate_(o.gate_), bytes_(o.bytes_) { o.gate_ = nullptr; }
    Slot(const Slot &) = delete;
    Slot &operator=(const Slot &) = delete;
    Slot &operator=(Slot &&) = delete;
    ~Slot() {
      if (gate_) gate_->Leave(bytes_);
    }
    explicit operator bool() const { return gate_ != nullptr; }

   private:
    BuildGate *gate_{nullptr};
    size_t bytes_{0};
  };

  // fits(n): whether n more bytes can be allocated now. Builds already admitted
  // may not have allocated theirs yet, so they are included in n. A thread must
  // not enter again while it holds a slot.
  template <class Fits>
  Slot Enter(size_t bytes, const Fits &fits) {
    std::unique_lock<std::mutex> lock(mutex_);
    while (!fits(reserved_ + bytes)) {
      if (builds_ == 0) return Slot();
      left_.wait(lock);
    }
    reserved_ += bytes;
    ++builds_;
    return Slot(this, bytes);
  }

 private:
  void Leave(size_t bytes) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      reserved_ -= bytes;
      --builds_;
    }
    left_.notify_all();
  }

  std::mutex mutex_;
  std::condition_variable left_;
  size_t reserved_{0};
  size_t builds_{0};
};

}  // namespace lusdr
