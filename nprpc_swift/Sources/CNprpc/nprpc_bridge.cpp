// Copyright (c) 2021-2025, Nikita Pennie <nikitapnn1@gmail.com>
// SPDX-License-Identifier: MIT

#include <nprpc/impl/deferred_call.hpp>
#include "include/nprpc_bridge.hpp"
#include "nprpc_bridge_error.hpp"

// Include full nprpc headers in implementation
// Should never include boost/asio/ssl.hpp or boost/beast/ssl.hpp in the Swift bridge headers
// because they pull in OpenSSL symbols
#include <nprpc/nprpc.hpp>
#include <nprpc/basic.hpp>
#include <nprpc/endpoint.hpp>
#include <nprpc/object_ptr.hpp>
#include <nprpc/stream_base.hpp>
#include <nprpc/impl/nprpc_impl.hpp>
#include <nprpc/impl/stream_manager.hpp>
#include <nprpc/impl/session.hpp>
#include <nprpc/session_context.h>
#include <nprpc/http_auth.hpp>
#include <nprpc/impl/misc/thread_identity.hpp>

// Self-contained bridge logging (no monorepo src/ dependency)
#include "include/nprpc_bridge_log.hpp"
// Generated base types — installed as a public header with libnprpc
#include <nprpc_base.hpp>

#include <boost/asio/io_context.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/strand.hpp>
#include <boost/asio/thread_pool.hpp>
#include <boost/asio/use_future.hpp>

#include <cstdlib>
#include <cstring>
#include <sstream>
#include <string_view>

// Forward declarations for nprpc impl internals
// Avoids including nprpc_impl.hpp which has template issues with Swift's clang
namespace nprpc::impl {
    class RpcImpl;
    class Session;
    NPRPC_API extern RpcImpl* g_rpc;

    NPRPC_API void rpc_call(const nprpc::EndPoint& endpoint, nprpc::flat_buffer& buffer, uint32_t timeout_ms);

    NPRPC_API void rpc_call_async_no_reply(
        const nprpc::EndPoint& endpoint,
        nprpc::flat_buffer&& buffer,
        uint32_t timeout_ms);

}

namespace nprpc_swift {

// Per-thread free-list of owned flat_buffer shells (option B: async-safe pool).
// Lives outside extern "C" so the helper type is not forced into C linkage.
//
// Why not the TLS bump arena?  Swift always uses send_receive_async: the
// buffer is moved into the session while the caller's thread continues.  A
// TLS bump reset would reclaim slab pages still referenced by in-flight
// requests.  A free-list of heap flat_buffers is safe: moved storage rides
// with the request; completed response shells return capacity to the pool.
namespace {

constexpr std::size_t kFlatBufferPoolMaxSlots = 8;
// Don't pin multi‑MB slabs forever after a rare large call.
constexpr std::size_t kFlatBufferPoolMaxCapacity = 2 * 1024 * 1024;

struct FlatBufferTlsPool {
  nprpc::flat_buffer* slots[kFlatBufferPoolMaxSlots] = {};
  std::size_t count = 0;

  nprpc::flat_buffer* acquire()
  {
    if (count > 0) {
      nprpc::flat_buffer* p = slots[--count];
      slots[count] = nullptr;
      p->clear();
      p->set_arena(nullptr);
      return p;
    }
    return new nprpc::flat_buffer();
  }

  void release(nprpc::flat_buffer* p)
  {
    if (!p)
      return;

    if (p->is_view_mode() || p->has_write_reservation() || p->has_pending_read()) {
      delete p;
      return;
    }

    // Descriptors nobody took are closed now, not when the shell is reused.
    p->fds().clear();

    // After std::move into async send the caller's shell is capacity 0.
    // Pooling those LIFO-buries high-capacity response shells.
    if (p->capacity() == 0) {
      delete p;
      return;
    }

    if (p->capacity() > kFlatBufferPoolMaxCapacity) {
      delete p;
      return;
    }

    p->clear();
    p->set_arena(nullptr);
    p->clear_reservation();

    if (count < kFlatBufferPoolMaxSlots) {
      slots[count++] = p;
    } else {
      delete p;
    }
  }
};

} // namespace

FlatBufferTlsPool& flat_buffer_tls_pool() noexcept
{
  thread_local FlatBufferTlsPool pool;
  return pool;
}

namespace {
const char* copy_string_to_c_heap(const std::string& value) {
    auto* buffer = new char[value.size() + 1];
    std::memcpy(buffer, value.c_str(), value.size() + 1);
    return buffer;
}

void decode_allowed_origins(std::string_view encoded,
                            std::vector<std::string>& out) {
    size_t start = 0;
    while (start <= encoded.size()) {
        const auto end = encoded.find('\n', start);
        const auto len = end == std::string_view::npos ? encoded.size() - start
                                                       : end - start;
        if (len != 0) {
            out.emplace_back(encoded.substr(start, len));
        }
        if (end == std::string_view::npos) {
            break;
        }
        start = end + 1;
    }
}

// "pattern\nvalue\n..." -> (pattern, value) pairs. Unlike origins, empty
// lines are kept: an empty value means "send no Cache-Control".
void decode_cache_control_rules(
    std::string_view encoded,
    std::vector<std::pair<std::string, std::string>>& out) {
    if (encoded.empty()) {
        return;
    }
    std::vector<std::string_view> lines;
    size_t start = 0;
    while (true) {
        const auto end = encoded.find('\n', start);
        lines.push_back(encoded.substr(
            start, end == std::string_view::npos ? std::string_view::npos
                                                 : end - start));
        if (end == std::string_view::npos) {
            break;
        }
        start = end + 1;
    }
    for (size_t i = 0; i + 1 < lines.size(); i += 2) {
        out.emplace_back(lines[i], lines[i + 1]);
    }
}
}

struct RpcHandleImpl {
    nprpc::Rpc* rpc_instance = nullptr;

    void run() {
        if (!rpc_instance) {
            NPRPC_LOG_ERROR("[SWB] RpcHandleImpl::run called but rpc_instance is null");
            return;
        }
        rpc_instance->run();
    }

    void start_thread_pool(size_t thread_count) noexcept {
        if (!rpc_instance) {
            NPRPC_LOG_ERROR("[SWB] RpcHandleImpl::start_thread_pool called but rpc_instance is null");
            return;
        }
        rpc_instance->start_thread_pool(thread_count);
    }

    void stop() noexcept {
        if (!rpc_instance) {
            NPRPC_LOG_ERROR("[SWB] RpcHandleImpl::stop called but rpc_instance is null");
            return;
        }
        rpc_instance->ioc().stop();
    }

    ~RpcHandleImpl() {
        if (rpc_instance) {
            rpc_instance->destroy();
            rpc_instance = nullptr;
        }
    }
};

// ============================================================================
// RpcHandle implementation
// ============================================================================

RpcHandle::~RpcHandle() {
    if (initialized_) {
        delete static_cast<RpcHandleImpl*>(impl_);
        impl_ = nullptr;
    }
}

RpcHandle::RpcHandle(RpcHandle&& other) noexcept 
    : initialized_(other.initialized_), impl_(other.impl_) {
    other.initialized_ = false;
    other.impl_ = nullptr;
}

RpcHandle& RpcHandle::operator=(RpcHandle&& other) noexcept {
    if (this != &other) {
        if (initialized_) {
            stop();
        }
        initialized_ = other.initialized_;
        impl_ = other.impl_;
        other.initialized_ = false;
        other.impl_ = nullptr;
    }
    return *this;
}

// ============================================================================
// Page handler bridge (see include/nprpc_page_bridge.hpp)
// ============================================================================

extern "C" {

void nprpc_page_response_set_status(void* response, unsigned status) {
    if (response) static_cast<nprpc::PageResponse*>(response)->status = status;
}

void nprpc_page_response_set_header(void* response,
                                    const char* name,
                                    const char* value) {
    if (!response || !name) return;
    static_cast<nprpc::PageResponse*>(response)->headers[name] =
        value ? value : "";
}

void nprpc_page_response_set_body(void* response, const char* data, size_t len) {
    if (!response) return;
    auto* res = static_cast<nprpc::PageResponse*>(response);
    res->body.assign(data ? data : "", data ? len : 0);
}

} // extern "C"

namespace {

/// Wrap the C callback as a nprpc::PageHandler.
///
/// The header name/value arrays are rebuilt per request because the C ABI hands
/// out flat arrays while nprpc::PageRequest carries a map.  Page renders are
/// already dominated by template work, so this is not worth optimising away.
nprpc::PageHandler make_page_handler(nprpc_page_handler_fn fn, void* ctx) {
    return [fn, ctx](const nprpc::PageRequest& req)
               -> std::optional<nprpc::PageResponse> {
        std::vector<const char*> names;
        std::vector<const char*> values;
        names.reserve(req.headers.size());
        values.reserve(req.headers.size());
        for (const auto& [name, value] : req.headers) {
            names.push_back(name.c_str());
            values.push_back(value.c_str());
        }

        nprpc_page_request c_req{};
        c_req.method = req.method.c_str();
        c_req.target = req.target.c_str();
        c_req.path = req.path.c_str();
        c_req.query = req.query.c_str();
        c_req.body = req.body.data();
        c_req.body_len = req.body.size();
        c_req.client_address = req.client_address.c_str();
        c_req.header_names = names.data();
        c_req.header_values = values.data();
        c_req.header_count = names.size();

        nprpc::PageResponse response;
        if (!fn(ctx, &c_req, &response)) return std::nullopt;
        return response;
    };
}

} // namespace

bool RpcHandle::initialize(RpcBuildConfig* config) {
    if (initialized_ || !config) {
        return false;  // Already initialized or null config
    }

    try {
        // Create implementation
        impl_ = new RpcHandleImpl();
        auto* impl = static_cast<RpcHandleImpl*>(impl_);

        // Convert RpcBuildConfig to nprpc::impl::BuildConfig
        nprpc::impl::BuildConfig cxxConfig;
        cxxConfig.telemetry_enabled = config->telemetry_enabled;
        cxxConfig.telemetry_min_interval_ms = config->telemetry_min_interval_ms;
        cxxConfig.telemetry_allow_anonymous = config->telemetry_allow_anonymous;
        cxxConfig.telemetry_router_stats_file = config->telemetry_router_stats_file;
        cxxConfig.log_level = static_cast<nprpc::LogLevel>(config->log_level);
        std::memcpy(&cxxConfig.uuid, config->uuid, 16);
        cxxConfig.tcp_port = config->tcp_port;
        cxxConfig.hostname = config->hostname;
        cxxConfig.http_port = config->http_port;
        cxxConfig.http_ssl_enabled = config->http_ssl_enabled;
        cxxConfig.http3_enabled = config->http3_enabled;
        cxxConfig.http_ssl_client_disable_verification = config->http_ssl_client_disable_verification;
        cxxConfig.http_cert_file = config->http_cert_file;
        cxxConfig.http_key_file = config->http_key_file;
        cxxConfig.http_dhparams_file = config->http_dhparams_file;
        cxxConfig.cert_watch_interval_sec = config->cert_watch_interval_sec;
        cxxConfig.http_root_dir = config->http_root_dir;
        decode_allowed_origins(config->http_allowed_origins,
                       cxxConfig.http_allowed_origins);
        cxxConfig.http_max_request_body_size = config->http_max_request_body_size;
        cxxConfig.http_keep_alive_timeout_sec = config->http_keep_alive_timeout_sec;
        cxxConfig.http_websocket_compression_enabled =
            config->http_websocket_compression_enabled;
        cxxConfig.http_websocket_max_message_size = config->http_websocket_max_message_size;
        cxxConfig.http_webtransport_max_message_size = config->http_webtransport_max_message_size;
        cxxConfig.http_websocket_max_active_sessions_per_ip =
            config->http_websocket_max_active_sessions_per_ip;
        cxxConfig.http_websocket_upgrades_per_ip_per_second =
            config->http_websocket_upgrades_per_ip_per_second;
        cxxConfig.http_websocket_upgrades_burst =
            config->http_websocket_upgrades_burst;
        cxxConfig.http_websocket_requests_per_session_per_second =
            config->http_websocket_requests_per_session_per_second;
        cxxConfig.http_websocket_requests_burst =
            config->http_websocket_requests_burst;
        cxxConfig.http3_worker_count = config->http3_worker_count;
        cxxConfig.http3_idle_timeout_ms = config->http3_idle_timeout_ms;
        cxxConfig.http_compression_enabled = config->http_compression_enabled;
        cxxConfig.http_compression_min_size = config->http_compression_min_size;
        decode_cache_control_rules(config->http_cache_control_rules,
                                   cxxConfig.http_cache_control_rules);
        cxxConfig.http3_max_active_connections_per_ip =
            config->http3_max_active_connections_per_ip;
        cxxConfig.http3_max_new_connections_per_ip_per_second =
            config->http3_max_new_connections_per_ip_per_second;
        cxxConfig.http3_max_new_connections_burst =
            config->http3_max_new_connections_burst;
        cxxConfig.http_rpc_max_requests_per_ip_per_second =
            config->http_rpc_max_requests_per_ip_per_second;
        cxxConfig.http_rpc_max_requests_burst =
            config->http_rpc_max_requests_burst;
        cxxConfig.http_webtransport_connects_per_ip_per_second =
            config->http_webtransport_connects_per_ip_per_second;
        cxxConfig.http_webtransport_connects_burst =
            config->http_webtransport_connects_burst;
        cxxConfig.http_webtransport_requests_per_session_per_second =
            config->http_webtransport_requests_per_session_per_second;
        cxxConfig.http_webtransport_requests_burst =
            config->http_webtransport_requests_burst;
        cxxConfig.http_webtransport_stream_opens_per_session_per_second =
            config->http_webtransport_stream_opens_per_session_per_second;
        cxxConfig.http_webtransport_stream_opens_burst =
            config->http_webtransport_stream_opens_burst;
        cxxConfig.watch_files = config->watch_files;
        if (config->page_handler) {
            cxxConfig.page_handler =
                make_page_handler(config->page_handler, config->page_handler_ctx);
        }
        cxxConfig.quic_port = config->quic_port;
        cxxConfig.quic_cert_file = config->quic_cert_file;
        cxxConfig.quic_key_file = config->quic_key_file;
        cxxConfig.quic_client_ca_file = config->quic_client_ca_file;
        cxxConfig.quic_client_tls = {config->quic_trusted_server_ca_file,
            config->quic_client_cert_file, config->quic_client_key_file};
        cxxConfig.quic_client_server_name = config->quic_client_server_name;
        cxxConfig.ssl_client_self_signed_cert_path = config->ssl_client_self_signed_cert_path;
        if (config->shm_ring_bytes) {
            cxxConfig.shm_ring_buffer_size = config->shm_ring_bytes;
            cxxConfig.shm_max_message_size = config->shm_message_bytes;
        }
        cxxConfig.shm_egress_channel  = config->shm_egress_channel;
        cxxConfig.shm_ingress_channel = config->shm_ingress_channel;

        // Build Rpc using the provided config
        class RpcSwiftBuilder : public nprpc::RpcBuilderBase {
        public:
            explicit RpcSwiftBuilder(std::shared_ptr<nprpc::impl::BuildConfig> cfg)
                : nprpc::RpcBuilderBase(std::move(cfg)) {}

            nprpc::Rpc* build() {
                return nprpc::RpcBuilderBase::build();
            }
        };

        impl->rpc_instance = RpcSwiftBuilder(
            std::make_shared<nprpc::impl::BuildConfig>(std::move(cxxConfig))).build();

        initialized_ = true;
        return true;
    } catch (const std::exception& e) {
        // Log error but don't throw to Swift (Swift runtime not built with exceptions)
        NPRPC_LOG_ERROR("[SWB] RpcHandle::initialize failed: {}", e.what());
        if (impl_) {
            delete static_cast<RpcHandleImpl*>(impl_);
            impl_ = nullptr;
        }
        return false;
    } catch (...) {
        NPRPC_LOG_ERROR("[SWB] RpcHandle::initialize failed with unknown exception");
        if (impl_) {
            delete static_cast<RpcHandleImpl*>(impl_);
            impl_ = nullptr;
        }
        return false;
    }
}

int RpcHandle::run() {
    if (!initialized_ || !impl_)
        return -1;
    auto* impl = static_cast<RpcHandleImpl*>(impl_);
    try {
        impl->run();
    } catch (const std::exception& e) {
        NPRPC_LOG_ERROR("RpcHandle::run failed: {}", e.what());
        return -2;
    } catch (...) {
        NPRPC_LOG_ERROR("RpcHandle::run failed with unknown exception");
        return -2;
    }
    return 0;
}

void RpcHandle::start_thread_pool(size_t thread_count) noexcept {
    if (!initialized_ || !impl_) return;
    auto* impl = static_cast<RpcHandleImpl*>(impl_);
    impl->start_thread_pool(thread_count);
}

void RpcHandle::stop() noexcept {
    if (!initialized_ || !impl_) return;
    auto* impl = static_cast<RpcHandleImpl*>(impl_);
    impl->stop();
}

bool RpcHandle::reload_certificates() noexcept {
    if (!initialized_) return false;
    try {
        return nprpc::reload_certificates();
    } catch (const std::exception& e) {
        // Swift runtime is not built with exceptions — never let one escape.
        NPRPC_LOG_ERROR("[SWB] RpcHandle::reload_certificates failed: {}", e.what());
        return false;
    }
}

bool RpcHandle::configure_quic_client_server_name(const std::string& name) noexcept {
    if (!initialized_ || !impl_) return false;
    try {
        static_cast<RpcHandleImpl*>(impl_)->rpc_instance->configure_quic_client_server_name(name);
        return true;
    } catch (const std::exception& e) {
        NPRPC_LOG_ERROR("[SWB] QUIC client server name configuration failed: {}", e.what());
        return false;
    }
}

bool RpcHandle::configure_quic_client_tls(const std::string& ca, const std::string& cert, const std::string& key) noexcept {
    if (!initialized_ || !impl_) return false;
    try {
        static_cast<RpcHandleImpl*>(impl_)->rpc_instance->configure_quic_client_tls({ca, cert, key});
        return true;
    } catch (const std::exception& e) {
        NPRPC_LOG_ERROR("[SWB] QUIC client TLS configuration failed: {}", e.what());
        return false;
    }
}

std::string RpcHandle::telemetry_reference() const {
    if (!initialized_ || !impl_) return {};
    auto* impl = static_cast<RpcHandleImpl*>(impl_);
    return impl->rpc_instance ? impl->rpc_instance->telemetry_reference() : std::string{};
}

std::string RpcHandle::get_debug_info() const {
    std::ostringstream oss;
    oss << "RpcHandle { initialized: " << (initialized_ ? "true" : "false") << " }";
    return oss.str();
}

void* RpcHandle::create_poa(uint32_t max_objects,
                            uint32_t lifespan,
                            uint32_t id_policy,
                            void (*post)(void*, void (*)(void*), void*),
                            bool (*is_running_on)(void*),
                            void* executor_ctx) {
    if (!initialized_ || !impl_) return nullptr;

    try {
        auto* impl = static_cast<RpcHandleImpl*>(impl_);
        if (!impl->rpc_instance) return nullptr;

        auto builder = impl->rpc_instance->create_poa();

        if (max_objects > 0) {
            builder.with_max_objects(max_objects);
        }

        builder.with_lifespan(lifespan == 0 
            ? nprpc::PoaPolicy::Lifespan::Persistent 
            : nprpc::PoaPolicy::Lifespan::Transient);

        builder.with_object_id_policy(id_policy == 0
            ? nprpc::PoaPolicy::ObjectIdPolicy::SystemGenerated
            : nprpc::PoaPolicy::ObjectIdPolicy::UserSupplied);

        if (post) {
            nprpc::DispatchExecutor ex;
            ex.post = post;
            ex.is_running_on = is_running_on;
            ex.ctx = executor_ctx;
            builder.with_dispatch_executor(ex);
        }

        return builder.build();
    } catch (const std::exception& e) {
        NPRPC_LOG_ERROR("[SWB] RpcHandle::create_poa failed: {}", e.what());
        return nullptr;
    }
}

bool RpcHandle::add_to_host_json(
    const std::string& name,
    uint64_t object_id,
    uint16_t poa_idx,
    uint16_t flags,
    const uint8_t* origin,
    size_t origin_size,
    const std::string& class_id,
    const std::string& urls)
{
    if (!initialized_ || !impl_ || !origin || origin_size != 16) {
        return false;
    }

    try {
        auto* impl = static_cast<RpcHandleImpl*>(impl_);
        if (!impl->rpc_instance) return false;

        nprpc::ObjectId oid;
        auto& data = oid.get_data();
        data.object_id = object_id;
        data.poa_idx = poa_idx;
        data.flags = flags;
        std::copy(origin, origin + origin_size, data.origin.begin());
        data.class_id = class_id;
        data.urls = urls;

        impl->rpc_instance->add_to_host_json(name, oid);
        return true;
    } catch (const std::exception& e) {
        NPRPC_LOG_ERROR("[SWB] RpcHandle::add_to_host_json failed: {}", e.what());
        return false;
    } catch (...) {
        NPRPC_LOG_ERROR("[SWB] RpcHandle::add_to_host_json failed with unknown exception");
        return false;
    }
}

void RpcHandle::clear_host_json() {
    if (!initialized_ || !impl_) return;

    try {
        auto* impl = static_cast<RpcHandleImpl*>(impl_);
        if (!impl->rpc_instance) return;
        impl->rpc_instance->clear_host_json();
    } catch (const std::exception& e) {
        NPRPC_LOG_ERROR("[SWB] RpcHandle::clear_host_json failed: {}", e.what());
    } catch (...) {
        NPRPC_LOG_ERROR("[SWB] RpcHandle::clear_host_json failed with unknown exception");
    }
}

std::string RpcHandle::produce_host_json(const std::string& output_path) {
    if (!initialized_ || !impl_) {
        return {};
    }

    try {
        auto* impl = static_cast<RpcHandleImpl*>(impl_);
        if (!impl->rpc_instance) return {};
        return impl->rpc_instance->produce_host_json(output_path);
    } catch (const std::exception& e) {
        NPRPC_LOG_ERROR("[SWB] RpcHandle::produce_host_json failed: {}", e.what());
        return {};
    } catch (...) {
        NPRPC_LOG_ERROR("[SWB] RpcHandle::produce_host_json failed with unknown exception");
        return {};
    }
}

// ============================================================================
// EndPointInfo implementation
// ============================================================================

std::optional<EndPointInfo> EndPointInfo::parse(const std::string& url) {
    // Simple URL parsing for POC
    // Format: scheme://host:port/path

    EndPointInfo info;

    // Find scheme
    auto scheme_end = url.find("://");
    if (scheme_end == std::string::npos) {
        return std::nullopt;
    }

    std::string scheme = url.substr(0, scheme_end);
    if (scheme == "tcp") info.type = EndPointType::Tcp;
    else if (scheme == "ws" || scheme == "wss") info.type = EndPointType::WebSocket;
    else if (scheme == "http" || scheme == "https") info.type = EndPointType::Http;
    else if (scheme == "quic") info.type = EndPointType::Quic;
    else if (scheme == "shm" || scheme == "mem") info.type = EndPointType::SharedMemory;
    else return std::nullopt;

    // Parse host:port
    size_t host_start = scheme_end + 3;
    size_t path_start = url.find('/', host_start);
    std::string host_port;

    if (path_start != std::string::npos) {
        host_port = url.substr(host_start, path_start - host_start);
        info.path = url.substr(path_start);
    } else {
        host_port = url.substr(host_start);
    }

    // Split host:port
    auto colon_pos = host_port.rfind(':');
    if (colon_pos != std::string::npos) {
        info.hostname = host_port.substr(0, colon_pos);
        info.port = static_cast<uint16_t>(std::stoi(host_port.substr(colon_pos + 1)));
    } else {
        info.hostname = host_port;
    }

    return info;
}

std::string EndPointInfo::to_url() const {
    std::ostringstream oss;

    switch (type) {
        case EndPointType::Tcp: oss << "tcp://"; break;
        case EndPointType::WebSocket: oss << "ws://"; break;
        case EndPointType::Http: oss << "http://"; break;
        case EndPointType::Quic: oss << "quic://"; break;
        case EndPointType::SharedMemory: oss << "shm://"; break;
        default: oss << "unknown://"; break;
    }

    oss << hostname;
    if (port > 0) {
        oss << ":" << port;
    }
    if (!path.empty()) {
        oss << path;
    }

    return oss.str();
}

} // namespace nprpc_swift

namespace {
using nprpc_swift::detail::AsyncCompletion;
using nprpc_swift::detail::BridgeError;
using nprpc_swift::detail::BridgeResult;
using nprpc_swift::detail::capture;

BridgeResult<std::shared_ptr<nprpc::impl::Session>> session_for_object(void* object_ptr) noexcept {
    return capture([&]() -> BridgeResult<std::shared_ptr<nprpc::impl::Session>> {
        auto* object = static_cast<nprpc::Object*>(object_ptr);
        if (!object)
            return std::unexpected(BridgeError(NPRPC_BRIDGE_INVALID_ARGUMENT, "Null RPC object"));
        if (!nprpc::impl::g_rpc)
            return std::unexpected(BridgeError(NPRPC_BRIDGE_NOT_INITIALIZED, "NPRPC runtime is not initialized"));
        if (object->get_endpoint().empty() && !object->select_endpoint())
            return std::unexpected(BridgeError(NPRPC_BRIDGE_NO_ENDPOINT, "No endpoint to connect to"));
        auto session = nprpc::impl::g_rpc->get_session_result(object->get_endpoint());
        if (!session) return std::unexpected(BridgeError(session.error()));
        return std::move(*session);
    });
}

// All setup, including endpoint selection, is inside the exception boundary.
template<class Configure>
BridgeResult<void> start_async_rpc(void* obj_ptr, void* buffer_ptr, void* context,
                                  uint32_t timeout_ms, bool receive_response,
                                  std::shared_ptr<AsyncCompletion>& completion,
                                  Configure configure, uint32_t* call_id = nullptr) noexcept {
    return capture([&]() -> BridgeResult<void> {
        if (!obj_ptr || !buffer_ptr)
            return std::unexpected(BridgeError(NPRPC_BRIDGE_INVALID_ARGUMENT, "Invalid RPC arguments"));
        auto* obj = static_cast<nprpc::Object*>(obj_ptr);
        auto session = session_for_object(obj_ptr);
        if (!session) return std::unexpected(session.error());

        completion = std::make_shared<AsyncCompletion>(context, receive_response);
        configure(*completion);
        if (call_id)
            *call_id = (*session)->reserve_call_id(*static_cast<nprpc::flat_buffer*>(buffer_ptr));
        auto started = (*session)->send_receive_async_result(
            std::move(*static_cast<nprpc::flat_buffer*>(buffer_ptr)),
            [state = completion](nprpc::Result<void> result, nprpc::flat_buffer& buf) noexcept {
                state->complete(result, buf);
            }, timeout_ms > 0 ? timeout_ms : obj->get_timeout());
        if (!started) return std::unexpected(BridgeError(started.error()));
        return {};
    });
}

int legacy_start_status(const BridgeResult<void>& result,
                        const std::shared_ptr<AsyncCompletion>& completion) noexcept {
    // A synchronous completion already consumed the callback context.
    if (result || (completion && completion->abandon())) return 0;
    switch (result.error().code) {
    case nprpc::ErrorCode::no_endpoint: return -2;
    default: return -3;
    }
}
} // namespace

// ============================================================================
// C Bridge Functions for Swift Interop
// ============================================================================

extern "C" {

uint32_t nprpc_get_thread_id() {
    uint32_t id = nprpc::impl::get_thread_id() & 0xFFFFFFFF; // Ensure it fits in 32 bits
    return id;
}

const char* nprpc_get_thread_name() {
    return nprpc::impl::get_thread_name_cstr();
}

void* nprpc_flatbuffer_acquire()
{
  return nprpc_swift::flat_buffer_tls_pool().acquire();
}

void nprpc_flatbuffer_release(void* fb)
{
  nprpc_swift::flat_buffer_tls_pool().release(static_cast<nprpc::flat_buffer*>(fb));
}

void* nprpc_flatbuffer_create()
{
  return nprpc_flatbuffer_acquire();
}

void nprpc_flatbuffer_destroy(void* fb)
{
  nprpc_flatbuffer_release(fb);
}

void* nprpc_flatbuffer_data(void* fb) {
    auto* buffer = static_cast<nprpc::flat_buffer*>(fb);
    auto span = buffer->data();
    return span.size() > 0 ? span.data() : nullptr;
}

const void* nprpc_flatbuffer_cdata(void* fb) {
    auto* buffer = static_cast<nprpc::flat_buffer*>(fb);
    auto span = buffer->cdata();
    return span.size() > 0 ? span.data() : nullptr;
}

size_t nprpc_flatbuffer_size(void* fb) {
    return static_cast<nprpc::flat_buffer*>(fb)->size();
}

bool nprpc_flatbuffer_is_view(void* fb) {
    if (!fb) return false;
    return static_cast<nprpc::flat_buffer*>(fb)->is_view_mode();
}

void nprpc_flatbuffer_prepare(void* fb, size_t n) {
    static_cast<nprpc::flat_buffer*>(fb)->prepare(n);
}

void nprpc_flatbuffer_commit(void* fb, size_t n) {
    static_cast<nprpc::flat_buffer*>(fb)->commit(n);
}

void nprpc_flatbuffer_consume(void* fb, size_t n) {
    static_cast<nprpc::flat_buffer*>(fb)->consume(n);
}

uint32_t nprpc_flatbuffer_attach_fd(void* fb, int fd) {
    return static_cast<nprpc::flat_buffer*>(fb)->attach_fd(nprpc::UniqueFd(fd));
}

int nprpc_flatbuffer_take_fd(void* fb, uint32_t index) {
    return static_cast<nprpc::flat_buffer*>(fb)->take_fd(index).release();
}

void nprpc_flatbuffer_move_fds(void* dst, void* src) {
    if (dst == src)
        return;
    static_cast<nprpc::flat_buffer*>(dst)->fds() =
        std::move(static_cast<nprpc::flat_buffer*>(src)->fds());
    static_cast<nprpc::flat_buffer*>(src)->fds().clear();
}

int nprpc_fd_dup(int fd) {
    try {
        return nprpc::UniqueFd::dup(fd).release();
    } catch (const std::system_error& e) {
        errno = e.code().value();
        return -1;
    }
}

void nprpc_fd_close(int fd) {
    nprpc::UniqueFd closing(fd);
}

// Object operations
void nprpc_object_release(void* obj) {
    if (!obj) return;
    auto* object = static_cast<nprpc::Object*>(obj);
    object->release();
}

uint32_t nprpc_object_add_ref(void* obj) {
    if (!obj) return 0;
    return static_cast<nprpc::Object*>(obj)->add_ref();
}

uint32_t nprpc_object_get_timeout(void* obj) {
    if (!obj) return 0;
    return static_cast<nprpc::Object*>(obj)->get_timeout();
}

uint32_t nprpc_object_set_timeout(void* obj, uint32_t timeout_ms) {
    if (!obj) return 0;
    return static_cast<nprpc::Object*>(obj)->set_timeout(timeout_ms);
}

// Thread-local storage for hostname string to ensure lifetime
static thread_local std::string g_endpoint_hostname;

uint32_t nprpc_object_get_endpoint_type(void* obj) {
    if (!obj) return 0;
    const auto& ep = static_cast<nprpc::Object*>(obj)->get_endpoint();
    return static_cast<uint32_t>(ep.type());
}

const char* nprpc_object_get_endpoint_hostname(void* obj) {
    if (!obj) return "";
    const auto& ep = static_cast<nprpc::Object*>(obj)->get_endpoint();
    // Copy to thread-local to ensure lifetime
    g_endpoint_hostname = std::string(ep.hostname());
    return g_endpoint_hostname.c_str();
}

uint16_t nprpc_object_get_endpoint_port(void* obj) {
    if (!obj) return 0;
    const auto& ep = static_cast<nprpc::Object*>(obj)->get_endpoint();
    return ep.port();
}

bool nprpc_object_select_endpoint(void* obj) {
    if (!obj) return false;
    return static_cast<nprpc::Object*>(obj)->select_endpoint();
}

bool nprpc_object_select_endpoint_with_info(void* obj, uint32_t type, const char* hostname, uint16_t port) {
    if (!obj) return false;
    nprpc::EndPoint ep(static_cast<nprpc::EndPointType>(type), hostname, port);
    return static_cast<nprpc::Object*>(obj)->select_endpoint(ep);
}

// Raw EndPoint* accessor functions (for dispatch endpoint parameter)
uint32_t nprpc_endpoint_get_type(void* endpoint_ptr) {
    if (!endpoint_ptr) return 0;
    const auto* ep = static_cast<nprpc::EndPoint*>(endpoint_ptr);
    return static_cast<uint32_t>(ep->type());
}

const char* nprpc_endpoint_get_hostname(void* endpoint_ptr) {
    if (!endpoint_ptr) return "";
    const auto* ep = static_cast<nprpc::EndPoint*>(endpoint_ptr);
    // Copy to thread-local to ensure lifetime
    g_endpoint_hostname = std::string(ep->hostname());
    return g_endpoint_hostname.c_str();
}

uint16_t nprpc_endpoint_get_port(void* endpoint_ptr) {
    if (!endpoint_ptr) return 0;
    const auto* ep = static_cast<nprpc::EndPoint*>(endpoint_ptr);
    return ep->port();
}

// ObjectId accessor functions for Swift
// NOTE: These are for raw ObjectId* from nprpc_poa_activate_swift_servant
// Use nprpc_object_get_* for Object* from nprpc_create_object_from_components

uint64_t nprpc_objectid_get_object_id(void* ptr) {
    if (!ptr) return 0;
    auto* oid = static_cast<nprpc::ObjectId*>(ptr);
    return oid->object_id();
}

uint16_t nprpc_objectid_get_poa_idx(void* ptr) {
    if (!ptr) return 0;
    return static_cast<nprpc::ObjectId*>(ptr)->poa_idx();
}

uint16_t nprpc_objectid_get_flags(void* ptr) {
    if (!ptr) return 0;
    return static_cast<nprpc::ObjectId*>(ptr)->flags();
}

const char* nprpc_objectid_get_class_id(void* ptr) {
    if (!ptr) return nullptr;
    return static_cast<nprpc::ObjectId*>(ptr)->class_id().data();
}

const char* nprpc_objectid_get_urls(void* ptr) {
    if (!ptr) return nullptr;
    return static_cast<nprpc::ObjectId*>(ptr)->urls().data();
}

const uint8_t* nprpc_objectid_get_origin(void* ptr) {
    if (!ptr) return nullptr;
    return static_cast<nprpc::ObjectId*>(ptr)->origin().data();
}

void nprpc_objectid_destroy(void* oid_ptr) {
    delete static_cast<nprpc::ObjectId*>(oid_ptr);
}

// Object accessor functions for Swift
// NOTE: These are for Object* from nprpc_create_object_from_components
// Object has a vtable, so static_cast<Object*> properly handles inheritance

uint64_t nprpc_object_get_object_id(void* ptr) {
    if (!ptr) return 0;
    return static_cast<nprpc::Object*>(ptr)->object_id();
}

uint16_t nprpc_object_get_poa_idx(void* ptr) {
    if (!ptr) return 0;
    return static_cast<nprpc::Object*>(ptr)->poa_idx();
}

uint16_t nprpc_object_get_flags(void* ptr) {
    if (!ptr) return 0;
    return static_cast<nprpc::Object*>(ptr)->flags();
}

const char* nprpc_object_get_class_id(void* ptr) {
    if (!ptr) return nullptr;
    return static_cast<nprpc::Object*>(ptr)->class_id().data();
}

const char* nprpc_object_get_urls(void* ptr) {
    if (!ptr) return nullptr;
    return static_cast<nprpc::Object*>(ptr)->urls().data();
}

const uint8_t* nprpc_object_get_origin(void* ptr) {
    if (!ptr) return nullptr;
    return static_cast<nprpc::Object*>(ptr)->origin().data();
}

void nprpc_object_send_async_result(void* obj_ptr, void* buffer_ptr, void* context,
                                   swift_rpc_completion callback, uint32_t timeout_ms,
                                   bool receive_response, uint32_t* call_id) noexcept {
    if (!callback) return;
    std::shared_ptr<AsyncCompletion> completion;
    const auto result = start_async_rpc(obj_ptr, buffer_ptr, context, timeout_ms,
        receive_response, completion, [callback](AsyncCompletion& state) { state.callback = callback; }, call_id);
    if (!result) {
        if (completion) completion->fail(result.error());
        else {
            const auto error = result.error().view();
            callback(context, &error, nullptr);
        }
    }
}

namespace {
using DeferredCallPtr = std::shared_ptr<nprpc::impl::DeferredCall>;
DeferredCallPtr& deferred(void* call) noexcept { return *static_cast<DeferredCallPtr*>(call); }
}

void* nprpc_deferred_call_begin() noexcept {
    try {
        auto call = nprpc::impl::DeferredCall::begin(nprpc::get_context());
        return call ? new DeferredCallPtr(std::move(call)) : nullptr;
    } catch (const std::exception& e) {
        NPRPC_LOG_ERROR("[SWB] Could not begin a coroutine call: {}", e.what());
        return nullptr;
    }
}

void* nprpc_deferred_call_tx(void* call) noexcept { return &deferred(call)->tx; }

void nprpc_deferred_call_finish(void* call) noexcept {
    try {
        deferred(call)->finish();
    } catch (const std::exception& e) {
        NPRPC_LOG_ERROR("[SWB] Could not send a coroutine reply: {}", e.what());
    }
}

void nprpc_deferred_call_release(void* call) noexcept { delete static_cast<DeferredCallPtr*>(call); }

bool nprpc_deferred_call_has_executor(void* call) noexcept {
    auto* poa = deferred(call)->ctx.call.poa;
    return poa && poa->dispatch_executor();
}

void nprpc_deferred_call_post(void* call, void* context, void (*fn)(void*)) noexcept {
    const auto& target = *deferred(call)->resume_target;
    target.post(target.ctx, fn, context);
}

void nprpc_deferred_call_on_stop(void* call, void* context, void (*fire)(void*),
                                 void (*release)(void*)) noexcept {
    try {
        std::shared_ptr<void> owned(context, release);
        deferred(call)->on_stop([owned, fire] { fire(owned.get()); });
    } catch (const std::exception& e) {
        NPRPC_LOG_ERROR("[SWB] Could not watch for a call's cancellation: {}", e.what());
    }
}

void nprpc_object_cancel_call(void* obj_ptr, uint32_t call_id) noexcept {
    if (!obj_ptr || call_id == 0) return;
    (void)capture([&]() -> BridgeResult<void> {
        auto session = session_for_object(obj_ptr);
        if (!session) return std::unexpected(session.error());
        (*session)->cancel_call(call_id);
        return {};
    });
}

bool nprpc_current_call_cancelled() noexcept {
    try {
        return nprpc::get_call_context().stop_token.stop_requested();
    } catch (const std::exception&) {
        return false; // not inside a servant method
    }
}

// Compatibility ABI: initiation failures still return -1/-2/-3 without a callback.
int nprpc_object_send_async(void* obj_ptr, void* buffer_ptr, void* context,
                            swift_async_callback callback, uint32_t timeout_ms) {
    if (!obj_ptr || !buffer_ptr || !callback) return -1;
    std::shared_ptr<AsyncCompletion> completion;
    const auto result = start_async_rpc(obj_ptr, buffer_ptr, context, timeout_ms,
        false, completion, [callback](AsyncCompletion& state) { state.legacy_callback = callback; });
    return legacy_start_status(result, completion);
}

const char* nprpc_object_check_fd_passing(void* obj_ptr) {
    const auto result = capture([&]() -> BridgeResult<void> {
        auto session = session_for_object(obj_ptr);
        if (!session) return std::unexpected(session.error());
        (*session)->require_fd_passing();
        return {};
    });
    if (result) return nullptr;
    thread_local std::array<char, 512> error;
    error = result.error().message;
    return error.data();
}

// Fire-and-forget for IDL `[unreliable]` methods. Must use send_unreliable /
// send_datagram — never the reply-waiting send_receive_async path.
int nprpc_object_send_unreliable(void* obj_ptr, void* buffer_ptr) {
    if (!obj_ptr || !buffer_ptr) {
        return -1;
    }

    auto* obj = static_cast<nprpc::Object*>(obj_ptr);
    auto* buffer = static_cast<nprpc::flat_buffer*>(buffer_ptr);

    if (obj->get_endpoint().empty()) {
        if (!obj->select_endpoint()) {
            return -2;
        }
    }

    if (!nprpc::impl::g_rpc) {
        return -3;
    }

    try {
        nprpc::impl::g_rpc->send_unreliable(obj->get_endpoint(),
                                            std::move(*buffer));
        return 0;
    } catch (const std::exception& e) {
        NPRPC_LOG_ERROR("[SWB] nprpc_object_send_unreliable exception: {}",
                        e.what());
        return -3;
    } catch (...) {
        return -3;
    }
}

int nprpc_object_send_async_receive(void* obj_ptr, void* buffer_ptr, void* context,
                                    swift_async_receive_callback callback, uint32_t timeout_ms) {
    if (!obj_ptr || !buffer_ptr || !callback) return -1;
    std::shared_ptr<AsyncCompletion> completion;
    const auto result = start_async_rpc(obj_ptr, buffer_ptr, context, timeout_ms,
        true, completion, [callback](AsyncCompletion& state) { state.legacy_receive = callback; });
    return legacy_start_status(result, completion);
}

// Object string serialization (NPRPC IOR format)
const char* nprpc_object_to_string(void* obj_ptr) {
    if (!obj_ptr) return nullptr;

    auto* obj = static_cast<nprpc::Object*>(obj_ptr);
    std::string str = obj->to_string();

    // Allocate a copy that Swift can own and free
    char* result = new char[str.size() + 1];
    std::memcpy(result, str.c_str(), str.size() + 1);
    return result;
}

void* nprpc_object_from_string(const char* str) {
    if (!str) return nullptr;
    return nprpc::Object::from_string(str);
}

void nprpc_free_string(const char* str) {
    delete[] str;
}

// Create Object from ObjectId components
void* nprpc_create_object_from_components(
    uint64_t object_id,
    uint16_t poa_idx,
    uint16_t flags,
    const uint8_t* origin,
    const char* class_id,
    const char* urls)
{
    if (!origin || !class_id || !urls) {
        return nullptr;
    }

    try {
        // Create a temporary ObjectId with the data
        nprpc::ObjectId temp_oid;
        auto& data = temp_oid.get_data();
        data.object_id = object_id;
        data.poa_idx = poa_idx;
        data.flags = flags;
        std::memcpy(data.origin.data(), origin, 16);
        data.class_id = class_id;
        data.urls = urls;

        // Serialize to string and deserialize to Object
        // This uses the existing from_string infrastructure
        std::string oid_str = temp_oid.to_string();
        auto* obj = nprpc::Object::from_string(oid_str);
        return obj;
    } catch (const std::exception& e) {
        NPRPC_LOG_ERROR("[SWB] nprpc_create_object_from_components exception: {}", e.what());
        return nullptr;
    } catch (...) {
        return nullptr;
    }
}

// Create Object from flat buffer ObjectId with endpoint selection
// This is the Swift equivalent of C++ create_object_from_flat
// Takes raw buffer pointer and offset, creates temporary flat_buffer view
int nprpc_create_object_from_flat(
    void* buffer_ptr,
    uint32_t offset,
    uint32_t endpoint_type,
    const char* endpoint_hostname,
    uint16_t endpoint_port,
    void** out_object)
{
    if (!out_object) return -1;
    *out_object = nullptr;

    if (!buffer_ptr || !endpoint_hostname) {
        return -2;  // Invalid parameters
    }

    try {
        // Create a view-mode flat_buffer wrapping the raw pointer
        nprpc::flat_buffer buf(
            static_cast<std::uint8_t*>(buffer_ptr),
            // We kind of have to guess the size here since we only have a pointer and offset
            // FIXME: This is a bit hacky - we assume the ObjectId is within the next 64KB of the buffer
            // This is a vulnerability now, actually no, since a reasonable string length (class_id, urls)
            // has been checked in safety checks in Swift before calling this function, but still not ideal
            offset + 65535,  // size
            offset + 65535,  // max_size (read-only, same as size)
            nullptr          // no endpoint needed for reading
        );

        // Create ObjectId_Direct accessor on the stack
        nprpc::detail::flat::ObjectId_Direct direct(buf, offset);

        // Create the remote endpoint on the stack
        nprpc::EndPoint remote_endpoint(
            static_cast<nprpc::EndPointType>(endpoint_type),
            endpoint_hostname,
            endpoint_port
        );

        // Call the actual create_object_from_flat
        nprpc::Object* obj = nprpc::impl::create_object_from_flat(direct, remote_endpoint);

        if (!obj) {
            return 0;  // Success but null object (invalid_object_id)
        }

        *out_object = obj;
        return 1;  // Success with valid object
    } catch (const nprpc::Exception& e) {
        // This is thrown when endpoint selection fails
        NPRPC_LOG_ERROR("[SWB] nprpc_create_object_from_flat: {}", e.what());
        return -3;  // Cannot select endpoint
    } catch (const std::exception& e) {
        NPRPC_LOG_ERROR("[SWB] nprpc_create_object_from_flat exception: {}", e.what());
        return -4;  // Other exception
    } catch (...) {
        return -5;  // Unknown exception
    }
}

// ============================================================================
// POA operations
// ============================================================================

void* nprpc_rpc_create_poa(void* rpc_handle, uint32_t max_objects, uint32_t lifespan, uint32_t id_policy) {
    if (!rpc_handle) return nullptr;

    auto* handle = static_cast<nprpc_swift::RpcHandle*>(rpc_handle);
    return handle->create_poa(max_objects, lifespan, id_policy);
}

void* nprpc_rpc_create_poa_with_executor(
    void* rpc_handle,
    uint32_t max_objects,
    uint32_t lifespan,
    uint32_t id_policy,
    void (*post)(void* ctx, void (*fn)(void* arg), void* arg),
    bool (*is_running_on)(void* ctx),
    void* executor_ctx)
{
    if (!rpc_handle) return nullptr;

    auto* handle = static_cast<nprpc_swift::RpcHandle*>(rpc_handle);
    return handle->create_poa(max_objects, lifespan, id_policy,
                              post, is_running_on, executor_ctx);
}

bool nprpc_rpc_add_to_host_json(
    void* rpc_handle,
    const char* name,
    uint64_t object_id,
    uint16_t poa_idx,
    uint16_t flags,
    const uint8_t* origin,
    size_t origin_size,
    const char* class_id,
    const char* urls)
{
    if (!rpc_handle || !name || !origin || !class_id || !urls) {
        return false;
    }

    auto* handle = static_cast<nprpc_swift::RpcHandle*>(rpc_handle);
    return handle->add_to_host_json(
        name,
        object_id,
        poa_idx,
        flags,
        origin,
        origin_size,
        class_id,
        urls);
}

void nprpc_rpc_clear_host_json(void* rpc_handle) {
    if (!rpc_handle) return;
    auto* handle = static_cast<nprpc_swift::RpcHandle*>(rpc_handle);
    handle->clear_host_json();
}

const char* nprpc_rpc_produce_host_json(void* rpc_handle, const char* output_path) {
    if (!rpc_handle) return nullptr;
    auto* handle = static_cast<nprpc_swift::RpcHandle*>(rpc_handle);
    const std::string result = handle->produce_host_json(output_path ? output_path : "");
    if (result.empty()) {
        return nullptr;
    }
    return nprpc_swift::copy_string_to_c_heap(result);
}

uint16_t nprpc_poa_get_index(void* poa_handle) {
    if (!poa_handle) return 0;
    return static_cast<nprpc::Poa*>(poa_handle)->get_index();
}

void nprpc_poa_deactivate_object(void* poa_handle, uint64_t object_id) {
    if (!poa_handle) return;
    static_cast<nprpc::Poa*>(poa_handle)->deactivate_object(object_id);
}

// Swift Servant Bridge
class SwiftServantBridge : public nprpc::ObjectServant {
public:
    // Updated dispatch function signature to include session context
    using DispatchFunc = void (*)(void*, void*, void*, void*, void*);

    using ReleaseFunc = void (*)(void*);

    SwiftServantBridge(void* swift_servant, const std::string& class_name, DispatchFunc dispatch)
        : swift_servant_(swift_servant)
        , class_name_(class_name)
        , dispatch_func_(dispatch)
    {}

    /// Activation retained the Swift servant for as long as the POA holds
    /// this bridge; once the POA has it, the bridge gives that back when it
    /// goes — a deactivation, or the last session holding a transient object
    /// disconnecting. Armed only after activation succeeded: before that,
    /// Swift releases its own retain.
    void arm(ReleaseFunc release) { release_func_ = release; }

    ~SwiftServantBridge() override {
        if (release_func_ && swift_servant_) release_func_(swift_servant_);
    }

    std::string_view get_class() const noexcept override {
        return class_name_;
    }

    void dispatch(nprpc::SessionContext& ctx, bool from_parent) override {
        // Call Swift dispatch through trampoline
        // Pass rx_buffer, tx_buffer, endpoint, and session context (for streaming)
        if (dispatch_func_ && swift_servant_) {
            dispatch_func_(swift_servant_, ctx.rx_buffer, ctx.tx_buffer, &ctx.remote_endpoint, &ctx);
        }
    }

private:
    void* swift_servant_;
    std::string class_name_;
    DispatchFunc dispatch_func_;
    ReleaseFunc release_func_ = nullptr;
};

// Activate a Swift servant in a POA
// Returns serialized ObjectId in a new flat_buffer that Swift must destroy
void* nprpc_poa_activate_swift_servant(
    void* poa_handle,
    void* swift_servant,
    const char* class_name,
    uint32_t activation_flags,
    void (*dispatch_func)(void*, void*, void*, void*, void*),
    void (*release_func)(void*),
    void* session_ctx)
{
    auto* poa = static_cast<nprpc::Poa*>(poa_handle);
    if (!poa || !swift_servant || !class_name || !dispatch_func) {
        return nullptr;
    }

    try {
        auto bridge = std::make_unique<SwiftServantBridge>(
            swift_servant, class_name, dispatch_func);

        auto* ctx = static_cast<nprpc::SessionContext*>(session_ctx);
        auto* raw = bridge.release();
        auto oid = poa->activate_object(raw,
            static_cast<nprpc::ObjectActivationFlags>(activation_flags), ctx);
        raw->arm(release_func);

        // Allocate and copy ObjectId to return to Swift
        // Swift will need to free this memory
        auto* oid_copy = new nprpc::ObjectId(oid);

        // Return pointer to ObjectId - Swift will read it and delete it
        return oid_copy;
    } catch (...) {
        return nullptr;
    }
}

// Activate a Swift servant in a POA with user-supplied object ID
void* nprpc_poa_activate_swift_servant_with_id(
    void* poa_handle,
    void* swift_servant,
    const char* class_name,
    uint32_t activation_flags,
    void (*dispatch_func)(void*, void*, void*, void*, void*),
    void (*release_func)(void*),
    void* session_ctx,
    uint64_t object_id)
{
    auto* poa = static_cast<nprpc::Poa*>(poa_handle);
    if (!poa || !swift_servant || !class_name || !dispatch_func) {
        return nullptr;
    }

    try {
        auto bridge = std::make_unique<SwiftServantBridge>(
            swift_servant, class_name, dispatch_func);

        auto* ctx = static_cast<nprpc::SessionContext*>(session_ctx);
        auto* raw = bridge.release();
        auto oid = poa->activate_object_with_id(object_id, raw,
            static_cast<nprpc::ObjectActivationFlags>(activation_flags), ctx);
        raw->arm(release_func);

        // Allocate and copy ObjectId to return to Swift
        // Swift will need to free this memory
        auto* oid_copy = new nprpc::ObjectId(oid);

        // Return pointer to ObjectId - Swift will read it and delete it
        return oid_copy;
    } catch (...) {
        return nullptr;
    }
}

// ============================================================================
// Streaming operations
// ============================================================================

uint64_t nprpc_generate_stream_id() {
    return nprpc::impl::StreamManager::generate_stream_id();
}

uint64_t nprpc_generate_unreliable_stream_id() {
    return nprpc::impl::StreamManager::generate_stream_id(true);
}

void* nprpc_object_get_stream_manager(void* object_ptr) {
    auto session = session_for_object(object_ptr);
    return session ? (*session)->ctx().stream_manager : nullptr;
}

void* nprpc_object_get_session(void* object_ptr) {
    auto session = session_for_object(object_ptr);
    return session ? session->get() : nullptr;
}

void* nprpc_session_get_stream_manager(void* session_ptr) {
    auto* session = static_cast<nprpc::impl::Session*>(session_ptr);
    if (!session || !session->ctx().stream_manager) {
        NPRPC_LOG_WARN("[SWB] nprpc_session_get_stream_manager: no session or stream_manager");
        return nullptr;
    }

    return session->ctx().stream_manager;
}

void* nprpc_get_stream_manager(void* session_ctx) {
    auto* ctx = static_cast<nprpc::SessionContext*>(session_ctx);
    if (!ctx) {
        NPRPC_LOG_WARN("[SWB] nprpc_get_stream_manager: session_ctx is null");
        return nullptr;
    }
    return ctx->stream_manager;
}

void nprpc_stream_manager_retain(void* stream_manager) {
    auto* mgr = static_cast<nprpc::impl::StreamManager*>(stream_manager);
    if (!mgr) return;
    mgr->external_retain();
}

void nprpc_stream_manager_release(void* stream_manager) {
    auto* mgr = static_cast<nprpc::impl::StreamManager*>(stream_manager);
    if (!mgr) return;
    mgr->external_release();
}

bool nprpc_stream_manager_send_chunk(
    void* stream_manager,
    uint64_t stream_id,
    const void* data,
    uint32_t data_size,
    uint64_t sequence)
{
    auto* mgr = static_cast<nprpc::impl::StreamManager*>(stream_manager);
    if (!mgr) {
        NPRPC_LOG_ERROR("[SWB] send_chunk: stream_manager is null");
        return false;
    }

    std::span<const uint8_t> data_span(
        static_cast<const uint8_t*>(data),
        data_size
    );

    return mgr->send_chunk(stream_id, data_span, sequence);
}

void nprpc_stream_manager_send_complete(void* stream_manager, uint64_t stream_id, uint64_t final_sequence) {
    auto* mgr = static_cast<nprpc::impl::StreamManager*>(stream_manager);
    if (!mgr) return;

    mgr->send_complete(stream_id, final_sequence);
}

void nprpc_stream_manager_send_cancel(void* stream_manager, uint64_t stream_id) {
    auto* mgr = static_cast<nprpc::impl::StreamManager*>(stream_manager);
    if (!mgr) return;

    mgr->send_cancel(stream_id);
}

void nprpc_stream_manager_discard_reader(void* stream_manager, uint64_t stream_id) {
    if (auto* mgr = static_cast<nprpc::impl::StreamManager*>(stream_manager))
        mgr->discard_reader(stream_id);
}

void nprpc_stream_manager_send_error(
    void* stream_manager,
    uint64_t stream_id,
    uint32_t error_code,
    const void* error_data,
    uint32_t error_data_size)
{
    auto* mgr = static_cast<nprpc::impl::StreamManager*>(stream_manager);
    if (!mgr) return;

    std::span<const uint8_t> data_span(
        static_cast<const uint8_t*>(error_data),
        error_data_size
    );

    mgr->send_error(stream_id, error_code, data_span);
}

void nprpc_stream_manager_on_window_update(
    void* stream_manager,
    uint64_t stream_id,
    uint32_t credits)
{
    auto* mgr = static_cast<nprpc::impl::StreamManager*>(stream_manager);
    if (!mgr) return;
    mgr->on_window_update(stream_id, credits);
}

void nprpc_stream_manager_send_window_update(
    void* stream_manager,
    uint64_t stream_id,
    uint32_t credits)
{
    auto* mgr = static_cast<nprpc::impl::StreamManager*>(stream_manager);
    if (!mgr) return;
    mgr->send_window_update(stream_id, credits);
}

void nprpc_stream_manager_register_external_writer(
    void* stream_manager,
    uint64_t stream_id,
    uint32_t initial_credits)
{
    auto* mgr = static_cast<nprpc::impl::StreamManager*>(stream_manager);
    if (!mgr) return;
    mgr->register_external_writer(stream_id, initial_credits);
}

void nprpc_stream_manager_write_chunk_async(
    void* stream_manager,
    uint64_t stream_id,
    const void* data,
    uint32_t data_size,
    uint64_t sequence,
    void* context,
    nprpc_write_callback callback)
{
    auto* mgr = static_cast<nprpc::impl::StreamManager*>(stream_manager);
    if (!mgr) {
        if (callback) callback(context, false);
        return;
    }

    std::span<const uint8_t> data_span(
        static_cast<const uint8_t*>(data),
        data_size);

    // write_chunk_or_queue checks the per-stream credits and either sends
    // immediately or parks the write until on_window_update() drains it.
    mgr->write_chunk_or_queue(
        stream_id,
        data_span,
        sequence,
        [ctx = context, cb = callback](bool success) {
            if (cb) cb(ctx, success);
        });
}

// Legacy session context versions
void nprpc_stream_send_chunk(
    void* session_ctx,
    uint64_t stream_id,
    const void* data,
    uint32_t data_size,
    uint64_t sequence)
{
    auto* ctx = static_cast<nprpc::SessionContext*>(session_ctx);
    if (!ctx || !ctx->stream_manager) return;

    // Create a span from the data
    std::span<const uint8_t> data_span(
        static_cast<const uint8_t*>(data),
        data_size
    );

    ctx->stream_manager->send_chunk(stream_id, data_span, sequence);
}

uint32_t nprpc_session_quic_client_fingerprint(void* session_ctx, char* out, uint32_t out_size) {
    auto* ctx = static_cast<nprpc::SessionContext*>(session_ctx);
    if (!ctx || !ctx->quic_client_authenticated || !out) return 0;
    const auto& fp = ctx->quic_client_fingerprint;
    if (fp.empty() || out_size < fp.size() + 1) return 0;
    std::memcpy(out, fp.data(), fp.size());
    out[fp.size()] = '\0';
    return static_cast<uint32_t>(fp.size());
}

void nprpc_stream_send_complete(void* session_ctx, uint64_t stream_id, uint64_t final_sequence) {
    auto* ctx = static_cast<nprpc::SessionContext*>(session_ctx);
    if (!ctx || !ctx->stream_manager) return;

    ctx->stream_manager->send_complete(stream_id, final_sequence);
}

void nprpc_stream_send_error(
    void* session_ctx,
    uint64_t stream_id,
    uint32_t error_code,
    const void* error_data,
    uint32_t error_data_size)
{
    auto* ctx = static_cast<nprpc::SessionContext*>(session_ctx);
    if (!ctx || !ctx->stream_manager) return;

    std::span<const uint8_t> data_span(
        static_cast<const uint8_t*>(error_data),
        error_data_size
    );

    ctx->stream_manager->send_error(stream_id, error_code, data_span);
}

// Swift stream reader bridge - stores Swift callbacks
struct SwiftStreamReader : public nprpc::StreamReaderBase {
    void* swift_context;
    void (*on_chunk_callback)(void*, const void*, uint32_t);
    void (*on_complete_callback)(void*);
    void (*on_error_callback)(void*, uint32_t);
    void (*on_destroy_callback)(void*);

    SwiftStreamReader(
        void* context,
        void (*on_chunk)(void*, const void*, uint32_t),
        void (*on_complete)(void*),
        void (*on_error)(void*, uint32_t),
        void (*on_destroy)(void*)
    ) : swift_context(context),
        on_chunk_callback(on_chunk),
        on_complete_callback(on_complete),
        on_error_callback(on_error),
        on_destroy_callback(on_destroy) {}

    ~SwiftStreamReader() override {
        if (swift_context && on_destroy_callback) {
            on_destroy_callback(swift_context);
        }
    }

    void on_chunk_received(nprpc::flat_buffer fb) override {
        // Extract data from StreamChunk
        // Chunk layout: Header (16) + stream_id (8) + sequence (8) + data vector header (8)
        constexpr size_t header_size = 16;
        constexpr size_t chunk_offset = header_size;

        auto data = fb.data();
        if (data.size() < chunk_offset + 24) return;

        // Read data vector
        const uint8_t* chunk_ptr = static_cast<const uint8_t*>(data.data()) + chunk_offset;
        uint32_t data_rel_offset = *reinterpret_cast<const uint32_t*>(chunk_ptr + 16);
        uint32_t data_count = *reinterpret_cast<const uint32_t*>(chunk_ptr + 20);

        if (data_count > 0 && on_chunk_callback) {
            const void* data_ptr = chunk_ptr + 16 + data_rel_offset;
            on_chunk_callback(swift_context, data_ptr, data_count);
        }
    }

    void on_complete() override {
        if (on_complete_callback) {
            on_complete_callback(swift_context);
        }
    }

    void on_error(uint32_t error_code, nprpc::flat_buffer error_data) override {
        if (on_error_callback) {
            on_error_callback(swift_context, error_code);
        }
    }
};

void nprpc_stream_register_reader(
    void* object_ptr,
    uint64_t stream_id,
    void* context,
    void (*on_chunk)(void*, const void*, uint32_t),
    void (*on_complete)(void*),
    void (*on_error)(void*, uint32_t),
    void (*on_destroy)(void*))
{
    auto* obj = static_cast<nprpc::Object*>(object_ptr);
    if (!obj) {
        NPRPC_LOG_ERROR("[SWB] nprpc_stream_register_reader: object_ptr is null");
        if (context && on_destroy) {
            on_destroy(context);
        }
        return;
    }

    // Get session from object's endpoint
    auto session = session_for_object(object_ptr);
    if (!session || !(*session)->ctx().stream_manager) {
        NPRPC_LOG_ERROR("[SWB] nprpc_stream_register_reader: no session or stream_manager");
        if (context && on_destroy) {
            on_destroy(context);
        }
        return;
    }

    // Create and register the Swift reader bridge
    // Note: Memory ownership is transferred to stream_manager
    auto reader = std::make_unique<SwiftStreamReader>(context, on_chunk, on_complete, on_error, on_destroy);
    (*session)->ctx().stream_manager->register_reader(stream_id, std::move(reader));
}

void nprpc_stream_set_reader_unreliable(
    void* object_ptr,
    uint64_t stream_id,
    bool unreliable)
{
    auto* obj = static_cast<nprpc::Object*>(object_ptr);
    if (!obj) {
        NPRPC_LOG_ERROR("[SWB] nprpc_stream_set_reader_unreliable: object_ptr is null");
        return;
    }

    auto session = session_for_object(object_ptr);
    if (!session || !(*session)->ctx().stream_manager) {
        NPRPC_LOG_ERROR("[SWB] nprpc_stream_set_reader_unreliable: no session or stream_manager");
        return;
    }

    (*session)->ctx().stream_manager->set_reader_unreliable(stream_id, unreliable);
}

void nprpc_stream_manager_register_reader(
    void* stream_manager,
    uint64_t stream_id,
    void* context,
    void (*on_chunk)(void*, const void*, uint32_t),
    void (*on_complete)(void*),
    void (*on_error)(void*, uint32_t),
    void (*on_destroy)(void*))
{
    auto* mgr = static_cast<nprpc::impl::StreamManager*>(stream_manager);
    if (!mgr) {
        NPRPC_LOG_ERROR("[SWB] nprpc_stream_manager_register_reader: stream_manager is null");
        if (context && on_destroy) {
            on_destroy(context);
        }
        return;
    }

    auto reader = std::make_unique<SwiftStreamReader>(context, on_chunk, on_complete, on_error, on_destroy);
    mgr->register_reader(stream_id, std::move(reader));
}

void nprpc_stream_manager_set_reader_unreliable(
    void* stream_manager,
    uint64_t stream_id,
    bool unreliable)
{
    auto* mgr = static_cast<nprpc::impl::StreamManager*>(stream_manager);
    if (!mgr) {
        NPRPC_LOG_ERROR("[SWB] nprpc_stream_manager_set_reader_unreliable: stream_manager is null");
        return;
    }

    mgr->set_reader_unreliable(stream_id, unreliable);
}

void nprpc_stream_manager_defer_stream_start(
    void* stream_manager,
    uint64_t stream_id)
{
    auto* mgr = static_cast<nprpc::impl::StreamManager*>(stream_manager);
    if (!mgr) {
        NPRPC_LOG_ERROR("[SWB] nprpc_stream_manager_defer_stream_start: stream_manager is null");
        return;
    }

    mgr->defer_stream_start(stream_id);
}

int nprpc_stream_send_init(
    void* object_ptr,
    void* buffer_ptr,
    uint32_t timeout_ms)
{
    auto* obj = static_cast<nprpc::Object*>(object_ptr);
    if (!obj || !buffer_ptr) return -1;

    auto* session = static_cast<nprpc::impl::Session*>(nprpc_object_get_session(object_ptr));
    if (!session) {
        return -2;
    }

    return nprpc_session_stream_send_init(session, buffer_ptr, timeout_ms);
}

int nprpc_session_stream_init(
    void* session_ptr,
    void* buffer_ptr,
    uint32_t timeout_ms,
    void* context,
    void (*on_error)(void* context, const NprpcBridgeError* error))
{
    const auto fail = [&](const nprpc_swift::detail::BridgeError& error) {
        if (on_error) {
            const auto view = error.view();
            on_error(context, &view);
        }
        return -1;
    };
    auto* session = static_cast<nprpc::impl::Session*>(session_ptr);
    auto* buf = static_cast<nprpc::flat_buffer*>(buffer_ptr);
    if (!session || !buf)
        return fail({NPRPC_BRIDGE_INVALID_ARGUMENT, "Invalid StreamInit arguments"});

    nprpc::impl::flat::StreamInit_Direct init(*buf, sizeof(nprpc::impl::Header));
    const auto stream_id = init.stream_id();

    const auto sent = session->send_receive_result(*buf, timeout_ms);
    if (!sent) return fail(sent.error());

    const auto reply = nprpc::impl::reply_message_id(*buf);
    if (!reply) return fail({NPRPC_BRIDGE_INTERNAL_ERROR, "StreamInit reply is too short"});
    if (*reply == nprpc::impl::MessageId::Exception) return 1;
    if (*reply != nprpc::impl::MessageId::Success) return 2;

    const auto started = nprpc_swift::detail::capture([&]() -> nprpc::Result<void> {
        if (session->ctx().stream_manager) {
            session->ctx().stream_manager->defer_stream_start(stream_id);
            session->ctx().stream_manager->on_reply_sent();
        }
        return {};
    });
    return started ? 0 : fail(started.error());
}

int nprpc_session_stream_send_init(
    void* session_ptr,
    void* buffer_ptr,
    uint32_t timeout_ms)
{
    const int result = nprpc_session_stream_init(session_ptr, buffer_ptr, timeout_ms, nullptr, nullptr);
    return result == 2 ? -1 : result;
}

} // extern "C"
// ============================================================================
// HTTP Cookie bridge implementations
// ============================================================================

extern "C" {

// Thread-local buffer so the returned pointer stays valid until the next call.
static thread_local std::string g_cookie_value;

const char* nprpc_http_get_cookie(const char* name)
{
    if (!name) return nullptr;
    auto val = nprpc::http::get_cookie(name);
    if (!val.has_value()) return nullptr;
    g_cookie_value = std::move(*val);
    return g_cookie_value.c_str();
}

void nprpc_http_set_cookie(
    const char* name,
    const char* value,
    bool        http_only,
    bool        secure,
    const char* same_site,
    int32_t     max_age_seconds,
    const char* path,
    const char* domain)
{
    if (!name || !value) return;
    nprpc::http::CookieOptions opts;
    opts.http_only  = http_only;
    opts.secure     = secure;
    opts.same_site  = same_site  ? same_site  : "Strict";
    opts.max_age    = max_age_seconds >= 0
                        ? std::optional<int>(max_age_seconds)
                        : std::nullopt;
    opts.path       = (path   && path[0])   ? path   : "/";
    opts.domain     = (domain && domain[0]) ? domain : "";
    nprpc::http::set_cookie(name, value, opts);
}

void nprpc_http_clear_cookie(
    const char* name,
    const char* path,
    const char* domain)
{
    if (!name) return;
    nprpc::http::clear_cookie(
        name,
        (path   && path[0])   ? std::string_view(path)   : "/",
        (domain && domain[0]) ? std::string_view(domain) : "");
}

} // extern "C"
