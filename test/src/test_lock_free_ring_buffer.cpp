#include <array>
#include <random>
#include <thread>
#include <vector>
#include <csignal>
#include <sys/wait.h>
#include <unistd.h>
#include <cstring>

#include <arpa/inet.h>
#include <netinet/in.h>

#include <gtest/gtest.h>

#include <nprpc/impl/lock_free_ring_buffer.hpp>
// visibility is hidden, so include the cpp directly
#include "../../nprpc/src/shm/lock_free_ring_buffer.cpp"

using namespace nprpc::impl;

static std::string random_string(size_t length)
{
  const char charset[] = "0123456789"
                         "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
                         "abcdefghijklmnopqrstuvwxyz";
  std::default_random_engine rng(std::random_device{}());
  std::uniform_int_distribution<> dist(0, sizeof(charset) - 2);

  std::string result;
  result.resize(length);
  for (size_t i = 0; i < length; ++i) {
    result[i] = charset[dist(rng)];
  }
  return result;
}

static const auto test_messages = ([]() -> std::vector<std::string> {
  constexpr size_t num_messages = 1000;
  std::vector<std::string> messages;
  for (size_t i = 0; i < num_messages; ++i)
    messages.push_back(random_string(std::rand() % 30 + 5));
  return messages;
})();

const std::string& get_test_message()
{
  static size_t index = 0;
  auto& msg = test_messages[index];
  index = (index + 1) % test_messages.size();
  return msg;
}

// Basic write and read test
TEST(LockFreeRingBuffer, WriteRead)
{
  // Slot format now carries 8 bytes of per-message metadata plus a spare byte
  // to distinguish full from empty, so keep the ring comfortably larger than
  // the generated test messages.
  auto buffer = LockFreeRingBuffer::create("test_ring_buffer", 64);

  ASSERT_NE(buffer, nullptr);

  size_t max_attempts = 1000000;
  while (max_attempts-- > 0) {
    // Write message
    const auto& message = get_test_message();
    size_t message_size = message.size();

    bool write_result = buffer->try_write(message.c_str(), message_size);
    ASSERT_TRUE(write_result);

    // Read message
    char read_buffer[64];
    size_t bytes_read = buffer->try_read(read_buffer, sizeof(read_buffer));
    ASSERT_EQ(bytes_read, message_size);
    ASSERT_EQ(std::string_view(read_buffer, bytes_read),
              std::string_view(message));
  }
}

// Test with 1MB payloads to match benchmark scenario
TEST(LockFreeRingBuffer, LargePayload1MB)
{
  // Use default 16MB buffer size
  auto buffer =
      LockFreeRingBuffer::create("test_ring_buffer_1mb", 16 * 1024 * 1024);
  ASSERT_NE(buffer, nullptr);

  // Test 1MB payload multiple times to force wraparound
  std::vector<uint8_t> write_data(1 * 1024 * 1024);
  std::vector<uint8_t> read_data(1 * 1024 * 1024);

  for (int i = 0; i < 20; ++i) {
    // Fill with pattern
    std::fill(write_data.begin(), write_data.end(),
              static_cast<uint8_t>(i & 0xFF));

    bool write_result = buffer->try_write(write_data.data(), write_data.size());
    ASSERT_TRUE(write_result) << "Failed to write 1MB on iteration " << i;

    size_t bytes_read = buffer->try_read(read_data.data(), read_data.size());
    ASSERT_EQ(bytes_read, write_data.size())
        << "Read size mismatch on iteration " << i;
    ASSERT_EQ(read_data, write_data) << "Data corruption on iteration " << i;
  }
}

// Test wraparound at buffer boundary
TEST(LockFreeRingBuffer, Wraparound)
{
  size_t buffer_size = 1024; // Small buffer to force wraparound
  auto buffer =
      LockFreeRingBuffer::create("test_ring_buffer_wrap", buffer_size);
  ASSERT_NE(buffer, nullptr);

  std::vector<uint8_t> data(500); // ~50% of buffer size
  std::vector<uint8_t> read_buf(500);

  // Write enough to cause wraparound
  for (int i = 0; i < 10; ++i) {
    std::fill(data.begin(), data.end(), static_cast<uint8_t>(i));

    bool write_result = buffer->try_write(data.data(), data.size());
    ASSERT_TRUE(write_result) << "Write failed on iteration " << i;

    size_t bytes_read = buffer->try_read(read_buf.data(), read_buf.size());
    ASSERT_EQ(bytes_read, data.size());
    ASSERT_EQ(read_buf, data) << "Wraparound corruption on iteration " << i;
  }
}

int main(int argc, char** argv)
{
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

// ─────────────────────────────────────────────────────────────────────────────
// Zero-copy API: try_reserve_write / commit_write / try_read_view / commit_read
// ─────────────────────────────────────────────────────────────────────────────

TEST(LockFreeRingBuffer, ZeroCopyBasic)
{
  auto ring = LockFreeRingBuffer::create("test_zc_basic", 4096);
  ASSERT_NE(ring, nullptr);

  const std::string msg = "hello zero-copy";
  const size_t msg_len  = msg.size();

  // Write via zero-copy reserve/commit.
  auto rsv = ring->try_reserve_write(msg_len);
  ASSERT_TRUE(rsv) << "try_reserve_write failed";
  ASSERT_NE(rsv.data, nullptr);
  ASSERT_GE(rsv.max_size, msg_len);
  std::memcpy(rsv.data, msg.data(), msg_len);
  ring->commit_write(rsv, msg_len);

  // Read via zero-copy view/commit.
  auto view = ring->try_read_view();
  ASSERT_TRUE(view) << "try_read_view returned nothing";
  ASSERT_EQ(view.size, msg_len);
  ASSERT_EQ(std::string_view(reinterpret_cast<const char*>(view.data), view.size), msg);
  ring->commit_read(view);

  // Ring should be empty afterwards.
  auto empty = ring->try_read_view();
  ASSERT_FALSE(empty) << "ring should be empty after commit_read";
}

TEST(LockFreeRingBuffer, ZeroCopyMultipleMessages)
{
  auto ring = LockFreeRingBuffer::create("test_zc_multi", 64 * 1024);
  ASSERT_NE(ring, nullptr);

  const std::vector<std::string> messages = {
      "first",
      "second message is longer",
      "third",
      std::string(500, 'x'),
      "fifth and last",
  };

  // Write all messages.
  for (const auto& m : messages) {
    auto rsv = ring->try_reserve_write(m.size());
    ASSERT_TRUE(rsv) << "reserve failed for '" << m << "'";
    std::memcpy(rsv.data, m.data(), m.size());
    ring->commit_write(rsv, m.size());
  }

  // Read them back in order.
  for (const auto& expected : messages) {
    auto view = ring->try_read_view();
    ASSERT_TRUE(view) << "expected message '" << expected << "' missing";
    ASSERT_EQ(view.size, expected.size());
    ASSERT_EQ(std::string_view(reinterpret_cast<const char*>(view.data), view.size),
              expected);
    ring->commit_read(view);
  }

  ASSERT_FALSE(ring->try_read_view()) << "ring should be empty";
}

TEST(LockFreeRingBuffer, ZeroCopyWraparound)
{
  // Small ring (~1 KB) — messages of ~200 bytes force multiple laps.
  auto ring = LockFreeRingBuffer::create("test_zc_wrap", 1024);
  ASSERT_NE(ring, nullptr);

  const size_t payload_size = 200;
  std::vector<uint8_t> write_buf(payload_size);
  const int iterations = 20; // >>5 full laps

  for (int i = 0; i < iterations; ++i) {
    std::fill(write_buf.begin(), write_buf.end(), static_cast<uint8_t>(i & 0xFF));

    auto rsv = ring->try_reserve_write(payload_size);
    ASSERT_TRUE(rsv) << "reserve failed at iteration " << i;
    std::memcpy(rsv.data, write_buf.data(), payload_size);
    ring->commit_write(rsv, payload_size);

    auto view = ring->try_read_view();
    ASSERT_TRUE(view) << "read_view failed at iteration " << i;
    ASSERT_EQ(view.size, payload_size);
    for (size_t j = 0; j < payload_size; ++j)
      ASSERT_EQ(view.data[j], static_cast<uint8_t>(i & 0xFF))
          << "data corruption at iteration " << i << " byte " << j;
    ring->commit_read(view);
  }
}

// Simulates the actual ShmEgressFrame write + read pattern used in
// Http3Server → npquicrouter to make sure the framing is correct.
#pragma pack(push, 1)
struct TestShmEgressFrame {
  uint32_t payload_len;
  uint16_t gso_segment_size;
  uint8_t  ep_len;
  uint8_t  _pad;
  uint8_t  ep_storage[28];
};
#pragma pack(pop)
static_assert(sizeof(TestShmEgressFrame) == 36,
              "TestShmEgressFrame size mismatch");

TEST(LockFreeRingBuffer, ZeroCopyShmEgressFrameLayout)
{
  auto ring = LockFreeRingBuffer::create("test_zc_egress", 32 * 1024 * 1024);
  ASSERT_NE(ring, nullptr);

  // Simulate several differently-sized UDP payloads.
  const std::vector<size_t> payload_sizes = {52, 1200, 1200, 56, 1200, 58, 1200};
  const uint16_t gso = 1200;

  for (size_t idx = 0; idx < payload_sizes.size(); ++idx) {
    const size_t plen      = payload_sizes[idx];
    const size_t msg_size  = sizeof(TestShmEgressFrame) + plen;

    auto rsv = ring->try_reserve_write(msg_size);
    ASSERT_TRUE(rsv) << "reserve failed for payload " << plen;

    TestShmEgressFrame hdr{};
    hdr.payload_len      = static_cast<uint32_t>(plen);
    hdr.gso_segment_size = (plen > gso) ? gso : 0;
    hdr.ep_len           = sizeof(sockaddr_in); // 16
    // Fake sockaddr_in: 127.0.0.1:40184
    sockaddr_in sin{};
    sin.sin_family = AF_INET;
    sin.sin_port   = htons(40184);
    sin.sin_addr.s_addr = htonl(0x7f000001); // 127.0.0.1
    std::memcpy(hdr.ep_storage, &sin, sizeof(sin));

    std::memcpy(rsv.data, &hdr, sizeof(hdr));
    // Fill payload with a recognisable pattern.
    std::memset(rsv.data + sizeof(hdr), static_cast<uint8_t>(idx & 0xFF), plen);
    ring->commit_write(rsv, msg_size);
  }

  // Read back and verify.
  for (size_t idx = 0; idx < payload_sizes.size(); ++idx) {
    const size_t plen = payload_sizes[idx];

    auto view = ring->try_read_view();
    ASSERT_TRUE(view) << "read_view missing at idx=" << idx;
    ASSERT_GE(view.size, sizeof(TestShmEgressFrame)) << "frame too short";

    TestShmEgressFrame hdr{};
    std::memcpy(&hdr, view.data, sizeof(hdr));

    ASSERT_EQ(hdr.payload_len, plen)             << "payload_len mismatch at idx=" << idx;
    ASSERT_EQ(hdr.ep_len, sizeof(sockaddr_in))   << "ep_len mismatch at idx=" << idx;
    ASSERT_EQ(view.size, sizeof(TestShmEgressFrame) + plen)
        << "total size mismatch at idx=" << idx;

    const uint8_t* payload = view.data + sizeof(hdr);
    for (size_t j = 0; j < plen; ++j)
      ASSERT_EQ(payload[j], static_cast<uint8_t>(idx & 0xFF))
          << "payload corruption at idx=" << idx << " byte=" << j;

    ring->commit_read(view);
  }

  ASSERT_FALSE(ring->try_read_view()) << "ring should be empty";
}

// Producer thread writes N messages; consumer thread reads them back and
// checks ordering and data integrity.
TEST(LockFreeRingBuffer, ZeroCopyConcurrentMPSC)
{
  constexpr size_t kMessages       = 20000000;
  constexpr size_t kPayload        = 128;
  constexpr size_t kProducerCount  = 4;
  constexpr size_t kMsgsPerProd    = kMessages / kProducerCount;

  LockFreeRingBuffer::remove("test_zc_mpsc"); // Clean up from previous runs
  auto ring = LockFreeRingBuffer::create("test_zc_mpsc", 128 * 1024 * 1024);
  ASSERT_NE(ring, nullptr);

  std::atomic<size_t> consumed{0};

  // Consumer thread: reads until all messages accounted for.
  std::thread consumer([&] {
    size_t got = 0;
    while (got < kMessages) {
      auto view = ring->try_read_view();
      if (!view) { std::this_thread::yield(); continue; }
      ASSERT_EQ(view.size, kPayload);
      ring->commit_read(view);
      ++got;
    }
    consumed.store(got, std::memory_order_release);
  });

  // Producer threads: each writes kMsgsPerProd messages.
  std::vector<std::thread> producers;
  for (size_t p = 0; p < kProducerCount; ++p) {
    producers.emplace_back([&, p] {
      std::vector<uint8_t> buf(kPayload, static_cast<uint8_t>(p));
      for (size_t i = 0; i < kMsgsPerProd; ++i) {
        LockFreeRingBuffer::WriteReservation rsv;
        while (!(rsv = ring->try_reserve_write(kPayload)))
          std::this_thread::yield();
        std::memcpy(rsv.data, buf.data(), kPayload);
        ring->commit_write(rsv, kPayload);
      }
    });
  }

  for (auto& t : producers) t.join();
  consumer.join();

  ASSERT_EQ(consumed.load(), kMessages);
  ASSERT_FALSE(ring->try_read_view()) << "ring should be empty after all reads";
}

// Multiple producers under PAYLOAD pressure with variable-size messages.
//
// ZeroCopyConcurrentMPSC above never stresses the payload ring: with fixed
// 128-byte messages in a 128 MB ring, the 1024 header slots are the binding
// constraint and at most 128 KB of payload is ever in flight.  This test
// inverts that: a 64 KB ring with messages up to ~8 KB means only a handful
// of messages fit at once, so racing producers constantly contend on the
// payload capacity check.  Variable sizes additionally make slot-order vs
// payload-order mismatches visible in the read cursor arithmetic.  Every
// byte of every message is verified, along with per-producer FIFO order.
TEST(LockFreeRingBuffer, ConcurrentProducersPayloadPressure)
{
  constexpr size_t   kBufferSize    = 64 * 1024;
  constexpr uint32_t kProducerCount = 4;
  constexpr uint32_t kMsgsPerProd   = 50000;

  LockFreeRingBuffer::remove("test_mpsc_pressure"); // Clean up previous runs
  auto ring = LockFreeRingBuffer::create("test_mpsc_pressure", kBufferSize);
  ASSERT_NE(ring, nullptr);

  struct MsgHeader {
    uint32_t producer;
    uint32_t seq;
  };

  auto fill_byte = [](uint32_t producer, uint32_t seq, size_t i) {
    return static_cast<uint8_t>(producer * 31 + seq * 7 + i);
  };

  std::vector<std::thread> producers;
  for (uint32_t p = 0; p < kProducerCount; ++p) {
    producers.emplace_back([&, p] {
      std::minstd_rand rng(p + 1);
      std::vector<uint8_t> buf;
      for (uint32_t seq = 0; seq < kMsgsPerProd; ++seq) {
        // 100 B .. ~8 KiB: a few concurrent claims approach ring capacity.
        size_t payload = 100 + rng() % (8 * 1024);
        buf.resize(sizeof(MsgHeader) + payload);
        MsgHeader hdr{p, seq};
        std::memcpy(buf.data(), &hdr, sizeof(hdr));
        for (size_t i = 0; i < payload; ++i)
          buf[sizeof(hdr) + i] = fill_byte(p, seq, i);

        // Alternate between the two write APIs; they share the claim path
        // but commit differently.
        if (seq & 1) {
          LockFreeRingBuffer::WriteReservation rsv;
          while (!(rsv = ring->try_reserve_write(buf.size())))
            std::this_thread::yield();
          std::memcpy(rsv.data, buf.data(), buf.size());
          ring->commit_write(rsv, buf.size());
        } else {
          while (!ring->try_write(buf.data(), buf.size()))
            std::this_thread::yield();
        }
      }
    });
  }

  // Consume on the test thread so gtest ASSERTs abort the test properly.
  const size_t total = size_t(kProducerCount) * kMsgsPerProd;
  std::array<uint32_t, kProducerCount> next_seq{};
  std::vector<uint8_t> rbuf(16 * 1024);
  std::vector<uint8_t> expected;
  for (size_t got = 0; got < total;) {
    size_t n = ring->try_read(rbuf.data(), rbuf.size());
    if (n == 0) {
      std::this_thread::yield();
      continue;
    }
    ASSERT_GE(n, sizeof(MsgHeader));
    MsgHeader hdr;
    std::memcpy(&hdr, rbuf.data(), sizeof(hdr));
    ASSERT_LT(hdr.producer, kProducerCount) << "corrupt producer id";
    ASSERT_EQ(hdr.seq, next_seq[hdr.producer])
        << "per-producer FIFO order broken (producer " << hdr.producer << ")";
    ++next_seq[hdr.producer];

    expected.resize(n - sizeof(MsgHeader));
    for (size_t i = 0; i < expected.size(); ++i)
      expected[i] = fill_byte(hdr.producer, hdr.seq, i);
    ASSERT_EQ(std::memcmp(rbuf.data() + sizeof(MsgHeader), expected.data(),
                          expected.size()),
              0)
        << "payload corruption in msg " << hdr.seq << " from producer "
        << hdr.producer;
    ++got;
  }

  for (auto& t : producers) t.join();

  ASSERT_EQ(ring->try_read(rbuf.data(), rbuf.size()), 0u)
      << "ring should be empty after all messages consumed";
}

// Producers in several processes keep a small ring full.  Where the CPU may
// reorder loads (ARM), a producer that reads read_cursor before write_cursor
// takes a full ring for an empty one and overwrites unread messages.
TEST(LockFreeRingBuffer, FullRingIsNeverOverwritten)
{
  constexpr uint32_t kProducers = 4;
  constexpr uint32_t kMessages = 750'000;
  constexpr size_t kMaxWords = 300;

  const std::string name = "test_full_ring_" + std::to_string(::getpid());
  auto ring = LockFreeRingBuffer::create(name, 8192);

  // Every word of a message is its producer and sequence number.
  auto word = [](uint32_t producer, uint32_t seq) {
    return uint64_t(producer) << 32 | seq;
  };

  std::vector<pid_t> children;
  for (uint32_t p = 0; p < kProducers; ++p) {
    const pid_t pid = ::fork();
    ASSERT_NE(pid, -1);
    if (pid == 0) {
      auto out = LockFreeRingBuffer::open(name);
      std::vector<uint64_t> message(kMaxWords);
      for (uint32_t seq = 0; seq < kMessages; ++seq) {
        const size_t words = 1 + (seq * 7919u + p) % kMaxWords;
        std::fill_n(message.begin(), words, word(p, seq));
        while (!out->try_write(message.data(), words * sizeof(uint64_t)))
          std::this_thread::yield();
      }
      ::_exit(0);
    }
    children.push_back(pid);
  }

  std::vector<uint32_t> next(kProducers, 0);
  uint64_t received = 0;
  uint64_t bad = 0;
  auto last_progress = std::chrono::steady_clock::now();
  while (received < uint64_t(kProducers) * kMessages && bad == 0) {
    auto view = ring->try_read_view();
    if (!view) {
      if (std::chrono::steady_clock::now() - last_progress >
          std::chrono::seconds(10))
        break;
      ring->wait_for_readable();
      continue;
    }
    last_progress = std::chrono::steady_clock::now();

    std::vector<uint64_t> message(view.size / sizeof(uint64_t));
    std::memcpy(message.data(), view.data, message.size() * sizeof(uint64_t));
    const uint32_t p = static_cast<uint32_t>(message.at(0) >> 32);
    if (p >= kProducers)
      ++bad;
    else
      for (uint64_t w : message)
        bad += w != word(p, next[p]);
    if (p < kProducers)
      ++next[p];
    ++received;
    ring->commit_read(view);
  }

  EXPECT_EQ(bad, 0u) << "after " << received << " messages";
  EXPECT_TRUE(bad != 0 || received == uint64_t(kProducers) * kMessages)
      << "stalled after " << received << " messages";

  for (pid_t pid : children) {
    if (HasFailure())
      ::kill(pid, SIGKILL); // may be waiting for room that will not come
    int status = 0;
    ::waitpid(pid, &status, 0);
  }
}

// Aborted reservations must be skipped by the consumer, releasing both the
// slot and its claimed payload bytes.
TEST(LockFreeRingBuffer, AbortedWriteIsSkipped)
{
  LockFreeRingBuffer::remove("test_abort_write");
  auto ring = LockFreeRingBuffer::create("test_abort_write", 4096);
  ASSERT_NE(ring, nullptr);

  // Reserve then abort; the consumer must deliver only the real message
  // written afterwards.
  auto rsv = ring->try_reserve_write(100);
  ASSERT_TRUE(rsv);
  ring->abort_write(rsv);

  const std::string msg = "after abort";
  ASSERT_TRUE(ring->try_write(msg.data(), msg.size()));

  char buf[64];
  size_t n = ring->try_read(buf, sizeof(buf));
  ASSERT_EQ(n, msg.size());
  ASSERT_EQ(std::string_view(buf, n), msg);
  ASSERT_EQ(ring->try_read(buf, sizeof(buf)), 0u) << "ring should be empty";

  // commit_write with actual_size == 0 must behave as abort, not wedge the
  // consumer on an uncommitted slot.
  auto rsv2 = ring->try_reserve_write(50);
  ASSERT_TRUE(rsv2);
  ring->commit_write(rsv2, 0);
  ASSERT_TRUE(ring->try_write(msg.data(), msg.size()));
  n = ring->try_read(buf, sizeof(buf));
  ASSERT_EQ(std::string_view(buf, n), msg);

  // Aborted payload bytes must be reclaimed: fill the ring several times
  // over with aborted reservations; capacity must not leak.
  for (int i = 0; i < 100; ++i) {
    auto r = ring->try_reserve_write(1024);
    ASSERT_TRUE(r) << "capacity leaked after " << i << " aborts";
    ring->abort_write(r);
    // Consumer view must skip the aborted slot and report empty.
    ASSERT_FALSE(ring->try_read_view());
  }
}

// A claimed-but-uncommitted slot must not hang the consumer inside try_read /
// try_read_view; it reports empty and retries on the next call.
TEST(LockFreeRingBuffer, UncommittedSlotDoesNotHangReader)
{
  LockFreeRingBuffer::remove("test_uncommitted");
  auto ring = LockFreeRingBuffer::create("test_uncommitted", 4096);
  ASSERT_NE(ring, nullptr);

  auto rsv = ring->try_reserve_write(100);
  ASSERT_TRUE(rsv);

  // No commit yet: reads must return "empty" after the bounded spin instead
  // of blocking forever.
  char buf[256];
  ASSERT_EQ(ring->try_read(buf, sizeof(buf)), 0u);
  ASSERT_FALSE(ring->try_read_view());

  // Late commit: the message becomes readable.
  std::memset(rsv.data, 0xAB, 100);
  ring->commit_write(rsv, 100);
  ASSERT_EQ(ring->try_read(buf, sizeof(buf)), 100u);
  for (size_t i = 0; i < 100; ++i)
    ASSERT_EQ(static_cast<uint8_t>(buf[i]), 0xAB);
}

// npquicrouter recreates its rings on every start.  A backend that opened the
// old ones keeps them mapped and hears nothing — and nothing about the
// mapping itself says so.  segment_id_of(name) against the mapped ring's
// segment_id() is what the HTTP/3 server polls to notice and reattach.
TEST(LockFreeRingBuffer, SegmentIdTracksRecreatedName)
{
  const std::string name = "test_segment_recreate";
  LockFreeRingBuffer::remove(name);

  auto creator = LockFreeRingBuffer::create(name, 4096);
  auto reader  = LockFreeRingBuffer::open(name);
  ASSERT_EQ(creator->segment_id(), reader->segment_id());
  ASSERT_EQ(LockFreeRingBuffer::segment_id_of(name), reader->segment_id());

  // The router goes away (its destructor unlinks the name)...
  creator.reset();
  EXPECT_FALSE(LockFreeRingBuffer::segment_id_of(name).has_value());

  // ...and a new one creates the ring again under the same name.
  auto recreated = LockFreeRingBuffer::create(name, 4096);
  const auto now = LockFreeRingBuffer::segment_id_of(name);
  ASSERT_TRUE(now.has_value());
  EXPECT_EQ(*now, recreated->segment_id());
  EXPECT_NE(*now, reader->segment_id());

  // The stale reader is exactly the failure: a write to the name's ring never
  // reaches it.  Reopening by name is the cure.
  const char msg[] = "after restart";
  ASSERT_TRUE(recreated->try_write(msg, sizeof(msg)));
  char buf[64] = {};
  EXPECT_EQ(reader->try_read(buf, sizeof(buf)), 0u);

  reader = LockFreeRingBuffer::open(name);
  EXPECT_EQ(reader->segment_id(), *now);
  ASSERT_EQ(reader->try_read(buf, sizeof(buf)), sizeof(msg));
  EXPECT_STREQ(buf, msg);
}

// A reader killed while it sleeps must not take the ring down with it.
//
// The wake-up used to be a process-shared mutex + condvar in the header.  A
// reader waking up retakes the mutex, and one SIGKILLed at that moment left
// it locked for good: the next producer to notify blocked forever.  In
// production that producer was npquicrouter's event loop, and a
// `docker rm -f` of one backend stopped every site behind the router.  This
// kills a reader at random points of its wait loop, many times, and after
// each kill requires a write and a read to go through.  Against the mutex it
// fails within a few rounds: Boost here notices the dead owner and throws
// lock_exception from the producer; the router's build blocked instead.
// Either way the producer was done for.
namespace {
extern "C" void wake_watchdog(int)
{
  static const char msg[] =
      "KilledReaderDoesNotBlockProducers: producer blocked after a reader "
      "was killed mid-wait (orphaned wake-up lock)\n";
  (void)!::write(2, msg, sizeof(msg) - 1);
  ::_exit(1);
}
} // namespace

TEST(LockFreeRingBuffer, KilledReaderDoesNotBlockProducers)
{
  const std::string name = "test_killed_reader";
  LockFreeRingBuffer::remove(name);
  auto ring = LockFreeRingBuffer::create(name, 64 * 1024);

  std::signal(SIGALRM, wake_watchdog);
  std::mt19937 rng(12345);
  std::uniform_int_distribution<int> delay_us(0, 3000);

  constexpr int kRounds = 300;
  for (int round = 0; round < kRounds; ++round) {
    const pid_t child = ::fork();
    ASSERT_NE(child, -1);
    if (child == 0) {
      // A reader with nothing to read: the idle HTTP/3 ingress thread, sped
      // up.
      // Never return into gtest from here: a child that unwound would run
      // the rest of the suite as a second process.
      //
      // Zero timeouts keep it cycling through the wait machinery, so a kill
      // lands inside it often rather than once in a few hundred tries.
      try {
        auto reader = LockFreeRingBuffer::open(name);
        uint32_t sink = 0;
        for (;;) {
          reader->read_with_timeout(&sink, sizeof(sink),
                                    std::chrono::milliseconds(0));
          reader->wait_for_readable(std::chrono::milliseconds(0));
        }
      } catch (...) {
      }
      ::_exit(2);
    }

    ::usleep(static_cast<useconds_t>(delay_us(rng)));
    ::kill(child, SIGKILL);
    int status = 0;
    ASSERT_EQ(::waitpid(child, &status, 0), child);

    // With the reader gone mid-wait, a producer and a reader must still get
    // through.  alarm() turns a deadlock into a failure instead of a hang.
    ::alarm(5);
    const uint32_t msg = static_cast<uint32_t>(round);
    ASSERT_TRUE(ring->try_write(&msg, sizeof(msg)));
    uint32_t got = 0;
    ASSERT_EQ(ring->read_with_timeout(&got, sizeof(got),
                                      std::chrono::milliseconds(1000)),
              sizeof(got));
    EXPECT_EQ(got, msg);
    ring->wait_for_readable(std::chrono::milliseconds(1)); // must time out
    ::alarm(0);
  }
  std::signal(SIGALRM, SIG_DFL);
}

TEST(LockFreeRingBuffer, ReserveWaitingGetsRoomOnceTheReaderDrains)
{
  const std::string name = "test_ring_reserve_waiting_drain";
  LockFreeRingBuffer::remove(name);
  auto ring = LockFreeRingBuffer::create(name, 1024 * 1024, 512 * 1024);
  std::vector<char> message(512 * 1024, 'x');
  while (ring->try_write(message.data(), message.size())) {}

  std::thread reader([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    std::vector<char> out(message.size());
    EXPECT_EQ(ring->try_read(out.data(), out.size()), out.size());
  });

  std::atomic<bool> give_up{false};
  auto reservation =
      ring->reserve_write_waiting(message.size(), std::chrono::seconds(5), give_up);
  EXPECT_TRUE(reservation);
  if (reservation)
    ring->abort_write(reservation);
  reader.join();
  LockFreeRingBuffer::remove(name);
}

TEST(LockFreeRingBuffer, ReserveWaitingGivesUp)
{
  const std::string name = "test_ring_reserve_waiting_give_up";
  LockFreeRingBuffer::remove(name);
  auto ring = LockFreeRingBuffer::create(name, 1024 * 1024, 512 * 1024);
  std::vector<char> message(512 * 1024, 'x');
  while (ring->try_write(message.data(), message.size())) {}

  std::atomic<bool> give_up{false};
  auto started = std::chrono::steady_clock::now();
  EXPECT_FALSE(ring->reserve_write_waiting(message.size(), std::chrono::milliseconds(20), give_up));
  const auto waited = std::chrono::steady_clock::now() - started;
  EXPECT_GE(waited, std::chrono::milliseconds(20));
  EXPECT_LT(waited, std::chrono::seconds(5));

  give_up = true;
  started = std::chrono::steady_clock::now();
  EXPECT_FALSE(ring->reserve_write_waiting(message.size(), std::chrono::seconds(30), give_up));
  EXPECT_LT(std::chrono::steady_clock::now() - started, std::chrono::seconds(5));
  LockFreeRingBuffer::remove(name);
}
