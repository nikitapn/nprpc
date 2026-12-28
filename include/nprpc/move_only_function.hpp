// Copyright (c) 2021-2026, Nikita Pennie <nikitapnn1@gmail.com>
// SPDX-License-Identifier: MIT

#pragma once

#include <functional>
#include <memory>
#include <type_traits>
#include <utility>

namespace nprpc {

#if defined(__cpp_lib_move_only_function)

template <typename Signature>
using move_only_function = std::move_only_function<Signature>;

#else

/// The part of std::move_only_function this library uses, for standard
/// libraries that do not have it yet (libc++).
template <typename Signature>
class move_only_function;

template <typename R, typename... Args>
class move_only_function<R(Args...)>
{
  struct Callable {
    virtual ~Callable() = default;
    virtual R call(Args... args) = 0;
  };

  template <typename F>
  struct Holder final : Callable {
    F f;
    template <typename U>
    explicit Holder(U&& u) : f(std::forward<U>(u)) {}
    R call(Args... args) override
    {
      return std::invoke_r<R>(f, std::forward<Args>(args)...);
    }
  };

  std::unique_ptr<Callable> callable_;

public:
  move_only_function() noexcept = default;
  move_only_function(std::nullptr_t) noexcept {}

  template <typename F>
    requires(!std::is_same_v<std::remove_cvref_t<F>, move_only_function> &&
             std::is_invocable_r_v<R, std::decay_t<F>&, Args...>)
  move_only_function(F&& f)
  {
    // A null function pointer or empty std::function makes an empty wrapper.
    if constexpr (requires { f == nullptr; }) {
      if (f == nullptr)
        return;
    }
    callable_ = std::make_unique<Holder<std::decay_t<F>>>(std::forward<F>(f));
  }

  explicit operator bool() const noexcept { return callable_ != nullptr; }

  R operator()(Args... args)
  {
    return callable_->call(std::forward<Args>(args)...);
  }
};

#endif

} // namespace nprpc
