// SPDX-License-Identifier: Apache-2.0
// Copyright 2026-Present Light Transport Entertainment Inc.
#include "lusdr_thread.hh"

#include <thread>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <process.h>
#include <windows.h>
#else
#include <pthread.h>
#endif

namespace lusdr {

struct StackThread::Impl {
  std::function<void()> fn;
  std::thread fallback;
  bool started = false;
#if defined(_WIN32)
  HANDLE handle = nullptr;
  static unsigned __stdcall Entry(void *arg) {
    static_cast<Impl *>(arg)->fn();
    return 0;
  }
#else
  pthread_t tid{};
  static void *Entry(void *arg) {
    static_cast<Impl *>(arg)->fn();
    return nullptr;
  }
#endif
};

StackThread::StackThread(std::function<void()> fn, size_t stack_bytes)
    : impl_(new Impl) {
  impl_->fn = std::move(fn);
#if defined(_WIN32)
  impl_->handle = reinterpret_cast<HANDLE>(_beginthreadex(
      nullptr, unsigned(stack_bytes), &Impl::Entry, impl_.get(),
      STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr));
  impl_->started = impl_->handle != nullptr;
#else
  pthread_attr_t attr;
  if (pthread_attr_init(&attr) == 0) {
    pthread_attr_setstacksize(&attr, stack_bytes);
    impl_->started =
        pthread_create(&impl_->tid, &attr, &Impl::Entry, impl_.get()) == 0;
    pthread_attr_destroy(&attr);
  }
#endif
  if (!impl_->started) impl_->fallback = std::thread(impl_->fn);
}

StackThread::~StackThread() { join(); }

void StackThread::join() {
  if (!impl_) return;
  if (impl_->fallback.joinable()) impl_->fallback.join();
  if (!impl_->started) return;
#if defined(_WIN32)
  WaitForSingleObject(impl_->handle, INFINITE);
  CloseHandle(impl_->handle);
#else
  pthread_join(impl_->tid, nullptr);
#endif
  impl_->started = false;
}

}  // namespace lusdr
