// Copyright (c) 2021-2025, Nikita Pennie <nikitapnn1@gmail.com>
// SPDX-License-Identifier: MIT

#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <deque>
#include <vector>

#include <nprpc_base_ext.hpp>
#include <nprpc/export.hpp>
#include <nprpc/task.hpp>

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>

namespace nprpc {

struct SessionContext;
class StreamWriterBase;
class StreamReaderBase;

namespace impl {

class Session;

// Manages active streams per session
class NPRPC_API StreamManager : public std::enable_shared_from_this<StreamManager>
{
public:
  // Producer's starting credit pool when StreamInit carried no window
  // advertisement (initial_credits == 0, i.e. a legacy peer).
  static constexpr int32_t kInitialWindowSize = 8;
  // Window a consumer advertises in StreamInit.initial_credits when it opens
  // a stream.  Readers grant batched refills at half this window, so the
  // producer never stalls as long as grants make the round trip within
  // window/2 chunk periods.
  static constexpr uint32_t kDefaultReaderWindow = 32;

  // How many chunks may wait for credits before a write is refused outright.
  //
  // A parked write holds a heap copy of its payload and a callback its caller
  // is waiting on, and it is released only by a window update from the
  // consumer.  A consumer that has stopped consuming sends none, so without a
  // ceiling the queue is bounded by nothing but the producer's patience: the
  // reproduction reached ~780 MiB in 200k writes.  Past the ceiling the write
  // fails immediately, which is a message the producer can act on.
  static constexpr size_t kMaxParkedWrites = 1024;

  // Callback types for sending.  false means the message provably did not go
  // out (a full shared-memory ring, a dead session) — the caller must treat
  // the chunk as lost rather than sent, since on a reliable stream the
  // consumer will see a sequence gap.
  using SendCallback = std::function<bool(flat_buffer&&)>;
  // Callback type for sending on native QUIC stream (reliable stream data)
  using SendNativeStreamCallback = std::function<bool(flat_buffer&&)>;
  // Callback type for sending datagrams (unreliable stream data)
  using SendDatagramCallback = std::function<bool(flat_buffer&&)>;

  // Generate unique stream ID (client-side).  The top byte says how the stream
  // is delivered, so sending a chunk needs no lookup.  It is a whole byte because
  // older clients generate 64 random bits: one in 256 of their IDs looks tagged,
  // and register_stream() refuses those on a reliable method.
  static constexpr uint64_t kUnreliableStreamTag = 0xA5;
  static constexpr int kStreamTagShift = 56;
  static uint64_t generate_stream_id(bool unreliable = false);
  static constexpr bool is_unreliable_stream_id(uint64_t stream_id) noexcept
  {
    return (stream_id >> kStreamTagShift) == kUnreliableStreamTag;
  }

  StreamManager(SessionContext& session,
               std::shared_ptr<std::weak_ptr<Session>> self_cell,
               boost::asio::any_io_executor executor);
  ~StreamManager();

  // Telemetry's gauge for the owning transport.  Set before any stream opens;
  // unset means this session's streams are not counted.
  void set_active_stream_counter(std::atomic<int64_t>* counter) noexcept { active_stream_counter_ = counter; }

  // Set the callback for sending on main stream (control messages)
  void set_send_callback(SendCallback callback) { send_callback_ = std::move(callback); }

  // Set the callback for sending on native QUIC streams (reliable stream data)
  void set_send_native_stream_callback(SendNativeStreamCallback callback) { send_native_stream_callback_ = std::move(callback); }

  // Set the callback for sending datagrams (unreliable stream data)
  void set_send_datagram_callback(SendDatagramCallback callback) { send_datagram_callback_ = std::move(callback); }

  // Server-side: register outgoing stream.  `unreliable` is what the IDL says;
  // throws if the stream ID asks for datagrams on a reliable method.  An
  // untagged ID on an unreliable method is simply delivered reliably.
  // initial_credits is the consumer's window from StreamInit.initial_credits;
  // 0 means the peer didn't advertise one — fall back to kInitialWindowSize.
  void register_stream(uint64_t stream_id,
                       std::unique_ptr<StreamWriterBase> writer,
                       bool unreliable = false,
                       uint32_t initial_credits = 0);

  // Client-side: register incoming stream
  void register_reader(uint64_t stream_id, StreamReaderBase* reader);
  void register_reader(uint64_t stream_id, std::unique_ptr<StreamReaderBase> reader);
  void unregister_reader(uint64_t stream_id, StreamReaderBase* reader);
  // Forgets a stream's reader, whatever it is, for a client that has given up on
  // the stream. Chunks still arriving are dropped. Safe from inside a delivery
  // to that same reader: it's destroyed once the delivery ends.
  void discard_reader(uint64_t stream_id);
  void set_reader_unreliable(uint64_t stream_id, bool unreliable);

  // Handle incoming messages
  void on_chunk_received(flat_buffer&& fb);
  void on_stream_complete(uint64_t stream_id, uint64_t final_sequence);
  void on_stream_error(uint64_t stream_id, uint32_t error_code, flat_buffer&& error_data);
  void on_stream_cancel(uint64_t stream_id);
  // Flow control: credit grant from the remote consumer
  void on_window_update(uint64_t stream_id, uint32_t credits);

  // External writer interface (called from C bridge / Swift).
  // Registers a stream entry with the initial credit window so that
  // write_chunk_or_queue() can perform credit-based flow control.
  // initial_credits: consumer's window from StreamInit (0 = default).
  void register_external_writer(uint64_t stream_id, uint32_t initial_credits = 0);

  // Try to send a chunk for an external writer.  If credits are available
  // the chunk is sent synchronously and callback(success) is called before
  // return.  If no credits are available the data is queued and
  // callback(success) is called (on the stream executor) when credits are
  // granted via on_window_update(). success is false when the underlying
  // session has died (see send_chunk()) — the chunk was dropped, not sent.
  void write_chunk_or_queue(uint64_t stream_id,
                            std::span<const uint8_t> data,
                            uint64_t sequence,
                            std::function<void(bool)> callback);

  // Send methods. send_chunk() returns false (without throwing/aborting) if
  // the owning session has already died — the caller (ultimately the Swift
  // NPRPCStreamWriter) surfaces this as a thrown error rather than the
  // write silently vanishing.
  bool send_chunk(uint64_t stream_id,
                  std::span<const uint8_t> data,
                  uint64_t sequence);
  void send_complete(uint64_t stream_id, uint64_t final_sequence);
  void send_error(uint64_t stream_id,
                  uint32_t error_code,
                  std::span<const uint8_t> error_data);
  void send_cancel(uint64_t stream_id);
  // Flow control: grant credits to the remote producer
  void send_window_update(uint64_t stream_id, uint32_t credits);

  // Defer stream activation until after the current reply is queued.
  void defer_stream_start(uint64_t stream_id);
  void start_task_after_reply(uint64_t stream_id, ::nprpc::Task<> task);
  void on_reply_sent();

  // Cleanup
  void cancel_all();
  // Ends every writer coroutine, and nothing else.  They hold a share of this
  // manager, so a session has to do this for its own share to ever be the last
  // one.  Handlers and readers are left to cancel_all() or the destructor.
  void stop_pumps();

  // External (non-C++-owner) shared ownership, for holders reachable only
  // through the opaque `void*` handle crossing the C bridge (the Swift
  // NPRPCStreamWriter/NPRPCStreamReader). Session owns this object via its
  // own shared_ptr (stream_manager_owner_) for as long as the session is
  // alive, but a Swift writer/reader can legitimately outlive the session
  // (e.g. it just hasn't noticed the disconnect yet) — external_retain()
  // takes this object's own share to keep it alive until the matching
  // external_release(), regardless of whether Session has already dropped
  // its own share. Without this, StreamManager either had to leak forever
  // (the previous behavior) or risk being freed out from under a Swift-side
  // raw pointer that has no way to know it's now dangling.
  void external_retain();
  void external_release();

  template <typename Fn>
  void post(Fn&& fn)
  {
    boost::asio::post(stream_executor_, [fn = std::forward<Fn>(fn)]() mutable { fn(); });
  }

private:
  // Dangles once the session is gone; a writer coroutine can outlive it.
  SessionContext& session_;
  // Independent of session_'s own lifetime — kept alive by our own copy of
  // the shared_ptr, always safe to lock() even after the owning Session (and
  // session_) has been destroyed. See Session::bind_self() / self_cell_.
  std::shared_ptr<std::weak_ptr<Session>> self_cell_;
  boost::asio::any_io_executor stream_executor_;
  SendCallback send_callback_;
  SendNativeStreamCallback send_native_stream_callback_;
  SendDatagramCallback send_datagram_callback_;

  // A tag alone can also mean reliable fallback. Only the datagram path
  // can lose a chunk and therefore never get its reader credit back.
  bool uses_datagrams(uint64_t stream_id) const noexcept
  {
    return is_unreliable_stream_id(stream_id) && send_datagram_callback_;
  }

  // One entry per outstanding external_retain(). Guarded by mutex_.
  std::vector<std::shared_ptr<StreamManager>> extra_owners_;

  std::atomic<int64_t>* active_stream_counter_ = nullptr;

  // Held by a stream's entry, so every way of erasing one updates the gauge.
  class StreamGauge {
    std::atomic<int64_t>* counter_ = nullptr;
  public:
    StreamGauge() = default;
    explicit StreamGauge(std::atomic<int64_t>* counter) noexcept : counter_(counter) {
      if (counter_) counter_->fetch_add(1, std::memory_order_relaxed);
    }
    StreamGauge(StreamGauge&& other) noexcept : counter_(std::exchange(other.counter_, nullptr)) {}
    StreamGauge& operator=(StreamGauge&& other) noexcept {
      std::swap(counter_, other.counter_);
      return *this;
    }
    ~StreamGauge() {
      if (counter_) counter_->fetch_sub(1, std::memory_order_relaxed);
    }
  };

  // Active outgoing streams (server-side)
  struct StreamInfo {
    std::unique_ptr<StreamWriterBase> writer;  // null for external (Swift) writers
    int32_t credits = kInitialWindowSize;
    StreamGauge gauge;
    // A coroutine in start_stream() owns the writer now; `writer` above is null.
    bool pumped = false;
    // Timer used to put the coroutine to sleep when credits are exhausted.
    // Shared with the coroutine so queued cancellation cannot outlive it.
    // Guarded by mutex_.
    std::shared_ptr<boost::asio::steady_timer> credit_timer;
    std::shared_ptr<boost::asio::steady_timer> pacing_timer;
    // Queue for external (non-coroutine) writers.  When credits reach 0,
    // write requests are parked here and drained by on_window_update().
    struct PendingWrite {
      std::vector<uint8_t> data;
      uint64_t sequence;
      std::function<void(bool)> callback; // invoked when the chunk is sent (or dropped)
    };
    std::deque<PendingWrite> pending_writes;
  };
  std::unordered_map<uint64_t, StreamInfo> writers_;

  // Active incoming streams (client-side)
  struct ReaderState {
    StreamReaderBase* reader = nullptr;
    std::unique_ptr<StreamReaderBase> owned_reader;
    bool unreliable = false;
    std::optional<uint64_t> final_sequence;
    uint64_t next_expected_sequence = 0;
    std::map<uint64_t, flat_buffer> pending_chunks;
    StreamGauge gauge;
  };
  std::unordered_map<uint64_t, ReaderState> readers_;

  std::unordered_map<uint64_t, std::vector<flat_buffer>> pending_messages_;
  std::unordered_map<uint64_t, ::nprpc::Task<>> active_tasks_;
  std::vector<uint64_t> pending_stream_starts_;
  std::unordered_set<uint64_t> started_streams_;

  // Mutex for thread-safe access
  std::mutex mutex_;

  // Held while calling into a reader, and by unregister_reader(), so a reader
  // being destroyed on another thread waits for a delivery already inside it.
  // Finding no entry proves nothing: the last chunk erases the entry before it
  // is delivered.  Recursive because a delivery can end up destroying a reader.
  // Taken before mutex_, never while holding it.
  std::recursive_mutex reader_delivery_mutex_;
  // Both guarded by reader_delivery_mutex_. A chunk delivery calls its reader
  // without owning it, so one discarded meanwhile has to outlive that call.
  int chunk_deliveries_ = 0;
  std::vector<std::unique_ptr<StreamReaderBase>> discarded_readers_;

  bool is_stream_started(uint64_t stream_id) const;
  // Returns false without dispatching if the owning session has died, and
  // false after dispatching if the transport refused the message.
  bool dispatch_buffer(uint64_t stream_id, flat_buffer&& fb);
  // Logs a refused send and passes `sent` through, so every dispatch route
  // reports the same way.
  bool report_send(uint64_t stream_id, bool sent);
  // Moves every write parked for credits out of `writers_[stream_id]`.
  // Callers must invoke the returned callbacks with false *outside* mutex_:
  // they resume whoever was waiting on the write, which can re-enter here.
  std::vector<std::function<void(bool)>> take_parked_callbacks(uint64_t stream_id);
  void start_stream(uint64_t stream_id);
};

}} // namespace impl
