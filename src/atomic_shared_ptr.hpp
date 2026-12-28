// Copyright (c) 2021-2026, Nikita Pennie <nikitapnn1@gmail.com>
// SPDX-License-Identifier: MIT

#pragma once

#include <atomic>
#include <memory>
#include <mutex>
#include <utility>

namespace nprpc::impl {

#if defined(__cpp_lib_atomic_shared_ptr)

template <typename T>
using AtomicSharedPtr = std::atomic<std::shared_ptr<T>>;

#else

// std::atomic<std::shared_ptr<T>> for standard libraries without it (libc++).
// The orders are accepted for the interface; the mutex is at least as strong.
template <typename T>
class AtomicSharedPtr
{
  mutable std::mutex mutex_;
  std::shared_ptr<T> ptr_;

public:
  AtomicSharedPtr() = default;
  AtomicSharedPtr(std::shared_ptr<T> ptr) : ptr_(std::move(ptr)) {}

  std::shared_ptr<T> load(std::memory_order = std::memory_order_seq_cst) const
  {
    std::lock_guard lock(mutex_);
    return ptr_;
  }

  void store(std::shared_ptr<T> ptr,
             std::memory_order = std::memory_order_seq_cst)
  {
    std::lock_guard lock(mutex_);
    ptr_.swap(ptr);
    // `ptr`, a parameter, lets go of the old value after the lock does.
  }
};

#endif

} // namespace nprpc::impl
