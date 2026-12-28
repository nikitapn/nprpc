// swift-tools-version: 6.3
// The swift-tools-version declares the minimum version of Swift required to build this package.
//
// Consumer / GitHub mode (default): no unsafeFlags. Link against a system-wide
// libnprpc (headers on the default include path, libnprpc.so on the linker path).
//
// Monorepo / developer mode: set NPRPC_ROOT (and optionally NPRPC_BUILD_DIR) so
// the package can pick up an in-tree CMake build. That path uses unsafeFlags and
// is only intended for local development — not for packages that depend on NPRPC
// via SPM.

import Foundation
import PackageDescription

// MARK: - Path resolution (dev only)

let env = ProcessInfo.processInfo.environment

/// Absolute path to the nprpc monorepo root, if building against an in-tree tree.
/// Precedence:
///   1. NPRPC_SYSTEM_ONLY=1 → force system install (no monorepo paths / no unsafeFlags)
///   2. NPRPC_ROOT env
///   3. Auto-detect parent of this package when it looks like a monorepo checkout
///      (contains include/nprpc/nprpc.hpp)
let nprpcRoot: String? = {
    if env["NPRPC_SYSTEM_ONLY"] == "1" {
        return nil
    }
    if let root = env["NPRPC_ROOT"], !root.isEmpty {
        return root
    }
    let packageDir = URL(fileURLWithPath: #filePath)
        .deletingLastPathComponent()
        .path
    let parent = URL(fileURLWithPath: packageDir)
        .deletingLastPathComponent()
        .path
    let marker = (parent as NSString).appendingPathComponent("include/nprpc/nprpc.hpp")
    if FileManager.default.fileExists(atPath: marker) {
        return parent
    }
    return nil
}()

/// CMake build directory name or absolute path (only used when nprpcRoot != nil).
///
/// Without NPRPC_BUILD_DIR, `.build_relwith_debinfo`: the full-transport
/// build, and the one LavaUI's scripts/build-nprpc.sh and its compositor
/// (meson) use too, so one desktop loads one libnprpc.
let nprpcBuildDir: String = {
    if let dir = env["NPRPC_BUILD_DIR"], !dir.isEmpty {
        return dir
    }
    return ".build_relwith_debinfo"
}()

let buildPath: String? = {
    guard let root = nprpcRoot else { return nil }
    if nprpcBuildDir.hasPrefix("/") {
        return nprpcBuildDir
    }
    return (root as NSString).appendingPathComponent(nprpcBuildDir)
}()

// MARK: - Target settings

var cNprpcCxxSettings: [CXXSetting] = []
#if os(macOS)
// SwiftPM builds this package into libNPRPC.a, which on a case-insensitive disk
// is also what -lnprpc finds.  The versioned name (libnprpc.1.dylib, from the
// library's SOVERSION) cannot be mistaken for it.
let cNprpcLibrary = "nprpc.1"
#else
let cNprpcLibrary = "nprpc"
#endif
var cNprpcLinkerSettings: [LinkerSetting] = [
    .linkedLibrary(cNprpcLibrary),
]

if let root = nprpcRoot, let buildPath {
    // In-tree development against a CMake build. Not used for published SPM consumers.
    let boostInstall = (buildPath as NSString).appendingPathComponent("boost_install")
    cNprpcCxxSettings += [
        .unsafeFlags(["-I", (root as NSString).appendingPathComponent("include")]),
        .unsafeFlags(["-I", (buildPath as NSString).appendingPathComponent("include")]),
        // Docker-only vendored Boost; missing path is a no-op for the linker when empty.
        .unsafeFlags(["-I", (boostInstall as NSString).appendingPathComponent("include")]),
    ]
    #if os(macOS)
    // Homebrew's headers are not on Xcode's default search path.  Only Boost's
    // own directory: the shared one would also bring in Homebrew's OpenSSL.
    let boostPrefix = [env["BOOST_ROOT"], "/opt/homebrew/opt/boost", "/usr/local/opt/boost"]
        .compactMap { $0 }
        .first { FileManager.default.fileExists(atPath: $0 + "/include/boost") }
    if let boostPrefix {
        cNprpcCxxSettings.append(.unsafeFlags(["-I", boostPrefix + "/include"]))
    }
    #endif
    cNprpcLinkerSettings += [
        .unsafeFlags(["-L", buildPath]),
        .unsafeFlags(["-L", (boostInstall as NSString).appendingPathComponent("lib")]),
        // Absolute rpaths — $ORIGIN is unreliable with Swift's injected rpath order on Linux.
        .unsafeFlags(["-Xlinker", "-rpath", "-Xlinker", buildPath]),
        .unsafeFlags([
            "-Xlinker", "-rpath", "-Xlinker",
            (boostInstall as NSString).appendingPathComponent("lib"),
        ]),
    ]
}

// MARK: - Dependencies

/// swift-mustache backs NPRPCWeb. In the monorepo it is the third_party
/// submodule, so every package in the tree resolves the same copy; published
/// consumers fetch it.
let mustacheDependency: Package.Dependency = {
    if let root = nprpcRoot {
        return .package(path: (root as NSString).appendingPathComponent("third_party/swift-mustache"))
    }
    return .package(url: "https://github.com/hummingbird-project/swift-mustache.git", from: "2.1.0")
}()

// MARK: - Package

let package = Package(
    name: "NPRPC",
    platforms: [
        .macOS("14.4"),
    ],
    products: [
        .library(
            name: "NPRPC",
            targets: ["NPRPC"]
        ),
        // Server-rendered pages: templates for a page handler. Separate from
        // NPRPC so RPC-only users do not pull in swift-mustache.
        .library(
            name: "NPRPCWeb",
            targets: ["NPRPCWeb"]
        ),
        .executable(
            name: "nprpc-swift-benchmark",
            targets: ["NPRPCBenchmark"]
        ),
    ],
    dependencies: [
        mustacheDependency,
    ],
    targets: [
        .target(
            name: "CNprpc",
            dependencies: [],
            path: "Sources/CNprpc",
            publicHeadersPath: "include",
            cxxSettings: cNprpcCxxSettings,
            linkerSettings: cNprpcLinkerSettings
        ),
        .target(
            name: "NPRPC",
            dependencies: ["CNprpc"],
            path: "Sources/NPRPC",
            swiftSettings: [
                .interoperabilityMode(.Cxx),
            ]
        ),
        .target(
            name: "NPRPCWeb",
            dependencies: [.product(name: "Mustache", package: "swift-mustache")],
            path: "Sources/NPRPCWeb"
        ),
        .testTarget(
            name: "NPRPCWebTests",
            dependencies: ["NPRPCWeb"],
            path: "Tests/NPRPCWebTests"
        ),
        .testTarget(
            name: "NPRPCTests",
            dependencies: ["NPRPC"],
            swiftSettings: [
                .interoperabilityMode(.Cxx),
            ]
        ),
        .executableTarget(
            name: "NPRPCBenchmark",
            dependencies: ["NPRPC"],
            path: "Sources/NPRPCBenchmark",
            swiftSettings: [
                .interoperabilityMode(.Cxx),
            ]
        ),
    ],
    cxxLanguageStandard: .cxx2b
)
