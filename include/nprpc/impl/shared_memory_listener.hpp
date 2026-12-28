// Copyright (c) 2021-2025, Nikita Pennie <nikitapnn1@gmail.com>
// SPDX-License-Identifier: MIT

#pragma once

#include <nprpc/export.hpp>
#include <nprpc/impl/lock_free_ring_buffer.hpp>
#include <nprpc/impl/process_identity.hpp>
#include <nprpc/unique_fd.hpp>

#include <atomic>
#include <boost/asio.hpp>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>

namespace nprpc::impl {

class SharedMemoryChannel;
class ShmFdLink;

/**
 * @brief Handshake message for establishing shared memory connections
 *
 * Client sends this to the listener's well-known queue.
 * Server responds with the same message, confirming the channel IDs.
 */
struct SharedMemoryHandshake {
  static constexpr uint32_t MAGIC = 0x534D454D; // "SMEM"
  // v2 added client_pid / client_start_token.  Bumped rather than made
  // optional: a client that cannot name its process cannot be reaped when it
  // dies, and the server would keep the session (and its streams) forever.
  static constexpr uint32_t VERSION = 2;

  uint32_t magic;
  uint32_t version;
  char channel_id[64];    // UUID for the dedicated client-server channel
  char ready_flag_shm[64]; // Name of the client-owned one-page shm with the ready atomic
  // Identity of the connecting process, so the server can notice when it
  // dies without closing the channel — see ProcessIdentity.
  uint32_t client_pid;
  uint64_t client_start_token;

  SharedMemoryHandshake()
      : magic(MAGIC)
      , version(VERSION)
      , client_pid(0)
      , client_start_token(0)
  {
    channel_id[0]     = '\0';
    ready_flag_shm[0] = '\0';
  }

  ProcessIdentity client_process() const noexcept
  {
    return ProcessIdentity{client_pid, client_start_token};
  }

  bool is_valid() const
  {
    return magic == MAGIC && version == VERSION &&
           channel_id[0] != '\0' && ready_flag_shm[0] != '\0';
  }
};

/**
 * @brief Listener for accepting shared memory connections
 *
 * Similar to TCP socket listener, but uses a well-known message queue
 * for accepting connections. Each accepted connection gets its own
 * dedicated bidirectional channel.
 *
 * Protocol:
 * 1. Server creates listener with well-known name (e.g., "mem://server_name")
 * 2. Client generates UUID for dedicated channel
 * 3. Client sends handshake to well-known queue with channel UUID
 * 4. Server receives handshake, creates dedicated channel with that UUID
 * 5. Server sends handshake back to confirm
 * 6. Both sides now use the dedicated channel for RPC communication
 */
/**
 * @brief Remove shared memory left behind by processes that are gone.
 *
 * A server creates its clients' rings and removes them again when the channel
 * closes — but only if it lives long enough to run the destructor. Killed,
 * crashed, or exit()ed without unwinding, it leaves two resident rings per
 * client behind for good.
 *
 * A segment is removed only when one of the processes named in it is provably
 * dead and none of the others is alive; an unreadable segment, or one whose
 * writer has not identified itself yet, is left alone. Called at listener
 * startup, which is the first moment a process is in a position to notice.
 *
 * @return how many segments were removed.
 */
NPRPC_API size_t reap_stale_shm_segments();

class NPRPC_API SharedMemoryListener
{
public:
  using AcceptHandler =
      std::function<void(std::unique_ptr<SharedMemoryChannel>)>;

private:
  std::string listener_name_;
  boost::asio::io_context& ioc_;

  std::unique_ptr<LockFreeRingBuffer> accept_ring_;
  std::unique_ptr<std::thread> accept_thread_;
  std::atomic<bool> running_{false};

  AcceptHandler accept_handler_;

  // Descriptor side channels (ShmFdLink): a Unix socket beside the accept
  // ring, and a thread that binds each connection to its channel.  Absent
  // where the socket cannot be made; channels then carry no descriptors.
  UniqueFd fd_listen_socket_;
  std::string fd_socket_path_;
  std::unique_ptr<std::thread> fd_accept_thread_;
#if defined(__APPLE__)
  UniqueFd fd_wake_read_, fd_wake_write_; // closing the write end stops it
#endif
  // Channels accepted but not yet joined by their side channel.
  std::mutex fd_links_mut_;
  std::unordered_map<std::string, std::weak_ptr<ShmFdLink>> fd_links_;

public:
  /**
   * @brief Construct a new Shared Memory Listener
   *
   * @param ioc IO context for async operations
   * @param listener_name Well-known name for the listener (e.g.,
   * "nprpc_server")
   * @param accept_handler Callback invoked with each new connection
   */
  SharedMemoryListener(boost::asio::io_context& ioc,
                       const std::string& listener_name,
                       AcceptHandler accept_handler);

  ~SharedMemoryListener();

  // Non-copyable, non-movable
  SharedMemoryListener(const SharedMemoryListener&) = delete;
  SharedMemoryListener& operator=(const SharedMemoryListener&) = delete;
  SharedMemoryListener(SharedMemoryListener&&) = delete;
  SharedMemoryListener& operator=(SharedMemoryListener&&) = delete;

  /**
   * @brief Start accepting connections
   */
  void start();

  /**
   * @brief Stop accepting connections
   */
  void stop();

  /**
   * @brief Get the listener name (for clients to connect to)
   */
  const std::string& listener_name() const { return listener_name_; }

  /**
   * @brief Get the endpoint string for this listener
   */
  std::string endpoint_string() const { return "mem://" + listener_name_; }

private:
  void accept_loop();
  void handle_connection_request(const SharedMemoryHandshake& handshake);

  void open_fd_socket();
  void close_fd_socket();
  void fd_accept_loop();
  void handle_fd_connection(UniqueFd connection);
};

/**
 * @brief Client-side connection establishment
 *
 * @param ioc IO context
 * @param listener_name Well-known listener name to connect to
 * @return std::unique_ptr<SharedMemoryChannel> Dedicated channel for this
 * connection
 */
NPRPC_API std::unique_ptr<SharedMemoryChannel>
connect_to_shared_memory_listener(boost::asio::io_context& ioc,
                                  const std::string& listener_name);

} // namespace nprpc::impl
