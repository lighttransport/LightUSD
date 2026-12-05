// SPDX-License-Identifier: Apache-2.0
// Copyright 2026-Present Light Transport Entertainment Inc.
//
// Worker threads with an explicit stack size. std::thread takes the platform
// default: 8 MB on Linux, but 1 MB on Windows and 512 KB on macOS secondary
// threads, which deep shading (MaterialX graph evaluation under the BSDF
// path) or BVH builds can exhaust. Render and build pools use this instead.
#pragma once

#include <cstddef>
#include <functional>
#include <memory>

namespace lusdr {

// Stack size for render/build workers.
constexpr size_t kWorkerStackBytes = size_t(16) << 20;

// Starts `fn` on a new thread with the given stack; falls back to a default
// std::thread if the platform refuses. Not movable: hold pools as
// std::vector<std::unique_ptr<StackThread>>. The destructor joins.
class StackThread {
 public:
  explicit StackThread(std::function<void()> fn,
                       size_t stack_bytes = kWorkerStackBytes);
  StackThread(const StackThread &) = delete;
  StackThread &operator=(const StackThread &) = delete;
  ~StackThread();
  void join();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace lusdr
