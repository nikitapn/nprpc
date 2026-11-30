// swift-tools-version: 6.3
import PackageDescription

let package = Package(
    name: "NPRPCMonitorApp",
    products: [.executable(name: "NPRPCMonitor", targets: ["NPRPCMonitor"])],
    dependencies: [
        .package(path: ".."),
        .package(path: "../../nprpc_swift"),
        .package(path: "../../../HelloWorld")
    ],
    targets: [.executableTarget(name: "NPRPCMonitor", dependencies: [
        .product(name: "MonitorAPI", package: "nprpc_monitor"),
        .product(name: "NPRPC", package: "nprpc_swift"),
        .product(name: "LavaUI", package: "HelloWorld"),
        .product(name: "LavaHost", package: "HelloWorld")
    ], swiftSettings: [.interoperabilityMode(.Cxx)])],
    cxxLanguageStandard: .gnucxx2b)
