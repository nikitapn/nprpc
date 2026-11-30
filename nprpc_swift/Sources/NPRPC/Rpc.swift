// Copyright (c) 2021-2025, Nikita Pennie <nikitapnn1@gmail.com>
// SPDX-License-Identifier: MIT

// Swift wrapper for NPRPC Rpc singleton and configuration

import CNprpc
import Foundation

/// Configuration for NPRPC runtime
public struct RpcConfiguration: Sendable {
    /// Nameserver host.
    public var nameserverHost: String
    /// Nameserver port.
    public var nameserverPort: UInt16

    /// TCP listen port (0 = don't listen on this transport).
    public var listenTcpPort: UInt16
    /// WebSocket listen port (0 = don't listen on this transport).
    public var listenWsPort: UInt16
    /// HTTP listen port (0 = don't listen on this transport).
    public var listenHttpPort: UInt16
    /// QUIC listen port (0 = don't listen on this transport).
    public var listenQuicPort: UInt16

    /// Directory served as static files over HTTP.
    public var httpRootDir: String

    /// TLS certificate (PEM) for HTTPS and WSS.
    public var sslCertFile: String
    /// TLS private key (PEM) for HTTPS and WSS.
    public var sslKeyFile: String
    /// TLS certificate (PEM) for QUIC.
    public var quicCertFile: String
    /// TLS private key (PEM) for QUIC.
    public var quicKeyFile: String

    /// Thread pool size for io_context
    public var threadPoolSize: UInt16

    /// Default configuration (nameserver only)
    public init(
        nameserverHost: String = "127.0.0.1",
        nameserverPort: UInt16 = 15000,
        listenTcpPort: UInt16 = 0,
        listenWsPort: UInt16 = 0,
        listenHttpPort: UInt16 = 0,
        listenQuicPort: UInt16 = 0,
        httpRootDir: String = "",
        sslCertFile: String = "",
        sslKeyFile: String = "",
        quicCertFile: String = "",
        quicKeyFile: String = "",
        threadPoolSize: UInt16 = 4
    ) {
        self.nameserverHost = nameserverHost
        self.nameserverPort = nameserverPort
        self.listenTcpPort = listenTcpPort
        self.listenWsPort = listenWsPort
        self.listenHttpPort = listenHttpPort
        self.listenQuicPort = listenQuicPort
        self.httpRootDir = httpRootDir
        self.sslCertFile = sslCertFile
        self.sslKeyFile = sslKeyFile
        self.quicCertFile = quicCertFile
        self.quicKeyFile = quicKeyFile
        self.threadPoolSize = threadPoolSize
    }

    /// Convert to C++ RpcBuildConfig (matches nprpc::impl::BuildConfig)
    func toCxxConfig() -> nprpc_swift.RpcBuildConfig {
        var config = nprpc_swift.RpcBuildConfig()
        // Note: RpcBuildConfig matches nprpc::impl::BuildConfig structure
        config.hostname = std.string(nameserverHost)
        config.tcp_port = listenTcpPort
        config.http_port = listenHttpPort
        config.quic_port = listenQuicPort
        config.http_root_dir = std.string(httpRootDir)
        config.http_cert_file = std.string(sslCertFile)
        config.http_key_file = std.string(sslKeyFile)
        config.quic_cert_file = std.string(quicCertFile)
        config.quic_key_file = std.string(quicKeyFile)
        return config
    }
}

/// NPRPC runtime singleton
/// 
/// This is the main entry point for NPRPC applications. It manages:
/// - Network transport listeners (TCP, WebSocket, HTTP, QUIC)
/// - Connection to nameserver
/// - io_context for async operations
/// - POA management
///
/// Usage:
/// ```swift
/// let config = RpcConfiguration(
///     nameserverHost: "127.0.0.1",
///     nameserverPort: 15000,
///     listenTcpPort: 8080
/// )
/// 
/// let rpc = try Rpc.initialize(config)
/// 
/// // Create POAs, activate servants...
/// 
/// // Run event loop (blocks until stopped)
/// try rpc.run()
/// ```
public final class Rpc {
    var handle: UnsafeMutablePointer<nprpc_swift.RpcHandle>?
    private var isRunning: Bool = false

    /// Private initializer - use `initialize()` instead
    private init() {
        self.handle = nil
    }

    /// Internal initializer for builder access
    internal init(handle: UnsafeMutablePointer<nprpc_swift.RpcHandle>?) {
        self.handle = handle
    }

    deinit {
        if let handle = handle {
            handle.deinitialize(count: 1)
            handle.deallocate()
        }
    }

    /// Initialize the NPRPC runtime with configuration
    /// - Parameter config: Runtime configuration
    /// - Returns: Initialized Rpc instance
    /// - Throws: RuntimeError if initialization fails
    public static func initialize(_ config: RpcConfiguration) throws -> Rpc {
        let rpc = Rpc()

        // Allocate handle
        rpc.handle = UnsafeMutablePointer<nprpc_swift.RpcHandle>.allocate(capacity: 1)
        rpc.handle!.initialize(to: nprpc_swift.RpcHandle())

        // Convert Swift config to C++
        var cxxConfig = config.toCxxConfig()

        // Initialize (pass pointer to config and thread pool size)
        // Use thread pool size from config (default 4)
        guard rpc.handle!.pointee.initialize(&cxxConfig) else {
            rpc.handle!.deinitialize(count: 1)
            rpc.handle!.deallocate()
            rpc.handle = nil
            throw RuntimeError(message: "Failed to initialize NPRPC runtime")
        }

        return rpc
    }

    /// Run the io_context event loop (blocks until stopped)
    /// - Throws: RuntimeError if not initialized or if run fails
    public func run() throws {
        guard let handle = handle else {
            throw RuntimeError(message: "Rpc not initialized")
        }

        guard !isRunning else {
            throw RuntimeError(message: "Rpc is already running")
        }

        isRunning = true
        defer { isRunning = false }
        let result = handle.pointee.run()
        if result != 0 {
            throw RuntimeError(message: "Rpc run failed with error code \(result)")
        }
    }

    /// Start the thread pool for handling async operations (non-blocking)
    /// - Parameter threadCount: Number of threads to start (must be > 0)
    /// - Throws: RuntimeError if not initialized or already running
    public func startThreadPool(_ threadCount: Int) throws {
        guard let handle = handle else {
            throw RuntimeError(message: "Rpc not initialized")
        }

        guard !isRunning else {
            throw RuntimeError(message: "Already running")
        }

        guard threadCount > 0 else {
            throw RuntimeError(message: "Thread count must be > 0")
        }

        isRunning = true
        handle.pointee.start_thread_pool(threadCount)
    }

    /// Re-read the configured TLS certificate and key files.
    ///
    /// Applies to every listener that terminates TLS with them: HTTP/1.1 +
    /// WebSocket, HTTP/3, and the QUIC RPC listener.  Connections already
    /// established keep the certificate they handshook with; new handshakes
    /// use the reloaded one.
    ///
    /// A subsystem whose files fail to parse keeps its previous certificate
    /// rather than dropping to none, so a half-written renewal cannot take
    /// TLS down.
    ///
    /// Safe to call from any thread while the server is running — typically
    /// from a `DispatchSource` signal handler on SIGHUP, driven by a certbot
    /// deploy hook.
    ///
    /// - Returns: true if every configured subsystem reloaded successfully.
    @discardableResult
    public func reloadCertificates() -> Bool {
        guard let handle = handle else { return false }
        return handle.pointee.reload_certificates()
    }

    /// Configure TLS for NEW QUIC connections, including on a borrowed runtime.
    /// Empty caFile uses system trust. Established sessions retain their identity.
    public func configureQuicClientTls(caFile: String = "", certFile: String = "", keyFile: String = "") throws {
        guard let handle, handle.pointee.configure_quic_client_tls(std.string(caFile), std.string(certFile), std.string(keyFile)) else {
            throw RuntimeError(message: "Invalid QUIC client TLS configuration")
        }
    }

    /// For NEW QUIC connections, including on a borrowed runtime: check
    /// servers' certificates against `name` rather than the host they were
    /// reached at. Empty goes back to the host.
    public func configureQuicClientServerName(_ name: String) throws {
        guard let handle, handle.pointee.configure_quic_client_server_name(std.string(name)) else {
            throw RuntimeError(message: "Invalid QUIC client server name configuration")
        }
    }

    /// The built-in telemetry service's QUIC reference, or nil when disabled.
    public var telemetryReference: String? {
        guard let handle else { return nil }
        let value = String(handle.pointee.telemetry_reference())
        return value.isEmpty ? nil : value
    }

    /// Stop the io_context event loop
    public func stop() {
        guard let handle = handle else { return }
        handle.pointee.stop()
        isRunning = false
    }

    /// Check if runtime is initialized
    public var isInitialized: Bool {
        return handle?.pointee.is_initialized() ?? false
    }

    /// Register an activated object under a stable name for browser bootstrap.
    public func addToHostJson(name: String, objectId: detail.ObjectId) throws {
        guard let handle = handle else {
            throw RuntimeError(message: "Rpc not initialized")
        }

        let origin = objectId.origin
        guard origin.count == 16 else {
            throw RuntimeError(message: "ObjectId origin must contain 16 bytes")
        }

        let ok = origin.withUnsafeBufferPointer { originPtr in
            nprpc_rpc_add_to_host_json(
                handle,
                name,
                objectId.object_id,
                objectId.poa_idx,
                objectId.flags,
                originPtr.baseAddress,
                origin.count,
                objectId.class_id,
                objectId.urls
            )
        }

        if !ok {
            throw RuntimeError(message: "Failed to add object to host json")
        }
    }

    /// Clear the pending host.json object registry.
    public func clearHostJson() {
        guard let handle = handle else { return }
        nprpc_rpc_clear_host_json(handle)
    }

    /// Produce host.json and return the file path written by the runtime.
    @discardableResult
    public func produceHostJson(outputPath: String? = nil) throws -> String {
        guard let handle = handle else {
            throw RuntimeError(message: "Rpc not initialized")
        }

        let cString = nprpc_rpc_produce_host_json(handle, outputPath)
        guard let cString else {
            throw RuntimeError(message: "Failed to produce host json")
        }
        defer { nprpc_free_string(cString) }
        return String(cString: cString)
    }

    /// Get debug information
    public func debugInfo() -> String {
        guard let handle = handle else {
            return "Rpc { not initialized }"
        }
        let cxxStr = handle.pointee.get_debug_info()
        return String(cString: nprpc_swift.string_to_cstr(cxxStr))
    }
}
