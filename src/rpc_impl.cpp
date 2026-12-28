// Copyright (c) 2021-2025, Nikita Pennie <nikitapnn1@gmail.com>
// SPDX-License-Identifier: MIT

#include <nprpc/impl/nprpc_impl.hpp>
#include <nprpc/impl/result.hpp>
#include <nprpc/impl/telemetry.hpp>
#include <nprpc/impl/shared_memory_channel.hpp>
#include <nprpc/impl/shared_memory_connection.hpp>
#include <nprpc/serialization/oarchive.h>
#include <nprpc/impl/misc/thread_identity.hpp>
#ifdef NPRPC_QUIC_ENABLED
#include <nprpc/impl/quic_transport.hpp>
#endif
#ifdef NPRPC_WEBSOCKET_ENABLED
#include <nprpc/impl/websocket_session.hpp>
#endif
#ifdef NPRPC_SSL_ENABLED
#include <nprpc/impl/ssl.hpp>
#include <boost/asio/ssl/context.hpp>
#endif
#if defined(NPRPC_HTTP_ENABLED) || defined(NPRPC_HTTP3_ENABLED)
#include <nprpc/impl/http_page_cache.hpp>
#endif
#include "atomic_shared_ptr.hpp"
#include "logging.hpp"
#include <nprpc_nameserver.hpp>

#if defined(__linux__) && defined(NPRPC_TCP_ENABLED)
namespace nprpc::impl {
std::shared_ptr<Session> make_uring_client_connection(
    const EndPoint& endpoint, boost::asio::any_io_executor ex);
} // namespace nprpc::impl
#endif

#include <boost/uuid/uuid.hpp>
#include <boost/uuid/uuid_generators.hpp>
#include <boost/uuid/uuid_io.hpp>

#include <cassert>
#include <filesystem>
#include <fstream>
#include <functional>
#include <sstream>

#if defined(_WIN32) && defined(NPRPC_SSL_ENABLED)
#include <wincrypt.h>
namespace {
void add_windows_root_certs(boost::asio::ssl::context& ctx)
{
  HCERTSTORE hStore = CertOpenSystemStore(0, "ROOT");
  if (hStore == NULL) {
    return;
  }

  X509_STORE* store = X509_STORE_new();
  PCCERT_CONTEXT pContext = NULL;
  while ((pContext = CertEnumCertificatesInStore(hStore, pContext)) != NULL) {
    X509* x509 = d2i_X509(NULL, (const unsigned char**)&pContext->pbCertEncoded,
                          pContext->cbCertEncoded);
    if (x509 != NULL) {
      X509_STORE_add_cert(store, x509);
      X509_free(x509);
    }
  }

  CertFreeCertificateContext(pContext);
  CertCloseStore(hStore, 0);

  SSL_CTX_set_cert_store(ctx.native_handle(), store);
}
} // namespace
#endif // BOOST_OS_WINDOWS

namespace nprpc::impl {

#ifdef NPRPC_SSL_ENABLED
namespace {
// Published by build_server_ssl_context() / reload_server_ssl_context(),
// read once per accepted connection by the HTTP listener.
AtomicSharedPtr<net::ssl::context> g_ssl_context_server;
} // namespace

net::ssl::context ssl_context_client{net::ssl::context::tlsv13_client};

std::shared_ptr<net::ssl::context> server_ssl_context()
{
  return g_ssl_context_server.load(std::memory_order_acquire);
}

std::shared_ptr<net::ssl::context> build_server_ssl_context()
{
  auto read_file_to_string = [](std::string const& file) {
    std::ifstream is(file, std::ios_base::in);
    if (!is) {
      throw std::runtime_error("could not open certificate file: \"" + file +
                               "\"");
    }
    return std::string(std::istreambuf_iterator<char>(is),
                       std::istreambuf_iterator<char>());
  };

  // Read every file up front: a half-written certbot output must fail here,
  // before the current context has been replaced.
  std::string const cert = read_file_to_string(g_cfg.http_cert_file);
  std::string const key = read_file_to_string(g_cfg.http_key_file);
  std::string const dh = g_cfg.http_dhparams_file.empty()
                             ? std::string()
                             : read_file_to_string(g_cfg.http_dhparams_file);

  auto ctx =
      std::make_shared<net::ssl::context>(net::ssl::context::tlsv13_server);

  ctx->set_options(boost::asio::ssl::context::default_workarounds |
                   boost::asio::ssl::context::no_sslv2 |
                   boost::asio::ssl::context::no_sslv3 |
                   boost::asio::ssl::context::no_tlsv1 |   // Also disable TLS 1.0
                   boost::asio::ssl::context::no_tlsv1_1 | // Also disable TLS 1.1
                   boost::asio::ssl::context::single_dh_use |
                   boost::asio::ssl::context::no_compression // Prevent CRIME attacks
  );

  ctx->use_certificate_chain(boost::asio::buffer(cert.data(), cert.size()));

  ctx->use_private_key(boost::asio::buffer(key.data(), key.size()),
                       boost::asio::ssl::context::file_format::pem);

  if (!dh.empty())
    ctx->use_tmp_dh(boost::asio::buffer(dh.data(), dh.size()));

  return ctx;
}

void reload_server_ssl_context()
{
  // Build first, publish second — on a throw the old context stays in place.
  auto ctx = build_server_ssl_context();
  g_ssl_context_server.store(std::move(ctx), std::memory_order_release);
}
#endif

namespace {
size_t default_stream_pool_size() noexcept
{
  return 1;
  // const auto hw = std::thread::hardware_concurrency();
  // if (hw == 0)
  //   return 1;
  // return std::min<size_t>(4, hw);
}
} // namespace

namespace {
std::string escape_json_string(std::string_view value)
{
  std::string escaped;
  escaped.reserve(value.size());

  for (const char ch : value) {
    switch (ch) {
    case '\\':
      escaped += "\\\\";
      break;
    case '"':
      escaped += "\\\"";
      break;
    case '\b':
      escaped += "\\b";
      break;
    case '\f':
      escaped += "\\f";
      break;
    case '\n':
      escaped += "\\n";
      break;
    case '\r':
      escaped += "\\r";
      break;
    case '\t':
      escaped += "\\t";
      break;
    default:
      escaped += ch;
      break;
    }
  }

  return escaped;
}

std::string serialize_host_object(const ObjectId& object_id)
{
  std::ostringstream os;
  nprpc::detail::serialization::json_oarchive oa(os);
  auto copy = object_id;
  oa << copy;
  return os.str();
}
} // namespace

} // namespace nprpc::impl

namespace nprpc {
NPRPC_API boost::asio::io_context& get_io_context() {
  return impl::g_rpc->ioc();
}
} // namespace nprpc

namespace nprpc {

NPRPC_API Rpc* RpcBuilderBase::build()
{
  // The builders are public API in nprpc; the runtime they start is impl.
  using namespace impl;

  if (impl::g_rpc)
    throw Exception("NPRPC has been previously initialized");

  // Apply the level first, so it governs everything build() logs.
  nprpc::impl::get_logger()->set_level(cfg_->log_level);
  log_startup_info(*cfg_);

#ifndef NPRPC_TCP_ENABLED
  if (cfg_->tcp_port != 0)
    throw Exception("TCP transport was not compiled in (NPRPC_ENABLE_TCP=OFF)");
#endif
#ifndef NPRPC_HTTP_ENABLED
  if (cfg_->http_port != 0)
    throw Exception(
        "HTTP transport was not compiled in (NPRPC_ENABLE_HTTP=OFF)");
#endif
#ifndef NPRPC_SSL_ENABLED
  if (cfg_->http_ssl_enabled)
    throw Exception("SSL was not compiled in (NPRPC_ENABLE_SSL=OFF)");
#endif
#ifndef NPRPC_QUIC_ENABLED
  if (cfg_->quic_port != 0)
    throw Exception(
        "QUIC transport was not compiled in (NPRPC_ENABLE_QUIC=OFF)");
#endif
#ifndef NPRPC_HTTP3_ENABLED
  if (cfg_->http3_enabled)
    throw Exception("HTTP/3 was not compiled in (NPRPC_ENABLE_HTTP3=OFF)");
#endif

  if (cfg_->telemetry_enabled && cfg_->quic_port == 0)
    throw Exception("Telemetry requires a QUIC listener (with_quic)");
  if (cfg_->telemetry_enabled && (cfg_->telemetry_min_interval_ms < 250 || cfg_->telemetry_min_interval_ms > 10000))
    throw Exception("Telemetry minimum interval must be between 250 and 10000 ms");
  if (cfg_->telemetry_enabled && cfg_->quic_client_ca_file.empty() && !cfg_->telemetry_allow_anonymous)
    throw Exception("Telemetry requires client certificates or allow_anonymous_telemetry()");

  if (!cfg_->quic_client_ca_file.empty() && cfg_->quic_port == 0)
    throw Exception("Required QUIC client certificates need a QUIC listener");

  // First check if the configuration is valid
  if (cfg_->http_ssl_enabled) {
    if (cfg_->http_cert_file.empty() || cfg_->http_key_file.empty()) {
      throw Exception(
          "HTTP SSL enabled but certificate or key file not specified");
    }
  }

  if (cfg_->http3_enabled) {
    if (cfg_->http_cert_file.empty() || cfg_->http_key_file.empty()) {
      throw Exception(
          "HTTP/3 enabled but certificate or key file not specified");
    }
    if (cfg_->http_root_dir.empty()) {
      throw Exception("HTTP/3 enabled but root directory not specified");
    }
  }

  if (cfg_->http_port != 0 && cfg_->http_root_dir.empty()) {
    NPRPC_LOG_INFO(
        "[nprpc][I] HTTP root directory not specified, only upgrading to "
        "WebSocket will be available.");
  }

  if (cfg_->quic_port != 0) {
    if (cfg_->quic_cert_file.empty() || cfg_->quic_key_file.empty()) {
      throw Exception("QUIC enabled but certificate or key file not specified");
    }
  }

#ifdef NPRPC_SSL_ENABLED
  if (cfg_->http_ssl_enabled) {
    // build_server_ssl_context() reads g_cfg, which is filled in below, so
    // seed the three paths it needs before building.
    g_cfg.http_cert_file = cfg_->http_cert_file;
    g_cfg.http_key_file = cfg_->http_key_file;
    g_cfg.http_dhparams_file = cfg_->http_dhparams_file;
    reload_server_ssl_context();
  }

  // Configure SSL client settings based on RpcBuilder options.
  // This Boost.Asio context is only used for outbound WSS/HTTPS. Native QUIC
  // and HTTP/3 configure their own TLS contexts for ngtcp2. Skip verify-path
  // setup when nothing in the builder asks for HTTP/TLS —
  // set_default_verify_paths SIGSEGVs on Ubuntu 24.04 + Boost.Asio
  // (a SHM-only compositor dies immediately after
  // "SSL client verification paths set").
  const bool need_ssl_client =
      cfg_->http_ssl_enabled || cfg_->http_port != 0 ||
      !cfg_->ssl_client_self_signed_cert_path.empty() ||
      cfg_->http_ssl_client_disable_verification;
  if (!need_ssl_client) {
    NPRPC_LOG_INFO("SSL client context unused (no HTTP/WSS)");
  } else if (cfg_->http_ssl_client_disable_verification) {
    NPRPC_LOG_INFO("SSL client verification disabled (for testing only)");
    ssl_context_client.set_verify_mode(net::ssl::verify_none);
  } else {
#ifdef _WIN32
    // On Windows, add system root certificates to the SSL context
    add_windows_root_certs(ssl_context_client);
#else
    // On other platforms, set default verification paths
    boost::system::error_code ec;
    ssl_context_client.set_default_verify_paths(ec);
    if (ec) {
      NPRPC_LOG_WARN(
          "Warning: Failed to set default SSL verification paths: {}",
          ec.message());
    } else {
      NPRPC_LOG_INFO("SSL client verification paths set successfully.");
    }
#endif // _WIN32
    if (!cfg_->ssl_client_self_signed_cert_path.empty()) {
      try {
        ssl_context_client.load_verify_file(
            cfg_->ssl_client_self_signed_cert_path);
        NPRPC_LOG_INFO("Loaded self-signed certificate for SSL client: {}",
                       cfg_->ssl_client_self_signed_cert_path);
      } catch (const std::exception& ex) {
        NPRPC_LOG_WARN("Warning: Failed to load self-signed certificate: {}",
                       ex.what());
        throw;
      }
    }
    ssl_context_client.set_verify_mode(net::ssl::verify_peer);
  }
#endif // NPRPC_SSL_ENABLED

  // Copy builder config to global config
  g_cfg.hostname = cfg_->hostname;
  g_cfg.listen_tcp_port = cfg_->tcp_port;
  g_cfg.listen_http_port = cfg_->http_port;
  g_cfg.listen_quic_port = cfg_->quic_port;
  g_cfg.http3_enabled = cfg_->http3_enabled;
  g_cfg.use_epoll_tcp = cfg_->use_epoll_tcp;
  g_cfg.use_uring_tcp = cfg_->use_uring_tcp;
  g_cfg.http_ssl_enabled = cfg_->http_ssl_enabled;
  g_cfg.http_cert_file = cfg_->http_cert_file;
  g_cfg.http_key_file = cfg_->http_key_file;
  g_cfg.http_dhparams_file = cfg_->http_dhparams_file;
  g_cfg.cert_watch_interval_sec = cfg_->cert_watch_interval_sec;
  g_cfg.http_root_dir = cfg_->http_root_dir;
  g_cfg.http_allowed_origins = cfg_->http_allowed_origins;
  g_cfg.http_max_request_body_size = cfg_->http_max_request_body_size;
  g_cfg.http_keep_alive_timeout_sec = cfg_->http_keep_alive_timeout_sec;
  g_cfg.http_websocket_max_message_size = cfg_->http_websocket_max_message_size;
  g_cfg.http_webtransport_max_message_size =
      cfg_->http_webtransport_max_message_size;
  g_cfg.http_websocket_max_active_sessions_per_ip =
      cfg_->http_websocket_max_active_sessions_per_ip;
  g_cfg.http_websocket_upgrades_per_ip_per_second =
      cfg_->http_websocket_upgrades_per_ip_per_second;
  g_cfg.http_websocket_upgrades_burst =
      cfg_->http_websocket_upgrades_burst;
  g_cfg.http_websocket_requests_per_session_per_second =
      cfg_->http_websocket_requests_per_session_per_second;
  g_cfg.http_websocket_requests_burst =
      cfg_->http_websocket_requests_burst;
    g_cfg.http3_worker_count = cfg_->http3_worker_count;
  g_cfg.http3_idle_timeout_ms = cfg_->http3_idle_timeout_ms;
  g_cfg.http_compression_enabled = cfg_->http_compression_enabled;
  g_cfg.http_compression_min_size = cfg_->http_compression_min_size;
  g_cfg.http_cache_control_rules = cfg_->http_cache_control_rules;
  g_cfg.http3_max_active_connections_per_ip =
      cfg_->http3_max_active_connections_per_ip;
  g_cfg.http3_max_new_connections_per_ip_per_second =
      cfg_->http3_max_new_connections_per_ip_per_second;
  g_cfg.http3_max_new_connections_burst = cfg_->http3_max_new_connections_burst;
  g_cfg.http_rpc_max_requests_per_ip_per_second =
      cfg_->http_rpc_max_requests_per_ip_per_second;
    g_cfg.http_rpc_max_requests_burst = cfg_->http_rpc_max_requests_burst;
    g_cfg.http_webtransport_connects_per_ip_per_second =
      cfg_->http_webtransport_connects_per_ip_per_second;
    g_cfg.http_webtransport_connects_burst =
      cfg_->http_webtransport_connects_burst;
    g_cfg.http_webtransport_requests_per_session_per_second =
      cfg_->http_webtransport_requests_per_session_per_second;
    g_cfg.http_webtransport_requests_burst =
      cfg_->http_webtransport_requests_burst;
    g_cfg.http_webtransport_stream_opens_per_session_per_second =
      cfg_->http_webtransport_stream_opens_per_session_per_second;
    g_cfg.http_webtransport_stream_opens_burst =
      cfg_->http_webtransport_stream_opens_burst;
  g_cfg.watch_files = cfg_->watch_files;
  g_cfg.page_handler = cfg_->page_handler;
  g_cfg.http_page_cache_max_bytes = cfg_->http_page_cache_max_bytes;
#if defined(NPRPC_HTTP_ENABLED) || defined(NPRPC_HTTP3_ENABLED)
  get_page_cache().set_max_memory(g_cfg.http_page_cache_max_bytes);
#endif
  g_cfg.quic_cert_file = cfg_->quic_cert_file;
  g_cfg.quic_key_file = cfg_->quic_key_file;
  g_cfg.quic_client_ca_file = cfg_->quic_client_ca_file;
  g_cfg.quic_max_connections = cfg_->quic_max_connections;
  g_cfg.quic_max_connections_per_ip = cfg_->quic_max_connections_per_ip;
  g_cfg.quic_new_connections_per_ip_per_second = cfg_->quic_new_connections_per_ip_per_second;
#ifdef NPRPC_QUIC_ENABLED
  // A certificate trusted for outbound TLS is trusted for outbound QUIC too.
  if (cfg_->quic_client_tls.ca_file.empty())
    cfg_->quic_client_tls.ca_file = cfg_->ssl_client_self_signed_cert_path;
  set_quic_client_tls(cfg_->quic_client_tls);
  set_quic_client_server_name(cfg_->quic_client_server_name);
  if (cfg_->quic_port != 0) validate_quic_server_tls();
#else
  if (!cfg_->quic_client_tls.ca_file.empty() || !cfg_->quic_client_tls.certificate_file.empty() || !cfg_->quic_client_tls.private_key_file.empty() || !cfg_->quic_client_ca_file.empty() || !cfg_->quic_client_server_name.empty())
    throw Exception("QUIC TLS configuration requires QUIC support");
#endif
  g_cfg.shm_egress_channel  = cfg_->shm_egress_channel;
  g_cfg.shm_ingress_channel = cfg_->shm_ingress_channel;
  g_cfg.shm_ring_buffer_size = cfg_->shm_ring_buffer_size;
  g_cfg.shm_max_message_size = cfg_->shm_max_message_size;

  impl::g_rpc = new impl::RpcImpl();
  try {
    if (cfg_->telemetry_enabled)
      static_cast<impl::RpcImpl*>(impl::g_rpc)->start_telemetry(cfg_->telemetry_min_interval_ms,
                                                             cfg_->telemetry_router_stats_file);
  } catch (...) {
    impl::g_rpc->destroy();
    throw;
  }
  return impl::g_rpc;
}

} // namespace nprpc

namespace nprpc::impl {

} // namespace nprpc::impl

namespace nprpc {
NPRPC_API void Rpc::configure_quic_client_server_name(std::string name)
{
#ifdef NPRPC_QUIC_ENABLED
  impl::set_quic_client_server_name(std::move(name));
#else
  throw Exception("QUIC TLS configuration requires QUIC support");
#endif
}
} // namespace nprpc

namespace nprpc::impl {

void RpcImpl::configure_quic_client_tls(const QuicClientTlsConfig& config)
{
#ifdef NPRPC_QUIC_ENABLED
  set_quic_client_tls(config);
#else
  throw Exception("QUIC TLS configuration requires QUIC support");
#endif
}

Poa* RpcImpl::create_poa_impl(uint32_t objects_max,
                              PoaPolicy::Lifespan lifespan,
                              PoaPolicy::ObjectIdPolicy object_id_policy,
                              DispatchExecutor dispatch_executor,
                              PoaPolicy::TransportAffinity transport_affinity)
{
  std::lock_guard<std::mutex> lk(poas_mut_);

  auto it =
      std::find(std::begin(poas_created_), std::end(poas_created_), false);
  if (it == std::end(poas_created_))
    throw std::runtime_error("Maximum number of POAs reached");

  auto index = std::distance(std::begin(poas_created_), it);
  auto poa = std::make_shared<PoaImpl>(objects_max,
                                       static_cast<uint16_t>(index),
                                       lifespan,
                                       object_id_policy,
                                       dispatch_executor,
                                       transport_affinity);
  poas_[index] = poa;
  (*it) = true; // Mark this POA as created

  return poa.get();
}

void RpcImpl::start_thread_pool(size_t thread_count) noexcept
{
  pool_ = std::make_unique<boost::asio::thread_pool>(thread_count);
  for (size_t i = 0; i < thread_count; ++i) {
    boost::asio::post(*pool_, [this, i] { 
      nprpc::impl::set_thread_name("rpc_worker_" + std::to_string(i));
      ioc_.run();
    });
  }
}

void RpcImpl::run()
{
  ioc_.run();
}

#ifdef NPRPC_TCP_ENABLED
extern void init_socket(boost::asio::io_context& ioc);
#endif
#ifdef NPRPC_HTTP_ENABLED
extern void init_http_server(boost::asio::io_context& ioc);
#endif
extern void init_shared_memory_listener(boost::asio::io_context& ioc);

NPRPC_API Config g_cfg;
NPRPC_API RpcImpl* g_rpc;

// Forward declarations for cleanup
void stop_shared_memory_listener();
#ifdef NPRPC_TCP_ENABLED
void stop_socket_listener();
#endif
#ifdef NPRPC_HTTP_ENABLED
void stop_http_server();
#endif
#if defined(NPRPC_HTTP_ENABLED) || defined(NPRPC_HTTP3_ENABLED)
void stop_file_watcher();
#endif
#ifdef NPRPC_HTTP3_ENABLED
void stop_http3_server();
#endif

#ifdef NPRPC_HTTP3_ENABLED
bool reload_http3_certificates();
#endif
#ifdef NPRPC_QUIC_ENABLED
bool reload_quic_certificates();
#endif

//==============================================================================
// Certificate reload
//==============================================================================

namespace {

// Polls the certificate/key files and calls nprpc::reload_certificates() when
// either changes.  Only created when cert_watch_interval_sec is non-zero.
class CertificateWatcher : public std::enable_shared_from_this<CertificateWatcher>
{
public:
  CertificateWatcher(boost::asio::io_context& ioc, std::chrono::seconds interval)
      : timer_(ioc), interval_(interval)
  {
  }

  void start()
  {
    stamp_ = current_stamp();
    schedule();
  }

  void stop()
  {
    stopped_ = true;
    timer_.cancel();
  }

private:
  // mtime + size of both files. Size is included because a same-second
  // rewrite of a PEM almost always changes its length.
  using Stamp = std::array<std::pair<std::int64_t, std::uintmax_t>, 2>;

  static Stamp current_stamp()
  {
    Stamp stamp{};
    const std::string* files[2] = {&g_cfg.http_cert_file, &g_cfg.http_key_file};
    for (size_t i = 0; i < 2; ++i) {
      std::error_code ec;
      const auto t = std::filesystem::last_write_time(*files[i], ec);
      if (ec)
        continue; // missing mid-renewal: leave zeroed, retry next tick
      stamp[i] = {t.time_since_epoch().count(),
                  std::filesystem::file_size(*files[i], ec)};
      if (ec)
        stamp[i].second = 0;
    }
    return stamp;
  }

  void schedule()
  {
    timer_.expires_after(interval_);
    timer_.async_wait(
        [self = shared_from_this()](const boost::system::error_code& ec) {
          if (ec || self->stopped_)
            return;
          self->tick();
        });
  }

  void tick()
  {
    const auto now = current_stamp();
    if (now != stamp_ && now != Stamp{}) {
      stamp_ = now;
      NPRPC_LOG_INFO("[cert] certificate files changed on disk, reloading");
      nprpc::reload_certificates();
    }
    schedule();
  }

  boost::asio::steady_timer timer_;
  std::chrono::seconds interval_;
  Stamp stamp_{};
  bool stopped_ = false;
};

std::shared_ptr<CertificateWatcher> g_cert_watcher;

} // namespace

void start_certificate_watcher(boost::asio::io_context& ioc)
{
  if (g_cfg.cert_watch_interval_sec == 0)
    return;
  if (g_cfg.http_cert_file.empty() || g_cfg.http_key_file.empty())
    return;

  g_cert_watcher = std::make_shared<CertificateWatcher>(
      ioc, std::chrono::seconds(g_cfg.cert_watch_interval_sec));
  g_cert_watcher->start();

  NPRPC_LOG_INFO("[cert] watching '{}' every {}s", g_cfg.http_cert_file,
                 g_cfg.cert_watch_interval_sec);
}

void stop_certificate_watcher()
{
  if (g_cert_watcher) {
    g_cert_watcher->stop();
    g_cert_watcher.reset();
  }
}

} // namespace nprpc::impl

namespace nprpc {

bool reload_certificates()
{
  bool ok = true;

#ifdef NPRPC_SSL_ENABLED
  if (impl::g_cfg.http_ssl_enabled) {
    try {
      impl::reload_server_ssl_context();
      NPRPC_LOG_INFO("[cert] HTTP/1.1 + WebSocket reloaded from '{}'",
                     impl::g_cfg.http_cert_file);
    } catch (const std::exception& e) {
      // Keep serving the certificate we already have: a truncated or
      // half-written renewal must not take TLS down.
      NPRPC_LOG_ERROR("[cert] HTTP/1.1 reload failed, keeping the previous "
                      "certificate: {}",
                      e.what());
      ok = false;
    }
  }
#endif

#ifdef NPRPC_HTTP3_ENABLED
  if (!impl::reload_http3_certificates()) {
    NPRPC_LOG_ERROR("[cert] HTTP/3 reload failed");
    ok = false;
  }
#endif

#ifdef NPRPC_QUIC_ENABLED
  if (!impl::reload_quic_certificates()) {
    NPRPC_LOG_ERROR("[cert] QUIC reload failed");
    ok = false;
  }
#endif

  return ok;
}

void invalidate_page_cache(std::string_view target)
{
#if defined(NPRPC_HTTP_ENABLED) || defined(NPRPC_HTTP3_ENABLED)
  impl::get_page_cache().invalidate(target);
#else
  (void)target;
#endif
}

void invalidate_page_cache_prefix(std::string_view prefix)
{
#if defined(NPRPC_HTTP_ENABLED) || defined(NPRPC_HTTP3_ENABLED)
  impl::get_page_cache().invalidate_prefix(prefix);
#else
  (void)prefix;
#endif
}

void clear_page_cache()
{
#if defined(NPRPC_HTTP_ENABLED) || defined(NPRPC_HTTP3_ENABLED)
  impl::get_page_cache().clear();
#endif
}

} // namespace nprpc

namespace nprpc::impl {

void RpcImpl::destroy()
{
  ioc_.stop();

  stop_certificate_watcher();

  // Stop all listeners first
#ifdef NPRPC_TCP_ENABLED
  stop_socket_listener();
#endif
#ifdef NPRPC_HTTP_ENABLED
  stop_http_server();
#endif
  stop_shared_memory_listener();
#if defined(NPRPC_HTTP_ENABLED) || defined(NPRPC_HTTP3_ENABLED)
  stop_file_watcher();
#endif
#ifdef NPRPC_QUIC_ENABLED
  stop_quic_listener();
#endif
#ifdef NPRPC_HTTP3_ENABLED
  stop_http3_server();
#endif

  // Shutdown and clear open sessions to release their async operations
  // Move sessions out of the locked section to avoid deadlock:
  // destructor -> close() -> close_session() -> lock connections_mut_
  std::vector<std::shared_ptr<Session>> sessions_to_destroy;
  {
    std::shared_lock<std::shared_mutex> lk(connections_mut_);
    for (auto& session : opened_sessions_) {
      session->shutdown();
    }
    sessions_to_destroy = std::move(opened_sessions_);
  }
  // Now destroy sessions outside the lock
  sessions_to_destroy.clear();

#ifdef NPRPC_QUIC_ENABLED
  stop_quic_client();
#endif

  // Drain any handlers posted by session shutdown (e.g. cancellation
  // completions). ioc_ was stopped above, so restart it to allow poll() to run.
  ioc_.restart();
  ioc_.poll();

  // Again: the restart above also restarts any worker that was still inside
  // a handler when the first stop() came, and then join() waits for it
  // forever — which is what a session torn down after its peer process died
  // tends to cause.
  ioc_.stop();

  if (pool_) {
    pool_->join();
  }

  if (stream_pool_) {
    stream_pool_->join();
  }

  g_telemetry_enabled.store(false, std::memory_order_relaxed);
  delete this;
  g_rpc = nullptr;
}

void RpcImpl::destroy_poa(Poa* poa)
{
  if (!poa)
    return;

  std::lock_guard<std::mutex> lk(poas_mut_);

  auto idx = poa->get_index();
  if (idx >= poas_.size()) {
    throw std::out_of_range("Poa index out of range");
  }

  poas_[idx].reset();
  poas_created_[idx] = false;
}

void RpcImpl::add_to_host_json(std::string_view name,
                               const ObjectId& object_id)
{
  if (name.empty()) {
    throw Exception("Host JSON object name cannot be empty");
  }

  std::lock_guard<std::mutex> lk{host_json_mut_};
  if (auto it = std::find_if(host_json_objects_.begin(), host_json_objects_.end(),
                             [name](const auto& entry) {
                               return entry.first == name;
                             });
      it != host_json_objects_.end()) {
    it->second = object_id;
    return;
  }

  host_json_objects_.emplace_back(std::string(name), object_id);
}

void RpcImpl::clear_host_json()
{
  std::lock_guard<std::mutex> lk{host_json_mut_};
  host_json_objects_.clear();
}

std::string RpcImpl::produce_host_json(std::string_view output_path)
{
  namespace fs = std::filesystem;

  fs::path path;

  if (output_path.empty()) {
    if (g_cfg.http_root_dir.empty()) {
      throw Exception(
          "produce_host_json requires RpcBuilderHttp::root_dir(...) or an explicit output path");
    }
    path = fs::path(g_cfg.http_root_dir) / "host.json";
  } else {
    path = fs::path(output_path);
  }

  std::vector<std::pair<std::string, ObjectId>> entries;
  {
    std::lock_guard<std::mutex> lk{host_json_mut_};
    entries = host_json_objects_;
  }

  std::ostringstream os;
  os << "{\n";
  os << "\t\"secured\": "
     << ((!g_cfg.http_cert_file.empty() && !g_cfg.http_key_file.empty()) ? "true"
                                                                        : "false")
     << ",\n";
  os << "\t\"webtransport\": " << (g_cfg.http3_enabled ? "true" : "false")
     << ",\n";
  os << "\t\"objects\": {";

  for (std::size_t i = 0; i < entries.size(); ++i) {
    os << "\n\t\t\"" << escape_json_string(entries[i].first) << "\": ";
    os << serialize_host_object(entries[i].second);
    if (i + 1 != entries.size()) {
      os << ',';
    }
  }

  if (!entries.empty()) {
    os << '\n';
  }

  os << "\t}\n";
  os << "}\n";

  if (const auto parent = path.parent_path(); !parent.empty()) {
    fs::create_directories(parent);
  }

  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out) {
    throw Exception("Failed to open host json output file: " + path.string());
  }
  out << os.str();
  if (!out) {
    throw Exception("Failed to write host json output file: " + path.string());
  }

  return path.string();
}

NPRPC_API std::shared_ptr<Session>
RpcImpl::get_session(const EndPoint& endpoint)
{
  auto session = get_session_impl(endpoint);
  if (!session) throw nprpc::ExceptionCommFailure(nprpc::CommFailureReason::ConnectionFailed,
                                     session.error().message.data());
  return std::move(*session);
}

NPRPC_API Result<std::shared_ptr<Session>>
RpcImpl::get_session_result(const EndPoint& endpoint) noexcept
{
  return capture_result([&] { return get_session_impl(endpoint); }, ErrorCode::connection_failure);
}

Result<std::shared_ptr<Session>>
RpcImpl::get_session_impl(const EndPoint& endpoint)
{
  {
    // Fast path: check if session already exists for this endpoint
    std::shared_lock lk(connections_mut_);
    if (auto it = std::find_if(opened_sessions_.begin(), opened_sessions_.end(),
                              [&endpoint](auto const& ptr) {
                                return ptr->remote_endpoint() == endpoint;
                              });
        it != opened_sessions_.end()) {
      return (*it);
    }
  }

  std::unique_lock session_creation_lock(session_creation_mutex_);

  {
    // Check again if session was created while waiting for the lock
    std::shared_lock lk(connections_mut_);
    if (auto it = std::find_if(opened_sessions_.begin(), opened_sessions_.end(),
                              [&endpoint](auto const& ptr) {
                                return ptr->remote_endpoint() == endpoint;
                              });
        it != opened_sessions_.end()) {
      return (*it);
    }
  }

  std::shared_ptr<Session> con;
  switch (endpoint.type()) {
  case EndPointType::TcpPrivate:
    return std::unexpected(Error(ErrorCode::connection_failure,
        "nprpc::impl::RpcImpl::get_session: Cannot create Ephemeral TCP connection"));
  case EndPointType::Tcp:
#ifdef NPRPC_TCP_ENABLED
#if defined(__linux__)
    if (g_cfg.use_uring_tcp) {
      con = make_uring_client_connection(endpoint, ioc_.get_executor());
      break;
    }
#endif
    {
      auto sc = std::make_shared<SocketConnection>(
          endpoint,
          boost::asio::ip::tcp::socket(boost::asio::make_strand(ioc_)));
      sc->bind_self(sc);
      sc->start();
      con = std::move(sc);
    }
    break;
#else
    return std::unexpected(Error(ErrorCode::unsupported_transport,
        "nprpc::impl::RpcImpl::get_session: TCP transport was not compiled in"));
#endif
  case EndPointType::WebSocket:
#ifdef NPRPC_WEBSOCKET_ENABLED
    con = make_client_plain_websocket_session(endpoint, ioc_);
    break;
#else
    return std::unexpected(Error(ErrorCode::unsupported_transport,
        "nprpc::impl::RpcImpl::get_session: WebSocket transport was not compiled in"));
#endif
  case EndPointType::SecuredWebSocket:
#if defined(NPRPC_WEBSOCKET_ENABLED) && defined(NPRPC_SSL_ENABLED)
    con = make_client_ssl_websocket_session(endpoint, ioc_);
    break;
#else
    return std::unexpected(Error(ErrorCode::unsupported_transport,
        "nprpc::impl::RpcImpl::get_session: WSS was not compiled in"));
#endif
  case EndPointType::SharedMemory:
    {
      auto smc = std::make_shared<SharedMemoryConnection>(endpoint, ioc_);
      smc->bind_self(smc);
      con = std::move(smc);
    }
    break;
   case EndPointType::Quic:
#ifdef NPRPC_QUIC_ENABLED
    con = make_quic_client_session(endpoint, ioc_);
    break;
#else
    return std::unexpected(Error(ErrorCode::unsupported_transport,
        "nprpc::impl::RpcImpl::get_session: QUIC transport was not compiled in"));
#endif
   default: {
     char message[128];
     std::snprintf(message, sizeof(message),
         "nprpc::impl::RpcImpl::get_session: Unknown endpoint type: %d",
         static_cast<int>(endpoint.type()));
     return std::unexpected(Error(ErrorCode::unsupported_transport, message));
   }
  }

  add_connection(con);

  return con;
}

NPRPC_API void RpcImpl::call(const EndPoint& endpoint,
                             flat_buffer& buffer,
                             uint32_t timeout_ms)
{
  get_session(endpoint)->send_receive(buffer, timeout_ms);
}

Result<void> RpcImpl::call_result(const EndPoint& endpoint, flat_buffer& buffer,
                                  uint32_t timeout_ms) noexcept
{
  auto session = get_session_result(endpoint);
  if (!session) return std::unexpected(session.error());
  return (*session)->send_receive_result(buffer, timeout_ms);
}

Result<void> RpcImpl::call_async_result(const EndPoint& endpoint, flat_buffer&& buffer,
                                        Session::ResultHandler handler, uint32_t timeout_ms) noexcept
{
  if (!handler)
    return std::unexpected(Error(ErrorCode::invalid_argument, "Missing RPC completion handler"));
  auto session = get_session_result(endpoint);
  if (!session) return std::unexpected(session.error());
  return (*session)->send_receive_async_result(std::move(buffer), std::move(handler), timeout_ms);
}

// Free function wrapper for external callers (e.g., Swift bridge)
NPRPC_API void rpc_call(const EndPoint& endpoint,
                        flat_buffer& buffer,
                        uint32_t timeout_ms)
{
  g_rpc->call(endpoint, buffer, timeout_ms);
}

// Free function wrapper for async calls with callback (e.g., Swift bridge)
NPRPC_API void rpc_call_async(
    const EndPoint& endpoint,
    flat_buffer&& buffer,
    std::function<void(const boost::system::error_code&, flat_buffer&)>&& completion_handler,
    uint32_t timeout_ms)
{
  g_rpc->call_async(endpoint, std::move(buffer), std::make_optional(std::move(completion_handler)), timeout_ms);
}

// Free function wrapper for async fire-and-forget (no callback, for streaming init)
NPRPC_API void rpc_call_async_no_reply(
    const EndPoint& endpoint,
    flat_buffer&& buffer,
    uint32_t timeout_ms)
{
  g_rpc->call_async(endpoint, std::move(buffer), std::nullopt, timeout_ms);
}

// Free function wrapper for get_session (e.g., Swift bridge for streaming)
NPRPC_API std::shared_ptr<Session> get_session_for_endpoint(const EndPoint& endpoint)
{
  return g_rpc->get_session(endpoint);
}

NPRPC_API void RpcImpl::send_unreliable(const EndPoint& endpoint,
                                        flat_buffer&& buffer)
{
  get_session(endpoint)->send_datagram(std::move(buffer));
}

NPRPC_API void RpcImpl::call_async(
    const EndPoint& endpoint,
    flat_buffer&& buffer,
    std::optional<std::function<void(const boost::system::error_code&,
                                     flat_buffer&)>>&& completion_handler,
    uint32_t timeout_ms)
{
  get_session(endpoint)->send_receive_async(
      std::move(buffer), std::move(completion_handler), timeout_ms);
}

NPRPC_API bool RpcImpl::prepare_zero_copy_buffer(SessionContext& ctx,
                                                 flat_buffer& buffer,
                                                 size_t max_size)
{
  if (!is_shared_memory(ctx.remote_endpoint))
    return false;

  // The ring requires the exact final wire size to be claimed up-front.
  // Callers (npidl-generated stubs) must measure the payload first via
  // nprpc::flat::detail::grow_size walks, then pass that size here.
  SharedMemoryChannel* channel = ctx.shm_channel;
  if (!channel) {
    // Client-side: session context should carry the channel (set by
    // SharedMemoryConnection).  Fall back to looking up the connection.
    try {
      auto session = get_session(ctx.remote_endpoint);
      auto* shm_conn = dynamic_cast<SharedMemoryConnection*>(session.get());
      if (!shm_conn)
        return false;
      channel = shm_conn->channel();
    } catch (const std::exception& e) {
      NPRPC_LOG_ERROR("prepare_zero_copy_buffer: {}", e.what());
      return false;
    }
  }

  if (!channel)
    return false;

  auto reservation = channel->reserve_write(max_size);
  if (!reservation)
    return false;

  buffer.set_view(reservation.data, 0, reservation.max_size,
                  &ctx.remote_endpoint, reservation.slot_idx, true,
                  channel);
  return true;
}

NPRPC_API void abort_zero_copy_reservation(void* channel, uint64_t slot_idx)
{
  if (!channel)
    return;
  auto* ch = static_cast<SharedMemoryChannel*>(channel);
  LockFreeRingBuffer::WriteReservation rsv;
  rsv.data = nullptr;
  rsv.max_size = 0;
  rsv.slot_idx = slot_idx;
  rsv.valid = true;
  ch->abort_write(rsv);
}

// Helper function called from flat_buffer::grow() when view mode buffer needs
// to expand.  Preferred path is measure-then-reserve so this is rarely hit;
// if it does fire, reallocate_in_view_mode has already aborted the old slot.
NPRPC_API bool prepare_zero_copy_buffer_grow(const EndPoint& endpoint,
                                             flat_buffer& buffer,
                                             size_t new_size,
                                             const void* existing_data,
                                             size_t existing_size)
{
  if (!RpcImpl::is_shared_memory(endpoint) || !g_rpc)
    return false;

  // Prefer a long-lived SessionContext so the EndPoint* stored in the
  // flat_buffer view remains valid for the lifetime of the reservation.
  // get_context() is only valid during servant dispatch — do not call it
  // unconditionally (client-side grow has no thread-local context).
  SessionContext* ctx = nullptr;
  try {
    auto& thr_ctx = get_context();
    if (thr_ctx.shm_channel && thr_ctx.remote_endpoint == endpoint)
      ctx = &thr_ctx;
  } catch (const nprpc::Exception&) {
    // No thread-local session context (e.g. client proxy path).
  }
  if (!ctx) {
    try {
      auto session = g_rpc->get_session(endpoint);
      if (session)
        ctx = &session->ctx();
    } catch (...) {
      return false;
    }
  }
  if (!ctx)
    return false;

  if (!g_rpc->prepare_zero_copy_buffer(*ctx, buffer, new_size))
    return false;

  if (existing_size > 0 && existing_data) {
    std::memcpy(buffer.data_ptr(), existing_data, existing_size);
    buffer.commit(existing_size);
  }
  return true;
}

NPRPC_API std::optional<ObjectGuard> RpcImpl::get_object(poa_idx_t poa_idx,
                                                         oid_t object_id)
{
  auto poa = g_rpc->get_poa(poa_idx);
  if (!poa)
    return std::nullopt;
  return (*poa)->get_object(object_id);
}

bool RpcImpl::has_session(const EndPoint& endpoint) const noexcept
{
  std::shared_lock<std::shared_mutex> lk(connections_mut_);
  return std::find_if(opened_sessions_.begin(), opened_sessions_.end(),
                      [endpoint](auto const& ptr) {
                        return ptr->remote_endpoint() == endpoint;
                      }) != opened_sessions_.end();
}

NPRPC_API SessionContext* RpcImpl::get_object_session_context(Object* obj)
{
  if (!obj)
    return nullptr;

  // We need to find the session context based on the endpoint
  auto session = g_rpc->get_session(obj->get_endpoint());
  if (session) {
    return &session->ctx();
  }

  return nullptr;
}

bool RpcImpl::close_session(Session* session)
{
  std::unique_lock<std::shared_mutex> lk(connections_mut_);
  // This session itself first: a connection that dropped and was already
  // replaced must not take its replacement to the same endpoint with it.
  // Then, as before, any to its endpoint.
  auto it = std::find_if(opened_sessions_.begin(), opened_sessions_.end(),
                         [session](auto const& ptr) { return ptr.get() == session; });
  if (it == opened_sessions_.end())
    it = std::find_if(opened_sessions_.begin(), opened_sessions_.end(),
                      [session](auto const& ptr) {
                        return ptr->remote_endpoint() == session->remote_endpoint();
                      });
  if (it != opened_sessions_.end()) {
    opened_sessions_.erase(it);
  } else {
    NPRPC_LOG_WARN("Error: session not found");
    return false;
  }
  return true;
}

ObjectPtr<common::Nameserver>
RpcImpl::get_nameserver(std::string_view nameserver_ip)
{
  auto ip = std::string(nameserver_ip);
  ObjectPtr<common::Nameserver> obj(new common::Nameserver(0));
  detail::ObjectId& oid = obj->get_data();

  oid.object_id = 0ull;
  oid.poa_idx = 0;
  oid.flags = static_cast<nprpc::oflags_t>(detail::ObjectFlag::Persistent);
  oid.origin.fill(0);
  oid.class_id = common::INameserver_Servant::_get_class();
  oid.urls.clear();
#ifdef NPRPC_TCP_ENABLED
  oid.urls += "tcp://" + ip + ":15000;";
#endif
#ifdef NPRPC_WEBSOCKET_ENABLED
  oid.urls += "ws://" + ip + ":15001;";
#endif
  if (oid.urls.empty()) {
    throw nprpc::Exception(
        "get_nameserver: no compiled-in transport can reach the nameserver");
  }

  [[maybe_unused]] bool res = obj->select_endpoint();
  assert(res && "Nameserver must have a valid endpoint");

  return obj;
}

RpcImpl::RpcImpl()
    : work_guard_(boost::asio::make_work_guard(ioc_))
{
  stream_pool_ = std::make_unique<boost::asio::thread_pool>(default_stream_pool_size());
  poas_created_.fill(false);

#if defined(NPRPC_HTTP_ENABLED) || defined(NPRPC_HTTP3_ENABLED)
  if (g_cfg.watch_files && !g_cfg.http_root_dir.empty()) {
    extern void start_file_watcher(const std::filesystem::path&);
    start_file_watcher(g_cfg.http_root_dir);
  }
#endif // NPRPC_HTTP_ENABLED || NPRPC_HTTP3_ENABLED

#ifdef NPRPC_TCP_ENABLED
  init_socket(ioc_);
#endif
#ifdef NPRPC_HTTP_ENABLED
  init_http_server(ioc_);
#endif
  init_shared_memory_listener(ioc_);
#ifdef NPRPC_QUIC_ENABLED
  init_quic(ioc_);
#endif
#ifdef NPRPC_HTTP3_ENABLED
  extern void init_http3_server(boost::asio::io_context & ioc);
  init_http3_server(ioc_);
#endif

  extern void start_certificate_watcher(boost::asio::io_context & ioc);
  start_certificate_watcher(ioc_);
}

void ReferenceListImpl::add_ref(ObjectServant* obj)
{
  // Check if we've exceeded the maximum references per session
  if (refs_.size() >= max_references_per_session) {
    NPRPC_LOG_ERROR("Maximum references per session exceeded ({}), "
                    "rejecting AddReference "
                    "for: {}",
                    max_references_per_session, obj->get_class());
    return;
  }

  if (auto it = std::find_if(begin(refs_), end(refs_),
                             [obj](auto& pair) { return pair.second == obj; });
      it != end(refs_)) {
    NPRPC_LOG_ERROR("duplicate reference: {}", obj->get_class());
    return;
  }

  refs_.push_back({{obj->poa_index(), obj->oid()}, obj});
  obj->add_ref();
}

bool ReferenceListImpl::remove_ref(poa_idx_t poa_idx, oid_t oid)
{
  if (auto it = std::find_if(begin(refs_), end(refs_),
                             [poa_idx, oid](auto& pair) {
                               return pair.first.poa_idx == poa_idx &&
                                      pair.first.object_id == oid;
                             });
      it != end(refs_)) {
    auto ptr = (*it).second;
    refs_.erase(it);
    ptr->release();
    return true;
  }
  return false;
}

ReferenceListImpl::~ReferenceListImpl()
{
  for (auto& ref : refs_)
    ref.second->release();
}

NPRPC_API Object* create_object_from_flat(detail::flat::ObjectId_Direct direct,
                                          EndPoint remote_endpoint)
{
  if (direct.object_id() == invalid_object_id)
    return nullptr;

  auto obj = std::unique_ptr<Object>(new Object());
  obj->local_ref_cnt_ = 1;

  auto& oid = obj->get_data();
  oid = nprpc::detail::helpers::ObjectId::from_flat(direct);

  if (direct.flags() &
      static_cast<nprpc::oflags_t>(detail::ObjectFlag::Ephemeral)) {
    // should always use existing session
    oid.urls = remote_endpoint.to_string();
    obj->endpoint_ = remote_endpoint;
  } else {
    if (!obj->select_endpoint(remote_endpoint)) {
      // Something is malformed, we cannot select an endpoint
      throw nprpc::Exception(
          "Cannot select endpoint for object: " + std::string(oid.class_id) +
          ", available endpoints: " + obj->urls());
    }
  }

  return obj.release();
}

NPRPC_API void fill_guid(std::array<std::uint8_t, 16>& guid) noexcept
{
  auto& g = impl::g_cfg.uuid;
  std::copy(g.begin(), g.end(), guid.begin());
}

std::optional<ObjectGuard> PoaImpl::get_object(oid_t oid) noexcept
{
  if (auto* user = std::get_if<UserObjects>(&id_to_ptr_)) {
    if (oid >= max_objects_)
      return std::nullopt;
    auto* obj = user->slots[oid].load(std::memory_order_acquire);
    if (obj)
      return ObjectGuard(obj);
    return std::nullopt;
  }

  auto& sys = std::get<SystemObjects>(id_to_ptr_);
  if (auto obj = sys.get(oid))
    return ObjectGuard(obj);

  return std::nullopt;
}

ObjectId PoaImpl::finalize_activation(ObjectServant* obj,
                                      oid_t object_id,
                                      ObjectActivationFlags activation_flags,
                                      SessionContext* ctx)
{
  ObjectId result;
  auto& oid = result.get_data();

  obj->poa_ = shared_from_this();
  obj->object_id_ = object_id;
  obj->activation_time_ = std::chrono::system_clock::now();

  oid.object_id = object_id;
  oid.poa_idx = get_index();
  oid.flags = 0;
  if (pl_lifespan_ == PoaPolicy::Lifespan::Persistent)
    oid.flags |= static_cast<oflags_t>(detail::ObjectFlag::Persistent);
  fill_guid(oid.origin);
  oid.class_id = obj->get_class();

  using namespace std::string_literals;
  const std::string default_url =
      g_cfg.hostname.empty() ? "127.0.0.1"s : g_cfg.hostname;

  bool tcp_enabled = (activation_flags & ObjectActivationFlags::tcp);
  bool wt_enabled  = (activation_flags & ObjectActivationFlags::wt);
  bool http_enabled = (activation_flags & ObjectActivationFlags::http);
  bool https_enabled = (activation_flags & ObjectActivationFlags::https);
  bool ws_enabled = (activation_flags & ObjectActivationFlags::ws);
  bool wss_enabled = (activation_flags & ObjectActivationFlags::wss);
  bool web_enabled = http_enabled || https_enabled || ws_enabled || wss_enabled || wt_enabled;

#ifndef NPRPC_TCP_ENABLED
  if (tcp_enabled)
    throw std::runtime_error(
        "TCP is enabled for object activation, but NPRPC was built with NPRPC_ENABLE_TCP=OFF");
#endif
#ifndef NPRPC_HTTP_ENABLED
  if (http_enabled || https_enabled)
    throw std::runtime_error(
        "HTTP is enabled for object activation, but NPRPC was built with NPRPC_ENABLE_HTTP=OFF");
#endif
#ifndef NPRPC_WEBSOCKET_ENABLED
  if (ws_enabled || wss_enabled)
    throw std::runtime_error(
        "WebSocket is enabled for object activation, but NPRPC was built with NPRPC_ENABLE_WEBSOCKET=OFF");
#endif
#ifndef NPRPC_SSL_ENABLED
  if (https_enabled || wss_enabled)
    throw std::runtime_error(
        "TLS is enabled for object activation, but NPRPC was built with NPRPC_ENABLE_SSL=OFF");
#endif

  if (web_enabled && g_cfg.listen_http_port == 0) {
    throw std::runtime_error(
        "Web transport is enabled for object activation, but no HTTP port is configured.");
  }

  if (wt_enabled) {
#ifndef NPRPC_HTTP3_ENABLED
    throw std::runtime_error(
        "WebTransport is enabled for object activation, but HTTP/3 support is not compiled in.");
#endif
    if (!g_cfg.http3_enabled) {
      throw std::runtime_error(
          "WebTransport is enabled for object activation, but HTTP/3 is not enabled.");
    }
  }

  if (wss_enabled && g_cfg.hostname.empty()) {
    throw std::runtime_error("WebSocket Secure (WSS) requires a hostname");
  }

  if (https_enabled && g_cfg.hostname.empty()) {
    throw std::runtime_error("HTTPS requires a hostname");
  }

  if (tcp_enabled && g_cfg.listen_tcp_port != 0) {
    oid.urls += (std::string(tcp_prefix) + default_url + ":" +
                 std::to_string(g_cfg.listen_tcp_port)) +
                ';';
  }

  if (web_enabled && g_cfg.listen_http_port != 0) {
    oid.urls += (std::string(web_prefix) + default_url + ":" +
                 std::to_string(g_cfg.listen_http_port)) +
                ';';
    // Set correct object flags
    if (http_enabled) {
      oid.flags |= static_cast<oflags_t>(detail::ObjectFlag::HttpUnsecured);
    }
    if (https_enabled) {
      oid.flags |= static_cast<oflags_t>(detail::ObjectFlag::HttpSecured);
    }
    if (ws_enabled) {
      oid.flags |= static_cast<oflags_t>(detail::ObjectFlag::WebSocketUnsecured);
    }
    if (wss_enabled) {
      oid.flags |= static_cast<oflags_t>(detail::ObjectFlag::WebSocketSecured);
    }
    if (wt_enabled) {
      oid.flags |= static_cast<oflags_t>(detail::ObjectFlag::WebTransport);
    }
  }

  if (activation_flags & ObjectActivationFlags::shm) {
    oid.urls += (std::string(mem_prefix) + g_server_listener_uuid) + ';';
  }

  if ((activation_flags & ObjectActivationFlags::quic) &&
      g_cfg.listen_quic_port != 0) {
    oid.urls += (std::string(quic_prefix) + default_url + ":" +
                 std::to_string(g_cfg.listen_quic_port)) +
                ';';
  }

  // Ensure at least one URL was added (unless session-specific which uses Ephemeral connection)
  if (oid.urls.empty() && !(activation_flags & ObjectActivationFlags::privateSession)) {
    throw std::runtime_error("No transport configured for activation. "
                             "Check that at least one requested transport "
                             "(TCP, WebSocket, etc.) has been configured in RpcBuilder.");
  }

  if (pl_lifespan_ == PoaPolicy::Lifespan::Transient) {
    if (!ctx) {
      throw std::runtime_error("Object created with transient policy "
                               "requires session context for "
                               "activation");
    }
    ctx->ref_list.add_ref(obj);
  }

  if (activation_flags & ObjectActivationFlags::privateSession) {
    obj->session_ctx_ = ctx;
    oid.flags |= static_cast<oflags_t>(detail::ObjectFlag::Ephemeral);
  }

  return result;
}

ObjectId PoaImpl::activate_object(ObjectServant* obj,
                                  ObjectActivationFlags activation_flags,
                                  SessionContext* ctx)
{
  if (std::holds_alternative<UserObjects>(id_to_ptr_)) {
    throw Exception("POA requires user-supplied object IDs; call "
                    "activate_object_with_id");
  }

  auto& sys = std::get<SystemObjects>(id_to_ptr_);
  auto object_id_internal = sys.add(obj);
  if (object_id_internal == invalid_object_id)
    throw Exception("Poa fixed size has been exceeded");

  return finalize_activation(obj, object_id_internal, activation_flags, ctx);
}

ObjectId PoaImpl::activate_object_with_id(oid_t object_id,
                                          ObjectServant* obj,
                                          ObjectActivationFlags activation_flags,
                                          SessionContext* ctx)
{
  auto* user = std::get_if<UserObjects>(&id_to_ptr_);
  if (!user) {
    throw Exception("POA is configured for system-generated object IDs");
  }
  if (object_id >= max_objects_) {
    throw Exception("Object id exceeds max_objects for this POA");
  }

  ObjectServant* expected = nullptr;
  if (!user->slots[object_id].compare_exchange_strong(
          expected, obj, std::memory_order_acq_rel)) {
    throw Exception("Object id already in use");
  }

  try {
    return finalize_activation(obj, object_id, activation_flags, ctx);
  } catch (...) {
    user->slots[object_id].store(nullptr, std::memory_order_release);
    throw;
  }
}

void PoaImpl::deactivate_object(oid_t object_id)
{
  ObjectServant* obj = nullptr;

  if (auto* user = std::get_if<UserObjects>(&id_to_ptr_)) {
    if (object_id < max_objects_) {
      obj = user->slots[object_id].exchange(nullptr, std::memory_order_acq_rel);
    }
  } else {
    auto& sys = std::get<SystemObjects>(id_to_ptr_);
    obj = sys.get(object_id);
    if (obj) {
      sys.remove(object_id);
    }
  }

  if (obj) {
    obj->to_delete_.store(true);
  } else {
    std::cerr << "deactivate_object: object not found. id = " << object_id
              << '\n';
  }
}

void PoaImpl::delete_object(ObjectServant* obj)
{
  if (obj->in_use_cnt_.load(std::memory_order_acquire) == 0) {
    obj->destroy();
  } else {
    std::cerr << "delete_object: object is in use. id = " << obj->oid() << '\n';
    boost::asio::post(impl::g_rpc->ioc(),
                      std::bind(&PoaImpl::delete_object, obj));
  }
}

} // namespace nprpc::impl
