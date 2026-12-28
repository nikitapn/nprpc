// SPDX-License-Identifier: MIT
#include "quic_udp_receiver.hpp"

#include <boost/asio/io_context.hpp>
#include <gtest/gtest.h>

#include <chrono>
#include <thread>
#include <vector>

namespace {
using boost::asio::ip::udp;
using nprpc::impl::PacketSource;
using nprpc::impl::QuicUdpReceiver;
using Packet = QuicUdpReceiver::Packet;

class QuicUdpReceiverTest : public ::testing::Test
{
protected:
  boost::asio::io_context io;
  udp::endpoint local{boost::asio::ip::address_v4::loopback(), 0};
  udp::socket rx{io, local}, tx{io, local};
  QuicUdpReceiver receiver;
  int fd = rx.native_handle();

  void send(udp::socket& socket, std::initializer_list<uint8_t> bytes)
  {
    socket.send_to(boost::asio::buffer(bytes.begin(), bytes.size()), rx.local_endpoint());
  }

  // Drains until `done`.  A datagram may arrive a moment after send() returns:
  // macOS delivers them on another thread, even over loopback.
  template<class Drain, class Done>
  void drain_until(Drain drain, Done done)
  {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!done() && std::chrono::steady_clock::now() < deadline)
      if (drain() <= 0) std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
};

TEST_F(QuicUdpReceiverTest, UncoalescedPacketsPreserveSourceAndOrder)
{
  // Leave GRO disabled. Cross several recvmmsg calls, including a zero-length
  // datagram that must not stop the drain or get handed to ngtcp2.
  const int on = 1;
  ASSERT_EQ(::setsockopt(fd, IPPROTO_IP, IP_PKTINFO, &on, sizeof(on)), 0);
  for (uint8_t i = 0; i < 12; ++i) {
    if (i == 4) send(tx, {});
    send(tx, {i});
  }
  int next = 0;
  auto receive = [&](const auto& peer, const PacketSource& source, Packet packet) {
    EXPECT_EQ(peer, tx.local_endpoint());
    EXPECT_EQ(source.address, local.address());
    EXPECT_EQ(packet.size(), 1u);
    EXPECT_EQ(packet.front(), next++);
    return true;
  };
  drain_until([&] { return receiver.drain(fd, receive); }, [&] { return next >= 12; });
  EXPECT_EQ(next, 12);
  EXPECT_EQ(receiver.drain(fd, receive), 0);
}

TEST_F(QuicUdpReceiverTest, SeparatesConnectionsPeersAndLongHeaders)
{
  udp::socket other{io, local};
  send(tx,    {0x40, 1, 2, 0});
  send(tx,    {0x40, 1, 3, 1}); // Different CID on the same UDP flow.
  send(other, {0x40, 1, 3, 2}); // Same CID on another path.
  send(other, {0xc0, 1, 3, 3});
  send(other, {0xc0, 1, 3, 4});
  send(other, {0x40});          // Too short for a CID.
  send(other, {0x40, 1, 3, 6});
  size_t next = 0;
  auto deliver = [&](auto peer, const auto&, auto packets, size_t bytes) {
    ASSERT_EQ(packets.size(), 1u);
    EXPECT_EQ(peer, next < 2 ? tx.local_endpoint() : other.local_endpoint());
    EXPECT_EQ(bytes, next == 5 ? 1u : 4u);
    if (next != 5) EXPECT_EQ(packets.front().back(), next);
    ++next;
  };
  drain_until([&] { return receiver.drain_grouped<2>(fd, deliver); }, [&] { return next >= 7; });
  EXPECT_EQ(next, 7u);
}

#if defined(__linux__)
TEST_F(QuicUdpReceiverTest, OnlyTheLastPacketInAGroupCanBeShort)
{
  send(tx, {0x40, 1, 2, 0, 0});
  send(tx, {0x41, 1, 2, 0, 1});
  send(tx, {0x40, 1, 2, 2});
  send(tx, {0x40, 1, 2, 3});
  std::vector<size_t> sizes;
  size_t next = 0;
  const int n = receiver.drain_grouped<2>(fd, [&](const auto&, const auto&, auto packets, size_t bytes) {
    sizes.push_back(packets.size());
    EXPECT_EQ(bytes, sizes.size() == 1 ? 14u : 4u);
    for (auto packet : packets) EXPECT_EQ(packet.back(), next++);
  });
  EXPECT_EQ(n, 4);
  EXPECT_EQ(sizes, (std::vector<size_t>{3, 1}));
}
#endif

#if defined(__linux__) && defined(UDP_GRO) && defined(UDP_SEGMENT)
TEST_F(QuicUdpReceiverTest, SplitsSegmentedSendIncludingShortTail)
{
  QuicUdpReceiver::enable_gro(fd);
  const int stride = 512;
  if (::setsockopt(tx.native_handle(), SOL_UDP, UDP_SEGMENT, &stride, sizeof(stride)) != 0)
    GTEST_SKIP() << "UDP segmentation unavailable";
  std::vector<uint8_t> data(3 * stride + 31);
  for (size_t i = 0; i < data.size(); ++i) data[i] = i / stride;
  tx.send_to(boost::asio::buffer(data), rx.local_endpoint());
  int next = 0;
  auto receive = [&](const auto&, const auto&, Packet packet) {
    EXPECT_EQ(packet.size(), next == 3 ? 31u : 512u);
    EXPECT_EQ(packet.front(), next);
    EXPECT_EQ(packet.back(), next);
    ++next;
    return true;
  };
  while (receiver.drain(fd, receive) > 0) {}
  EXPECT_EQ(next, 4);
}
#endif
} // namespace
