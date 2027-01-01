// Copyright (c) 2021-2025, Nikita Pennie <nikitapnn1@gmail.com>
// SPDX-License-Identifier: MIT

#include "logging.hpp"

#if __cpp_lib_format

namespace nprpc::impl {

NPRPC_API std::shared_ptr<SimpleLogger>& get_logger()
{
  // Leaked on purpose: a process that exits without Rpc::destroy() still has
  // the shared memory listener's threads, and they log while another static's
  // destructor stops them, which may be after this one's would have run.
  static auto& logger = *new std::shared_ptr<SimpleLogger>(
      std::make_shared<SimpleLogger>("NPRPC", LogLevel::info));
  return logger;
}

} // namespace nprpc::impl

#endif // __cpp_lib_format
