// Copyright (c) 2021-2025, Nikita Pennie <nikitapnn1@gmail.com>
// SPDX-License-Identifier: MIT

#pragma once

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <deque>
#include <expected>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <variant>
#include <vector>

#ifdef NPRPC_TCP_ENABLED
#include <boost/asio/awaitable.hpp>
#include <boost/asio/ip/tcp.hpp>
#endif
#include <boost/asio/deadline_timer.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/strand.hpp>
#include <boost/core/exchange.hpp>
#include <boost/asio/thread_pool.hpp>

#include <nprpc/impl/id_to_ptr.hpp>
#include <nprpc/impl/session.hpp>
#include <nprpc/config_default.hpp>
#include <nprpc/nprpc.hpp>
#include <nprpc/result.hpp>

namespace nprpc::impl {

struct Config {
  LogLevel log_level = static_cast<LogLevel>(NPRPC_DEFAULT_LOG_LEVEL_U32);
  uuid_t uuid;
  std::string hostname;
  std::string listen_address = "0.0.0.0";
  uint16_t listen_tcp_port = 0;
  uint16_t listen_http_port = 0; // Used for both HTTP/1.1 and HTTP/3
  uint16_t listen_quic_port = 0;
  bool http3_enabled = false; // Enable HTTP/3 on same port as HTTP
  bool use_epoll_tcp = false; // Use raw epoll server instead of Asio (Linux only)
  bool use_uring_tcp = false; // Use io_uring server instead of Asio (Linux only)
  bool http_ssl_enabled = false; // TLS on the HTTP/1.1 + WebSocket listener
  std::string http_cert_file; // TLS cert for HTTP/1.1, WebSocket and HTTP/3
  std::string http_key_file;  // TLS key for HTTP/1.1, WebSocket and HTTP/3
  std::string http_dhparams_file; // optional DH params for HTTP/1.1
  uint32_t cert_watch_interval_sec = 0; // 0 = no certificate file polling
  std::string quic_cert_file;
  std::string quic_key_file;
  std::string quic_client_ca_file;
  size_t quic_max_connections = 0;
  size_t quic_max_connections_per_ip = 0;
  size_t quic_new_connections_per_ip_per_second = 0;
  std::string http_root_dir;
  std::vector<std::string> http_allowed_origins;
  size_t http_max_request_body_size = NPRPC_DEFAULT_HTTP_MAX_REQUEST_BODY_SIZE;
  uint32_t http_keep_alive_timeout_sec = NPRPC_DEFAULT_HTTP_KEEP_ALIVE_TIMEOUT_SEC; // 0 = no keep-alive
  bool http_websocket_compression_enabled = NPRPC_DEFAULT_HTTP_WEBSOCKET_COMPRESSION_ENABLED;
  size_t http_websocket_max_message_size = NPRPC_DEFAULT_HTTP_WEBSOCKET_MAX_MESSAGE_SIZE;
  size_t http_webtransport_max_message_size = NPRPC_DEFAULT_HTTP_WEBTRANSPORT_MAX_MESSAGE_SIZE;
  size_t http_websocket_max_active_sessions_per_ip = NPRPC_DEFAULT_HTTP_WEBSOCKET_MAX_ACTIVE_SESSIONS_PER_IP;
  size_t http_websocket_upgrades_per_ip_per_second = NPRPC_DEFAULT_HTTP_WEBSOCKET_UPGRADES_PER_IP_PER_SECOND;
  size_t http_websocket_upgrades_burst = NPRPC_DEFAULT_HTTP_WEBSOCKET_UPGRADES_BURST;
  size_t http_websocket_requests_per_session_per_second = NPRPC_DEFAULT_HTTP_WEBSOCKET_REQUESTS_PER_SESSION_PER_SECOND;
  size_t http_websocket_requests_burst = NPRPC_DEFAULT_HTTP_WEBSOCKET_REQUESTS_BURST;
  size_t http3_worker_count = NPRPC_DEFAULT_HTTP3_WORKER_COUNT; // 0 = auto fallback
  uint32_t http3_idle_timeout_ms = NPRPC_DEFAULT_HTTP3_IDLE_TIMEOUT_MS; // 0 = client's value only
  bool http_compression_enabled = NPRPC_DEFAULT_HTTP_COMPRESSION_ENABLED;
  size_t http_compression_min_size = NPRPC_DEFAULT_HTTP_COMPRESSION_MIN_SIZE;
  std::vector<std::pair<std::string, std::string>> http_cache_control_rules;
  size_t http3_max_active_connections_per_ip = NPRPC_DEFAULT_HTTP3_MAX_ACTIVE_CONNECTIONS_PER_IP;
  size_t http3_max_new_connections_per_ip_per_second = NPRPC_DEFAULT_HTTP3_MAX_NEW_CONNECTIONS_PER_IP_PER_SECOND;
  size_t http3_max_new_connections_burst = NPRPC_DEFAULT_HTTP3_MAX_NEW_CONNECTIONS_BURST;
  size_t http_rpc_max_requests_per_ip_per_second = NPRPC_DEFAULT_HTTP_RPC_MAX_REQUESTS_PER_IP_PER_SECOND;
  size_t http_rpc_max_requests_burst = NPRPC_DEFAULT_HTTP_RPC_MAX_REQUESTS_BURST;
  size_t http_webtransport_connects_per_ip_per_second = NPRPC_DEFAULT_HTTP_WEBTRANSPORT_CONNECTS_PER_IP_PER_SECOND;
  size_t http_webtransport_connects_burst = NPRPC_DEFAULT_HTTP_WEBTRANSPORT_CONNECTS_BURST;
  size_t http_webtransport_requests_per_session_per_second = NPRPC_DEFAULT_HTTP_WEBTRANSPORT_REQUESTS_PER_SESSION_PER_SECOND;
  size_t http_webtransport_requests_burst = NPRPC_DEFAULT_HTTP_WEBTRANSPORT_REQUESTS_BURST;
  size_t http_webtransport_stream_opens_per_session_per_second = NPRPC_DEFAULT_HTTP_WEBTRANSPORT_STREAM_OPENS_PER_SESSION_PER_SECOND;
  size_t http_webtransport_stream_opens_burst = NPRPC_DEFAULT_HTTP_WEBTRANSPORT_STREAM_OPENS_BURST;
  PageHandler page_handler;    // In-process renderer (see nprpc/page_handler.hpp)
  size_t http_page_cache_max_bytes = NPRPC_DEFAULT_HTTP_PAGE_CACHE_MAX_BYTES;
  bool watch_files = NPRPC_DEFAULT_WATCH_FILES;   // Enable inotify-based cache invalidation (dev mode)
  // SHM channels for npquicrouter integration (see BuildConfig).
  std::string shm_egress_channel;
  std::string shm_ingress_channel;
  // Per-client ring sizing for the shared-memory listener (see BuildConfig).
  size_t shm_ring_buffer_size = NPRPC_DEFAULT_SHM_RING_BUFFER_SIZE;
  size_t shm_max_message_size = NPRPC_DEFAULT_SHM_MAX_MESSAGE_SIZE;
};

NPRPC_API void fill_guid(std::array<std::uint8_t, 16>& guid) noexcept;

// Logs the version, dependency commits and UUID; build() calls it once the
// configured log level is in effect.
void log_startup_info(const BuildConfig& cfg);

class RpcImpl;
class PoaImpl;

NPRPC_API extern Config g_cfg;
NPRPC_API extern RpcImpl* g_rpc;
NPRPC_API extern std::string g_server_listener_uuid;

struct IOWork {
  virtual void on_failed(const boost::system::error_code& ec) noexcept = 0;
  virtual void on_executed() noexcept = 0;
  virtual flat_buffer& buffer() noexcept = 0;
  virtual ~IOWork() = default;

  // The request id its reply will carry.
  uint32_t call_id = 0;

  // When the reply stops being worth waiting for; default-constructed means
  // no deadline.  Stamped once when the work is queued and swept
  // periodically, rather than arming a timer per request — on shared memory
  // an asio timer per request measured ~1.7 us, a fifth of the round trip.
  std::chrono::steady_clock::time_point deadline{};
};

#ifdef NPRPC_TCP_ENABLED
class SocketConnection : public Session,
                         public std::enable_shared_from_this<SocketConnection>
{
  // Outgoing message: buffer + optional write-completion callback.
  struct outgoing_message {
    flat_buffer buffer;
    std::function<void(const boost::system::error_code&)> completion_handler;
    outgoing_message(flat_buffer&& buf,
                     std::function<void(const boost::system::error_code&)>&& h)
        : buffer(std::move(buf)), completion_handler(std::move(h)) {}
  };

  // In-flight RPC registered before the write is enqueued.
  struct pending_request {
    std::function<void(const boost::system::error_code&, flat_buffer&)> completion_handler;
    std::shared_ptr<boost::asio::steady_timer> timeout_timer; // null if no timeout

    static std::function<void(const boost::system::error_code&, flat_buffer&)>
    empty_handler() {
      return [](const boost::system::error_code&, flat_buffer&) {};
    }

    explicit pending_request(
        std::function<void(const boost::system::error_code&, flat_buffer&)>&& h)
        : completion_handler(std::move(h)) {}
  };

  boost::asio::ip::tcp::endpoint endpoint_; // for reconnect
  boost::asio::ip::tcp::socket   socket_;

  // Write queue and read state — accessed only on the socket strand.
  std::deque<outgoing_message>                          write_queue_;
  std::unordered_map<uint32_t, pending_request>         pending_requests_;
  bool                                                  write_loop_running_{false};
  flat_buffer                                           rx_buffer_{flat_buffer::default_initial_size()};

  void inject_request_id(flat_buffer& buf, uint32_t id);
  uint32_t extract_request_id(const flat_buffer& buf);

  // Enqueue a buffer and (re)start the write coroutine if idle.
  // Must be called on the socket strand.
  void enqueue_write(flat_buffer&& buf,
                     std::function<void(const boost::system::error_code&)>&& completion_handler);

  // Write coroutine — drains write_queue_ one message at a time.
  boost::asio::awaitable<void> write_loop();

  // Read coroutine — loops forever, dispatching responses to pending_requests_.
  boost::asio::awaitable<void> read_loop();

  // Fail and remove all pending requests (connection error / close).
  void fail_all_pending(boost::system::error_code ec);

protected:
  virtual void timeout_action() final
  {
    // Sweep timed-out requests on the strand; per-request steady_timers handle
    // individual timeouts so this is a safety net for any missed ones.
    boost::asio::post(socket_.get_executor(),
                      [self = shared_from_this()]() {
                        const auto now = std::chrono::steady_clock::now();
                        auto it = self->pending_requests_.begin();
                        while (it != self->pending_requests_.end()) {
                          if (it->second.timeout_timer &&
                              it->second.timeout_timer->expiry() <= now) {
                            flat_buffer empty{};
                            it->second.completion_handler(
                                boost::asio::error::timed_out, empty);
                            it = self->pending_requests_.erase(it);
                          } else {
                            ++it;
                          }
                        }
                      });
  }

public:
  auto get_executor() noexcept { return socket_.get_executor(); }

  // Must be called once after make_shared — shared_from_this() is valid here.
  void start();

  boost::system::error_code do_send_receive(flat_buffer& buffer, uint32_t timeout_ms) override;

  void send_receive_async(
      flat_buffer&& buffer,
      std::optional<std::function<void(const boost::system::error_code&,
                                       flat_buffer&)>>&& completion_handler,
      uint32_t timeout_ms) override;

  // Written straight out: these frames get no reply, so nothing may wait for one.
  bool send_stream_message(flat_buffer&& buffer) override;

  // UNTESTED
  void shutdown() override
  {
    Session::shutdown();
    boost::system::error_code ec;
    socket_.shutdown(boost::asio::ip::tcp::socket::shutdown_both, ec);
    socket_.close(ec);
  }

  SocketConnection(const EndPoint& endpoint,
                   boost::asio::ip::tcp::socket&& socket);
};
#endif // NPRPC_TCP_ENABLED

class RpcImpl : public Rpc
{
  friend PoaBuilder;

  static constexpr size_t max_poa_objects = 6;
  static constexpr std::uint16_t invalid_port = -1;

  boost::asio::io_context ioc_;
  boost::asio::executor_work_guard<boost::asio::io_context::executor_type> work_guard_;
  std::unique_ptr<boost::asio::thread_pool> pool_;
  std::unique_ptr<boost::asio::thread_pool> stream_pool_;
  std::string telemetry_reference_;
  std::mutex poas_mut_;
  std::array<std::shared_ptr<PoaImpl>, max_poa_objects> poas_;
  std::array<bool, max_poa_objects> poas_created_;
  mutable std::shared_mutex connections_mut_;
  mutable std::mutex session_creation_mutex_; // serialises slow-path creation
  std::vector<std::shared_ptr<Session>> opened_sessions_;
  mutable std::mutex host_json_mut_;
  std::vector<std::pair<std::string, ObjectId>> host_json_objects_;

public:
  std::string telemetry_reference() const override { return telemetry_reference_; }
  void start_telemetry(uint32_t min_interval_ms, std::string router_stats_file);
  void configure_quic_client_tls(const QuicClientTlsConfig& config) override;
  uint16_t port() const noexcept { return g_cfg.listen_tcp_port; }
  uint16_t websocket_port() const noexcept { return g_cfg.listen_http_port; }

  template <typename SessionSharedPtr>
  requires std::is_convertible_v<std::remove_reference_t<SessionSharedPtr>, std::shared_ptr<Session>>
  void add_connection(SessionSharedPtr&& session)
  {
    std::unique_lock<std::shared_mutex> lk(connections_mut_);
    opened_sessions_.push_back(std::forward<SessionSharedPtr>(session));
  }

  bool has_session(const EndPoint& endpoint) const noexcept;
  /// Acquire/cache a session, returning routine failures without throwing.
  /// Unmigrated constructor exceptions are translated at this boundary.
  [[nodiscard]] NPRPC_API Result<std::shared_ptr<Session>>
  get_session_result(const EndPoint& endpoint) noexcept;
  /// Compatibility API: routine acquisition failures throw ExceptionCommFailure.
  NPRPC_API std::shared_ptr<Session> get_session(const EndPoint& endpoint);
  NPRPC_API void call(const EndPoint& endpoint,
                      flat_buffer& buffer,
                      uint32_t timeout_ms = 2500);

  [[nodiscard]] NPRPC_API Result<void> call_result(
      const EndPoint& endpoint, flat_buffer& buffer, uint32_t timeout_ms = 2500) noexcept;
  [[nodiscard]] NPRPC_API Result<void> call_async_result(
      const EndPoint& endpoint, flat_buffer&& buffer,
      Session::ResultHandler handler, uint32_t timeout_ms = 2500) noexcept;

  NPRPC_API void call_async(
      const EndPoint& endpoint,
      flat_buffer&& buffer,
      std::optional<std::function<void(const boost::system::error_code&,
                                       flat_buffer&)>>&& completion_handler,
      uint32_t timeout_ms = 2500);

  /**
   * @brief Send unreliable message (fire-and-forget, no reply expected)
   *
   * Used for [unreliable] methods across all transports:
   * - Shared memory: write the ring with no reply waiter
   * - QUIC: Uses QUIC DATAGRAM extension (RFC 9221)
   * - TCP/WebSocket: Falls back to async send (transport still delivers
   *   the frame; do not use a reply waiter for void unreliable methods)
   *
   * @param endpoint Target endpoint
   * @param buffer Message buffer to send (moved)
   */
  NPRPC_API void send_unreliable(const EndPoint& endpoint,
                                 flat_buffer&& buffer);

  /**
   * @brief Check if endpoint uses shared memory transport
   */
  static bool is_shared_memory(const EndPoint& endpoint) noexcept
  {
    return endpoint.type() == EndPointType::SharedMemory;
  }

  /**
   * @brief Prepare a zero-copy buffer for shared memory call
   *
   * If endpoint is shared memory, returns a buffer in view mode pointing
   * directly into the send ring buffer. Otherwise returns false and
   * buffer remains unchanged (caller should use normal heap buffer).
   *
   * @param endpoint Target endpoint
   * @param buffer Buffer to set up (will be set to view mode if shared
   * memory)
   * @param max_size Maximum message size to reserve
   * @return true if buffer was set up for zero-copy, false otherwise
   */
  NPRPC_API bool prepare_zero_copy_buffer(SessionContext& ctx,
                                          flat_buffer& buffer,
                                          size_t max_size);

  NPRPC_API std::optional<ObjectGuard> get_object(poa_idx_t poa_idx, oid_t oid);

  NPRPC_API SessionContext* get_object_session_context(Object* obj) override;
  void add_to_host_json(std::string_view name,
                        const ObjectId& object_id) override;
  void clear_host_json() override;
  std::string produce_host_json(std::string_view output_path = {}) override;

  boost::asio::io_context& ioc() noexcept override { return ioc_; }
  boost::asio::any_io_executor stream_executor() noexcept
  {
    return stream_pool_->get_executor();
  }
  void start_thread_pool(size_t thread_count) noexcept override;
  void run() override;
  void destroy() override;
  void destroy_poa(Poa* poa) override;
  bool close_session(Session* con);
  virtual ObjectPtr<common::Nameserver>
  get_nameserver(std::string_view nameserver_ip) override;
  //	void check_unclaimed_objects(boost::system::error_code ec);

  enum class PoaLookupError : uint8_t {
    OutOfRange = 1, // idx >= max_poa_objects
    Empty = 2,      // slot never created / already destroyed
  };

  /// Look up a POA by index.  Does not throw — out-of-range and empty slots
  /// are both reported via std::expected (callers already treat failure as
  /// Error_PoaNotExist).
  [[nodiscard]] std::expected<PoaImpl*, PoaLookupError>
  get_poa(uint16_t idx) const noexcept
  {
    if (idx >= max_poa_objects)
      return std::unexpected(PoaLookupError::OutOfRange);
    if (auto* p = poas_[idx].get())
      return p;
    return std::unexpected(PoaLookupError::Empty);
  }

  explicit RpcImpl();

protected:
  // Shared implementation keeps exceptional legacy constructor behavior intact
  // for get_session(), while get_session_result() contains those exceptions.
  Result<std::shared_ptr<Session>> get_session_impl(const EndPoint& endpoint);

  Poa* create_poa_impl(
      uint32_t max_objects,
      PoaPolicy::Lifespan lifespan,
      PoaPolicy::ObjectIdPolicy object_id_policy,
      DispatchExecutor dispatch_executor = {},
      PoaPolicy::TransportAffinity transport_affinity =
          PoaPolicy::TransportAffinity::AllowBlockTransport);
};

class ObjectGuard
{
  ObjectServant* obj_;

public:
  ObjectServant* get() noexcept
  {
    return !obj_->to_delete_.load() ? obj_ : nullptr;
  }

  explicit ObjectGuard(ObjectServant* obj) noexcept
      : obj_(obj)
  {
    ++obj->in_use_cnt_;
  }

  ObjectGuard(ObjectGuard&& other) noexcept
      : obj_(boost::exchange(other.obj_, nullptr))
  {
  }

  ~ObjectGuard()
  {
    if (obj_)
      --obj_->in_use_cnt_;
  }

  ObjectGuard(const ObjectGuard&) = delete;
  ObjectGuard& operator=(const ObjectGuard&) = delete;
};

class PoaImpl : public Poa, public std::enable_shared_from_this<PoaImpl>
{
  // User-supplied IDs: simple array indexed by object_id (0..max_objects_-1),
  // lock-free
  struct UserObjects {
    std::unique_ptr<std::atomic<ObjectServant*>[]> slots;
    explicit UserObjects(uint32_t max_objects)
        : slots{std::make_unique<std::atomic<ObjectServant*>[]>(max_objects)}
    {
      for (uint32_t i = 0; i < max_objects; ++i) {
        slots[i].store(nullptr, std::memory_order_relaxed);
      }
    }
  };
  using SystemObjects = IdToPtr<ObjectServant*>;

  const uint32_t max_objects_;
  std::variant<SystemObjects, UserObjects> id_to_ptr_;
  PoaPolicy::Lifespan pl_lifespan_;

public:
  auto get_lifespan() const noexcept { return pl_lifespan_; }

  bool is_user_supplied_policy() const noexcept
  {
    return std::holds_alternative<UserObjects>(id_to_ptr_);
  }

  virtual ~PoaImpl() {}

  std::optional<ObjectGuard> get_object(oid_t oid) noexcept;

  ObjectId activate_object(ObjectServant* obj,
                           ObjectActivationFlags activation_flags,
                           SessionContext* ctx) override;

  ObjectId activate_object_with_id(oid_t object_id,
                                   ObjectServant* obj,
                                   ObjectActivationFlags activation_flags,
                                   SessionContext* ctx) override;

  void deactivate_object(oid_t object_id) override;

  static void delete_object(ObjectServant* obj);

  PoaImpl(uint32_t objects_max,
          uint16_t idx,
          PoaPolicy::Lifespan lifespan,
          PoaPolicy::ObjectIdPolicy object_id_policy,
          DispatchExecutor dispatch_executor = {},
          PoaPolicy::TransportAffinity transport_affinity =
              PoaPolicy::TransportAffinity::AllowBlockTransport)
      : Poa(idx)
      , max_objects_{objects_max}
      , id_to_ptr_{object_id_policy == PoaPolicy::ObjectIdPolicy::UserSupplied
                       ? std::variant<
                             SystemObjects,
                             UserObjects>{std::in_place_type<UserObjects>,
                                          objects_max}
                       : std::variant<
                             SystemObjects,
                             UserObjects>{std::in_place_type<SystemObjects>,
                                          objects_max}}
      , pl_lifespan_{lifespan}
  {
    set_dispatch_executor(dispatch_executor);
    set_transport_affinity(transport_affinity);
  }

private:
  ObjectId finalize_activation(ObjectServant* obj,
                               oid_t object_id,
                               ObjectActivationFlags activation_flags,
                               SessionContext* ctx);
};

inline void
make_simple_answer(SessionContext& ctx, MessageId id, uint32_t request_id = 0)
{
  assert(id == MessageId::Success || id == MessageId::Error_PoaNotExist ||
         id == MessageId::Error_ObjectNotExist ||
         id == MessageId::Error_CommFailure ||
         id == MessageId::Error_UnknownFunctionIdx ||
         id == MessageId::Error_UnknownMessageId ||
         id == MessageId::Error_BadAccess || id == MessageId::Error_BadInput ||
         id == MessageId::Error_Cancelled);

  static_assert(std::is_standard_layout_v<impl::flat::Header>,
                "impl::flat::Header must be a standard layout type");

  constexpr size_t header_size = sizeof(impl::flat::Header);

  assert(ctx.rx_buffer != nullptr);
  assert(ctx.tx_buffer != nullptr);
  auto& bin = *ctx.rx_buffer;
  auto& bout = *ctx.tx_buffer;

  if (!request_id && bin.size() >= header_size) {
    auto header = static_cast<const impl::flat::Header*>(bin.cdata().data());
    request_id = header->request_id;
  }

  // clear tx buffer
  bout.consume(bout.size());
  if (!::nprpc::impl::g_rpc->prepare_zero_copy_buffer(ctx, bout, header_size))
    bout.prepare(header_size);

  auto mb = bout.data();
  auto header = static_cast<impl::flat::Header*>(mb.data());
  header->size = sizeof(impl::flat::Header);
  header->msg_id = id;
  header->msg_type = impl::MessageType::Answer;
  header->request_id = request_id;

  bout.commit(header_size);
}

// Builds Error_CommFailure in `out`, which has room for comm_failure_size(message).
inline constexpr size_t comm_failure_fixed_size =
    sizeof(impl::flat::Header) + sizeof(::nprpc::flat::ExceptionCommFailure);

inline size_t comm_failure_size(std::string_view message) noexcept
{
  return ::nprpc::flat::detail::grow_size(comm_failure_fixed_size, 1, message.size());
}

inline void write_comm_failure(flat_buffer& out,
                               CommFailureReason reason,
                               const std::string& message,
                               uint32_t request_id)
{
  out.commit(comm_failure_fixed_size);
  ::nprpc::flat::ExceptionCommFailure_Direct body(out, sizeof(impl::flat::Header));
  body.__ex_id() = 0;
  body.reason() = reason;
  body.message(message);
  auto* header = static_cast<impl::flat::Header*>(out.data().data());
  header->size = static_cast<uint32_t>(out.size());
  header->msg_id = MessageId::Error_CommFailure;
  header->msg_type = impl::MessageType::Answer;
  header->request_id = request_id;
}

inline void make_comm_failure_answer(SessionContext& ctx,
                                     CommFailureReason reason,
                                     const std::string& message)
{
  auto& out = *ctx.tx_buffer;
  const auto request_id =
      static_cast<const impl::flat::Header*>(ctx.rx_buffer->cdata().data())->request_id;
  out.consume(out.size());
  const auto size = comm_failure_size(message);
  if (!::nprpc::impl::g_rpc->prepare_zero_copy_buffer(ctx, out, size))
    out.prepare(size);
  write_comm_failure(out, reason, message, request_id);
}

// The server's Error_CommFailure. Older servers send no body, and a body that
// doesn't hold together is treated the same way.
[[noreturn]] inline void throw_comm_failure(flat_buffer& reply)
{
  if (reply.size() >= comm_failure_fixed_size) {
    ::nprpc::flat::ExceptionCommFailure_Direct body(reply, sizeof(impl::flat::Header));
    const auto& flat = *static_cast<const ::nprpc::flat::ExceptionCommFailure*>(body.__data());
    if (flat.message.check_size_align(reply.data().data(),
                                      static_cast<std::uint32_t>(reply.size())))
      throw ExceptionCommFailure(body.reason(), std::string((std::string_view)body.message()));
  }
  throw ExceptionCommFailure();
}

NPRPC_API void dump_message(flat_buffer& buffer, bool rx);

//  0 - Success
//  1 - exception
// -1 - not handled
// The reply's message ID, or nothing if the buffer can't hold a header.
inline std::optional<MessageId> reply_message_id(const flat_buffer& buf) noexcept
{
  if (buf.size() < sizeof(impl::flat::Header)) return std::nullopt;
  return static_cast<const impl::flat::Header*>(buf.cdata().data())->msg_id;
}

inline int handle_standart_reply(flat_buffer& buf)
{
  if (buf.size() < sizeof(impl::flat::Header)) {
    // Empty buffer after a "successful" send_receive typically means the
    // transport delivered a reply into a zero-copy write view that was then
    // discarded (see SharedMemoryConnection::send_receive).
    std::fprintf(stderr,
                 "[nprpc] handle_standart_reply: reply buffer too small "
                 "(size=%zu, need>=%zu)\n",
                 buf.size(), sizeof(impl::flat::Header));
    std::fflush(stderr);
    throw ExceptionBadInput();
  }
  auto header = static_cast<const impl::flat::Header*>(buf.cdata().data());
  assert(header->size == buf.size());
  switch (header->msg_id) {
  case MessageId::Success:
    return 0;
  case MessageId::Exception:
    return 1;
  case MessageId::Error_ObjectNotExist:
    throw ExceptionObjectNotExist();
  case MessageId::Error_CommFailure:
    throw_comm_failure(buf);
  case MessageId::Error_UnknownFunctionIdx:
    throw ExceptionUnknownFunctionIndex();
  case MessageId::Error_UnknownMessageId:
    throw ExceptionUnknownMessageId();
  case MessageId::Error_BadAccess:
    throw ExceptionBadAccess();
  case MessageId::Error_BadInput:
    throw ExceptionBadInput();
  case MessageId::Error_Cancelled:
    throw OperationCancelled();
  default:
    return -1;
  }
}

inline void Session::close()
{
  closed_.store(true);
  notify_peer_gone();
  impl::g_rpc->close_session(this);
}

class ReferenceListImpl
{
  std::vector<std::pair<detail::ObjectIdLocal, ObjectServant*>> refs_;

public:
  ~ReferenceListImpl();

  void add_ref(ObjectServant* obj);
  bool remove_ref(poa_idx_t poa_idx, oid_t oid);
};

} // namespace nprpc::impl
