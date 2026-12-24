// SPDX-License-Identifier: MIT
#include <gtest/gtest.h>
#include "quic_frame_reader.hpp"

#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

namespace {
using nprpc::flat_buffer;
using nprpc::impl::QuicFrameReader;
constexpr uint32_t header_size = sizeof(nprpc::impl::flat::Header);

std::vector<uint8_t> make_frame(uint32_t size, uint8_t fill)
{
  std::vector<uint8_t> bytes(size, fill);
  std::memcpy(bytes.data(), &size, sizeof(size));
  return bytes;
}

TEST(QuicFrameReader, EverySplitOfTwoFrames)
{
  const auto first = make_frame(header_size, 0x4a);
  const auto second = make_frame(header_size + 71, 0xbf);
  for (size_t split = 0; split <= first.size() + second.size(); ++split) {
    SCOPED_TRACE(split);
    auto wire = first;
    wire.insert(wire.end(), second.begin(), second.end());
    QuicFrameReader reader;
    std::vector<flat_buffer> frames;
    auto deliver = [&](flat_buffer& frame) { frames.push_back(std::move(frame)); };
    ASSERT_TRUE(reader.feed(std::span(wire).first(split), deliver));
    EXPECT_EQ(frames.size(), (split >= first.size()) + (split == wire.size()));
    ASSERT_TRUE(reader.feed(std::span(wire).subspan(split), deliver));
    // ngtcp2 may reuse the input packet as soon as the callback returns.
    std::fill(wire.begin(), wire.end(), 0);
    ASSERT_EQ(frames.size(), 2u);
    ASSERT_EQ(frames[0].size(), first.size());
    ASSERT_EQ(frames[1].size(), second.size());
    EXPECT_EQ(std::memcmp(frames[0].data_ptr(), first.data(), first.size()), 0);
    EXPECT_EQ(std::memcmp(frames[1].data_ptr(), second.data(), second.size()), 0);
  }
}

TEST(QuicFrameReader, InterleavedStreamsAndLargeFragmentedPayload)
{
  QuicFrameReader rpc, stream;
  auto large = make_frame(1024 * 1024 + 7, 0x31);
  auto small = make_frame(38, 0x56);
  int delivered = 0;
  auto receive = [&](flat_buffer& frame) {
    const auto& expected = delivered++ == 0 ? small : large;
    ASSERT_EQ(frame.size(), expected.size());
    EXPECT_EQ(std::memcmp(frame.data_ptr(), expected.data(), expected.size()), 0);
  };
  auto remaining = std::span(large);
  ASSERT_TRUE(rpc.feed(remaining.first(4), receive));
  remaining = remaining.subspan(4);
  for (const auto& byte : small)
    ASSERT_TRUE(stream.feed({&byte, 1}, receive));
  EXPECT_EQ(delivered, 1);
  while (!remaining.empty()) {
    auto part = remaining.first(std::min<size_t>(remaining.size(), 1173));
    ASSERT_TRUE(rpc.feed(part, receive));
    remaining = remaining.subspan(part.size());
  }
  EXPECT_EQ(delivered, 2);
}

TEST(QuicFrameReader, RejectsInvalidLengthsAtTheEndOfThePrefix)
{
  for (uint32_t length : {0u, header_size - 1, QuicFrameReader::max_frame_size + 1, UINT32_MAX}) {
    QuicFrameReader reader;
    auto prefix = reinterpret_cast<const uint8_t*>(&length);
    auto deliver = [](flat_buffer&) { FAIL() << "delivered invalid frame"; };
    ASSERT_TRUE(reader.feed({prefix, 3}, deliver));
    EXPECT_FALSE(reader.feed({prefix + 3, 1}, deliver));
    EXPECT_EQ(reader.frame_length(), length);
  }
}
} // namespace
