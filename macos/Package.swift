// swift-tools-version:5.10
// Native macOS shell for Sumeru. Builds with the Command Line Tools (`swift build`); no Xcode
// project. `scripts/build-macos-app.sh` bundles it with the C++ engine (`engine/`) into Sumeru.app.
import PackageDescription

/// Every target treats compiler warnings as errors (safety rule 10 in AGENTS.md).
let strict: [SwiftSetting] = [.unsafeFlags(["-warnings-as-errors"])]

let package = Package(
    name: "Sumeru",
    platforms: [.macOS(.v14)],
    targets: [
        // Engine client, JSON models, agent recipes, draft parsing: no UI, fully unit-tested.
        .target(name: "SumeruKit", swiftSettings: strict),
        // SwiftUI views + app state.
        .target(name: "SumeruUI", dependencies: ["SumeruKit"], swiftSettings: strict),
        .executableTarget(name: "Sumeru", dependencies: ["SumeruUI"], swiftSettings: strict),
        .testTarget(name: "SumeruKitTests", dependencies: ["SumeruKit"], swiftSettings: strict),
    ]
)
