// SPDX-License-Identifier: MIT
#pragma once

#include <boost/asio/ip/udp.hpp>
#include <netinet/in.h>
#include <netinet/udp.h>
#include <sys/socket.h>
#include <sys/uio.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>

namespace nprpc::impl {

// A wildcard listener must send replies from the address the peer dialled.
struct PacketSource {
  std::optional<boost::asio::ip::address> address;
  int interface_index = 0;
};

// Each socket has just one outstanding read. Packet views are valid until
// the next receive, so a listener must copy before posting to another strand.
class QuicUdpReceiver
{
public:
  static void enable_gro(int fd)
  {
#if defined(__linux__) && defined(UDP_GRO)
    // Optional. recvmmsg still batches individual packets without GRO.
    const int on = 1;
    ::setsockopt(fd, SOL_UDP, UDP_GRO, &on, sizeof(on));
#else
    (void)fd;
#endif
  }

  // GRO groups by UDP flow, which can carry several QUIC connections.
  // Only combine consecutive short headers with the same destination CID
  // and path. Long headers still go through the normal handshake path.
  using Packet = std::span<const uint8_t>;

  template<size_t CidLength, class Dispatch>
  int drain_grouped(int fd, Dispatch&& dispatch)
  {
    std::array<Packet, 64> group;
    size_t count = 0;
    size_t bytes = 0;
    boost::asio::ip::udp::endpoint peer;
    PacketSource local;

    auto flush = [&] {
      if (!count) return;
      dispatch(peer, local, std::span<const Packet>(group.data(), count), bytes);
      count = bytes = 0;
    };
    auto append = [&](const auto& from, const PacketSource& source, Packet packet) {
      const bool short_header = packet.size() >= 1 + CidLength && !(packet[0] & 0x80);
      if (count && (!short_header || packet.size() > group[0].size() ||
                    from != peer || local.address != source.address ||
                    local.interface_index != source.interface_index ||
                    std::memcmp(group[0].data() + 1, packet.data() + 1, CidLength) != 0))
        flush();
      if (!count) {
        peer = from;
        local = source;
      }
      group[count++] = packet;
      bytes += packet.size();
      // The strand only needs one stride if just the tail can be short.
      if (!short_header || count == group.size() || packet.size() < group[0].size())
        flush();
      return true;
    };
    return drain(fd, append, flush);
  }

  // Return the number of datagrams drained, zero for EAGAIN, or -errno.
  // Bound work per wakeup, finishing the last syscall's batch in full.
  template<class Visit>
  int drain(int fd, Visit&& visit)
  {
    return drain(fd, visit, [] {});
  }

private:
  template<class Visit, class Flush>
  int drain(int fd, Visit&& visit, Flush&& flush)
  {
    int packets = 0;
    do {
      const int n = receive(fd);
      if (n < 0) {
        if (errno == EINTR) continue;
        return errno == EAGAIN || errno == EWOULDBLOCK ? packets : -errno;
      }
      if (!n) break;
      for (int i = 0; i < n; ++i) {
        auto& msg = messages_[i];
        auto& hdr = msg.msg_hdr;
        boost::asio::ip::udp::endpoint from;
        if (!msg.msg_len || (hdr.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) ||
            !hdr.msg_namelen || hdr.msg_namelen > from.capacity()) {
          ++packets;
          continue;
        }
        std::memcpy(from.data(), hdr.msg_name, hdr.msg_namelen);
        from.resize(hdr.msg_namelen);
        PacketSource source;
        size_t segment = msg.msg_len;
        read_control(hdr, source, segment);
        for (size_t off = 0; off < msg.msg_len; off += segment) {
          ++packets;
          const size_t len = std::min(segment, msg.msg_len - off);
          if (!visit(from, source, std::span<const uint8_t>(slots_[i].bytes + off, len)))
            return packets;
        }
      }
      flush(); // The next syscall reuses all packet storage.
      if (n < batch_size) break;
    } while (packets < 64);
    return packets;
  }

#if defined(__linux__)
  static constexpr int batch_size = 4; // Each slot may contain a whole GSO burst.
  std::array<mmsghdr, batch_size> messages_{};
  bool use_recvmmsg_ = true;
#else
  static constexpr int batch_size = 1;
  struct Message { msghdr msg_hdr; size_t msg_len; };
  std::array<Message, batch_size> messages_{};
#endif
  struct Slot {
    sockaddr_storage addr;
    iovec iov;
    alignas(cmsghdr) uint8_t control[CMSG_SPACE(sizeof(in_pktinfo)) +
                                    CMSG_SPACE(sizeof(in6_pktinfo)) +
                                    CMSG_SPACE(sizeof(int))];
    uint8_t bytes[65536];
  };
  std::array<Slot, batch_size> slots_;

  int receive(int fd)
  {
    for (int i = 0; i < batch_size; ++i) {
      auto& slot = slots_[i];
      auto& hdr = messages_[i].msg_hdr;
      slot.iov = {slot.bytes, sizeof(slot.bytes)};
      hdr.msg_name = &slot.addr;
      hdr.msg_namelen = sizeof(slot.addr);
      hdr.msg_iov = &slot.iov;
      hdr.msg_iovlen = 1;
      hdr.msg_control = slot.control;
      hdr.msg_controllen = sizeof(slot.control);
      hdr.msg_flags = 0;
    }
#if defined(__linux__)
    if (use_recvmmsg_) {
      const int n = ::recvmmsg(fd, messages_.data(), batch_size, MSG_DONTWAIT, nullptr);
      if (n >= 0 || errno != ENOSYS) return n;
      use_recvmmsg_ = false;
    }
#endif
    // Keep the same grouping and drain limits on kernels without recvmmsg.
    for (int i = 0; i < batch_size; ++i) {
      ssize_t n;
      do {
        n = ::recvmsg(fd, &messages_[i].msg_hdr, MSG_DONTWAIT);
      } while (n < 0 && errno == EINTR);
      if (n < 0) return i ? i : -1;
      messages_[i].msg_len = n;
    }
    return batch_size;
  }

  static void read_control(msghdr& hdr, PacketSource& source, size_t& segment)
  {
    for (auto* cm = CMSG_FIRSTHDR(&hdr); cm; cm = CMSG_NXTHDR(&hdr, cm)) {
#if defined(__linux__) && defined(UDP_GRO)
      if (cm->cmsg_level == SOL_UDP && cm->cmsg_type == UDP_GRO &&
          cm->cmsg_len >= CMSG_LEN(sizeof(int))) {
        int size;
        std::memcpy(&size, CMSG_DATA(cm), sizeof(size));
        if (size > 0) segment = size;
      }
#endif
      if (cm->cmsg_level == IPPROTO_IP && cm->cmsg_type == IP_PKTINFO &&
          cm->cmsg_len >= CMSG_LEN(sizeof(in_pktinfo))) {
        in_pktinfo info;
        std::memcpy(&info, CMSG_DATA(cm), sizeof(info));
        source.address = boost::asio::ip::address_v4(ntohl(info.ipi_addr.s_addr));
      } else if (cm->cmsg_level == IPPROTO_IPV6 && cm->cmsg_type == IPV6_PKTINFO &&
                 cm->cmsg_len >= CMSG_LEN(sizeof(in6_pktinfo))) {
        in6_pktinfo info;
        std::memcpy(&info, CMSG_DATA(cm), sizeof(info));
        boost::asio::ip::address_v6::bytes_type bytes;
        std::memcpy(bytes.data(), &info.ipi6_addr, bytes.size());
        const boost::asio::ip::address_v6 address(bytes);
        // For IPv4-mapped senders use the accompanying IP_PKTINFO, except on
        // macOS, where there is none.
        if (address.is_v4_mapped()) {
#if defined(__APPLE__)
          source.address = boost::asio::ip::make_address_v4(
              boost::asio::ip::v4_mapped, address);
#endif
        } else {
          source.address = address;
          source.interface_index = static_cast<int>(info.ipi6_ifindex);
        }
      }
    }
  }
};

} // namespace nprpc::impl
