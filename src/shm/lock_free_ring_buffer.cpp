// Copyright (c) 2021-2025, Nikita Pennie <nikitapnn1@gmail.com>
// SPDX-License-Identifier: MIT

#include "../logging.hpp"
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#if defined(__linux__)
#include <linux/futex.h>
#include <sys/syscall.h>
#elif defined(__APPLE__)
#include <os/os_sync_wait_on_address.h>
#endif
#include <unistd.h>

#include <boost/date_time/posix_time/posix_time_types.hpp>
#include <boost/interprocess/mapped_region.hpp>
#include <boost/interprocess/shared_memory_object.hpp>

#include <thread>

#include <nprpc/common.hpp>
#include <nprpc/impl/lock_free_ring_buffer.hpp>
#include <nprpc/impl/nprpc_impl.hpp>

namespace nprpc::impl {

// Helper to get page size
static size_t get_page_size()
{
  static size_t page_size = static_cast<size_t>(sysconf(_SC_PAGE_SIZE));
  return page_size;
}

// SHM layout:
//
//  [0 .. page_size)                          — page 0: RingBufferHeader (Boost)
//  [page_size .. page_size+header_ring_sz)   — SlotHeader[kRingSlots] (plain map)
//  [page_size+header_ring_sz .. total)       — payload data (mirrored separately)
//
// Header ring: NOT mirrored. SlotHeader[s] is always at a stable virtual
// address (shm_base + page_size + s*sizeof(SlotHeader)); direct index access,
// no wrap-boundary issue, actual_size always at the same offset.
//
// Payload ring: mirrored (2× ring_window). Variable-length payloads can straddle
// the ring boundary; the double-mmap lets the caller use a single memcpy.

static size_t round_up_page(size_t n)
{
  size_t page = get_page_size();
  return (n + page - 1) & ~(page - 1);
}

// Page-aligned size of SlotHeader[kRingSlots] in SHM.
static size_t header_ring_bytes()
{
  return round_up_page(kRingSlots * sizeof(SlotHeader));
}

// How long the consumer waits for a claimed slot to be committed before
// giving up and reporting "empty".  Covers the producer's window between
// the write_cursor CAS and the actual_size commit store (two plain stores
// plus the payload memcpy).  A very large memcpy can exceed this — the read
// cursor doesn't move, so the next call simply retries the slot; a producer
// that died mid-write stalls the ring but no longer hangs the consumer
// inside a try_ function.
static constexpr int kCommitSpinYields = 1024;

#if NPRPC_SHM_HAS_FUTEX
// A futex on the header's wake_seq.  Not FUTEX_PRIVATE: the word lives in
// shared memory and the waiter and the waker are different processes.  The
// _SHARED flags say the same on macOS.
static_assert(sizeof(std::atomic<uint32_t>) == sizeof(uint32_t) &&
                  std::atomic<uint32_t>::is_always_lock_free,
              "futex needs a plain 32-bit word");

static void futex_wait(std::atomic<uint32_t>* word, uint32_t expected,
                       std::chrono::milliseconds timeout)
{
  // Negative is kWaitForever: no timespec, and the kernel waits for a wake.
  const auto ms = timeout.count();
#if defined(__APPLE__)
  // As below, any error means "go and look".
  if (ms < 0)
    ::os_sync_wait_on_address(word, expected, sizeof(uint32_t),
                              OS_SYNC_WAIT_ON_ADDRESS_SHARED);
  else if (ms > 0) // 0 is an invalid timeout here
    ::os_sync_wait_on_address_with_timeout(
        word, expected, sizeof(uint32_t), OS_SYNC_WAIT_ON_ADDRESS_SHARED,
        OS_CLOCK_MACH_ABSOLUTE_TIME, static_cast<uint64_t>(ms) * 1'000'000);
#else
  timespec ts{static_cast<time_t>(ms / 1000),
              static_cast<long>((ms % 1000) * 1'000'000)};
  // EAGAIN (the word already moved), EINTR and ETIMEDOUT all mean "go and
  // look": the caller rechecks the ring either way.
  ::syscall(SYS_futex, reinterpret_cast<uint32_t*>(word), FUTEX_WAIT,
            expected, ms < 0 ? nullptr : &ts, nullptr, 0);
#endif
}

static void futex_wake_all(std::atomic<uint32_t>* word)
{
#if defined(__APPLE__)
  // Fails with ENOENT when nobody is waiting, which is fine.
  ::os_sync_wake_by_address_all(word, sizeof(uint32_t),
                                OS_SYNC_WAKE_BY_ADDRESS_SHARED);
#else
  ::syscall(SYS_futex, reinterpret_cast<uint32_t*>(word), FUTEX_WAKE,
            INT32_MAX, nullptr, nullptr, 0);
#endif
}
#endif

// `name` with the leading slash every segment name has.
static std::string slashed(const std::string& name)
{
  return name.empty() || name[0] != '/' ? "/" + name : name;
}

// What Boost.Interprocess calls the segment, and how to open and remove the
// object behind it.
static std::string managed_name(const std::string& name)
{
#if defined(__APPLE__)
  return shm_dir() + slashed(name);
#else
  return name;
#endif
}

static int open_segment(const std::string& name, int flags)
{
#if defined(__APPLE__)
  return ::open(managed_name(name).c_str(), flags | O_CLOEXEC);
#else
  return shm_open(slashed(name).c_str(), flags | O_CLOEXEC, 0600);
#endif
}

static bool remove_segment(const std::string& name)
{
#if defined(__APPLE__)
  return ::unlink(managed_name(name).c_str()) == 0;
#else
  return boost::interprocess::shared_memory_object::remove(name.c_str());
#endif
}

static ShmSegmentId segment_id_of_fd(int fd)
{
  struct stat st {};
  if (fstat(fd, &st) != 0)
    return {};
  return {static_cast<uint64_t>(st.st_dev), static_cast<uint64_t>(st.st_ino)};
}

// Shared mmap setup used by both create() and open().
static bool setup_mappings(int fd,
                           size_t page_size,
                           size_t hdr_ring_sz,
                           size_t ring_window,
                           SlotHeader** slot_headers_out,
                           uint8_t**    payload_region_out,
                           void**       mirror_base_out)
{
  // Map the slot-header region (plain, no mirror).
  void* hdr_map = mmap(nullptr, hdr_ring_sz,
                       PROT_READ | PROT_WRITE, MAP_SHARED,
                       fd, static_cast<off_t>(page_size));
  if (hdr_map == MAP_FAILED) {
    NPRPC_LOG_ERROR("mmap slot header ring failed: {}", strerror(errno));
    return false;
  }
  *slot_headers_out = static_cast<SlotHeader*>(hdr_map);

  // Reserve 2× ring_window for the mirrored payload mapping.
  size_t payload_offset = page_size + hdr_ring_sz;
  void* reserved = mmap(nullptr, 2 * ring_window, PROT_NONE,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (reserved == MAP_FAILED) {
    munmap(hdr_map, hdr_ring_sz);
    NPRPC_LOG_ERROR("mmap reserve for payload failed: {}", strerror(errno));
    return false;
  }

  void* first = mmap(reserved, ring_window, PROT_READ | PROT_WRITE,
                     MAP_SHARED | MAP_FIXED, fd,
                     static_cast<off_t>(payload_offset));
  if (first == MAP_FAILED || first != reserved) {
    munmap(hdr_map, hdr_ring_sz);
    munmap(reserved, 2 * ring_window);
    NPRPC_LOG_ERROR("mmap first payload window failed: {}", strerror(errno));
    return false;
  }

  void* second_addr = static_cast<uint8_t*>(reserved) + ring_window;
  void* second = mmap(second_addr, ring_window, PROT_READ | PROT_WRITE,
                      MAP_SHARED | MAP_FIXED, fd,
                      static_cast<off_t>(payload_offset));
  if (second == MAP_FAILED || second != second_addr) {
    munmap(first, ring_window);
    munmap(hdr_map, hdr_ring_sz);
    munmap(reserved, 2 * ring_window);
    NPRPC_LOG_ERROR("mmap second payload window failed: {}", strerror(errno));
    return false;
  }

  *payload_region_out = static_cast<uint8_t*>(reserved);
  *mirror_base_out    = reserved;
  return true;
}

size_t LockFreeRingBuffer::calculate_shm_size(size_t buffer_size)
{
  size_t page_size = get_page_size();
  return page_size + header_ring_bytes() + buffer_size;
}

std::unique_ptr<LockFreeRingBuffer>
LockFreeRingBuffer::create(const std::string& name, size_t buffer_size, size_t max_message_size)
{
  try {
    // Payload offsets live in the low 48 bits of the packed cursors.
    if (buffer_size >= (uint64_t(1) << kCursorSlotShift))
      throw std::runtime_error("buffer_size exceeds 48-bit payload cursor range");

    // A message the ring cannot hold would be a send that fails every time
    // rather than one that waits, so the limit is capped at what a claim can
    // actually reserve.  0 asks for exactly that cap.
    if (max_message_size == 0 || max_message_size >= buffer_size)
      max_message_size = buffer_size - 1;
    // The slot header stores it in 31 bits (the top one is kSlotHasFds); a
    // ring bigger than 2 GiB would otherwise wrap it round to something small
    // and confusing.
    if (max_message_size > kMaxRingMessageSize)
      max_message_size = kMaxRingMessageSize;

    size_t page_size   = get_page_size();
    size_t hdr_ring_sz = header_ring_bytes();
    size_t ring_window = round_up_page(buffer_size);
    // Size the file to the page-aligned mapping window, not buffer_size:
    // wrapping messages spill into [buffer_size, ring_window) through the
    // mirror, and MAP_SHARED stores past EOF are undefined.
    size_t total_size  = page_size + hdr_ring_sz + ring_window;

    ManagedShm shm(boost::interprocess::create_only,
                   managed_name(name).c_str(), total_size);

    auto* header = shm.construct<RingBufferHeader>("header")(
        buffer_size, static_cast<uint32_t>(max_message_size));
    if (!header)
      throw std::runtime_error("Failed to construct RingBufferHeader");

    {
      uint8_t* shm_base  = static_cast<uint8_t*>(shm.get_address());
      size_t   hdr_end   = (reinterpret_cast<uint8_t*>(header) - shm_base) + sizeof(RingBufferHeader);
      if (hdr_end > page_size)
        throw std::runtime_error("RingBufferHeader doesn't fit in first page");
    }

    int fd = open_segment(name, O_RDWR);
    if (fd == -1)
      throw std::runtime_error(std::string("open segment: ") + strerror(errno));

    SlotHeader* slot_headers   = nullptr;
    uint8_t*    payload_region = nullptr;
    void*       mirror_base    = nullptr;
    bool ok = setup_mappings(fd, page_size, hdr_ring_sz, ring_window,
                             &slot_headers, &payload_region, &mirror_base);
    const ShmSegmentId segment_id = segment_id_of_fd(fd);
    close(fd);
    if (!ok)
      throw std::runtime_error("setup_mappings failed");

    // Zero-initialise the slot header array (actual_size must start at 0).
    std::memset(slot_headers, 0, hdr_ring_sz);

    NPRPC_LOG_INFO(
        "Created ring buffer '{}': payload={} bytes, {} header slots, "
        "payload mirror at {}",
        name, buffer_size, kRingSlots, static_cast<void*>(payload_region));

    return std::unique_ptr<LockFreeRingBuffer>(new LockFreeRingBuffer(
        name, std::move(shm), header, slot_headers, payload_region,
        mirror_base, ring_window, true, segment_id));

  } catch (const boost::interprocess::interprocess_exception& e) {
    NPRPC_LOG_ERROR("Failed to create ring buffer '{}': {}", name, e.what());
    throw;
  }
}

std::optional<ProcessIdentity>
LockFreeRingBuffer::peek_owner(const std::string& name)
{
  try {
    // open_only maps the segment but touches none of the payload, and the
    // mapping goes away with `shm` at the end of this scope.  No mirror
    // windows, no slot header mapping: the header is all a sweep reads.
    ManagedShm shm(boost::interprocess::open_only, managed_name(name).c_str());

    auto result = shm.find<RingBufferHeader>("header");
    if (result.first == nullptr)
      return std::nullopt;

    return result.first->writer();
  } catch (...) {
    // Someone else's segment, a truncated one, a name that stopped existing
    // between the directory listing and here.  All of them mean "not mine".
    return std::nullopt;
  }
}

std::unique_ptr<LockFreeRingBuffer>
LockFreeRingBuffer::open(const std::string& name)
{
  try {
    ManagedShm shm(boost::interprocess::open_only, managed_name(name).c_str());

    auto result = shm.find<RingBufferHeader>("header");
    if (result.first == nullptr)
      throw std::runtime_error("Header not found in shared memory");
    RingBufferHeader* header = result.first;

    size_t page_size   = get_page_size();
    size_t hdr_ring_sz = header_ring_bytes();
    size_t ring_window = round_up_page(header->buffer_size);

    int fd = open_segment(name, O_RDWR);
    if (fd == -1)
      throw std::runtime_error(std::string("open segment: ") + strerror(errno));

    SlotHeader* slot_headers   = nullptr;
    uint8_t*    payload_region = nullptr;
    void*       mirror_base    = nullptr;
    bool ok = setup_mappings(fd, page_size, hdr_ring_sz, ring_window,
                             &slot_headers, &payload_region, &mirror_base);
    const ShmSegmentId segment_id = segment_id_of_fd(fd);
    close(fd);
    if (!ok)
      throw std::runtime_error("setup_mappings failed");

    NPRPC_LOG_INFO(
        "Opened ring buffer '{}': payload={} bytes, payload mirror at {}",
        name, header->buffer_size, static_cast<void*>(payload_region));

    return std::unique_ptr<LockFreeRingBuffer>(new LockFreeRingBuffer(
        name, std::move(shm), header, slot_headers, payload_region,
        mirror_base, ring_window, false, segment_id));

  } catch (const boost::interprocess::interprocess_exception& e) {
    NPRPC_LOG_ERROR("Failed to open ring buffer '{}': {}", name, e.what());
    throw;
  }
}

std::optional<ShmSegmentId>
LockFreeRingBuffer::segment_id_of(const std::string& name)
{
  const int fd = open_segment(name, O_RDONLY);
  if (fd == -1)
    return std::nullopt;
  const ShmSegmentId id = segment_id_of_fd(fd);
  close(fd);
  return id;
}

void LockFreeRingBuffer::remove(const std::string& name)
{
  remove_segment(name);
  NPRPC_LOG_INFO("Removed ring buffer '{}'", name);
}

LockFreeRingBuffer::LockFreeRingBuffer(
    const std::string& name,
    ManagedShm&& shm,
    RingBufferHeader* header,
    SlotHeader*       slot_headers,
    uint8_t*          payload_region,
    void*             mirror_base,
    size_t            ring_window,
    bool              is_creator,
    ShmSegmentId      segment_id)
    : name_(name)
    , shm_(std::move(shm))
    , header_(header)
    , slot_headers_(slot_headers)
    , payload_region_(payload_region)
    , mirror_base_(mirror_base)
    , ring_window_(ring_window)
    , is_creator_(is_creator)
    , segment_id_(segment_id)
{
}

LockFreeRingBuffer::~LockFreeRingBuffer()
{
  if (slot_headers_)
    munmap(slot_headers_, header_ring_bytes());

  if (mirror_base_)
    munmap(mirror_base_, 2 * ring_window_);

  if (is_creator_) {
    auto ok = remove_segment(name_);
    if (!ok)
      NPRPC_LOG_WARN("Failed to remove shared memory for ring buffer '{}'", name_);
    else
      NPRPC_LOG_INFO("LockFreeRingBuffer destroyed and removed: '{}'", name_);
  }
}

size_t LockFreeRingBuffer::used_payload_bytes() const
{
  uint64_t w = cursor_payload(header_->write_cursor.load(std::memory_order_acquire));
  uint64_t r = cursor_payload(header_->read_cursor.load(std::memory_order_acquire));
  return static_cast<size_t>((w - r + header_->buffer_size) % header_->buffer_size);
}

bool LockFreeRingBuffer::claim_slot_and_payload(size_t size,
                                                uint16_t& slot_out,
                                                uint64_t& payload_off_out)
{
  const uint64_t B = header_->buffer_size;
  // Acquire, here and when the CAS below fails, so that read_cursor is read
  // after write_cursor.  The other way round (which ARM does with a relaxed
  // load, and x86 never) pairs a new write position with an old read one.
  // They can then be more than B apart, `used` wraps to something small, and
  // the claim overwrites messages nobody has read.
  uint64_t old_cursor = header_->write_cursor.load(std::memory_order_acquire);
  for (;;) {
    // Consumer cursor snapshot.  It may be stale, but no older than the one
    // the producer of old_cursor checked, so the two are never more than B
    // apart and stale only under-reports free space.
    uint64_t rd = header_->read_cursor.load(std::memory_order_acquire);

    uint16_t in_flight =
        static_cast<uint16_t>(cursor_slot(old_cursor) - cursor_slot(rd));
    if (in_flight >= kRingSlots)
      return false;

    uint64_t w_pay = cursor_payload(old_cursor);
    uint64_t used  = (w_pay - cursor_payload(rd) + B) % B;
    if (used + size + 1 > B)
      return false;

    // One CAS claims the slot and the payload bytes together: the checks
    // above are atomic with the claim, and payload offsets are handed out
    // in slot order.
    uint64_t new_cursor =
        pack_cursor(static_cast<uint16_t>(cursor_slot(old_cursor) + 1),
                    (w_pay + size) % B);
    if (header_->write_cursor.compare_exchange_weak(
            old_cursor, new_cursor,
            std::memory_order_acq_rel, std::memory_order_acquire)) {
      slot_out        = cursor_slot(old_cursor);
      payload_off_out = w_pay;
      return true;
    }
    // CAS failure reloaded old_cursor; re-check capacity against it.
  }
}

bool LockFreeRingBuffer::try_write(const void* data, size_t size)
{
  if (size == 0 || size > header_->max_message_size) {
    NPRPC_LOG_ERROR("Message size {} exceeds this ring's {} byte limit; raise "
                    "it with RpcBuilder::shm_channel_sizes on the server that "
                    "created the channel",
                    size, header_->max_message_size);
    return false;
  }

  uint16_t slot;
  uint64_t payload_off;
  if (!claim_slot_and_payload(size, slot, payload_off))
    return false;

  // --- Fill slot header ---
  SlotHeader& sh = slot_headers_[slot % kRingSlots];
  sh.actual_size.store(0, std::memory_order_release);
  sh.claimed_size = static_cast<uint32_t>(size);
  sh.payload_off  = payload_off;

  // Copy data (mirrored: single memcpy safe across wrap boundary).
  std::memcpy(payload_region_ + payload_off, static_cast<const uint8_t*>(data), size);

  // Commit: consumer's spin signal.
  sh.actual_size.store(static_cast<uint32_t>(size), std::memory_order_release);

  notify_reader();

  return true;
}

size_t LockFreeRingBuffer::try_read(void* buffer, size_t buffer_size)
{
  for (;;) {
    uint64_t rd = header_->read_cursor.load(std::memory_order_relaxed);
    uint64_t wr = header_->write_cursor.load(std::memory_order_acquire);
    if (cursor_slot(rd) == cursor_slot(wr))
      return 0;

    SlotHeader& sh = slot_headers_[cursor_slot(rd) % kRingSlots];

    // Bounded wait for the producer's commit signal.
    uint32_t actual_size = sh.actual_size.load(std::memory_order_acquire);
    for (int i = 0; actual_size == 0 && i < kCommitSpinYields; ++i) {
      std::this_thread::yield();
      actual_size = sh.actual_size.load(std::memory_order_acquire);
    }
    if (actual_size == 0)
      return 0; // not committed yet; cursor unchanged, next call retries

    uint32_t claimed_size = sh.claimed_size;
    uint64_t payload_off  = sh.payload_off;

    // Validate everything read from shared memory before using it — a buggy
    // or hostile peer controls these fields.
    if (claimed_size == 0 || claimed_size > header_->max_message_size ||
        payload_off >= header_->buffer_size) {
      NPRPC_LOG_ERROR("Corrupt slot header: claimed_size={}, payload_off={}",
                      claimed_size, payload_off);
      return 0;
    }

    if (actual_size == kSlotSkipped) {
      // Aborted write: release the slot and its payload bytes, try the next.
      sh.actual_size.store(0, std::memory_order_release);
      header_->read_cursor.store(
          pack_cursor(static_cast<uint16_t>(cursor_slot(rd) + 1),
                      (payload_off + claimed_size) % header_->buffer_size),
          std::memory_order_release);
      continue;
    }

    // The copy path has no way to hand descriptors on; a reader that can
    // takes try_read_view.
    actual_size &= ~kSlotHasFds;

    if (actual_size > claimed_size) {
      NPRPC_LOG_ERROR("Corrupt actual_size {} > claimed_size {}",
                      actual_size, claimed_size);
      return 0;
    }
    if (actual_size > buffer_size) {
      NPRPC_LOG_ERROR("Buffer too small: message={}, buffer={}", actual_size, buffer_size);
      return 0;
    }

    std::memcpy(static_cast<uint8_t*>(buffer),
                payload_region_ + payload_off, actual_size);

    sh.actual_size.store(0, std::memory_order_release);

    header_->read_cursor.store(
        pack_cursor(static_cast<uint16_t>(cursor_slot(rd) + 1),
                    (payload_off + claimed_size) % header_->buffer_size),
        std::memory_order_release);

    return actual_size;
  }
}

size_t LockFreeRingBuffer::read_with_timeout(void* buffer,
                                             size_t buffer_size,
                                             std::chrono::milliseconds timeout)
{
  size_t bytes = try_read(buffer, buffer_size);
  if (bytes > 0)
    return bytes;

  const auto deadline = std::chrono::steady_clock::now() + timeout;
  for (;;) {
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
        deadline - std::chrono::steady_clock::now());
    if (left.count() <= 0)
      return 0;
    header_->waiting_readers.fetch_add(1, std::memory_order_seq_cst);
    sleep_until_notified(left);
    header_->waiting_readers.fetch_sub(1, std::memory_order_relaxed);
    if ((bytes = try_read(buffer, buffer_size)) > 0)
      return bytes;
  }
}

size_t LockFreeRingBuffer::available_bytes() const
{
  size_t used = used_payload_bytes();
  return header_->buffer_size - used - 1;
}

bool LockFreeRingBuffer::is_empty() const
{
  uint64_t rd = header_->read_cursor.load(std::memory_order_relaxed);
  uint64_t wr = header_->write_cursor.load(std::memory_order_acquire);
  return cursor_slot(rd) == cursor_slot(wr);
}

bool LockFreeRingBuffer::is_full(size_t message_size) const
{
  return message_size + 1 > available_bytes();
}

//------------------------------------------------------------------------------
// Zero-copy API
//------------------------------------------------------------------------------

LockFreeRingBuffer::WriteReservation
LockFreeRingBuffer::try_reserve_write(size_t min_size)
{
  if (min_size == 0 || min_size > header_->max_message_size) {
    NPRPC_LOG_ERROR("Requested size {} exceeds this ring's {} byte message "
                    "limit; raise it with RpcBuilder::shm_channel_sizes on the "
                    "server that created the channel",
                    min_size, header_->max_message_size);
    return {};
  }

  uint16_t slot;
  uint64_t payload_off;
  if (!claim_slot_and_payload(min_size, slot, payload_off))
    return {};

  // --- Initialise slot header ---
  SlotHeader& sh = slot_headers_[slot % kRingSlots];
  sh.actual_size.store(0, std::memory_order_release);
  sh.claimed_size = static_cast<uint32_t>(min_size);
  sh.payload_off  = payload_off;

  WriteReservation result;
  result.slot_idx = slot;
  result.data     = payload_region_ + payload_off;
  result.max_size = min_size;
  result.valid    = true;
  return result;
}

LockFreeRingBuffer::WriteReservation
LockFreeRingBuffer::reserve_write_waiting(size_t min_size,
                                          std::chrono::milliseconds timeout,
                                          const std::atomic<bool>& give_up)
{
  auto reservation = try_reserve_write(min_size);
  if (reservation || min_size == 0 || min_size > header_->max_message_size)
    return reservation;

  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (!reservation && !give_up.load(std::memory_order_acquire) &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::microseconds(100));
    reservation = try_reserve_write(min_size);
  }
  return reservation;
}

void LockFreeRingBuffer::commit_write(const WriteReservation& reservation,
                                      size_t actual_size,
                                      bool has_fds)
{
  if (!reservation.valid) {
    NPRPC_LOG_ERROR("commit_write: invalid reservation");
    return;
  }
  if (actual_size == 0) {
    // 0 is the "uncommitted" sentinel — storing it would leave the consumer
    // waiting on this slot forever.  Treat as an aborted write instead.
    NPRPC_LOG_WARN("commit_write: actual_size 0, aborting reservation");
    abort_write(reservation);
    return;
  }
  if (actual_size > reservation.max_size) {
    // Committing more than was reserved would let the consumer read past the
    // claimed payload bytes; abort rather than leave the slot uncommitted.
    NPRPC_LOG_ERROR("commit_write: actual_size {} exceeds reserved {}, aborting",
                    actual_size, reservation.max_size);
    abort_write(reservation);
    return;
  }

  SlotHeader& sh = slot_headers_[reservation.slot_idx % kRingSlots];
  sh.actual_size.store(static_cast<uint32_t>(actual_size) |
                           (has_fds ? kSlotHasFds : 0u),
                       std::memory_order_release);

  notify_reader();
}

void LockFreeRingBuffer::abort_write(const WriteReservation& reservation)
{
  if (!reservation.valid) {
    NPRPC_LOG_ERROR("abort_write: invalid reservation");
    return;
  }

  SlotHeader& sh = slot_headers_[reservation.slot_idx % kRingSlots];
  sh.actual_size.store(kSlotSkipped, std::memory_order_release);

  // Wake a sleeping reader so it can release the slot promptly.
  notify_reader();
}

LockFreeRingBuffer::ReadView LockFreeRingBuffer::try_read_view()
{
  for (;;) {
    uint64_t rd = header_->read_cursor.load(std::memory_order_relaxed);
    uint64_t wr = header_->write_cursor.load(std::memory_order_acquire);

    if (cursor_slot(rd) == cursor_slot(wr))
      return {};

    SlotHeader& sh = slot_headers_[cursor_slot(rd) % kRingSlots];

    // Bounded wait for the producer's commit signal.
    uint32_t actual_size = sh.actual_size.load(std::memory_order_acquire);
    for (int i = 0; actual_size == 0 && i < kCommitSpinYields; ++i) {
      std::this_thread::yield();
      actual_size = sh.actual_size.load(std::memory_order_acquire);
    }
    if (actual_size == 0)
      return {}; // not committed yet; cursor unchanged, next call retries

    uint32_t claimed_size = sh.claimed_size;
    uint64_t payload_off  = sh.payload_off;

    // Validate everything read from shared memory before using it — a buggy
    // or hostile peer controls these fields.
    if (claimed_size == 0 || claimed_size > header_->max_message_size ||
        payload_off >= header_->buffer_size) {
      NPRPC_LOG_ERROR("Corrupt slot header in read_view: claimed_size={}, payload_off={}",
                      claimed_size, payload_off);
      return {};
    }

    if (actual_size == kSlotSkipped) {
      // Aborted write: release the slot and its payload bytes, try the next.
      sh.actual_size.store(0, std::memory_order_release);
      header_->read_cursor.store(
          pack_cursor(static_cast<uint16_t>(cursor_slot(rd) + 1),
                      (payload_off + claimed_size) % header_->buffer_size),
          std::memory_order_release);
      continue;
    }

    const bool has_fds = (actual_size & kSlotHasFds) != 0;
    actual_size &= ~kSlotHasFds;

    if (actual_size > claimed_size) {
      NPRPC_LOG_ERROR("actual_size {} > claimed_size {} in read_view",
                      actual_size, claimed_size);
      return {};
    }

    ReadView result;
    result.data     = payload_region_ + payload_off;
    result.size     = actual_size;
    result.slot_idx = cursor_slot(rd);
    result.valid    = true;
    result.has_fds  = has_fds;
    return result;
  }
}

void LockFreeRingBuffer::commit_read(const ReadView& view)
{
  if (!view.valid) {
    NPRPC_LOG_ERROR("commit_read: invalid view");
    return;
  }

  SlotHeader& sh = slot_headers_[view.slot_idx % kRingSlots];

  // Zero actual_size (release) before advancing the cursor.  Producers that
  // acquire-load read_cursor will subsequently observe actual_size == 0
  // when they reuse this slot index.
  sh.actual_size.store(0, std::memory_order_release);

  uint32_t claimed_size = sh.claimed_size;
  uint64_t payload_off  = sh.payload_off;

  header_->read_cursor.store(
      pack_cursor(static_cast<uint16_t>(view.slot_idx + 1),
                  (payload_off + claimed_size) % header_->buffer_size),
      std::memory_order_release);
}


void LockFreeRingBuffer::wait_for_readable(std::chrono::milliseconds timeout)
{
  // Spin phase: yield-based, ~1-5 µs on a modern CPU under light contention.
  // This covers the common case where a burst of packets is in flight.
  for (int i = 0; i < 500 && is_empty(); ++i)
    std::this_thread::yield();

  if (!is_empty())
    return;

  header_->waiting_readers.fetch_add(1, std::memory_order_seq_cst);
  sleep_until_notified(timeout);
  header_->waiting_readers.fetch_sub(1, std::memory_order_relaxed);
}

uint32_t LockFreeRingBuffer::wake_token() const noexcept
{
  return header_->wake_seq.load(std::memory_order_seq_cst);
}

void LockFreeRingBuffer::wait_for_readable(std::chrono::milliseconds timeout,
                                           uint32_t token)
{
  for (int i = 0; i < 500 && is_empty(); ++i)
    std::this_thread::yield();

  if (!is_empty())
    return;

  // A token older than the one sleep_until_notified would read only makes
  // the futex more likely to return at once: anything that bumped wake_seq
  // since — a producer, or a wake_readers() — is a reason to look again.
  header_->waiting_readers.fetch_add(1, std::memory_order_seq_cst);
  sleep_until_notified(timeout, token);
  header_->waiting_readers.fetch_sub(1, std::memory_order_relaxed);
}

void LockFreeRingBuffer::wake_readers()
{
#if NPRPC_SHM_HAS_FUTEX
  header_->wake_seq.fetch_add(1, std::memory_order_seq_cst);
  futex_wake_all(&header_->wake_seq);
#else
  boost::interprocess::scoped_lock<boost::interprocess::interprocess_mutex>
      lock(header_->mutex);
  header_->data_available.notify_all();
#endif
}

// Why no wake-up is lost, with a futex.  The producer publishes (commit), bumps
// wake_seq, then reads waiting_readers; the reader bumps waiting_readers,
// reads wake_seq, rechecks is_empty() and only then waits for wake_seq to move
// off the value it read.  All four are seq_cst, so in their single total
// order either the producer's read of waiting_readers comes after the
// reader's increment — it sees a waiter and wakes it — or it comes before,
// and then so does the producer's bump of wake_seq: the reader reads the
// bumped value, and its is_empty() recheck, ordered after it, sees the data.
// FUTEX_WAIT itself returns at once if wake_seq moved in between.
void LockFreeRingBuffer::notify_reader()
{
#if NPRPC_SHM_HAS_FUTEX
  header_->wake_seq.fetch_add(1, std::memory_order_seq_cst);
  if (header_->waiting_readers.load(std::memory_order_seq_cst) > 0)
    futex_wake_all(&header_->wake_seq);
#else
  if (header_->waiting_readers.load(std::memory_order_seq_cst) > 0) {
    boost::interprocess::scoped_lock<boost::interprocess::interprocess_mutex>
        lock(header_->mutex);
    header_->data_available.notify_one();
  }
#endif
}

void LockFreeRingBuffer::sleep_until_notified(std::chrono::milliseconds timeout)
{
  sleep_until_notified(timeout,
                       header_->wake_seq.load(std::memory_order_seq_cst));
}

void LockFreeRingBuffer::sleep_until_notified(std::chrono::milliseconds timeout,
                                              [[maybe_unused]] uint32_t seen)
{
#if NPRPC_SHM_HAS_FUTEX
  if (is_empty())
    futex_wait(&header_->wake_seq, seen, timeout);
#else
  // Elsewhere, the process-shared condvar.  The same caveat that retired it
  // on Linux applies: a process killed while holding the mutex blocks every
  // later notify.
  boost::interprocess::scoped_lock<boost::interprocess::interprocess_mutex>
      lock(header_->mutex);
  if (is_empty()) {
    const auto deadline = boost::posix_time::microsec_clock::universal_time() +
                          boost::posix_time::milliseconds(timeout.count());
    header_->data_available.timed_wait(lock, deadline);
  }
#endif
}

} // namespace nprpc::impl
