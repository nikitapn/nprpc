#pragma once

#include <chrono>
#include <cstdint>
#include <cstring>
#include <vector>

namespace stream_bench {

using Bytes = std::vector<uint8_t>;
inline constexpr uint32_t download_bytes = 128 * 1024 * 1024;
inline constexpr uint32_t update_bytes = 1100;
inline constexpr uint32_t update_count = 100;
inline constexpr auto update_interval = std::chrono::milliseconds(20);

// The benchmark driver starts both processes on the same host.
inline int64_t now_ns()
{
  using namespace std::chrono;
  return duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
}

} // namespace stream_bench
