// Copyright (c) 2021-2025, Nikita Pennie <nikitapnn1@gmail.com>
// SPDX-License-Identifier: MIT
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace nprpc::impl {

// Names the HTTP/3 server in every connection ID it issues, so that npquicrouter
// can route an ID it has never seen: a client that changes network switches to
// one it was given inside an encrypted frame.
//
// Layout of a server connection ID (18 bytes):
//   [0]     worker, which the SO_REUSEPORT eBPF programs read
//   [1..4]  server ID
//   [5..17] random
//
// It is a hash of the SHM ingress channel, the one name both processes already
// share, so there is nothing more to configure. It is no secret and proves
// nothing: anyone who sees a packet can copy it.
inline constexpr std::size_t kQuicServerIdOffset = 1;
inline constexpr std::size_t kQuicServerIdSize = 4;

using QuicServerId = std::array<std::uint8_t, kQuicServerIdSize>;

constexpr QuicServerId quic_server_id(std::string_view shm_ingress_channel) noexcept
{
  std::uint32_t hash = 2166136261u; // FNV-1a
  for (const char c : shm_ingress_channel) {
    hash ^= static_cast<std::uint8_t>(c);
    hash *= 16777619u;
  }
  return {static_cast<std::uint8_t>(hash >> 24), static_cast<std::uint8_t>(hash >> 16),
          static_cast<std::uint8_t>(hash >> 8), static_cast<std::uint8_t>(hash)};
}

} // namespace nprpc::impl
