// SPDX-License-Identifier: MIT
#pragma once

#include <nprpc/flat_buffer.hpp>
#include <nprpc_base.hpp>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <span>
#include <utility>

namespace nprpc::impl {

// ngtcp2 owns the input until its receive callback returns. Keep only a
// partial length prefix separately and copy payload into its final owner.
class QuicFrameReader
{
public:
  static constexpr uint32_t max_frame_size = 64u * 1024 * 1024;

  // A bad length is fatal for this stream. The caller closes the connection.
  template <class Deliver>
  bool feed(std::span<const uint8_t> input, Deliver&& deliver)
  {
    while (!input.empty()) {
      if (prefix_size_ < sizeof(length_)) {
        const auto n = std::min(input.size(), sizeof(length_) - prefix_size_);
        std::memcpy(reinterpret_cast<uint8_t*>(&length_) + prefix_size_, input.data(), n);
        input = input.subspan(n);
        prefix_size_ += n;
        if (prefix_size_ < sizeof(length_)) break;
        if (length_ < sizeof(flat::Header) || length_ > max_frame_size)
          return false;

        frame_ = flat_buffer(length_);
        std::memcpy(frame_.prepare(sizeof(length_)).data(), &length_, sizeof(length_));
        frame_.commit(sizeof(length_));
        if (input.empty()) break;
      }

      const auto n = std::min(input.size(), length_ - frame_.size());
      std::memcpy(frame_.prepare(n).data(), input.data(), n);
      frame_.commit(n);
      input = input.subspan(n);
      if (frame_.size() == length_) {
        flat_buffer complete(std::move(frame_));
        prefix_size_ = 0;
        deliver(complete);
      }
    }
    return true;
  }

  uint32_t frame_length() const noexcept { return length_; }

private:
  flat_buffer frame_;
  uint32_t length_ = 0;
  size_t prefix_size_ = 0;
};

} // namespace nprpc::impl
