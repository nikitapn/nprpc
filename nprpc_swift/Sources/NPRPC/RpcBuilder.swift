// Copyright (c) 2021-2025, Nikita Pennie <nikitapnn1@gmail.com>
// SPDX-License-Identifier: MIT

// Swift fluent builder for Rpc - matches C++ API pattern

import CNprpc
import CxxStdlib

/// Internal configuration state shared across all builders
class BuildConfig {
    var shmSizes: (ring: Int, message: Int)?
    var telemetryEnabled = false
    var telemetryMinIntervalMs: UInt32 = 250
    var telemetryAllowAnonymous = false
    var telemetryRouterStatsFile = ""
    var logLevel: LogLevel = .warn
    var hostname: String = ""

    // TCP
    var tcpPort: UInt16 = 0

    // HTTP/WebSocket
    var httpPort: UInt16 = 0
    var httpSslEnabled: Bool = false
    var http3Enabled: Bool = false
    var httpCertFile: String = ""
    var httpKeyFile: String = ""
    var httpDhparamsFile: String = ""
    var httpRootDir: String = ""
    var httpAllowedOrigins: [String] = []
    var httpMaxRequestBodySize: UInt = 10_000
    var httpKeepAliveTimeoutSec: UInt32 = 6
    var httpWebSocketCompressionEnabled: Bool = true
    var httpWebSocketMaxMessageSize: UInt = 2 * 1024 * 1024
    var httpWebTransportMaxMessageSize: UInt = 2 * 1024 * 1024
    var httpWebSocketMaxActiveSessionsPerIp: UInt = 0
    var httpWebSocketUpgradesPerIpPerSecond: UInt = 0
    var httpWebSocketUpgradesBurst: UInt = 0
    var httpWebSocketRequestsPerSessionPerSecond: UInt = 0
    var httpWebSocketRequestsBurst: UInt = 0
    var http3WorkerCount: UInt = 4
    var http3IdleTimeoutMs: UInt32 = 30_000
    var httpCompressionEnabled: Bool = false
    var httpCompressionMinSize: UInt = 256
    var httpCacheControlRules: [(pattern: String, value: String)] = []
    var http3MaxActiveConnectionsPerIp: UInt = 0
    var http3MaxNewConnectionsPerIpPerSecond: UInt = 0
    var http3MaxNewConnectionsBurst: UInt = 0
    var httpRpcMaxRequestsPerIpPerSecond: UInt = 0
    var httpRpcMaxRequestsBurst: UInt = 0
    var httpWebTransportConnectsPerIpPerSecond: UInt = 0
    var httpWebTransportConnectsBurst: UInt = 0
    var httpWebTransportRequestsPerSessionPerSecond: UInt = 0
    var httpWebTransportRequestsBurst: UInt = 0
    var httpWebTransportStreamOpensPerSessionPerSecond: UInt = 0
    var httpWebTransportStreamOpensBurst: UInt = 0
    var watchFiles: Bool = false
    var pageHandler: PageHandler? = nil
    var certWatchIntervalSec: UInt32 = 0
    var http3ShmEgressChannel: String = ""
    var http3ShmIngressChannel: String = ""

    // QUIC
    var quicPort: UInt16 = 0
    var quicCertFile: String = ""
    var quicKeyFile: String = ""
    var quicClientCAFile = ""
    var quicTrustedServerCAFile = ""
    var quicClientCertFile = ""
    var quicClientKeyFile = ""
    var quicClientServerName = ""

    // SSL client settings
    var sslClientSelfSignedCertPath: String = ""
    var httpSslClientDisableVerification: Bool = false
}

/// Base protocol for all RPC builders providing common configuration
public protocol RpcBuilderProtocol {
    /// Enable the built-in QUIC telemetry service (requires withQuic).
    @discardableResult
    func enableTelemetry(_ enabled: Bool, minIntervalMs: UInt32) -> Self
    /// Let any QUIC peer holding the reference read telemetry. Without this,
    /// enableTelemetry requires requireClientCertificates.
    @discardableResult
    func allowAnonymousTelemetry(_ allowed: Bool) -> Self
    /// Add npquicrouter's stats file to each telemetry snapshot, so a monitor
    /// can read the router through this server.
    @discardableResult
    func telemetryRouterStatsFile(_ path: String) -> Self

    /// TLS trust and optional identity for outbound QUIC connections.
    @discardableResult
    func quicClientTls(caFile: String, certFile: String, keyFile: String) -> Self

    /// Check every outbound QUIC server's certificate against `name` instead
    /// of the host it was reached at — for self-signed servers listed in
    /// `quicClientTls`'s bundle, whose address their certificate cannot know.
    @discardableResult
    func quicClientServerName(_ name: String) -> Self

    /// Sizes of each ring and largest message for accepted shared-memory connections.
    @discardableResult
    func shmChannelSizes(ringBytes: Int, maxMessageBytes: Int) -> Self

    /// Set log level (uses LogLevel from Generated/nprpc.swift)
    @discardableResult
    func setLogLevel(_ level: LogLevel) -> Self

    /// Set hostname for advertised URLs
    @discardableResult
    func withHostname(_ hostname: String) -> Self

    /// Enable client to accept self-signed server certificates
    @discardableResult
    func enableSslClientSelfSignedCert(_ certPath: String) -> Self

    /// Disable SSL certificate verification for client connections
    @discardableResult
    func disableSslClientVerification() -> Self

    /// Add TCP transport on specified port
    func withTcp(_ port: UInt16) -> RpcBuilderTcp

    /// Add HTTP/WebSocket transport on specified port
    func withHttp(_ port: UInt16) -> RpcBuilderHttp

    /// Add QUIC transport on specified port
    func withQuic(_ port: UInt16) -> RpcBuilderQuic

    /// Build and initialize the Rpc instance
    func build() throws -> Rpc
}

extension RpcBuilderProtocol {
    @discardableResult
    public func quicClientTls(caFile: String) -> Self {
        quicClientTls(caFile: caFile, certFile: "", keyFile: "")
    }

    @discardableResult
    public func enableTelemetry(minIntervalMs: UInt32 = 250) -> Self {
        enableTelemetry(true, minIntervalMs: minIntervalMs)
    }

    @discardableResult
    public func allowAnonymousTelemetry() -> Self {
        allowAnonymousTelemetry(true)
    }

    @discardableResult
    public func enableTelemetry(_ enabled: Bool) -> Self {
        enableTelemetry(enabled, minIntervalMs: 250)
    }
}

/// Internal protocol for accessing configuration (not exposed publicly)
protocol RpcBuilderInternal: RpcBuilderProtocol {
    var config: BuildConfig { get }
}

/// Extension providing default implementations for protocol
extension RpcBuilderInternal {
    @discardableResult
    public func quicClientTls(caFile: String, certFile: String, keyFile: String) -> Self {
        config.quicTrustedServerCAFile = caFile
        config.quicClientCertFile = certFile
        config.quicClientKeyFile = keyFile
        return self
    }

    @discardableResult
    public func quicClientServerName(_ name: String) -> Self {
        config.quicClientServerName = name
        return self
    }

    @discardableResult
    public func enableTelemetry(_ enabled: Bool, minIntervalMs: UInt32) -> Self {
        config.telemetryEnabled = enabled
        config.telemetryMinIntervalMs = minIntervalMs
        return self
    }

    @discardableResult
    public func allowAnonymousTelemetry(_ allowed: Bool) -> Self {
        config.telemetryAllowAnonymous = allowed
        return self
    }

    @discardableResult
    public func telemetryRouterStatsFile(_ path: String) -> Self {
        config.telemetryRouterStatsFile = path
        return self
    }

    @discardableResult
    public func setLogLevel(_ level: LogLevel) -> Self {
        config.logLevel = level
        return self
    }

    @discardableResult
    public func withHostname(_ hostname: String) -> Self {
        config.hostname = hostname
        return self
    }

    @discardableResult
    public func enableSslClientSelfSignedCert(_ certPath: String) -> Self {
        config.sslClientSelfSignedCertPath = certPath
        return self
    }

    @discardableResult
    public func disableSslClientVerification() -> Self {
        config.httpSslClientDisableVerification = true
        return self
    }

    @discardableResult
    public func shmChannelSizes(ringBytes: Int, maxMessageBytes: Int) -> Self {
        config.shmSizes = (ringBytes, maxMessageBytes)
        return self
    }

    public func withTcp(_ port: UInt16) -> RpcBuilderTcp {
        config.tcpPort = port
        return RpcBuilderTcp(config: config)
    }

    public func withHttp(_ port: UInt16) -> RpcBuilderHttp {
        config.httpPort = port
        return RpcBuilderHttp(config: config)
    }

    public func withQuic(_ port: UInt16) -> RpcBuilderQuic {
        config.quicPort = port
        return RpcBuilderQuic(config: config)
    }

    public func build() throws -> Rpc {
        // Build RpcBuildConfig (Swift-visible struct matching nprpc::impl::BuildConfig)
        var cxxConfig = nprpc_swift.RpcBuildConfig()

        // Log level - convert Swift enum to uint32_t matching nprpc::LogLevel order
        // nprpc::LogLevel: off=0, critical=1, error=2, warn=3, info=4, debug=5, trace=6
        cxxConfig.telemetry_enabled = config.telemetryEnabled
        cxxConfig.telemetry_min_interval_ms = config.telemetryMinIntervalMs
        cxxConfig.telemetry_allow_anonymous = config.telemetryAllowAnonymous
        cxxConfig.telemetry_router_stats_file = std.string(config.telemetryRouterStatsFile)
        cxxConfig.log_level = UInt32(config.logLevel.rawValue)

        if let sizes = config.shmSizes {
            guard sizes.ring >= 65536, sizes.message > 0, sizes.message < sizes.ring,
                  sizes.message <= 0x7fff_fffe else {
                throw RuntimeError(message: "Invalid shared-memory channel sizes")
            }
            cxxConfig.shm_ring_bytes = sizes.ring
            cxxConfig.shm_message_bytes = sizes.message
        }

        // Hostname
        cxxConfig.hostname = std.string(config.hostname)

        // Transport ports
        cxxConfig.tcp_port = config.tcpPort
        cxxConfig.http_port = config.httpPort
        cxxConfig.quic_port = config.quicPort

        // HTTP/WebSocket settings
        cxxConfig.http_ssl_enabled = config.httpSslEnabled
        cxxConfig.http3_enabled = config.http3Enabled
        cxxConfig.http_ssl_client_disable_verification = config.httpSslClientDisableVerification
        cxxConfig.http_cert_file = std.string(config.httpCertFile)
        cxxConfig.http_key_file = std.string(config.httpKeyFile)
        cxxConfig.http_dhparams_file = std.string(config.httpDhparamsFile)
        cxxConfig.cert_watch_interval_sec = config.certWatchIntervalSec
        cxxConfig.http_root_dir = std.string(config.httpRootDir)
        cxxConfig.http_allowed_origins = std.string(config.httpAllowedOrigins.joined(separator: "\n"))
        cxxConfig.http_max_request_body_size = numericCast(config.httpMaxRequestBodySize)
        cxxConfig.http_keep_alive_timeout_sec = config.httpKeepAliveTimeoutSec
        cxxConfig.http_websocket_compression_enabled = config.httpWebSocketCompressionEnabled
        cxxConfig.http_websocket_max_message_size = numericCast(config.httpWebSocketMaxMessageSize)
        cxxConfig.http_webtransport_max_message_size = numericCast(config.httpWebTransportMaxMessageSize)
        cxxConfig.http_websocket_max_active_sessions_per_ip = numericCast(config.httpWebSocketMaxActiveSessionsPerIp)
        cxxConfig.http_websocket_upgrades_per_ip_per_second = numericCast(config.httpWebSocketUpgradesPerIpPerSecond)
        cxxConfig.http_websocket_upgrades_burst = numericCast(config.httpWebSocketUpgradesBurst)
        cxxConfig.http_websocket_requests_per_session_per_second = numericCast(config.httpWebSocketRequestsPerSessionPerSecond)
        cxxConfig.http_websocket_requests_burst = numericCast(config.httpWebSocketRequestsBurst)
        cxxConfig.http3_worker_count = numericCast(config.http3WorkerCount)
        cxxConfig.http3_idle_timeout_ms = config.http3IdleTimeoutMs
        cxxConfig.http_compression_enabled = config.httpCompressionEnabled
        cxxConfig.http_compression_min_size = numericCast(config.httpCompressionMinSize)
        cxxConfig.http_cache_control_rules = std.string(
            config.httpCacheControlRules.flatMap { [$0.pattern, $0.value] }.joined(separator: "\n"))
        cxxConfig.http3_max_active_connections_per_ip = numericCast(config.http3MaxActiveConnectionsPerIp)
        cxxConfig.http3_max_new_connections_per_ip_per_second = numericCast(config.http3MaxNewConnectionsPerIpPerSecond)
        cxxConfig.http3_max_new_connections_burst = numericCast(config.http3MaxNewConnectionsBurst)
        cxxConfig.http_rpc_max_requests_per_ip_per_second = numericCast(config.httpRpcMaxRequestsPerIpPerSecond)
        cxxConfig.http_rpc_max_requests_burst = numericCast(config.httpRpcMaxRequestsBurst)
        cxxConfig.http_webtransport_connects_per_ip_per_second = numericCast(config.httpWebTransportConnectsPerIpPerSecond)
        cxxConfig.http_webtransport_connects_burst = numericCast(config.httpWebTransportConnectsBurst)
        cxxConfig.http_webtransport_requests_per_session_per_second = numericCast(config.httpWebTransportRequestsPerSessionPerSecond)
        cxxConfig.http_webtransport_requests_burst = numericCast(config.httpWebTransportRequestsBurst)
        cxxConfig.http_webtransport_stream_opens_per_session_per_second = numericCast(config.httpWebTransportStreamOpensPerSessionPerSecond)
        cxxConfig.http_webtransport_stream_opens_burst = numericCast(config.httpWebTransportStreamOpensBurst)
        cxxConfig.watch_files = config.watchFiles

        // Retained for the life of the process: the C++ server keeps the raw
        // pointer in its global config and calls it until shutdown.
        if let pageHandler = config.pageHandler {
            let box = PageHandlerBox(pageHandler)
            cxxConfig.page_handler = nprpcPageHandlerTrampoline
            cxxConfig.page_handler_ctx =
                UnsafeMutableRawPointer(Unmanaged.passRetained(box).toOpaque())
        }
        cxxConfig.shm_egress_channel  = std.string(config.http3ShmEgressChannel)
        cxxConfig.shm_ingress_channel = std.string(config.http3ShmIngressChannel)

        // QUIC settings
        cxxConfig.quic_cert_file = std.string(config.quicCertFile)
        cxxConfig.quic_key_file = std.string(config.quicKeyFile)
        cxxConfig.quic_client_ca_file = std.string(config.quicClientCAFile)
        cxxConfig.quic_trusted_server_ca_file = std.string(config.quicTrustedServerCAFile)
        cxxConfig.quic_client_cert_file = std.string(config.quicClientCertFile)
        cxxConfig.quic_client_server_name = std.string(config.quicClientServerName)
        cxxConfig.quic_client_key_file = std.string(config.quicClientKeyFile)

        // SSL client settings
        cxxConfig.ssl_client_self_signed_cert_path = std.string(config.sslClientSelfSignedCertPath)

        // Create RpcHandle and initialize with config
        let handle = UnsafeMutablePointer<nprpc_swift.RpcHandle>.allocate(capacity: 1)
        handle.initialize(to: nprpc_swift.RpcHandle())

        guard handle.pointee.initialize(&cxxConfig) else {
            handle.deinitialize(count: 1)
            handle.deallocate()
            throw RuntimeError(message: "Failed to initialize NPRPC runtime")
        }

        return Rpc(handle: handle)
    }
}

/// Root builder - entry point for fluent API
public final class RpcBuilder: RpcBuilderInternal {
    internal let config: BuildConfig

    /// A builder with default settings.
    public init() {
        self.config = BuildConfig()
    }
}

/// TCP-specific builder
public final class RpcBuilderTcp: RpcBuilderInternal {
    internal let config: BuildConfig

    init(config: BuildConfig) {
        self.config = config
    }
}

/// HTTP/WebSocket-specific builder with SSL and page-rendering options
public final class RpcBuilderHttp: RpcBuilderInternal {
    internal let config: BuildConfig

    init(config: BuildConfig) {
        self.config = config
    }

    /// Enable SSL/TLS for HTTP and WebSocket
    @discardableResult
    public func ssl(certFile: String, keyFile: String, dhparamsFile: String = "") -> RpcBuilderHttp {
        config.httpSslEnabled = true
        config.httpCertFile = certFile
        config.httpKeyFile = keyFile
        config.httpDhparamsFile = dhparamsFile
        return self
    }

    /// Poll the certificate and key files and reload them in-process when
    /// either changes on disk, so a certbot renewal is picked up without a
    /// restart.  Zero (the default) disables polling; the certificate can
    /// still be reloaded on demand with `Rpc.reloadCertificates()`, which is
    /// the better fit when certbot can run a deploy hook.
    ///
    /// - Parameter interval: seconds between checks
    @discardableResult
    public func watchCertificates(intervalSeconds interval: UInt32) -> RpcBuilderHttp {
        config.certWatchIntervalSec = interval
        return self
    }

    /// Enable HTTP/3 support
    @discardableResult
    public func enableHttp3() -> RpcBuilderHttp {
        config.http3Enabled = true
        return self
    }

    /// Render pages in this process.
    ///
    /// `handler` is consulted for every GET/HEAD/POST the RPC endpoint did not
    /// claim.  Returning `nil` falls through to static file serving, so assets
    /// keep their zero-copy path.
    ///
    /// ```swift
    /// .withPageHandler { request in
    ///     guard request.path == "/blog" else { return nil }
    ///     let page = Int(request.queryItems["page"] ?? "1") ?? 1
    ///     return PageResponse(html: renderBlog(page))
    /// }
    /// ```
    @discardableResult
    public func withPageHandler(_ handler: @escaping PageHandler) -> RpcBuilderHttp {
        config.pageHandler = handler
        return self
    }

    /// Set HTTP document root directory
    @discardableResult
    public func rootDir(_ path: String) -> RpcBuilderHttp {
        config.httpRootDir = path
        return self
    }

    /// Allow browser cross-origin requests from the provided HTTPS origins.
    @discardableResult
    public func allowOrigins(_ origins: [String]) -> RpcBuilderHttp {
        config.httpAllowedOrigins = origins
        return self
    }

    /// Cap buffered HTTP request bodies before dispatch.
    @discardableResult
    public func maxRequestBodySize(_ bytes: UInt) -> RpcBuilderHttp {
        config.httpMaxRequestBodySize = bytes
        return self
    }

    /// How long an HTTP/1.1 connection may stay idle between requests before
    /// it is closed. Zero turns keep-alive off: every response closes the
    /// connection.
    ///
    /// - Parameter seconds: idle timeout in seconds
    @discardableResult
    public func keepAliveTimeout(seconds: UInt32) -> RpcBuilderHttp {
        config.httpKeepAliveTimeoutSec = seconds
        return self
    }

    /// Enable or disable WebSocket permessage-deflate negotiation.
    @discardableResult
    public func enableWebSocketCompression(_ enabled: Bool = true) -> RpcBuilderHttp {
        config.httpWebSocketCompressionEnabled = enabled
        return self
    }

    /// Cap inbound WebSocket message size.
    @discardableResult
    public func maxWebSocketMessageSize(_ bytes: UInt) -> RpcBuilderHttp {
        config.httpWebSocketMaxMessageSize = bytes
        return self
    }

    /// Cap inbound WebTransport control/native payload size.
    @discardableResult
    public func maxWebTransportMessageSize(_ bytes: UInt) -> RpcBuilderHttp {
        config.httpWebTransportMaxMessageSize = bytes
        return self
    }

    /// Set the number of dedicated HTTP/3 worker sockets/threads.
    /// Pass 0 to auto-size from hardware concurrency; default: 4.
    @discardableResult
    public func http3Workers(_ count: UInt) -> RpcBuilderHttp {
        config.http3WorkerCount = count
        return self
    }

    /// QUIC idle timeout the HTTP/3 server announces (max_idle_timeout): a
    /// connection with nothing sent for the shorter of this and the client's
    /// value is dropped. Zero announces no timeout, so only the client's
    /// applies. Default: 30 s.
    ///
    /// - Parameter milliseconds: idle timeout in milliseconds
    @discardableResult
    public func http3IdleTimeout(milliseconds: UInt32) -> RpcBuilderHttp {
        config.http3IdleTimeoutMs = milliseconds
        return self
    }

    /// Compress HTTP/1.1 and HTTP/3 responses (br/gzip/deflate, per
    /// Accept-Encoding): static text-like files and page-handler responses of
    /// at least `minSize` bytes.
    @discardableResult
    public func compression(_ enabled: Bool = true, minSize: UInt = 256) -> RpcBuilderHttp {
        config.httpCompressionEnabled = enabled
        config.httpCompressionMinSize = minSize
        return self
    }

    /// Send `value` as the Cache-Control of static files whose request path
    /// matches `pattern` (HTTP/1.1 and HTTP/3). First matching rule wins;
    /// unmatched files get `public, max-age=3600`; an empty `value` sends no
    /// Cache-Control. A pattern without "/" matches the file name in any
    /// directory (`*.html`), one with "/" the whole path (`/assets/**`); `*`
    /// stays within a path segment, `**` crosses them, `?` is one character.
    ///
    ///     .cacheControl("/assets/**", "public, max-age=31536000, immutable")
    ///     .cacheControl("*.html", "no-cache")
    @discardableResult
    public func cacheControl(_ pattern: String, _ value: String) -> RpcBuilderHttp {
        config.httpCacheControlRules.append((pattern: pattern, value: value))
        return self
    }

    /// Cap concurrently active WebSocket sessions per client IP.
    @discardableResult
    public func maxWebSocketSessionsPerIp(_ count: UInt) -> RpcBuilderHttp {
        config.httpWebSocketMaxActiveSessionsPerIp = count
        return self
    }

    /// Limit WebSocket upgrade attempts per client IP.
    @discardableResult
    public func maxWebSocketUpgradesPerIpPerSecond(_ rate: UInt, burst: UInt = 0) -> RpcBuilderHttp {
        config.httpWebSocketUpgradesPerIpPerSecond = rate
        config.httpWebSocketUpgradesBurst = burst
        return self
    }

    /// Limit request messages received on a single WebSocket session.
    @discardableResult
    public func maxWebSocketRequestsPerSessionPerSecond(_ rate: UInt, burst: UInt = 0) -> RpcBuilderHttp {
        config.httpWebSocketRequestsPerSessionPerSecond = rate
        config.httpWebSocketRequestsBurst = burst
        return self
    }

    /// Cap concurrently active HTTP/3 connections per client IP.
    @discardableResult
    public func maxHttp3ConnectionsPerIp(_ count: UInt) -> RpcBuilderHttp {
        config.http3MaxActiveConnectionsPerIp = count
        return self
    }

    /// Limit new HTTP/3 connection attempts per client IP.
    @discardableResult
    public func maxHttp3NewConnectionsPerIpPerSecond(_ rate: UInt, burst: UInt = 0) -> RpcBuilderHttp {
        config.http3MaxNewConnectionsPerIpPerSecond = rate
        config.http3MaxNewConnectionsBurst = burst
        return self
    }

    /// Limit HTTP RPC requests per client IP across HTTP/1.1 and HTTP/3.
    @discardableResult
    public func maxHttpRpcRequestsPerIpPerSecond(_ rate: UInt, burst: UInt = 0) -> RpcBuilderHttp {
        config.httpRpcMaxRequestsPerIpPerSecond = rate
        config.httpRpcMaxRequestsBurst = burst
        return self
    }

    /// Limit WebTransport CONNECT requests per client IP.
    @discardableResult
    public func maxWebTransportConnectsPerIpPerSecond(_ rate: UInt, burst: UInt = 0) -> RpcBuilderHttp {
        config.httpWebTransportConnectsPerIpPerSecond = rate
        config.httpWebTransportConnectsBurst = burst
        return self
    }

    /// Limit WebTransport framed requests per session.
    @discardableResult
    public func maxWebTransportRequestsPerSessionPerSecond(_ rate: UInt, burst: UInt = 0) -> RpcBuilderHttp {
        config.httpWebTransportRequestsPerSessionPerSecond = rate
        config.httpWebTransportRequestsBurst = burst
        return self
    }

    /// Limit WebTransport child stream opens per session.
    @discardableResult
    public func maxWebTransportStreamOpensPerSessionPerSecond(_ rate: UInt, burst: UInt = 0) -> RpcBuilderHttp {
        config.httpWebTransportStreamOpensPerSessionPerSecond = rate
        config.httpWebTransportStreamOpensBurst = burst
        return self
    }

    /// Enable inotify-based cache invalidation on the HTTP root directory.
    /// Any file written or renamed under rootDir() is immediately evicted
    /// from the file cache so the next request reloads it from disk.
    /// Useful during development — no effect on non-Linux platforms.
    @discardableResult
    public func watchFiles() -> RpcBuilderHttp {
        config.watchFiles = true
        return self
    }

    /// Configure shared memory channels for npquicrouter integration.
    ///
    /// The router recreates its rings each time it starts. The server checks
    /// once a second and reattaches, logging a warning, so the two can
    /// restart in any order.
    /// - Parameter egressChannel:  Matches "shm_egress_channel" in npquicrouter's config.json.
    /// - Parameter ingressChannel: Matches the route's "shm_ingress_channel" in npquicrouter's config.json.
    @discardableResult
    public func http3ShmChannels(egress egressChannel: String,
                                 ingress ingressChannel: String) -> RpcBuilderHttp {
        config.http3ShmEgressChannel  = egressChannel
        config.http3ShmIngressChannel = ingressChannel
        return self
    }
}

/// QUIC-specific builder with TLS configuration
public final class RpcBuilderQuic: RpcBuilderInternal {
    internal let config: BuildConfig

    init(config: BuildConfig) {
        self.config = config
    }

    /// Require client certificates chaining to this PEM trust bundle.
    @discardableResult
    public func requireClientCertificates(caFile: String) throws -> RpcBuilderQuic {
        guard !caFile.isEmpty else { throw RuntimeError(message: "Client certificate trust bundle must not be empty") }
        config.quicClientCAFile = caFile
        return self
    }

    /// Set QUIC port (alternative to withQuic)
    @discardableResult
    public func port(_ port: UInt16) -> RpcBuilderQuic {
        config.quicPort = port
        return self
    }

    /// Configure TLS certificates for QUIC
    @discardableResult
    public func ssl(certFile: String, keyFile: String) -> RpcBuilderQuic {
        config.quicCertFile = certFile
        config.quicKeyFile = keyFile
        return self
    }
}
