// Copyright (c) 2021-2025, Nikita Pennie <nikitapnn1@gmail.com>
// SPDX-License-Identifier: MIT

#pragma once

#include <nprpc/config_default.hpp>
#include <nprpc/impl/process_identity.hpp>

#include <atomic>
#if defined(__APPLE__)
#include <boost/interprocess/managed_mapped_file.hpp>
#include <limits.h>
#include <unistd.h>
#else
#include <boost/interprocess/managed_shared_memory.hpp>
#endif
#include <boost/interprocess/sync/interprocess_condition.hpp>
#include <boost/interprocess/sync/interprocess_mutex.hpp>
#include <boost/interprocess/sync/scoped_lock.hpp>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>

// A reader can sleep on wake_seq itself: a futex on Linux,
// os_sync_wait_on_address on macOS.  Elsewhere it is a process-shared condvar.
#if defined(__linux__) || defined(__APPLE__)
#define NPRPC_SHM_HAS_FUTEX 1
#else
#define NPRPC_SHM_HAS_FUTEX 0
#endif

namespace nprpc::impl {

#if defined(__APPLE__)
// On macOS the rings are mapped files.  POSIX shared memory there takes names
// of 31 characters at most, cannot be listed, and has no inode to tell one
// object from another of the same name.
using ManagedShm = boost::interprocess::managed_mapped_file;
#else
using ManagedShm = boost::interprocess::managed_shared_memory;
#endif

// The directory the segments are files in, without a trailing slash.  On macOS
// this is private to the user, and the same for all of their processes
// whatever TMPDIR says; the cache directory rather than the temporary one,
// which the system clears of files that look unused.
inline const std::string& shm_dir()
{
#if defined(__APPLE__)
  static const std::string dir = [] {
    char buf[PATH_MAX];
    const size_t n = ::confstr(_CS_DARWIN_USER_CACHE_DIR, buf, sizeof(buf));
    std::string path = n > 0 && n <= sizeof(buf) ? buf : "/tmp";
    while (path.size() > 1 && path.back() == '/')
      path.pop_back();
    return path;
  }();
#else
  static const std::string dir = "/dev/shm";
#endif
  return dir;
}

// Lock-free ring buffer for multiple producers, single consumer (MPSC).
// Uses memory-mapped shared memory with a mirrored payload mapping for
// true zero-copy IPC.
//
// Two-ring design:
//
// SHM layout:
// +-----------------------------------------+
// | RingBufferHeader  (page 0, metadata)    |
// +-----------------------------------------+
// | SlotHeader[N]     (fixed-size, no mirror)|  <- header ring
// +-----------------------------------------+
// | Payload ring × 2  (mirrored mapping)    |  <- variable-length data
// +-----------------------------------------+
//
// SlotHeader lives at a stable virtual address: headers[seq % N].
// actual_size is always at the same offset within SlotHeader, so consumer
// can zero it reliably regardless of payload size — the root correctness
// problem of the previous single-ring design.
//
// Cursors pack both ring positions into a single 64-bit word:
// [63:48] slot counter (mod 2^16), [47:0] payload byte offset (mod
// buffer_size).  Packing makes the slot claim, the payload claim and both
// capacity checks one atomic CAS, which is what makes multiple concurrent
// producers safe:
//  - the capacity check and the claim are atomic, so racing producers
//    cannot collectively overcommit the payload ring;
//  - payload offsets are assigned in slot order, so the consumer's cursor
//    update (payload_off + claimed_size of the slot it just consumed) is
//    always the exact start of the next live message's payload.
//
// Producer protocol (try_write / try_reserve_write + commit_write):
//   1. CAS write_cursor → claims header slot s = slot(old) % N and
//      claimed_size payload bytes at payload(old).  Fails (ring full) if
//      either the slot ring or the payload ring lacks capacity relative to
//      an acquire-loaded snapshot of read_cursor; a stale snapshot only
//      under-reports free space, never over-reports it.
//   2. Zero headers[s].actual_size (release) — stable address, always correct.
//   3. Store headers[s].claimed_size, headers[s].payload_off.
//   4. Fill data at payload_region + payload_off.
//   5. Release-store headers[s].actual_size != 0 — commit signal.
//
// Consumer protocol (try_read_view):
//   1. Spin (bounded) on headers[slot(read_cursor) % N].actual_size != 0;
//      returns empty if the producer hasn't committed yet (slow or dead) —
//      the read cursor doesn't move, so the next call retries the slot.
//   2. Read claimed_size / payload_off from header; both are validated
//      before use (they live in shared memory a peer can scribble on).
//   3. actual_size == kSlotSkipped → aborted write: release the slot and
//      its payload bytes, continue with the next slot.
//   4. Return ReadView pointing into payload ring; the kSlotHasFds bit of
//      actual_size becomes ReadView::has_fds.
//   5. commit_read() zeros actual_size (release), then release-stores
//      read_cursor = {slot+1, (payload_off + claimed_size) % buffer_size}.
//
// Synchronization:
// - write_cursor: claimed via CAS (acq_rel); loaded with acquire, so that a
//   producer reads read_cursor after it.
// - actual_size: zero at init, release-zeroed by consumer, release-set by
//   producer.
// - read_cursor: single-consumer, release store so producers' acquire load
//   sees both the zeroed actual_size and the consumer's finished payload
//   reads before the space is reused.

// Number of header slots.  Must be a power of two.
static constexpr uint32_t kRingSlots = 1024;

// actual_size sentinel: the slot was reserved but the write was aborted
// (abort_write / commit_write with size 0).  The consumer releases the slot
// and its claimed payload bytes without delivering anything.  Cannot collide
// with a real size: max_message_size is far below 2^32 - 1.
static constexpr uint32_t kSlotSkipped = 0xFFFFFFFFu;

// actual_size flag: file descriptors were sent for this message over the
// channel's side socket (ShmFdLink), tagged with its slot.  Leaves 31 bits
// for the size; max_message_size stays below kSlotSkipped & ~kSlotHasFds so
// a flagged size can never read as the skip marker.
static constexpr uint32_t kSlotHasFds = 0x80000000u;
static constexpr uint32_t kMaxRingMessageSize = 0x7FFFFFFEu;

// The slot counter lives in 16 bits and wraps mod 2^16; slot(counter) %
// kRingSlots is only stable across that wrap if kRingSlots divides 2^16.
static_assert((kRingSlots & (kRingSlots - 1)) == 0,
              "kRingSlots must be a power of two");
static_assert(kRingSlots <= (1u << 16),
              "slot counter is 16 bits; kRingSlots must divide 2^16");

// Packed-cursor helpers.
inline constexpr uint32_t kCursorSlotShift   = 48;
inline constexpr uint64_t kCursorPayloadMask = (uint64_t(1) << kCursorSlotShift) - 1;

inline constexpr uint16_t cursor_slot(uint64_t c)
{
  return static_cast<uint16_t>(c >> kCursorSlotShift);
}
inline constexpr uint64_t cursor_payload(uint64_t c)
{
  return c & kCursorPayloadMask;
}
inline constexpr uint64_t pack_cursor(uint16_t slot, uint64_t payload)
{
  return (static_cast<uint64_t>(slot) << kCursorSlotShift) | payload;
}

// Per-slot metadata stored in the fixed-size header ring.
// Each instance lives at headers[seq % kRingSlots] — a stable address
// independent of payload size.
struct alignas(16) SlotHeader {
  std::atomic<uint32_t> actual_size{0};  // 0 = uncommitted; kSlotSkipped = aborted; else commit signal
  uint32_t              claimed_size{0}; // payload bytes reserved
  uint64_t              payload_off{0};  // byte offset into payload ring
};
static_assert(sizeof(SlotHeader) == 16, "SlotHeader must be 16 bytes");

struct alignas(64) RingBufferHeader {
  // Packed producer cursor: {slot counter, payload offset} (see pack_cursor).
  // Claimed by producers with a single CAS so capacity check + claim are
  // atomic and payload offsets are assigned in slot order.
  alignas(64) std::atomic<uint64_t> write_cursor{0};

  // Packed consumer cursor: advanced only by the single consumer.  One
  // atomic word so producers always see a consistent (slot, payload)
  // snapshot for their capacity checks.
  alignas(64) std::atomic<uint64_t> read_cursor{0};

  // Fixed at creation
  size_t   buffer_size;        // Payload ring size in bytes
  uint32_t max_message_size;   // Maximum single message size

  // For blocking reads on platforms without futexes.  With one both are
  // unused (see wake_seq) but stay, so that no field after them moves and a
  // process built before the change still finds every field where it was.
  boost::interprocess::interprocess_mutex   mutex;
  boost::interprocess::interprocess_condition data_available;
  // Number of threads currently sleeping in read_with_timeout().
  // Producers check this before acquiring the mutex: if 0, skip the notify.
  std::atomic<uint32_t> waiting_readers{0};

  // Set to 1 by the producer's channel when it closes down cleanly, so the
  // consumer can tell "peer went away" from "peer has nothing to say".  Only
  // covers the graceful case — a killed process never gets to set it, which
  // is what the peer-process liveness probe is for (see ProcessIdentity).
  std::atomic<uint32_t> writer_detached{0};

  // Which process produces into this ring, published when its channel opens.
  // The consumer probes it to catch a producer that died without ever
  // reaching writer_detached.  Publish start_token and pid_ns first, then
  // pid: a non-zero pid (acquire) is the signal that the others are readable.
  std::atomic<uint64_t> writer_start_token{0};
  std::atomic<uint32_t> writer_pid{0};

  // The writer's pid namespace (ProcessIdentity::pid_ns).  Last in the
  // struct so that a reader built before it never looks at it; a ring made
  // by such a writer leaves it 0, which means "judge by pid alone".
  std::atomic<uint64_t> writer_pid_ns{0};

  // Futex wake-up: producers bump it after publishing and FUTEX_WAKE when a
  // reader is waiting; a reader FUTEX_WAITs on the value it saw.  It replaces
  // mutex + data_available because a lock shared between processes is one a
  // process can die holding.  A reader SIGKILLed on its way out of a wait
  // — every 10 ms, for an idle HTTP/3 ingress thread — left the mutex locked
  // for good, and the next producer to notify blocked on it: npquicrouter's
  // event loop, and with it every site behind the router.  A futex word has
  // no owner.  The worst a dead reader leaves behind is waiting_readers one
  // too high, which costs producers a spare wake syscall.
  std::atomic<uint32_t> wake_seq{0};

  RingBufferHeader(size_t buf_size, uint32_t max_msg_sz)
      : buffer_size(buf_size)
      , max_message_size(max_msg_sz)
  {
  }

  // Name `self` as this ring's writer (or owner, for an accept ring).
  void publish_writer(const ProcessIdentity& self) noexcept
  {
    writer_start_token.store(self.start_token, std::memory_order_relaxed);
    writer_pid_ns.store(self.pid_ns, std::memory_order_relaxed);
    // Release: a non-zero pid tells a reader the other fields are readable.
    writer_pid.store(self.pid, std::memory_order_release);
  }

  // Who publish_writer() named; pid 0 while nobody has.
  ProcessIdentity writer() const noexcept
  {
    const uint32_t pid = writer_pid.load(std::memory_order_acquire);
    if (pid == 0)
      return {};
    return ProcessIdentity{pid,
                           writer_start_token.load(std::memory_order_relaxed),
                           writer_pid_ns.load(std::memory_order_relaxed)};
  }
};

// Which shared-memory object a ring is, as opposed to what it is called.
//
// A name is only a pointer: remove() unlinks it and a later create() points
// it at a new object, while every process that had the old one mapped keeps
// the old one — alive, readable, writable, and read or written by nobody
// else.  Comparing identities is how a peer that did not do the recreating
// finds out it happened.
struct ShmSegmentId {
  uint64_t dev = 0;
  uint64_t ino = 0;
  friend bool operator==(const ShmSegmentId&, const ShmSegmentId&) = default;
};

class LockFreeRingBuffer
{
public:
  // Configuration for continuous circular buffer (variable-sized messages)
  static constexpr size_t DEFAULT_BUFFER_SIZE = NPRPC_DEFAULT_SHM_RING_BUFFER_SIZE;

  // Create new ring buffer in shared memory.
  //
  // max_message_size 0 means "as large as this ring can carry", which is one
  // byte short of buffer_size — the claim reserves size + 1.  A caller that
  // wants messages to queue rather than fill the ring passes a fraction of
  // buffer_size instead; SharedMemoryChannel passes half.
  static std::unique_ptr<LockFreeRingBuffer>
  create(const std::string& name, size_t buffer_size = DEFAULT_BUFFER_SIZE, size_t max_message_size = 0);

  // Open existing ring buffer
  static std::unique_ptr<LockFreeRingBuffer> open(const std::string& name);

  // Who produces into this ring, read without mapping the ring itself.
  //
  // For a sweep deciding whether a segment is still in use: nullopt means
  // "not a ring of ours, or unreadable", which must be left alone; a value
  // with pid 0 means the ring exists but nobody has claimed it yet, which
  // must also be left alone.  Only a pid whose process is provably gone is
  // evidence of anything.
  static std::optional<ProcessIdentity> peek_owner(const std::string& name);

  // Remove shared memory region (call when destroying channel)
  static void remove(const std::string& name);

  // The object `name` points at right now, or nullopt if nothing is called
  // that.  One shm_open and one fstat: cheap enough to poll once a second.
  static std::optional<ShmSegmentId> segment_id_of(const std::string& name);

  // The object this ring mapped, fixed when it was created or opened.
  // Differs from segment_id_of(name()) once the name has been recreated.
  const ShmSegmentId& segment_id() const noexcept { return segment_id_; }
  const std::string& name() const noexcept { return name_; }

  ~LockFreeRingBuffer();

  // Non-blocking write
  // Returns true if message was written, false if buffer full
  bool try_write(const void* data, size_t size);

  // Non-blocking read
  // Returns number of bytes read (0 if empty)
  size_t try_read(void* buffer, size_t buffer_size);

  // Blocking read with timeout
  // Returns number of bytes read (0 on timeout)
  size_t read_with_timeout(void* buffer,
                           size_t buffer_size,
                           std::chrono::milliseconds timeout);

  // Block until the ring is non-empty or timeout expires.
  // Spins briefly (yield-based) before falling asleep via the condvar so the
  // fast path (data arrives quickly) pays zero syscall cost.
  // Safe to call from a spinning consumer thread to eliminate the nanosleep
  // pattern while remaining correct for cross-process signaling.
  void wait_for_readable(std::chrono::milliseconds timeout = std::chrono::milliseconds(10));

  // A timeout that never expires: sleep until data or a wake_readers().
  // Needs NPRPC_SHM_HAS_FUTEX — elsewhere it is a process-shared condvar, and a wake
  // sent before the waiter takes its mutex is lost, so callers there keep a
  // finite timeout to recheck what they are waiting on.
  static constexpr std::chrono::milliseconds kWaitForever{-1};

  // The ring's wake counter, for a reader that checks some flag of its own
  // before sleeping.  Taken *before* the check and handed to
  // wait_for_readable(timeout, token): a wake_readers() that lands anywhere
  // after this point — between the check and the sleep included — then ends
  // the sleep instead of being lost.  Without it, a reader that sleeps with
  // no timeout can miss the one wake that was meant for it and sleep forever.
  uint32_t wake_token() const noexcept;

  // wait_for_readable, sleeping against a token from wake_token().
  void wait_for_readable(std::chrono::milliseconds timeout, uint32_t token);

  // Wake every reader sleeping in wait_for_readable / read_with_timeout, so it
  // rechecks whatever it is waiting on (a channel shutting down, say).
  void wake_readers();

  //--------------------------------------------------------------------------
  // Zero-copy API for direct buffer access
  //--------------------------------------------------------------------------

  struct WriteReservation {
    uint8_t* data;       // Pointer to write data (into payload ring)
    size_t   max_size;   // Maximum bytes that can be written (== reserved size)
    uint64_t slot_idx;   // Internal: slot counter claimed from write_cursor
    bool     valid;      // true if reservation succeeded

    explicit operator bool() const { return valid; }
  };

  struct ReadView {
    const uint8_t* data;     // Pointer to message data (into payload ring)
    size_t         size;     // Message size in bytes
    uint64_t       slot_idx; // Internal: slot counter from read_cursor
    bool           valid;    // true if read succeeded
    bool           has_fds = false; // descriptors were sent for this slot

    explicit operator bool() const { return valid; }
  };

  // Reserve space for writing a message (zero-copy write)
  // Call commit_write() after writing to complete the operation
  // @param min_size Minimum size you need (will fail if not available)
  // @return WriteReservation with pointer and max_size (full available
  // space), or invalid if no space
  WriteReservation try_reserve_write(size_t min_size);

  // try_reserve_write, waiting up to `timeout` for the reader to make room.
  // Gives up early once `give_up` is set. Nothing wakes a writer, so this polls.
  WriteReservation reserve_write_waiting(size_t min_size,
                                         std::chrono::milliseconds timeout,
                                         const std::atomic<bool>& give_up);

  // Commit a reserved write with the actual size written
  // Must be called after try_reserve_write() with the actual bytes written.
  // actual_size == 0 is treated as abort_write() (the consumer would
  // otherwise wait forever for the commit signal).
  // has_fds marks the message as having descriptors on the side socket.
  void commit_write(const WriteReservation& reservation,
                    size_t actual_size,
                    bool has_fds = false);

  // Abort a reserved write: commits a skip marker so the consumer releases
  // the slot and its payload bytes without delivering anything.  Call on
  // error paths where the payload cannot be produced after
  // try_reserve_write() succeeded — a reservation that is neither committed
  // nor aborted stalls the ring at that slot.
  void abort_write(const WriteReservation& reservation);

  // Get a read view into the ring buffer (zero-copy read)
  // Call commit_read() after processing to advance read pointer
  // @return ReadView with data pointer, or invalid if empty
  ReadView try_read_view();

  // Commit a read, advancing the read pointer
  void commit_read(const ReadView& view);

  // Statistics
  size_t buffer_size() const { return header_->buffer_size; }
  size_t available_bytes() const;
  bool is_empty() const;
  bool is_full(size_t message_size) const;

  // Access to header for synchronization (used by SharedMemoryChannel)
  RingBufferHeader* header() { return header_; }

private:
  LockFreeRingBuffer(const std::string& name,
                     ManagedShm&& shm,
                     RingBufferHeader* header,
                     SlotHeader*       slot_headers,
                     uint8_t*          payload_region,
                     void*             mirror_base,
                     size_t            ring_window,
                     bool              is_creator,
                     ShmSegmentId      segment_id);

  // Calculate total shared memory size needed
  static size_t calculate_shm_size(size_t buffer_size);

  // Atomically claim one header slot and `size` payload bytes with a single
  // CAS on write_cursor.  Returns false if either ring is full.
  bool claim_slot_and_payload(size_t size,
                              uint16_t& slot_out,
                              uint64_t& payload_off_out);

  // Helper to calculate used payload bytes
  size_t used_payload_bytes() const;

  // After a commit or abort: wake a reader sleeping for data, if any.
  void notify_reader();

  // Sleep until a producer notifies or `timeout` passes, unless the ring
  // already has something.  The caller has registered in waiting_readers.
  void sleep_until_notified(std::chrono::milliseconds timeout);
  void sleep_until_notified(std::chrono::milliseconds timeout, uint32_t seen);

  std::string name_;
  ManagedShm shm_;
  RingBufferHeader* header_;
  SlotHeader*       slot_headers_; // Fixed-size header ring (kRingSlots entries)
  uint8_t*          payload_region_; // Points to start of mirrored payload region
  void*             mirror_base_;    // Base address for munmap
  size_t            ring_window_;    // Size of each mapped window (page-aligned)
  bool              is_creator_;     // Should we remove shm on destruction?
  ShmSegmentId      segment_id_;
};

// Helper: Generate unique names for shared memory regions
inline std::string make_shm_name(const std::string& channel_id,
                                 const std::string& direction)
{
  return "/nprpc_" + channel_id + "_" + direction;
}

} // namespace nprpc::impl
