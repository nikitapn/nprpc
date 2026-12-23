// Copyright (c) 2021-2025, Nikita Pennie <nikitapnn1@gmail.com>
// SPDX-License-Identifier: MIT

#include "logging.hpp"
#include <nprpc/impl/nprpc_impl.hpp>
#include <nprpc/impl/session.hpp>
#include <nprpc/impl/shared_memory_channel.hpp>
#include <nprpc/impl/stream_manager.hpp>
#include <nprpc/session_context.h>
#include <nprpc/stream_base.hpp>

#include <atomic>
#include <random>
#include <stdexcept>

#define NPRPC_ENABLE_STREAM_MANAGER_TRACE 0

#if NPRPC_ENABLE_STREAM_MANAGER_TRACE
# define NPRPC_STREAM_MANAGER_LOG_TRACE(format_string, ...)              \
  NPRPC_LOG_TRACE(                                                       \
    "[StreamManager] ptr={:p} " format_string, static_cast<void*>(this) __VA_OPT__(, )__VA_ARGS__)
#else
# define NPRPC_STREAM_MANAGER_LOG_TRACE(format_string, ...) do {} while(0)
#endif

namespace nprpc::impl {

uint64_t StreamManager::generate_stream_id(bool unreliable)
{
  static std::atomic<uint64_t> counter{0};
  static const uint64_t random_base = []() {
    std::random_device rd;
    return (static_cast<uint64_t>(rd()) << 32) | rd();
  }();

  const uint64_t id = (random_base ^ (++counter)) & ((uint64_t{1} << kStreamTagShift) - 1);
  return unreliable ? id | (kUnreliableStreamTag << kStreamTagShift) : id;
}

StreamManager::StreamManager(SessionContext& session,
                             std::shared_ptr<std::weak_ptr<Session>> self_cell,
                             boost::asio::any_io_executor stream_executor)
    : session_(session), self_cell_(std::move(self_cell)), stream_executor_(stream_executor)
{
}

StreamManager::~StreamManager()
{
  // Handler coroutines go first, and by destruction rather than by the
  // resumption cancel_all() would give them: this manager is the thing they
  // would resume into, and there is no turn of the executor left in which
  // that could be made safe.  A handler that deserved to clean up has already
  // had its chance — a dying session calls cancel_all() long before it lets
  // go of the manager, and this destructor is what is left over.
  //
  // Outside the lock, because destroying a frame destroys the StreamReader
  // living in it, and that reader unregisters itself through mutex_.  Doing
  // it here also empties readers_ of exactly those readers, so the
  // cancel_all() below reaches only the ones owned from elsewhere — whose
  // owners are still waiting to be told.
  std::unordered_map<uint64_t, ::nprpc::Task<>> handlers;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    handlers.swap(active_tasks_);
  }
  handlers.clear();

  cancel_all();
}

void StreamManager::external_retain()
{
  std::lock_guard<std::mutex> lock(mutex_);
  extra_owners_.push_back(shared_from_this());
}

void StreamManager::external_release()
{
  // Drop the shared_ptr (and, if it's the last owner, run ~StreamManager())
  // outside the lock — cancel_all() takes mutex_ itself.
  std::shared_ptr<StreamManager> dropped;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (extra_owners_.empty()) {
      NPRPC_LOG_WARN("StreamManager::external_release: unbalanced release (no matching retain)");
      return;
    }
    dropped = std::move(extra_owners_.back());
    extra_owners_.pop_back();
  }
}

bool StreamManager::is_stream_started(uint64_t stream_id) const
{
  return started_streams_.contains(stream_id);
}

bool StreamManager::dispatch_buffer(uint64_t stream_id, flat_buffer&& fb)
{
  // self_cell_ outlives the owning Session (it's a separate heap
  // allocation, kept alive by our own copy), so this is always safe to
  // check even if the session has since been destroyed. If it has, every
  // send_callback_/send_native_stream_callback_ dispatch below would just
  // silently no-op against a dead session (see Session::bind_self()) — bail
  // out here instead so callers (ultimately NPRPCStreamWriter.write()) can
  // report the failure instead of believing the write succeeded.
  if (self_cell_ && self_cell_->expired()) {
    NPRPC_LOG_WARN("StreamManager::dispatch_buffer: session is gone, dropping stream_id={}", stream_id);
    return false;
  }

  NPRPC_STREAM_MANAGER_LOG_TRACE("Dispatching buffer to stream: stream_id={} buffer_size={}", stream_id, fb.data().size());
  auto* header = reinterpret_cast<flat::Header*>(fb.data().data());
  if (header->msg_id == MessageId::StreamDataChunk) {
    if (uses_datagrams(stream_id)) {
      if (!send_datagram_callback_(std::move(fb))) {
        NPRPC_LOG_WARN("StreamManager::send_chunk: datagram send failed (may be too large)");
        return false;
      }
      return true;
    } else if (send_native_stream_callback_) {
      return report_send(stream_id, send_native_stream_callback_(std::move(fb)));
    } else if (send_callback_) {
      return report_send(stream_id, send_callback_(std::move(fb)));
    } else {
      NPRPC_LOG_ERROR("StreamManager::dispatch_buffer: no send callback set for stream chunk");
      return false;
    }
  }

  // StreamCompletion/StreamError must go on the same native transport stream
  // as the data chunks, so that the WT bidi stream can be FIN'd after the
  // last buffer is drained.  Falls back to the control stream when native
  // streams are not in use (e.g. TCP transport).
  if (header->msg_id == MessageId::StreamCompletion ||
      header->msg_id == MessageId::StreamError) {
    if (send_native_stream_callback_) {
      return report_send(stream_id, send_native_stream_callback_(std::move(fb)));
    } else if (send_callback_) {
      return report_send(stream_id, send_callback_(std::move(fb)));
    } else {
      NPRPC_LOG_ERROR("StreamManager::dispatch_buffer: no send callback set");
      return false;
    }
  }

  if (send_callback_) {
    return report_send(stream_id, send_callback_(std::move(fb)));
  }
  NPRPC_LOG_ERROR("StreamManager::dispatch_buffer: no send callback set");
  return false;
}

bool StreamManager::report_send(uint64_t stream_id, bool sent)
{
  if (!sent) {
    // Worth a log line rather than only a return value: the immediate caller
    // may be a fire-and-forget path (send_complete, the coroutine writer)
    // that has nowhere to put the failure.
    NPRPC_LOG_WARN(
        "StreamManager: transport refused a stream message, stream_id={} "
        "(peer not draining or session gone)",
        stream_id);
  }
  return sent;
}

void StreamManager::defer_stream_start(uint64_t stream_id)
{
  NPRPC_STREAM_MANAGER_LOG_TRACE("Deferring stream start: stream_id={}", stream_id);
  std::lock_guard<std::mutex> lock(mutex_);
  pending_stream_starts_.push_back(stream_id);
}

void StreamManager::start_task_after_reply(uint64_t stream_id, ::nprpc::Task<> task)
{
  NPRPC_STREAM_MANAGER_LOG_TRACE("Registering task to start after reply: stream_id={}", stream_id);
  task.set_completion_handler([this, stream_id](std::exception_ptr ep) {
    this->post([this, stream_id, ep]() mutable {
      ::nprpc::Task<> completed_task;

      if (ep) {
        try {
          std::rethrow_exception(ep);
        } catch (const std::exception& e) {
          NPRPC_LOG_ERROR("StreamManager: async stream task {} failed: {}", stream_id, e.what());
          send_error(stream_id, 1, {});
        } catch (...) {
          NPRPC_LOG_ERROR("StreamManager: async stream task {} failed with unknown exception", stream_id);
          send_error(stream_id, 1, {});
        }
      }

      {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = active_tasks_.find(stream_id);
        if (it != active_tasks_.end()) {
          completed_task = std::move(it->second);
          active_tasks_.erase(it);
        }
      }
    });
  });

  const bool completed_inline = task.done();
  {
    std::lock_guard<std::mutex> lock(mutex_);
    active_tasks_[stream_id] = std::move(task);
    pending_stream_starts_.push_back(stream_id);
  }

  if (completed_inline) {
    post([this, keep_alive = weak_from_this().lock(), stream_id]() { start_stream(stream_id); });
  }
}

void StreamManager::on_reply_sent()
{
  NPRPC_STREAM_MANAGER_LOG_TRACE("Reply sent, checking for pending stream starts");
  std::vector<uint64_t> streams;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    streams.swap(pending_stream_starts_);
  }

  for (auto stream_id : streams) {
    post([this, keep_alive = weak_from_this().lock(), stream_id]() { start_stream(stream_id); });
  }
}

void StreamManager::start_stream(uint64_t stream_id)
{
  NPRPC_STREAM_MANAGER_LOG_TRACE("Starting stream: stream_id={}", stream_id);
  std::unique_ptr<StreamWriterBase> writer;
  std::chrono::milliseconds interval{0};
  std::vector<flat_buffer> pending;
  bool has_task = false;
  bool task_done = false;
  ::nprpc::Task<> completed_task;

  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!started_streams_.insert(stream_id).second)
      return;

    if (auto it = pending_messages_.find(stream_id); it != pending_messages_.end()) {
      pending = std::move(it->second);
      pending_messages_.erase(it);
    }

    if (auto writer_it = writers_.find(stream_id); writer_it != writers_.end()) {
      // The pump below becomes the writer's only owner, so resume() can never
      // race a cancellation arriving on a transport thread: cancelling erases
      // the entry and wakes the pump, and the pump does the rest.
      writer = std::move(writer_it->second.writer);
      if (writer) {
        interval = writer->interval();
        writer_it->second.pumped = true;
      }
    }

    if (auto task_it = active_tasks_.find(stream_id); task_it != active_tasks_.end()) {
      has_task = true;
      task_done = task_it->second.done();
    }
  }

  for (auto& fb : pending) {
    dispatch_buffer(stream_id, std::move(fb));
  }

  if (writer) {
    // Timers are not thread-safe and stream_executor_ is a thread pool.  On a
    // strand a wake-up cannot land between arming a timer and waiting on it.
    auto strand = boost::asio::make_strand(stream_executor_);
    boost::asio::co_spawn(strand,
      [this, keep_alive = weak_from_this().lock(), stream_id, writer = std::move(writer), interval, strand]() mutable -> boost::asio::awaitable<void> {
        // Datagram producers are paced by their interval and the transport.
        // A lost packet must never park a writer waiting for a refill.
        const bool needs_credit = !uses_datagrams(stream_id);
        // The coroutine parks itself on a steady_timer when credits run out.
        // on_window_update() cancels the timer to wake it back up.
        auto credit_timer = std::make_shared<boost::asio::steady_timer>(strand,
            boost::asio::steady_timer::time_point::max());

        auto pacing_timer = interval.count() > 0
          ? std::make_shared<boost::asio::steady_timer>(strand) : nullptr;
        auto next_sample = std::chrono::steady_clock::now();
        bool cancelled = false;
        while (true) {
          // Periodic streams park an Asio timer rather than blocking a worker.
          // Recheck ownership after the wait: cancellation may destroy the writer.
          if (interval.count() > 0) {
            {
              std::lock_guard lock(mutex_);
              if (writers_.find(stream_id) == writers_.end()) { cancelled = true; break; }
            }
            if (std::chrono::steady_clock::now() < next_sample) {
              {
                std::lock_guard lock(mutex_);
                auto it = writers_.find(stream_id);
                if (it == writers_.end()) { cancelled = true; break; }
                pacing_timer->expires_at(next_sample);
                it->second.pacing_timer = pacing_timer;
              }
              try {
                co_await pacing_timer->async_wait(boost::asio::use_awaitable);
              } catch (const boost::system::system_error&) {
                // Cancellation wakes the timer; ownership is checked above.
              }
              continue;
            }
          }
          // Grab one credit or register the timer to wait for one.
          bool need_wait = false;
          {
            std::lock_guard lock(mutex_);
            auto it = writers_.find(stream_id);
            if (it == writers_.end()) { cancelled = true; break; }

            if (needs_credit && it->second.credits > 0) {
              --it->second.credits;
            } else if (needs_credit) {
              // Arm the timer and register the pointer while holding the lock.
              // This eliminates the race where on_window_update() arrives and
              // cancels the timer before we co_await it.
              credit_timer->expires_at(
                  boost::asio::steady_timer::time_point::max());
              it->second.credit_timer = credit_timer;
              need_wait = true;
            }
          }

          if (need_wait) {
            try {
              co_await credit_timer->async_wait(boost::asio::use_awaitable);
            } catch (const boost::system::system_error&) {
              // operation_aborted: on_window_update() cancelled the timer.
            }
            // Loop back to re-check credits; credit_timer pointer was already
            // cleared by on_window_update().
            continue;
          }

          if (writer->is_done()) break;
          writer->resume();
          next_sample = std::chrono::steady_clock::now() + interval;
          if (writer->is_done()) break;

          co_await boost::asio::post(strand, boost::asio::use_awaitable);
        }

        // While keep_alive still holds the manager the writer's frame points at.
        if (cancelled) writer->cancel();
        writer.reset();

        // Tear down: remove timer pointer and erase the writer entry
        std::vector<std::function<void(bool)>> parked;
        {
          std::lock_guard lock(mutex_);
          parked = take_parked_callbacks(stream_id);
          auto it = writers_.find(stream_id);
          if (it != writers_.end()) {
            it->second.credit_timer = nullptr;
            writers_.erase(it);
          }
        }
        for (auto& cb : parked)
          cb(false);
      },
      boost::asio::detached);
  }

  if (has_task && task_done) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = active_tasks_.find(stream_id);
    if (it != active_tasks_.end()) {
      completed_task = std::move(it->second);
      active_tasks_.erase(it);
    }
  }
}

void StreamManager::register_stream(uint64_t stream_id,
                                    std::unique_ptr<StreamWriterBase> writer,
                                    bool unreliable,
                                    uint32_t initial_credits)
{
  if (is_unreliable_stream_id(stream_id) && !unreliable)
    throw std::invalid_argument("Stream ID asks for datagrams on a reliable stream");

  const int32_t credits = initial_credits > 0
      ? static_cast<int32_t>(initial_credits)
      : kInitialWindowSize;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    writers_[stream_id] = StreamInfo{std::move(writer), credits, StreamGauge(active_stream_counter_)};
  }

  NPRPC_STREAM_MANAGER_LOG_TRACE("Stream registered: {} (unreliable={}, credits={})",
                                 stream_id, unreliable, credits);
}

void StreamManager::register_reader(uint64_t stream_id,
                                    StreamReaderBase* reader)
{
  NPRPC_STREAM_MANAGER_LOG_TRACE("Registering borrowed reader: stream_id={}", stream_id);
  std::lock_guard<std::mutex> lock(mutex_);
  auto& state = readers_[stream_id];
  // Datagrams can arrive before the StreamInit reply. Waiting for the
  // proxy to set this flag afterwards could strand them behind a lost one.
  if (is_unreliable_stream_id(stream_id)) state.unreliable = true;
  state.reader = reader;
  state.owned_reader.reset();
  state.gauge = StreamGauge(active_stream_counter_);
}

void StreamManager::register_reader(uint64_t stream_id,
                                    std::unique_ptr<StreamReaderBase> reader)
{
  NPRPC_STREAM_MANAGER_LOG_TRACE("Registering owned reader: stream_id={}", stream_id);
  std::lock_guard<std::mutex> lock(mutex_);
  auto& state = readers_[stream_id];
  if (is_unreliable_stream_id(stream_id)) state.unreliable = true;
  state.reader = reader.get();
  state.owned_reader = std::move(reader);
  state.gauge = StreamGauge(active_stream_counter_);
}

void StreamManager::unregister_reader(uint64_t stream_id,
                                      StreamReaderBase* reader)
{
  NPRPC_STREAM_MANAGER_LOG_TRACE("Unregistering reader: stream_id={}", stream_id);
  std::lock_guard delivery(reader_delivery_mutex_);
  std::lock_guard<std::mutex> lock(mutex_);
  auto it = readers_.find(stream_id);
  if (it != readers_.end() && it->second.reader == reader) {
    readers_.erase(it);
  }
}

void StreamManager::discard_reader(uint64_t stream_id)
{
  NPRPC_STREAM_MANAGER_LOG_TRACE("Discarding reader: stream_id={}", stream_id);
  std::lock_guard delivery(reader_delivery_mutex_);
  std::unique_ptr<StreamReaderBase> owned_reader;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = readers_.find(stream_id);
    if (it == readers_.end()) return;
    owned_reader = std::move(it->second.owned_reader);
    readers_.erase(it);
  }
  if (chunk_deliveries_ > 0 && owned_reader)
    discarded_readers_.push_back(std::move(owned_reader));
}

void StreamManager::set_reader_unreliable(uint64_t stream_id, bool unreliable)
{
  std::lock_guard<std::mutex> lock(mutex_);
  auto& state = readers_[stream_id];
  state.unreliable = unreliable;
}

void StreamManager::on_chunk_received(flat_buffer&& fb)
{
  flat::StreamChunk_Direct chunk(fb, sizeof(flat::Header));
  const auto stream_id = chunk.stream_id();
  const auto sequence = chunk.sequence();

  NPRPC_STREAM_MANAGER_LOG_TRACE("on_chunk_received called: stream_id={} chunk_size={} sequence={}",
                                 stream_id, fb.data().size(), sequence);

  std::lock_guard delivery(reader_delivery_mutex_);
  StreamReaderBase* reader = nullptr;
  std::unique_ptr<StreamReaderBase> completed_reader;
  bool should_complete = false;
  std::vector<flat_buffer> ready_chunks;

  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = readers_.find(stream_id);
    if (it == readers_.end() || it->second.reader == nullptr) {
      NPRPC_LOG_WARN("Received chunk for unknown stream: {}", stream_id);
      return;
    }

    auto& state = it->second;
    reader = state.reader;
    if (state.unreliable) {
      ready_chunks.push_back(std::move(fb));
    } else if (sequence >= state.next_expected_sequence) {
      state.pending_chunks.emplace(sequence, std::move(fb));
      auto ready_it = state.pending_chunks.find(state.next_expected_sequence);
      while (ready_it != state.pending_chunks.end()) {
        ready_chunks.push_back(std::move(ready_it->second));
        state.pending_chunks.erase(ready_it);
        ++state.next_expected_sequence;
        ready_it = state.pending_chunks.find(state.next_expected_sequence);
      }
    }

    if (state.final_sequence && state.next_expected_sequence > *state.final_sequence) {
      should_complete = true;
      completed_reader = std::move(state.owned_reader);
      readers_.erase(it);
    }
  }

  ++chunk_deliveries_;
  for (auto& ready_fb : ready_chunks) {
    reader->on_chunk_received(std::move(ready_fb));
  }
  if (should_complete && reader) {
    reader->on_complete();
  }
  if (--chunk_deliveries_ == 0) discarded_readers_.clear();
}

void StreamManager::on_stream_complete(uint64_t stream_id, uint64_t final_sequence)
{
  NPRPC_STREAM_MANAGER_LOG_TRACE("on_stream_complete called: stream_id={} final_sequence={}", stream_id, final_sequence);
  std::lock_guard delivery(reader_delivery_mutex_);
  StreamReaderBase* reader = nullptr;
  std::unique_ptr<StreamReaderBase> owned_reader;

  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = readers_.find(stream_id);
    if (it == readers_.end() || it->second.reader == nullptr) {
      return;
    }

    reader = it->second.reader;
    if (it->second.unreliable || final_sequence == kEmptyStreamFinalSequence) {
      owned_reader = std::move(it->second.owned_reader);
      readers_.erase(it);
    } else if (it->second.next_expected_sequence > final_sequence) {
      owned_reader = std::move(it->second.owned_reader);
      readers_.erase(it);
    } else {
      // Not all chunks received yet — store final_sequence so that
      // on_chunk_received() will trigger on_complete() once it advances past it.
      it->second.final_sequence = final_sequence;
      reader = nullptr;
    }
  }

  if (reader) {
    reader->on_complete();
  }
}

void StreamManager::on_stream_error(uint64_t stream_id, uint32_t error_code, flat_buffer&& error_data)
{
  NPRPC_STREAM_MANAGER_LOG_TRACE("on_stream_error called: stream_id={}, error_code={}", stream_id, error_code);
  std::lock_guard delivery(reader_delivery_mutex_);
  StreamReaderBase* reader = nullptr;
  std::unique_ptr<StreamReaderBase> owned_reader;

  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = readers_.find(stream_id);
    if (it != readers_.end()) {
      reader = it->second.reader;
      owned_reader = std::move(it->second.owned_reader);
      readers_.erase(it);
    }
  }

  if (reader) {
    reader->on_error(error_code, std::move(error_data));
  }
}

std::vector<std::function<void(bool)>>
StreamManager::take_parked_callbacks(uint64_t stream_id)
{
  // mutex_ must be held by the caller.
  std::vector<std::function<void(bool)>> callbacks;
  auto it = writers_.find(stream_id);
  if (it == writers_.end())
    return callbacks;

  auto& parked = it->second.pending_writes;
  callbacks.reserve(parked.size());
  for (auto& pw : parked) {
    if (pw.callback)
      callbacks.push_back(std::move(pw.callback));
  }
  parked.clear();
  return callbacks;
}

void StreamManager::on_stream_cancel(uint64_t stream_id)
{
  NPRPC_STREAM_MANAGER_LOG_TRACE("on_stream_cancel called: stream_id={}", stream_id);
  std::unique_ptr<StreamWriterBase> writer;
  std::shared_ptr<boost::asio::steady_timer> pacing_timer;
  std::shared_ptr<boost::asio::steady_timer> credit_timer;
  std::vector<std::function<void(bool)>> parked;

  {
    std::lock_guard<std::mutex> lock(mutex_);
    parked = take_parked_callbacks(stream_id);

    auto writer_it = writers_.find(stream_id);
    if (writer_it != writers_.end()) {
      credit_timer = std::move(writer_it->second.credit_timer);
      pacing_timer = std::move(writer_it->second.pacing_timer);
      writer = std::move(writer_it->second.writer);
      writers_.erase(writer_it);
    }
  }

  if (credit_timer)
    boost::asio::dispatch(credit_timer->get_executor(), [credit_timer] { credit_timer->cancel(); });
  if (pacing_timer)
    boost::asio::dispatch(pacing_timer->get_executor(), [pacing_timer] { pacing_timer->cancel(); });

  // Before the reader/writer teardown: whoever is suspended on one of these
  // is waiting on a write to a stream that no longer exists, and nothing
  // else will ever wake them.
  for (auto& cb : parked)
    cb(false);

  {
    std::lock_guard delivery(reader_delivery_mutex_);
    StreamReaderBase* reader = nullptr;
    std::unique_ptr<StreamReaderBase> owned_reader;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      auto reader_it = readers_.find(stream_id);
      if (reader_it != readers_.end()) {
        reader = reader_it->second.reader;
        owned_reader = std::move(reader_it->second.owned_reader);
        readers_.erase(reader_it);
      }
    }
    if (reader) {
      reader->on_complete();
    }
  }

  if (writer) {
    writer->cancel();
  }
}

bool StreamManager::send_chunk(uint64_t stream_id,
                               std::span<const uint8_t> data,
                               uint64_t sequence)
{
  NPRPC_STREAM_MANAGER_LOG_TRACE("send_chunk called: stream_id={}, data.size()={}, sequence={}",
                  stream_id, data.size(), sequence);

  // TODO: Shared Memory Optimization - write directly to shared ring buffer

  // Build the message - start with fixed-size header and fields
  flat_buffer fb;
  constexpr size_t header_size = sizeof(flat::Header);
  // StreamChunk fixed part: stream_id(8) + sequence(8) + Vector overhead(8) = 24 bytes
  // Then variable data follows
  constexpr size_t chunk_fixed_size = sizeof(flat::StreamChunk);

  // Prepare initial buffer for header + fixed fields
  fb.prepare(header_size + chunk_fixed_size);
  fb.commit(header_size + chunk_fixed_size);

  // Fill in the header first (may need to update size after data allocation)
  auto* header = reinterpret_cast<flat::Header*>(fb.data().data());
  header->msg_id = MessageId::StreamDataChunk;
  header->msg_type = MessageType::Request;
  header->request_id = 0;

  // Fill in the chunk message
  flat::StreamChunk_Direct chunk_msg(fb, header_size);
  chunk_msg.stream_id() = stream_id;
  chunk_msg.sequence() = sequence;

  // Allocate and copy data using the Vector allocation pattern
  // Note: data() may reallocate the buffer, so header pointer may be invalid after this
  chunk_msg.data(static_cast<uint32_t>(data.size()));
  if (data.size() > 0) {
    auto data_span = chunk_msg.data();
    std::memcpy(data_span.data(), data.data(), data.size());
  }

  // Re-fetch header pointer after potential reallocation and update final size
  header = reinterpret_cast<flat::Header*>(fb.data().data());
  header->size = static_cast<uint32_t>(fb.size());

  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!is_stream_started(stream_id)) {
      auto& pending = pending_messages_[stream_id];
      // External writers can run before the init reply. Bound this gap
      // until the QUIC send queue takes over, even without reader credits.
      if (uses_datagrams(stream_id) && pending.size() >= kMaxParkedWrites)
        return false;
      pending.push_back(std::move(fb));
      return true; // not yet known to have failed - queued for start_stream()
    }
  }

  return dispatch_buffer(stream_id, std::move(fb));
}

void StreamManager::send_complete(uint64_t stream_id, uint64_t final_sequence)
{
  NPRPC_STREAM_MANAGER_LOG_TRACE("send_complete called: stream_id={} final_sequence={}", stream_id, final_sequence);
  flat_buffer fb;
  constexpr size_t header_size = sizeof(flat::Header);
  constexpr size_t msg_size = sizeof(flat::StreamComplete);  // stream_id(8) + final_sequence(8)
  constexpr size_t total_size = header_size + msg_size;

  fb.prepare(total_size);
  fb.commit(total_size);

  auto* header = reinterpret_cast<flat::Header*>(fb.data().data());
  header->size = total_size;
  header->msg_id = MessageId::StreamCompletion;
  header->msg_type = MessageType::Request;
  header->request_id = 0;

  flat::StreamComplete_Direct msg(fb, header_size);
  msg.stream_id() = stream_id;
  msg.final_sequence() = final_sequence;

  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!is_stream_started(stream_id)) {
      pending_messages_[stream_id].push_back(std::move(fb));
      return;
    }
  }

  dispatch_buffer(stream_id, std::move(fb));
}

void StreamManager::send_error(uint64_t stream_id,
                               uint32_t error_code,
                               std::span<const uint8_t> error_data)
{
  NPRPC_STREAM_MANAGER_LOG_TRACE("send_error called: stream_id={} error_code={} error_data.size()={}",
                                 stream_id, error_code, error_data.size());
  flat_buffer fb;
  constexpr size_t header_size = sizeof(flat::Header);
  constexpr size_t error_fixed_size = sizeof(flat::StreamError);

  // Prepare initial buffer for header + fixed fields
  fb.prepare(header_size + error_fixed_size);
  fb.commit(header_size + error_fixed_size);

  // Fill in the header
  auto* header = reinterpret_cast<flat::Header*>(fb.data().data());
  header->msg_id = MessageId::StreamError;
  header->msg_type = MessageType::Request;
  header->request_id = 0;

  // Fill in the error message
  flat::StreamError_Direct msg(fb, header_size);
  msg.stream_id() = stream_id;
  msg.error_code() = error_code;

  // Allocate and copy error data (may reallocate buffer)
  msg.error_data(static_cast<uint32_t>(error_data.size()));
  if (error_data.size() > 0) {
    auto data_span = msg.error_data();
    std::memcpy(data_span.data(), error_data.data(), error_data.size());
  }

  // Re-fetch header pointer after potential reallocation and update final size
  header = reinterpret_cast<flat::Header*>(fb.data().data());
  header->size = static_cast<uint32_t>(fb.size());

  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!is_stream_started(stream_id)) {
      pending_messages_[stream_id].push_back(std::move(fb));
      return;
    }
  }

  dispatch_buffer(stream_id, std::move(fb));
}

void StreamManager::send_cancel(uint64_t stream_id)
{
  NPRPC_STREAM_MANAGER_LOG_TRACE("send_cancel called: stream_id={}", stream_id);
  flat_buffer fb;
  constexpr size_t header_size = sizeof(flat::Header);
  constexpr size_t msg_size = sizeof(flat::StreamCancel);  // stream_id(8)
  constexpr size_t total_size = header_size + msg_size;

  fb.prepare(total_size);
  fb.commit(total_size);

  auto* header = reinterpret_cast<flat::Header*>(fb.data().data());
  header->size = total_size;
  header->msg_id = MessageId::StreamCancellation;
  header->msg_type = MessageType::Request;
  header->request_id = 0;

  flat::StreamCancel_Direct msg(fb, header_size);
  msg.stream_id() = stream_id;

  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!is_stream_started(stream_id)) {
      pending_messages_[stream_id].push_back(std::move(fb));
      return;
    }
  }

  dispatch_buffer(stream_id, std::move(fb));
}

void StreamManager::send_window_update(uint64_t stream_id, uint32_t credits)
{
  NPRPC_STREAM_MANAGER_LOG_TRACE("send_window_update stream_id={} credits={}", stream_id, credits);
  // Window updates flow from receiver to sender via the main reliable channel.
  flat_buffer fb;
  constexpr size_t header_size = sizeof(flat::Header);
  // stream_id (u64, 8 bytes) + credits (u32, 4 bytes) = 12 bytes payload;
  // sizeof(flat::StreamWindowUpdate) = 16 (including 4-byte padding).
  constexpr size_t msg_size = 12; // only the bytes we actually write
  constexpr size_t total_size = header_size + msg_size;

  fb.prepare(total_size);
  fb.commit(total_size);

  auto* header = reinterpret_cast<flat::Header*>(fb.data().data());
  header->size = total_size;
  header->msg_id = MessageId::StreamWindowUpdate;
  header->msg_type = MessageType::Request;
  header->request_id = 0;

  flat::StreamWindowUpdate_Direct msg(fb, header_size);
  msg.stream_id() = stream_id;
  msg.credits() = credits;

  // Window updates are always sent on the main (reliable) channel.
  if (send_callback_)
    send_callback_(std::move(fb));
}

void StreamManager::on_window_update(uint64_t stream_id, uint32_t credits)
{
  NPRPC_STREAM_MANAGER_LOG_TRACE("on_window_update stream_id={} credits={}", stream_id, credits);

  // Readers also send grants for compatibility with older producers.
  // No credit is spent on datagrams, so never accumulate those grants.
  if (uses_datagrams(stream_id)) return;

  std::shared_ptr<boost::asio::steady_timer> timer;
  std::vector<std::pair<flat_buffer, std::function<void(bool)>>> to_dispatch;

  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = writers_.find(stream_id);
    if (it == writers_.end()) return;

    it->second.credits += static_cast<int32_t>(credits);

    // Drain any pending external (Swift/C) writes using newly granted credits.
    while (it->second.credits > 0 && !it->second.pending_writes.empty()) {
      auto& pw = it->second.pending_writes.front();
      flat_buffer fb;
      constexpr size_t hdr = sizeof(flat::Header);
      constexpr size_t fixed = sizeof(flat::StreamChunk);
      fb.prepare(hdr + fixed);
      fb.commit(hdr + fixed);
      auto* header = reinterpret_cast<flat::Header*>(fb.data().data());
      header->msg_id = MessageId::StreamDataChunk;
      header->msg_type = MessageType::Request;
      header->request_id = 0;
      flat::StreamChunk_Direct msg(fb, hdr);
      msg.stream_id() = stream_id;
      msg.sequence() = pw.sequence;
      msg.data(static_cast<uint32_t>(pw.data.size()));
      if (!pw.data.empty()) {
        auto span = msg.data();
        std::memcpy(span.data(), pw.data.data(), pw.data.size());
      }
      header = reinterpret_cast<flat::Header*>(fb.data().data());
      header->size = static_cast<uint32_t>(fb.size());
      to_dispatch.emplace_back(std::move(fb), std::move(pw.callback));
      it->second.pending_writes.pop_front();
      --it->second.credits;
    }

    timer = it->second.credit_timer;
    it->second.credit_timer = nullptr;
  }

  // Send queued external chunks and invoke their callbacks (outside the lock).
  for (auto& [fb, cb] : to_dispatch) {
    const bool ok = dispatch_buffer(stream_id, std::move(fb));
    if (cb) cb(ok);
  }

  // Wake the co_spawn coroutine if it was parked waiting for credits.
  if (timer) {
    boost::asio::dispatch(timer->get_executor(),
        [timer]() { timer->cancel(); });
  }
}

void StreamManager::register_external_writer(uint64_t stream_id, uint32_t initial_credits)
{
  NPRPC_STREAM_MANAGER_LOG_TRACE("External writer registered for stream_id={} credits={}",
                                 stream_id, initial_credits);
  std::lock_guard<std::mutex> lock(mutex_);
  auto it = writers_.find(stream_id);
  if (it == writers_.end()) {
    // Create a StreamInfo entry with no coroutine writer but with credits.
    StreamInfo info{};
    if (initial_credits > 0)
      info.credits = static_cast<int32_t>(initial_credits);
    info.gauge = StreamGauge(active_stream_counter_);
    writers_[stream_id] = std::move(info);
  }
  // If already present (e.g. from a deferred stream start), leave credits alone.
}

void StreamManager::write_chunk_or_queue(uint64_t stream_id,
                                         std::span<const uint8_t> data,
                                         uint64_t sequence,
                                         std::function<void(bool)> callback)
{
  NPRPC_STREAM_MANAGER_LOG_TRACE("write_chunk_or_queue called: stream_id={}, data.size()={}, sequence={}",
                  stream_id, data.size(), sequence);

  flat_buffer fb_to_send;
  bool send_now = false;
  bool queue_full = false;

  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = writers_.find(stream_id);
    if (it == writers_.end() || uses_datagrams(stream_id)) {
      // Unregistered writes and datagrams never wait for reader credits.
      send_now = true;
    } else if (it->second.pending_writes.empty() && it->second.credits > 0) {
      --it->second.credits;
      send_now = true;
    } else if (it->second.pending_writes.size() >= kMaxParkedWrites) {
      // The consumer has been silent for kMaxParkedWrites chunks.  Queueing
      // one more would buy nothing: it is the same unread backlog, one
      // payload copy larger, and its caller would wait on it just as long.
      queue_full = true;
    } else {
      // No credits: enqueue.
      StreamInfo::PendingWrite pw;
      pw.data.assign(data.begin(), data.end());
      pw.sequence = sequence;
      pw.callback = std::move(callback);
      it->second.pending_writes.push_back(std::move(pw));
      return; // callback will be invoked by on_window_update
    }
  }

  if (queue_full) {
    NPRPC_LOG_WARN(
        "StreamManager: stream_id={} has {} writes parked for credits; "
        "refusing further writes until the consumer grants a window",
        stream_id, kMaxParkedWrites);
    if (callback) callback(false);
    return;
  }

  if (send_now) {
    const bool ok = send_chunk(stream_id, data, sequence);
    if (callback) callback(ok);
  }
}

void StreamManager::stop_pumps()
{
  std::vector<std::shared_ptr<boost::asio::steady_timer>> timers;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = writers_.begin(); it != writers_.end();) {
      if (!it->second.pumped) {
        ++it;
        continue;
      }
      if (it->second.credit_timer) timers.push_back(std::move(it->second.credit_timer));
      if (it->second.pacing_timer) timers.push_back(std::move(it->second.pacing_timer));
      it = writers_.erase(it);
    }
  }

  for (auto& timer : timers)
    boost::asio::dispatch(timer->get_executor(), [timer] { timer->cancel(); });
}

void StreamManager::cancel_all()
{
  // Nothing below the lock may touch a stream object, only move it out.
  //
  // Every one of these destructors and cancel() calls comes back in here:
  // ~StreamReader unregisters itself, StreamWriter::cancel() sends a
  // cancellation, a parked write's callback resumes a caller that usually
  // writes again.  All of them take mutex_, which this function would still
  // be holding — so the work happens after the lock is released, on copies
  // taken while it was held.
  std::vector<std::function<void(bool)>> parked;
  std::vector<std::unique_ptr<StreamWriterBase>> writers;
  std::vector<std::shared_ptr<boost::asio::steady_timer>> pacing_timers;
  std::unordered_map<uint64_t, ::nprpc::Task<>> handlers;
  {
    std::lock_guard<std::mutex> lock(mutex_);

    for (auto& [id, info] : writers_) {
      if (info.credit_timer) pacing_timers.push_back(std::move(info.credit_timer));
      if (info.pacing_timer) pacing_timers.push_back(std::move(info.pacing_timer));
      // Every write still waiting for credits belongs to a caller that is
      // suspended on its callback.  The session is going away, so the
      // window update that would have released them is never coming.
      for (auto& pw : info.pending_writes) {
        if (pw.callback)
          parked.push_back(std::move(pw.callback));
      }
      info.pending_writes.clear();

      // External (Swift/C-bridge) writers registered via
      // register_external_writer() have no StreamWriterBase — they never
      // set info.writer, it stays null by design (see the StreamInfo
      // comment above). This path was unreachable before StreamManager
      // gained real ownership/destruction (it used to leak forever), so
      // this null check was never exercised until now.
      if (info.writer)
        writers.push_back(std::move(info.writer));
    }
    writers_.clear();
    handlers.swap(active_tasks_);
    pending_messages_.clear();
    pending_stream_starts_.clear();
    started_streams_.clear();
  }

  for (auto& timer : pacing_timers)
    boost::asio::dispatch(timer->get_executor(), [timer] { timer->cancel(); });

  for (auto& cb : parked)
    cb(false);

  for (auto& writer : writers)
    writer->cancel();

  // A server-side stream handler is a coroutine parked on `co_await reader`,
  // and everything it does to undo accepting the stream — unsubscribe, drop
  // the resource the stream was a lease on — is written after that await.
  // Destroying the frame here would run its destructors and skip all of it,
  // so the handler is resumed with an error instead and left to end itself.
  //
  // Its completion handler goes first: it posts back into this manager, which
  // by the time a resumed handler finishes may be gone (a dead session drops
  // its StreamManager as soon as the last message in flight lets go).  We own
  // these frames from here on, so nobody needs telling that they ended.
  for (auto& [id, handler] : handlers)
    handler.set_completion_handler({});

  {
    // Collected only now, because the callbacks above can destroy a reader.
    std::lock_guard delivery(reader_delivery_mutex_);
    std::vector<std::pair<StreamReaderBase*, std::unique_ptr<StreamReaderBase>>> readers;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      readers.reserve(readers_.size());
      for (auto& [id, state] : readers_) {
        if (state.reader) {
          readers.emplace_back(state.reader, std::move(state.owned_reader));
        }
      }
      readers_.clear();
    }
    for (auto& [reader, _] : readers) {
      flat_buffer empty_fb;
      reader->on_error(0, std::move(empty_fb));
    }
  }

  if (handlers.empty())
    return;

  // on_error posted each handler's resumption onto the executor rather than
  // resuming inline, so the frames have to outlive this function.  Posting
  // their disposal behind those resumptions is what gives every handler its
  // one turn to run: asio runs posted work in order, so each frame is dropped
  // only after the coroutine inside it has finished with it.  The manager is
  // held too, because a handler's cleanup is entitled to call back into the
  // stream it is cleaning up after.
  post([keep = weak_from_this().lock(),
        handlers = std::move(handlers)]() mutable { handlers.clear(); });
}

} // namespace nprpc::impl
