// Copyright (c) 2021-2025, Nikita Pennie <nikitapnn1@gmail.com>
// SPDX-License-Identifier: MIT

// Bridge header for Swift C++ interop
// This header exposes a simplified C++ API that Swift can import directly

#pragma once

#include <cstdint>
#include <cstddef>
#include <string>
#include <memory>
#include <optional>

#include "nprpc_page_bridge.hpp"

// Swift interop macros
#ifndef SWIFT_RETURNS_INDEPENDENT_VALUE
#define SWIFT_RETURNS_INDEPENDENT_VALUE __attribute__((swift_attr("returns_independent_value")))
#endif

// Forward declarations only - avoid pulling in heavy implementation headers
// Swift only needs to see the types, not the full implementation
namespace nprpc {
    class Rpc;
    class Poa;
    class Object;
    template<typename T> class ObjectPtr;
    class flat_buffer;

    // Forward declare LogLevel (defined in nprpc_base_ext.hpp)
    enum class LogLevel : uint32_t;

    namespace impl {
        struct BuildConfig;
    }
}

namespace nprpc_swift {
/// Helper to convert std::string to C string for Swift (avoids interior pointer issues)
/// Swift can't call .c_str() due to lifetime concerns
inline const char* string_to_cstr(const std::string& str) {
    return str.c_str();
}

// ============================================================================
// BuildConfig - Replicates nprpc::impl::BuildConfig for Swift access
// We duplicate this struct to make it visible to Swift without exposing internal headers
// ============================================================================

struct RpcBuildConfig {
    bool telemetry_enabled = false;
    uint32_t telemetry_min_interval_ms = 250;
    bool telemetry_allow_anonymous = false;
    std::string telemetry_router_stats_file;
    uint32_t log_level;
    uint8_t uuid[16];

    uint16_t tcp_port;
    std::string hostname;

    // HTTP/HTTPS + WebSocket/SSL WebSocket
    uint16_t http_port;
    bool http_ssl_enabled;
    bool http3_enabled;
    bool http_ssl_client_disable_verification;
    std::string http_cert_file;
    std::string http_key_file;
    std::string http_dhparams_file;
    // Seconds between certificate/key mtime checks; 0 disables polling.
    uint32_t cert_watch_interval_sec = 0;
    std::string http_root_dir;
    std::string http_allowed_origins;
    size_t http_max_request_body_size;
    // Idle seconds allowed between HTTP/1.1 requests; 0 disables keep-alive.
    uint32_t http_keep_alive_timeout_sec = 6;
    bool http_websocket_compression_enabled;
    size_t http_websocket_max_message_size;
    size_t http_webtransport_max_message_size;
    size_t http_websocket_max_active_sessions_per_ip;
    size_t http_websocket_upgrades_per_ip_per_second;
    size_t http_websocket_upgrades_burst;
    size_t http_websocket_requests_per_session_per_second;
    size_t http_websocket_requests_burst;
    size_t http3_worker_count;
    // QUIC max_idle_timeout announced by the HTTP/3 server; 0 = client's only.
    uint32_t http3_idle_timeout_ms = 30000;
    bool http_compression_enabled;
    size_t http_compression_min_size;
    // Static-file Cache-Control rules as alternating lines:
    // "pattern\nvalue\npattern\nvalue". Values may be empty.
    std::string http_cache_control_rules;
    size_t http3_max_active_connections_per_ip;
    size_t http3_max_new_connections_per_ip_per_second;
    size_t http3_max_new_connections_burst;
    size_t http_rpc_max_requests_per_ip_per_second;
    size_t http_rpc_max_requests_burst;
    size_t http_webtransport_connects_per_ip_per_second;
    size_t http_webtransport_connects_burst;
    size_t http_webtransport_requests_per_session_per_second;
    size_t http_webtransport_requests_burst;
    size_t http_webtransport_stream_opens_per_session_per_second;
    size_t http_webtransport_stream_opens_burst;
    bool watch_files;

    // In-process page renderer (see nprpc_page_bridge.hpp).  nullptr means the
    // server serves static files as usual.
    nprpc_page_handler_fn page_handler;
    void* page_handler_ctx;

    // QUIC
    uint16_t quic_port;
    std::string quic_cert_file;
    std::string quic_key_file;
    std::string quic_client_ca_file;
    std::string quic_trusted_server_ca_file;
    std::string quic_client_cert_file;
    std::string quic_client_key_file;
    std::string quic_client_server_name;

    std::string ssl_client_self_signed_cert_path;

    size_t shm_ring_bytes = 0;
    size_t shm_message_bytes = 0;
    std::string shm_egress_channel;
    std::string shm_ingress_channel;
};

// ============================================================================
// RpcHandle - Opaque handle to Rpc singleton (Swift-friendly wrapper)
// ============================================================================

class RpcHandle {
public:
    RpcHandle() = default;
    ~RpcHandle();

    // Prevent copying (Rpc is a singleton)
    RpcHandle(const RpcHandle&) = delete;
    RpcHandle& operator=(const RpcHandle&) = delete;

    // Allow moving
    RpcHandle(RpcHandle&&) noexcept;
    RpcHandle& operator=(RpcHandle&&) noexcept;

    /// Initialize the RPC system with config
    /// @param config Configuration struct (pointer, can't use rvalue ref for Swift compat)
    /// @return true if successful, false on error
    bool initialize(RpcBuildConfig* config);

    /// Run the io_context (blocks until stopped)
    /// @return 0 - success, negative on error: -1 = not initialized, -2 = run failed
    int run();

    /// Start io_context in background threads
    /// @param thread_count Number of threads to run (must be > 0 to start thread pool)
    void start_thread_pool(size_t thread_count) noexcept;

    /// Stop the io_context
    void stop() noexcept;

    /// Re-read the configured TLS certificate/key files on every listener that
    /// terminates TLS with them (HTTP/1.1 + WebSocket, HTTP/3, QUIC RPC).
    /// Established connections keep the certificate they handshook with.
    /// @return false if any subsystem refused the new files; the ones that
    ///         refused keep serving their previous certificate.
    bool reload_certificates() noexcept;

    /// Check if initialized
    bool is_initialized() const { return initialized_; }

    /// Get debug info
    std::string get_debug_info() const;
    std::string telemetry_reference() const;
    bool configure_quic_client_tls(const std::string& ca, const std::string& cert, const std::string& key) noexcept;
    bool configure_quic_client_server_name(const std::string& name) noexcept;

    /// Create a POA
    /// @param max_objects Maximum number of objects (0 = default)
    /// @param lifespan 0 = persistent, 1 = transient
    /// @param id_policy 0 = system-generated, 1 = user-supplied
    /// @param post optional DispatchExecutor::post (nullptr = inline)
    /// @param is_running_on optional DispatchExecutor::is_running_on
    /// @param executor_ctx opaque ctx for post / is_running_on
    /// @return Opaque pointer to nprpc::Poa or nullptr on error
    SWIFT_RETURNS_INDEPENDENT_VALUE
    void* create_poa(uint32_t max_objects,
                     uint32_t lifespan,
                     uint32_t id_policy,
                     void (*post)(void*, void (*)(void*), void*) = nullptr,
                     bool (*is_running_on)(void*) = nullptr,
                     void* executor_ctx = nullptr);

    bool add_to_host_json(
        const std::string& name,
        uint64_t object_id,
        uint16_t poa_idx,
        uint16_t flags,
        const uint8_t* origin,
        size_t origin_size,
        const std::string& class_id,
        const std::string& urls);

    void clear_host_json();

    std::string produce_host_json(const std::string& output_path);

private:
    bool initialized_ = false;
    void* impl_ = nullptr;  // Opaque pointer to RpcHandleImpl
};

/// Create a new RPC handle
inline std::unique_ptr<RpcHandle> create_rpc() {
    return std::make_unique<RpcHandle>();
}

// ============================================================================
// EndPoint - Network endpoint (Swift-friendly)
// ============================================================================

enum class EndPointType : uint8_t {
    Unknown = 0,
    Tcp = 1,
    WebSocket = 2,
    Http = 3,
    Quic = 4,
    SharedMemory = 6
};

struct EndPointInfo {
    EndPointType type = EndPointType::Unknown;
    std::string hostname;
    uint16_t port = 0;
    std::string path;  // For WebSocket/HTTP

    /// Parse from URL string
    static std::optional<EndPointInfo> parse(const std::string& url);

    /// Convert back to URL string
    std::string to_url() const;
};

} // namespace nprpc_swift

// ============================================================================
// C Bridge Functions for Swift Interop
// ============================================================================

extern "C" {

// Get current thread ID for logging
uint32_t nprpc_get_thread_id();
const char* nprpc_get_thread_name();

// FlatBuffer operations
//
// create/destroy use a per-thread free-list (see nprpc_flatbuffer_acquire/release)
// so Swift client request buffers (and returned responses) recycle heap capacity
// instead of new/delete on every RPC.  Safe for async: storage travels with
// std::move into the session; the empty shell returns to the pool.
void* nprpc_flatbuffer_create();
void nprpc_flatbuffer_destroy(void* fb);

// Explicit pool API (create/destroy are thin wrappers over these).
void* nprpc_flatbuffer_acquire();
void nprpc_flatbuffer_release(void* fb);

void* nprpc_flatbuffer_data(void* fb);
const void* nprpc_flatbuffer_cdata(void* fb);
size_t nprpc_flatbuffer_size(void* fb);
// True when the buffer is a zero-copy view into external memory (e.g. SHM ring).
// Owned heap buffers (TCP/WS/QUIC) return false.
bool nprpc_flatbuffer_is_view(void* fb);
void nprpc_flatbuffer_prepare(void* fb, size_t n);
void nprpc_flatbuffer_commit(void* fb, size_t n);
void nprpc_flatbuffer_consume(void* fb, size_t n);

// File descriptors attached to a message (IDL `fd`).
// Attaches `fd`, taking ownership; returns the index an fd field stores.
uint32_t nprpc_flatbuffer_attach_fd(void* fb, int fd);
// Takes the descriptor at `index` out of the message; -1 if there is none.
int nprpc_flatbuffer_take_fd(void* fb, uint32_t index);
// Moves every attached descriptor from `src` to `dst`, replacing dst's.
void nprpc_flatbuffer_move_fds(void* dst, void* src);
// A close-on-exec duplicate of `fd`, or -1 with errno set.
int nprpc_fd_dup(int fd);
void nprpc_fd_close(int fd);

// Object operations
void nprpc_object_release(void* obj);
uint32_t nprpc_object_add_ref(void* obj);
uint32_t nprpc_object_get_timeout(void* obj);
uint32_t nprpc_object_set_timeout(void* obj, uint32_t timeout_ms);

// Object endpoint accessors
uint32_t nprpc_object_get_endpoint_type(void* obj);  // Returns EndPointType as uint32_t
const char* nprpc_object_get_endpoint_hostname(void* obj);  // Returns hostname string
uint16_t nprpc_object_get_endpoint_port(void* obj);  // Returns port number
bool nprpc_object_select_endpoint(void* obj);  // Select best endpoint
bool nprpc_object_select_endpoint_with_info(void* obj, uint32_t type, const char* hostname, uint16_t port);  // Select endpoint with hint

// Raw EndPoint* accessors (for dispatch endpoint parameter)
uint32_t nprpc_endpoint_get_type(void* endpoint_ptr);  // Returns EndPointType as uint32_t
const char* nprpc_endpoint_get_hostname(void* endpoint_ptr);  // Returns hostname string (temp memory)
uint16_t nprpc_endpoint_get_port(void* endpoint_ptr);  // Returns port number

// ObjectId accessor functions (for raw ObjectId* from poa_activate)
uint64_t nprpc_objectid_get_object_id(void* oid_ptr);
uint16_t nprpc_objectid_get_poa_idx(void* oid_ptr);
uint16_t nprpc_objectid_get_flags(void* oid_ptr);
const char* nprpc_objectid_get_class_id(void* oid_ptr);
const char* nprpc_objectid_get_urls(void* oid_ptr);
const uint8_t* nprpc_objectid_get_origin(void* oid_ptr);
void nprpc_objectid_destroy(void* oid_ptr);

// Object accessor functions (for Object* from create_object_from_components)
// These handle the vtable offset properly
uint64_t nprpc_object_get_object_id(void* obj_ptr);
uint16_t nprpc_object_get_poa_idx(void* obj_ptr);
uint16_t nprpc_object_get_flags(void* obj_ptr);
const char* nprpc_object_get_class_id(void* obj_ptr);
const char* nprpc_object_get_urls(void* obj_ptr);
const uint8_t* nprpc_object_get_origin(void* obj_ptr);

// Callback type for async RPC completion (fire-and-forget)
// context: user-provided context (e.g., boxed Swift continuation)
// error_code: 0 = success, negative = error
// error_message: error description (null on success), valid only during callback
typedef void (*swift_async_callback)(void* context, int error_code, const char* error_message);

// Callback type for async RPC with response
// context: user-provided context (e.g., boxed Swift continuation)
// error_code: 0 = success, negative = error
// error_message: error description (null on success), valid only during callback
// response_buffer: FlatBuffer handle containing the response (null on error)
//                  Ownership is transferred to callback - must be freed with nprpc_flatbuffer_destroy
typedef void (*swift_async_receive_callback)(void* context, int error_code, const char* error_message, void* response_buffer);

enum NprpcBridgeErrorKind : int32_t {
    NPRPC_BRIDGE_INVALID_ARGUMENT   = 1,
    NPRPC_BRIDGE_NO_ENDPOINT        = 2,
    NPRPC_BRIDGE_NOT_INITIALIZED    = 3,
    NPRPC_BRIDGE_TIMEOUT            = 4,
    NPRPC_BRIDGE_CANCELLED          = 5,
    NPRPC_BRIDGE_CONNECTION_FAILURE = 6,
    NPRPC_BRIDGE_OUT_OF_MEMORY      = 7,
    NPRPC_BRIDGE_INTERNAL_ERROR     = 8,
    NPRPC_BRIDGE_UNSUPPORTED_TRANSPORT = 9,
};

struct NprpcBridgeError {
    NprpcBridgeErrorKind kind;
    int32_t native_code;
    const char* native_category;
    const char* message;
};

// Error and its strings are borrowed for the duration of the callback.
// A null error means success. A returned response buffer belongs to the callback.
// Callbacks must not throw C++ exceptions. Diagnostic messages may be truncated
// to 511 bytes so translating an allocation failure needs no allocation itself.
typedef void (*swift_rpc_completion)(void* context, const NprpcBridgeError* error,
                                     void* response_buffer);

// With a nonnull callback, completes exactly once, including immediate rejection.
// Completion may run inline. The context is transferred to the callback on entry;
// the caller must not reclaim it based on a separate initiation status.
// receive_response=false discards the reply body, but still waits for a reply.
// Request storage is moved when dispatch begins. Validation failures before
// dispatch leave it intact; dispatch failures may already have consumed it.
// If non-null, call_id receives the id to pass to nprpc_object_cancel_call, and
// stays zero if the call never went out.
void nprpc_object_send_async_result(void* obj_ptr, void* buffer_ptr, void* context,
                                   swift_rpc_completion callback, uint32_t timeout_ms,
                                   bool receive_response, uint32_t* call_id) noexcept;

// A [coroutine] servant method, begun inside dispatch. Null if the session has too
// many in flight, in which case the client has been answered.
void* nprpc_deferred_call_begin() noexcept;
void* nprpc_deferred_call_tx(void* call) noexcept;
// Sends the reply built in the buffer from nprpc_deferred_call_tx.
void nprpc_deferred_call_finish(void* call) noexcept;
void nprpc_deferred_call_release(void* call) noexcept;
// Whether the POA has an executor the method has to keep running on.
bool nprpc_deferred_call_has_executor(void* call) noexcept;
void nprpc_deferred_call_post(void* call, void* context, void (*fn)(void*)) noexcept;
// `fire` runs if the client cancels; `release` when the call is destroyed.
void nprpc_deferred_call_on_stop(void* call, void* context, void (*fire)(void*),
                                 void (*release)(void*)) noexcept;

// Tells the server a call is no longer wanted. Its completion still runs.
void nprpc_object_cancel_call(void* obj_ptr, uint32_t call_id) noexcept;

// Inside a servant method: whether the client cancelled this call or went away.
// Always false outside one, and on a POA that runs on the transport thread.
bool nprpc_current_call_cancelled() noexcept;

// Object async RPC call with callback - for Swift async/await integration
// Used for async methods in IDL
// callback will be invoked when the operation completes (on success or failure)
// Returns: 0 = started successfully, negative = failed to start (callback not invoked)
int nprpc_object_send_async(
    void* obj_ptr,
    void* buffer_ptr,
    void* context,
    swift_async_callback callback,
    uint32_t timeout_ms
);

// Object async RPC call with response - for Swift async/await integration
// Used for async methods that have output parameters
// callback will be invoked when the operation completes with the response buffer
// Returns: 0 = started successfully, negative = failed to start (callback not invoked)
int nprpc_object_send_async_receive(
    void* obj_ptr,
    void* buffer_ptr,
    void* context,
    swift_async_receive_callback callback,
    uint32_t timeout_ms
);

// Fire-and-forget RPC for IDL `[unreliable]` methods.
// Writes the request and returns immediately — never waits for a reply and
// must not place a waiter on the transport's reply queue. Buffer storage is
// moved/consumed (same as the async send paths).
// Returns: 0 = sent (or best-effort handed to the transport), negative = failed
//   -1 invalid args, -2 no endpoint, -3 transport error
int nprpc_object_send_unreliable(void* obj_ptr, void* buffer_ptr);

// Null if calls to `obj` can carry file descriptors, else why not (valid
// until the next call on this thread).  Connects if not connected yet.
const char* nprpc_object_check_fd_passing(void* obj_ptr);

// Object string serialization (NPRPC IOR format)
// Returns: newly allocated string that caller must free with nprpc_free_string()
const char* nprpc_object_to_string(void* obj_ptr);

// Create Object from serialized string (NPRPC IOR format)
// Returns: new Object handle or nullptr on parse error
void* nprpc_object_from_string(const char* str);

// Free a string allocated by nprpc_object_to_string
void nprpc_free_string(const char* str);

// Create an Object from ObjectId components (for local proxy creation)
// Parameters:
//   object_id: unique object ID within POA
//   poa_idx: POA index
//   flags: object flags
//   origin: 16-byte UUID of origin process
//   class_id: class identifier string
//   urls: semicolon-separated endpoint URLs
// Returns: new Object handle or nullptr on error
void* nprpc_create_object_from_components(
    uint64_t object_id,
    uint16_t poa_idx,
    uint16_t flags,
    const uint8_t* origin,
    const char* class_id,
    const char* urls);

// Create an Object from flat buffer ObjectId with endpoint selection
// This is the Swift equivalent of C++ create_object_from_flat
// Parameters:
//   buffer_ptr: raw pointer to the flat buffer data
//   offset: offset within buffer where ObjectId starts
//   endpoint_type: EndPointType as uint32_t
//   endpoint_hostname: hostname string
//   endpoint_port: port number
//   out_object: output parameter for the created Object handle
// Returns: 1 = success with valid object, 0 = success but null object, negative = error
int nprpc_create_object_from_flat(
    void* buffer_ptr,
    uint32_t offset,
    uint32_t endpoint_type,
    const char* endpoint_hostname,
    uint16_t endpoint_port,
    void** out_object);

// ============================================================================
// POA operations
// ============================================================================

// Create a POA from RpcHandle
// Parameters:
//   rpc_handle: pointer to RpcHandle
//   max_objects: maximum number of objects (0 = unlimited)
//   lifespan: 0 = persistent, 1 = transient
//   id_policy: 0 = system-generated, 1 = user-supplied
// Returns: opaque pointer to nprpc::Poa or nullptr on error
void* nprpc_rpc_create_poa(void* rpc_handle, uint32_t max_objects, uint32_t lifespan, uint32_t id_policy);

// Create a POA with an optional dispatch executor (post+wait hop for servants).
// post / is_running_on / executor_ctx form nprpc::DispatchExecutor; all null
// means inline dispatch on the transport thread (same as nprpc_rpc_create_poa).
// The caller owns executor_ctx lifetime for the life of the POA.
void* nprpc_rpc_create_poa_with_executor(
    void* rpc_handle,
    uint32_t max_objects,
    uint32_t lifespan,
    uint32_t id_policy,
    void (*post)(void* ctx, void (*fn)(void* arg), void* arg),
    bool (*is_running_on)(void* ctx),
    void* executor_ctx);

bool nprpc_rpc_add_to_host_json(
    void* rpc_handle,
    const char* name,
    uint64_t object_id,
    uint16_t poa_idx,
    uint16_t flags,
    const uint8_t* origin,
    size_t origin_size,
    const char* class_id,
    const char* urls);

void nprpc_rpc_clear_host_json(void* rpc_handle);

const char* nprpc_rpc_produce_host_json(void* rpc_handle, const char* output_path);

void nprpc_free_string(const char* str);

// Get POA index
uint16_t nprpc_poa_get_index(void* poa_handle);

// Deactivate an object in a POA
void nprpc_poa_deactivate_object(void* poa_handle, uint64_t object_id);

// Swift Servant activation
// Returns pointer to nprpc::ObjectId that Swift must destroy with nprpc_objectid_destroy
// session_ctx: optional SessionContext* for session-specific activation (can be nullptr)
// release_func: called with swift_servant when the POA lets go of the object —
// the retain activation took is given back then. Not called if activation fails.
void* nprpc_poa_activate_swift_servant(
    void* poa_handle,
    void* swift_servant,
    const char* class_name,
    uint32_t activation_flags,
    void (*dispatch_func)(void*, void*, void*, void*, void*),
    void (*release_func)(void*),
    void* session_ctx);

void* nprpc_poa_activate_swift_servant_with_id(
    void* poa_handle,
    void* swift_servant,
    const char* class_name,
    uint32_t activation_flags,
    void (*dispatch_func)(void*, void*, void*, void*, void*),
    void (*release_func)(void*),
    void* session_ctx,
    uint64_t object_id);

// ============================================================================
// Streaming operations
// ============================================================================

// Generate a unique stream ID
uint64_t nprpc_generate_stream_id();
uint64_t nprpc_generate_unreliable_stream_id();

// Get stream_manager pointer for a client-side object.
// The returned pointer is valid for the lifetime of the underlying session.
void* nprpc_object_get_stream_manager(void* object_ptr);

// Get or create the exact Session* used for RPCs from this object.
// Ensures endpoint selection has happened before looking up the session.
void* nprpc_object_get_session(void* object_ptr);

// Get stream_manager pointer from a Session* returned by nprpc_object_get_session.
void* nprpc_session_get_stream_manager(void* session_ptr);

// Get stream_manager pointer from session context (for use in async Tasks)
// The stream_manager pointer remains valid for the lifetime of the session
void* nprpc_get_stream_manager(void* session_ctx);

// Take/release an external (Swift-side) share of ownership of a
// StreamManager, independent of whether its owning Session is still alive.
// Call nprpc_stream_manager_retain() once when a Swift object (e.g.
// NPRPCStreamWriter/NPRPCStreamReader) first captures a stream_manager
// pointer for later use, and nprpc_stream_manager_release() exactly once
// when that object is deallocated. Unbalanced calls are logged and ignored
// rather than crashing. Without this, the C++ side either has to leak the
// StreamManager forever (its Session may already be gone while a Swift
// writer/reader is still legitimately using it) or risk freeing it while a
// raw stream_manager pointer is still in use on the Swift side.
void nprpc_stream_manager_retain(void* stream_manager);
void nprpc_stream_manager_release(void* stream_manager);

// Send a stream chunk via stream_manager (server -> client)
// Parameters:
//   stream_manager: StreamManager* from nprpc_get_stream_manager
//   stream_id: stream identifier
//   data: chunk data pointer
//   data_size: size of data in bytes
//   sequence: sequence number
// Returns false if the chunk was dropped instead of sent — either
// stream_manager was null, or the owning session had already died (see
// Session::bind_self()). The caller should treat this as "the stream is no
// longer usable", not retry the same write.
bool nprpc_stream_manager_send_chunk(
    void* stream_manager,
    uint64_t stream_id,
    const void* data,
    uint32_t data_size,
    uint64_t sequence);

// Send stream completion via stream_manager (server -> client)
void nprpc_stream_manager_send_complete(void* stream_manager, uint64_t stream_id, uint64_t final_sequence);

// Send stream cancellation via stream_manager
void nprpc_stream_manager_send_cancel(void* stream_manager, uint64_t stream_id);

// Forget a stream's reader, releasing its on_destroy context.
void nprpc_stream_manager_discard_reader(void* stream_manager, uint64_t stream_id);

// Send stream error via stream_manager (server -> client)
void nprpc_stream_manager_send_error(
    void* stream_manager,
    uint64_t stream_id,
    uint32_t error_code,
    const void* error_data,
    uint32_t error_data_size);

// Notify the stream_manager that the remote consumer granted N additional
// chunk credits.  Called when a StreamWindowUpdate message is received.
void nprpc_stream_manager_on_window_update(
    void* stream_manager,
    uint64_t stream_id,
    uint32_t credits);

// Send a StreamWindowUpdate to the other side (receiver -> sender).
void nprpc_stream_manager_send_window_update(
    void* stream_manager,
    uint64_t stream_id,
    uint32_t credits);

// Register an external (Swift/C) writer for a stream so that it participates
// in credit-based flow control.  Must be called once per stream before the
// first nprpc_stream_manager_write_chunk_async() call.
// initial_credits: the consumer's window from StreamInit.initial_credits
// (0 = use the legacy default of 8).
void nprpc_stream_manager_register_external_writer(
    void* stream_manager,
    uint64_t stream_id,
    uint32_t initial_credits);

// Async write helper: calls 'callback(context, success)' when the chunk has
// been sent (either immediately if credits are available, or after the next
// StreamWindowUpdate unlocks the sender). success is false if the chunk was
// dropped because the owning session had already died — the stream is no
// longer usable. The callback is always invoked exactly once, on the stream
// executor thread.
typedef void (*nprpc_write_callback)(void* context, bool success);

void nprpc_stream_manager_write_chunk_async(
    void* stream_manager,
    uint64_t stream_id,
    const void* data,
    uint32_t data_size,
    uint64_t sequence,
    void* context,
    nprpc_write_callback callback);

// Legacy: Send a stream chunk via session context (deprecated - use stream_manager versions)
// Parameters:
//   session_ctx: SessionContext* from dispatch
//   stream_id: stream identifier
//   data: chunk data pointer
//   data_size: size of data in bytes
//   sequence: sequence number
void nprpc_stream_send_chunk(
    void* session_ctx,
    uint64_t stream_id,
    const void* data,
    uint32_t data_size,
    uint64_t sequence);

// The calling client's certificate fingerprint (SHA-256 of the DER, 64
// lowercase hex digits) for an authenticated QUIC session, copied into `out`
// with a terminating NUL. Returns its length, or 0 when the session has none
// or `out` is smaller than 65 bytes.
uint32_t nprpc_session_quic_client_fingerprint(void* session_ctx, char* out, uint32_t out_size);

// Send stream completion (server -> client)
void nprpc_stream_send_complete(void* session_ctx, uint64_t stream_id, uint64_t final_sequence);

// Send stream error (server -> client)
void nprpc_stream_send_error(
    void* session_ctx,
    uint64_t stream_id,
    uint32_t error_code,
    const void* error_data,
    uint32_t error_data_size);

// Register a stream reader to receive chunks (client side)
// Parameters:
//   object_ptr: Object* to get session from
//   stream_id: stream identifier
//   context: opaque Swift context
//   on_chunk: callback when chunk received (context, data_ptr, data_size)
//   on_complete: callback when stream completes (context)
//   on_error: callback when error occurs (context, error_code)
void nprpc_stream_register_reader(
    void* object_ptr,
    uint64_t stream_id,
    void* context,
    void (*on_chunk)(void*, const void*, uint32_t),
    void (*on_complete)(void*),
    void (*on_error)(void*, uint32_t),
    void (*on_destroy)(void*));

void nprpc_stream_set_reader_unreliable(
    void* object_ptr,
    uint64_t stream_id,
    bool unreliable);

// Register a stream reader directly on a StreamManager (server-side streaming handlers)
void nprpc_stream_manager_register_reader(
    void* stream_manager,
    uint64_t stream_id,
    void* context,
    void (*on_chunk)(void*, const void*, uint32_t),
    void (*on_complete)(void*),
    void (*on_error)(void*, uint32_t),
    void (*on_destroy)(void*));

void nprpc_stream_manager_set_reader_unreliable(
    void* stream_manager,
    uint64_t stream_id,
    bool unreliable);

void nprpc_stream_manager_defer_stream_start(
    void* stream_manager,
    uint64_t stream_id);

// Send StreamInit message (client -> server)
// Returns 0 on success, error code on failure
int nprpc_stream_send_init(
    void* object_ptr,
    void* buffer_ptr,
    uint32_t timeout_ms);

// Send StreamInit over an already selected Session* and arm the exact same
// session's StreamManager after the reply succeeds. Returns 0 on success, 1 if
// the reply is an IDL exception, and 2 if it's a standard error reply; for both,
// the reply is in the buffer. Returns -1 otherwise, after reporting why through
// on_error, whose error is borrowed for the duration of the callback.
int nprpc_session_stream_init(
    void* session_ptr,
    void* buffer_ptr,
    uint32_t timeout_ms,
    void* context,
    void (*on_error)(void* context, const NprpcBridgeError* error));

// The same with no error details, for stubs generated before it existed.
int nprpc_session_stream_send_init(
    void* session_ptr,
    void* buffer_ptr,
    uint32_t timeout_ms);

// ============================================================================
// HTTP Cookie helpers
// These delegate to nprpc::http::get_cookie / set_cookie / clear_cookie.
// They are only meaningful inside a servant dispatch that arrived over HTTP
// or WebSocket; they are safe (return nullptr / no-op) for native transports.
// ============================================================================

// Get a named cookie from the current HTTP/WS request.
// Returns a pointer into thread-local storage, valid until the next call.
// Returns nullptr when the cookie is absent or the session is not HTTP/WS.
const char* nprpc_http_get_cookie(const char* name);

// Queue a Set-Cookie header for the current HTTP response.
// max_age_seconds: >=0 sets Max-Age; -1 omits it (session cookie).
// http_only / secure: typical flags; same_site: "Strict", "Lax", or "None".
// path: defaults to "/" when empty; domain: empty = current host only.
void nprpc_http_set_cookie(
    const char* name,
    const char* value,
    bool        http_only,
    bool        secure,
    const char* same_site,
    int32_t     max_age_seconds,
    const char* path,
    const char* domain);

// Remove a cookie on the client by setting Max-Age=0.
void nprpc_http_clear_cookie(
    const char* name,
    const char* path,
    const char* domain);

} // extern "C"
