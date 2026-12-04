// swift-tools-version: 5.9
// SPDX-License-Identifier: GPL-3.0-only

import PackageDescription

let package = Package(
    name: "LumeCastCore",
    platforms: [
        .iOS(.v16),
        .macOS(.v13),
    ],
    products: [
        .library(
            name: "LumeCastCore",
            targets: ["LumeCastCore"]
        ),
    ],
    targets: [
        .target(
            name: "LumeCastCore",
            path: "Core"
        ),
        .testTarget(
            name: "LumeCastCoreXCTests",
            dependencies: ["LumeCastCore"],
            path: "Tests/LumeCastCoreXCTests"
        ),
    ]
)
