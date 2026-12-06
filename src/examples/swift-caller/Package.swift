// swift-tools-version:6.0
// The swift-caller example (README.md): a Swift client of the engine daemon's protocol, and a Swift activity worker.
import PackageDescription

let package = Package(
    name: "swift-caller",
    platforms: [.macOS(.v14)],
    products: [
        .library(name: "CenturionClient", targets: ["CenturionClient"]),
        .executable(name: "swift-caller", targets: ["swift-caller"]),
    ],
    targets: [
        .target(name: "CenturionClient"),
        .executableTarget(name: "swift-caller", dependencies: ["CenturionClient"]),
        .testTarget(name: "CenturionClientTests", dependencies: ["CenturionClient"]),
    ]
)
