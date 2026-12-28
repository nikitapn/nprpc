// Copyright (c) 2021-2025, Nikita Pennie <nikitapnn1@gmail.com>
// SPDX-License-Identifier: MIT

#pragma once

#include <nprpc/export.hpp>

#include <stdexcept>

namespace nprpc {
/// Base of every exception NPRPC raises, including those declared in IDL.
class NPRPC_EXCEPTION_TYPE Exception : public std::runtime_error
{
public:
  /// An exception with message `msg`.
  explicit Exception(char const* const msg) noexcept
      : std::runtime_error(msg)
  {
  }

  /// An exception with message `msg`.
  explicit Exception(std::string const& msg) noexcept
      : std::runtime_error(msg)
  {
  }
};

/// Thrown when an async RPC call is cancelled via std::stop_token.
class NPRPC_EXCEPTION_TYPE OperationCancelled : public Exception
{
public:
  /// The exception, with message "OperationCancelled".
  OperationCancelled() : Exception("OperationCancelled") {}
};

} // namespace nprpc