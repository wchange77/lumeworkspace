// SPDX-License-Identifier: GPL-3.0-only
//
// `lume-direct-macos`: Headless self-test and live ScreenCaptureKit -> IOSurfaceRef
// capture bringup tool for macOS Direct-Plug mode (Form Factor 2).

import CoreFoundation
import CoreMedia
import CoreVideo
import Foundation
import IOSurface
import ScreenCaptureKit

@main
struct LumeDirectMacOSCLI {
    static func main() async {
        let code = await runCLI(args: Array(CommandLine.arguments.dropFirst()))
        if code != 0 {
            exit(code)
        }
    }

    private static func runCLI(
        args: [String],
        stdout: (String) -> Void = { print($0) },
        stderr: (String) -> Void = { fputs("\($0)\n", Darwin.stderr) },
        liveCapture: (Int, CGWindowID?, String?, Int32, Int) async throws -> Void = runLiveCapture
    ) async -> Int32 {
        if args.isEmpty || args.contains("--help") || args.contains("-h") {
            printUsage(stdout: stdout)
            return 0
        }

        do {
            if args.contains("--self-test") {
                try await runSelfTest()
                stdout("[direct/macos] SELF-TEST PASSED — CMSampleBuffer -> IOSurfaceRef -> LumeFramePool, single-window catalog/lifecycle & exit paths verified.")
                return 0
            }
            if args.contains("--list-displays") {
                try await listDisplays()
                return 0
            }
            if args.contains("--list-windows") {
                try await listWindowsJSON(stdout: stdout)
                return 0
            }
            if let idx = args.firstIndex(of: "--capture-display") {
                let displayIdx = (idx + 1 < args.count) ? (Int(args[idx + 1]) ?? 0) : 0
                let fps = parseIntArg(args, flag: "--fps", defaultVal: 60)
                let seconds = parseIntArg(args, flag: "--seconds", defaultVal: 3)
                try await liveCapture(displayIdx, nil, nil, Int32(fps), seconds)
                return 0
            }
            if let idx = args.firstIndex(of: "--capture-window") ?? args.firstIndex(of: "--window-id"),
               idx + 1 < args.count,
               let winId = CGWindowID(args[idx + 1]) {
                let fps = parseIntArg(args, flag: "--fps", defaultVal: 60)
                let seconds = parseIntArg(args, flag: "--seconds", defaultVal: 3)
                try await liveCapture(0, winId, nil, Int32(fps), seconds)
                return 0
            }
            if let idx = args.firstIndex(of: "--window-title"), idx + 1 < args.count {
                let title = args[idx + 1]
                let fps = parseIntArg(args, flag: "--fps", defaultVal: 60)
                let seconds = parseIntArg(args, flag: "--seconds", defaultVal: 3)
                try await liveCapture(0, nil, title, Int32(fps), seconds)
                return 0
            }
            stderr("Unknown arguments: \(args.joined(separator: " "))")
            printUsage(stdout: stdout)
            return 2
        } catch {
            stderr("ERROR: \(error)")
            return 1
        }
    }

    private static func printUsage(stdout: (String) -> Void = { print($0) }) {
        stdout("""
        Usage: lume-direct-macos <mode>
          --self-test                           Headless CMSampleBuffer -> IOSurfaceRef -> LumeFramePool & single-window test (no screen permission required)
          --list-displays                       List ScreenCaptureKit shareable displays & windows
          --list-windows                        List filtered capturable application windows as JSON
          --capture-display <index> [--fps 60] [--seconds 3]
                                                Live zero-copy display capture into LumeFramePool
          --window-id <windowID> [--fps 60] [--seconds 3]
          --capture-window <windowID> [--fps 60] [--seconds 3]
                                                Live zero-copy single-window capture by CGWindowID
          --window-title <title> [--fps 60] [--seconds 3]
                                                Live zero-copy single-window capture selected by window/app title
        """)
    }

    private static func parseIntArg(_ args: [String], flag: String, defaultVal: Int) -> Int {
        if let idx = args.firstIndex(of: flag), idx + 1 < args.count, let v = Int(args[idx + 1]), v > 0 {
            return v
        }
        return defaultVal
    }

    private static func makeSampleBuffer(
        width: Int,
        height: Int,
        iosurfaceBacked: Bool,
        frameStatus: SCFrameStatus?,
        ptsSeconds: Double
    ) throws -> (CMSampleBuffer, IOSurfaceRef?) {
        var attrs: [CFString: Any] = [:]
        if iosurfaceBacked {
            attrs[kCVPixelBufferIOSurfacePropertiesKey] = [:] as CFDictionary
        }
        var pbOut: CVPixelBuffer?
        let pbRc = CVPixelBufferCreate(
            kCFAllocatorDefault,
            width,
            height,
            kCVPixelFormatType_32BGRA,
            attrs as CFDictionary,
            &pbOut
        )
        guard pbRc == kCVReturnSuccess, let pb = pbOut else {
            throw LumeDirectMacError.captureUnavailable("CVPixelBufferCreate failed (\(pbRc))")
        }

        var fmtDescOut: CMVideoFormatDescription?
        let fdRc = CMVideoFormatDescriptionCreateForImageBuffer(
            allocator: kCFAllocatorDefault,
            imageBuffer: pb,
            formatDescriptionOut: &fmtDescOut
        )
        guard fdRc == noErr, let fmtDesc = fmtDescOut else {
            throw LumeDirectMacError.captureUnavailable("CMVideoFormatDescriptionCreateForImageBuffer failed (\(fdRc))")
        }

        var timing = CMSampleTimingInfo(
            duration: CMTime(value: 1, timescale: 60),
            presentationTimeStamp: CMTime(seconds: ptsSeconds, preferredTimescale: 1_000_000),
            decodeTimeStamp: .invalid
        )
        var sbOut: CMSampleBuffer?
        let sbRc = CMSampleBufferCreateReadyWithImageBuffer(
            allocator: kCFAllocatorDefault,
            imageBuffer: pb,
            formatDescription: fmtDesc,
            sampleTiming: &timing,
            sampleBufferOut: &sbOut
        )
        guard sbRc == noErr, let sb = sbOut else {
            throw LumeDirectMacError.captureUnavailable("CMSampleBufferCreateReadyWithImageBuffer failed (\(sbRc))")
        }

        if let frameStatus {
            if let arr = CMSampleBufferGetSampleAttachmentsArray(sb, createIfNecessary: true) {
                let rawDict = unsafeBitCast(CFArrayGetValueAtIndex(arr, 0), to: CFMutableDictionary.self)
                let keyObj = SCStreamFrameInfo.status.rawValue as CFString
                let valObj = NSNumber(value: frameStatus.rawValue)
                withExtendedLifetime(keyObj) {
                    withExtendedLifetime(valObj) {
                        let key = Unmanaged.passUnretained(keyObj).toOpaque()
                        let val = Unmanaged.passUnretained(valObj).toOpaque()
                        CFDictionarySetValue(rawDict, key, val)
                    }
                }
            }
        }

        let surf = CVPixelBufferGetIOSurface(pb)?.takeUnretainedValue()
        return (sb, surf)
    }

    private static func makeIOSurfaceSampleBuffer(
        width: Int,
        height: Int,
        frameStatus: SCFrameStatus?,
        ptsSeconds: Double
    ) throws -> (CMSampleBuffer, IOSurfaceRef) {
        try autoreleasepool {
            let (sb, surfOpt) = try makeSampleBuffer(
                width: width,
                height: height,
                iosurfaceBacked: true,
                frameStatus: frameStatus,
                ptsSeconds: ptsSeconds
            )
            guard let surf = surfOpt else {
                throw LumeDirectMacError.captureUnavailable("IOSurface-backed sample buffer missing IOSurfaceRef")
            }
            return (sb, surf)
        }
    }

    private static func expect(_ cond: Bool, _ msg: String) throws {
        if !cond {
            throw LumeDirectMacError.invalidArgument("assertion failed: \(msg)")
        }
    }

    private static func runSelfTest() async throws {
        let bridge = try LumeDirectTileBridge(
            tileId: 1,
            width: 1920,
            height: 1080,
            label: "MacBook Built-in",
            singleWindow: false
        )

        // 1. Contract 3 tile.upsert NDJSON envelope check.
        let upsert = try bridge.formatTileUpsertNDJSON(online: true)
        try expect(upsert.contains("\"type\":\"tile.upsert\""), "upsert missing type")
        try expect(upsert.contains("\"kind\":\"local\""), "upsert missing kind=local")
        try expect(upsert.contains("\"width\":1920"), "upsert missing width")

        // 2. Non-complete ScreenCaptureKit frame (.idle) must be skipped cleanly.
        let (idleSb, idleSurf) = try makeIOSurfaceSampleBuffer(
            width: 1920, height: 1080, frameStatus: .idle, ptsSeconds: 1.0
        )
        let idleBefore = withExtendedLifetime(idleSb) { CFGetRetainCount(idleSurf) }
        let idleOutcome = try bridge.submitSampleBuffer(idleSb)
        try expect(idleOutcome == .skippedNonComplete, "idle frame must return .skippedNonComplete")
        let idleAfter = withExtendedLifetime(idleSb) { CFGetRetainCount(idleSurf) }
        try expect(idleAfter == idleBefore, "skipped frame must not leak IOSurface retain (expected \(idleBefore), got \(idleAfter))")

        // 3. Complete IOSurface-backed CMSampleBuffer -> 1:1 retain/release accounting.
        let (sb1, surf1) = try makeIOSurfaceSampleBuffer(
            width: 1920, height: 1080, frameStatus: .complete, ptsSeconds: 2.5
        )
        let baseRetain = withExtendedLifetime(sb1) { CFGetRetainCount(surf1) }
        let out1 = try bridge.submitSampleBuffer(sb1)
        try expect(out1 == .submitted(seq: 1), "first frame seq must be 1")
        let retainedSubmit = withExtendedLifetime(sb1) { CFGetRetainCount(surf1) }
        try expect(retainedSubmit == baseRetain + 1, "pool must retain IOSurfaceRef by +1 (expected \(baseRetain + 1), got \(retainedSubmit))")

        let consumed = try bridge.consumeLatest()
        try expect(consumed != nil, "consumeLatest must return submitted frame")
        let desc = consumed!.descriptor
        try expect(desc.handle_kind == LUME_HANDLE_IOSURFACE, "handle_kind must be LUME_HANDLE_IOSURFACE (3)")
        try expect(desc.format == LUME_FMT_BGRA8, "format must be LUME_FMT_BGRA8")
        try expect(desc.width == 1920 && desc.height == 1080, "descriptor dimensions mismatch")
        try expect(desc.capture_ts_us == 2_500_000, "capture_ts_us must convert PTS to microseconds")
        let expectedPtr = Int64(bitPattern: UInt64(UInt(bitPattern: Unmanaged.passUnretained(surf1).toOpaque())))
        try expect(desc.native_handle == expectedPtr, "native_handle must carry exact IOSurfaceRef pointer")

        try bridge.releaseFrame(consumed!.token)
        let retainedRelease = withExtendedLifetime(sb1) { CFGetRetainCount(surf1) }
        try expect(retainedRelease == baseRetain, "releaseFrame must restore IOSurfaceRef retain count 1:1 (expected \(baseRetain), got \(retainedRelease))")

        // 4. Dynamic display/window resize automatically triggers reconfigure & drains stale frames.
        let (sbResize, surfResize) = try makeIOSurfaceSampleBuffer(
            width: 1280, height: 720, frameStatus: .complete, ptsSeconds: 3.0
        )
        let resizeBase = withExtendedLifetime(sbResize) { CFGetRetainCount(surfResize) }
        let outResize = try bridge.submitSampleBuffer(sbResize)
        try expect(outResize == .submitted(seq: 2), "resized frame seq must advance monotonically")
        let consumedResize = try bridge.consumeLatest()
        try expect(consumedResize?.descriptor.width == 1280 && consumedResize?.descriptor.height == 720, "reconfigured size mismatch")
        try bridge.releaseFrame(consumedResize!.token)
        let resizeAfter = withExtendedLifetime(sbResize) { CFGetRetainCount(surfResize) }
        try expect(resizeAfter == resizeBase, "resized surface retain must return 1:1 (expected \(resizeBase), got \(resizeAfter))")

        // 5. Hidden visibility pauses pool and rejects submissions cleanly without leaking retains.
        try bridge.setVisibility(.hidden)
        let (sbPaused, surfPaused) = try makeIOSurfaceSampleBuffer(
            width: 1280, height: 720, frameStatus: .complete, ptsSeconds: 4.0
        )
        let pausedBase = withExtendedLifetime(sbPaused) { CFGetRetainCount(surfPaused) }
        let pausedOutcome = try bridge.submitSampleBuffer(sbPaused)
        try expect(pausedOutcome == .paused, "hidden tile must return .paused")
        let pausedAfter = withExtendedLifetime(sbPaused) { CFGetRetainCount(surfPaused) }
        try expect(pausedAfter == pausedBase, "paused rejection must not leak retain (expected \(pausedBase), got \(pausedAfter))")
        try bridge.setVisibility(.focus)

        // 6. Non-IOSurface CVPixelBuffer must fail closed.
        let (sbCpu, _) = try makeSampleBuffer(
            width: 640, height: 360, iosurfaceBacked: false, frameStatus: .complete, ptsSeconds: 5.0
        )
        var rejectedCpu = false
        do {
            _ = try bridge.submitSampleBuffer(sbCpu)
        } catch LumeDirectMacError.unsupportedPixelBuffer {
            rejectedCpu = true
        }
        try expect(rejectedCpu, "non-IOSurface CVPixelBuffer must be rejected")

        // 7. Pending frame overwrite (supersede) releases superseded IOSurfaceRef immediately.
        let (sbOld, surfOld) = try makeIOSurfaceSampleBuffer(
            width: 1280, height: 720, frameStatus: .complete, ptsSeconds: 6.0
        )
        let (sbNew, surfNew) = try makeIOSurfaceSampleBuffer(
            width: 1280, height: 720, frameStatus: .complete, ptsSeconds: 6.1
        )
        let oldBase = withExtendedLifetime(sbOld) { CFGetRetainCount(surfOld) }
        let newBase = withExtendedLifetime(sbNew) { CFGetRetainCount(surfNew) }
        _ = try bridge.submitSampleBuffer(sbOld)
        let oldPending = withExtendedLifetime(sbOld) { CFGetRetainCount(surfOld) }
        try expect(oldPending == oldBase + 1, "pending frame must be retained (expected \(oldBase + 1), got \(oldPending))")
        _ = try bridge.submitSampleBuffer(sbNew)
        let oldSuperseded = withExtendedLifetime(sbOld) { CFGetRetainCount(surfOld) }
        try expect(oldSuperseded == oldBase, "superseded pending frame must release immediately (expected \(oldBase), got \(oldSuperseded))")
        let newPending = withExtendedLifetime(sbNew) { CFGetRetainCount(surfNew) }
        try expect(newPending == newBase + 1, "newest frame must be retained (expected \(newBase + 1), got \(newPending))")
        let consumedNew = try bridge.consumeLatest()
        try expect(consumedNew?.descriptor.capture_ts_us == 6_100_000, "consumeLatest must yield newest frame")
        try bridge.releaseFrame(consumedNew!.token)
        let newAfter = withExtendedLifetime(sbNew) { CFGetRetainCount(surfNew) }
        try expect(newAfter == newBase, "newest frame retain must return 1:1 (expected \(newBase), got \(newAfter))")

        // 8. Pool stats accounting & post-close fail-closed safety.
        let st = try bridge.stats()
        try expect(st.released_total == 4 && st.superseded_total == 1 && st.consumed == 0 && st.pending == 0, "pool accounting mismatch")
        bridge.close()
        bridge.close() // Double-close must be idempotent.
        var rejectedClosed = false
        do {
            _ = try bridge.consumeLatest()
        } catch LumeDirectMacError.closed {
            rejectedClosed = true
        }
        try expect(rejectedClosed, "operations after close() must fail with .closed")

        // 9-12. Synthetic controllable capture session exit-path tests (no TCC required).
        try await runSyntheticCaptureSelfTests()

        // 13. Single-window catalog filtering, selection, JSON output, resize & close lifecycle (no TCC required).
        try await runSingleWindowLifecycleSelfTests()
    }

    private enum SyntheticStreamError: Error, CustomStringConvertible, Sendable {
        case disconnected(String)

        var description: String {
            switch self {
            case .disconnected(let reason): return "synthetic stream stopped: \(reason)"
            }
        }
    }

    private static func expectBridgeClosed(_ bridge: LumeDirectTileBridge, _ context: String) throws {
        var closed = false
        do {
            _ = try bridge.consumeLatest()
        } catch LumeDirectMacError.closed {
            closed = true
        }
        try expect(closed, "\(context): bridge must be closed after capture session")
    }

    private static func runSyntheticScenario(
        label: String,
        duration: TimeInterval = 0.02,
        pollIntervalNs: UInt64 = 2_000_000,
        start: (LumeDirectTileBridge, LumeScreenCaptureStream) async throws -> Void,
        stop: (LumeScreenCaptureStream) async -> Void = { await $0.stop() }
    ) async throws -> (exitCode: Int32, transcript: [(stream: String, line: String)], bridge: LumeDirectTileBridge) {
        let bridge = try LumeDirectTileBridge(
            tileId: 1,
            width: 640,
            height: 360,
            label: label,
            singleWindow: true
        )
        let capture = LumeScreenCaptureStream(bridge: bridge)
        var transcript: [(stream: String, line: String)] = []
        let stdout: (String) -> Void = { line in transcript.append(("stdout", line)) }
        let stderr: (String) -> Void = { line in transcript.append(("stderr", line)) }

        let code = await runCLI(
            args: ["--capture-display", "0", "--fps", "60", "--seconds", "1"],
            stdout: stdout,
            stderr: stderr,
            liveCapture: { _, _, _, _, _ in
                _ = try await runCaptureSession(
                    bridge: bridge,
                    capture: capture,
                    label: label,
                    duration: duration,
                    pollIntervalNs: pollIntervalNs,
                    start: { try await start(bridge, capture) },
                    stop: { await stop(capture) },
                    stdout: stdout,
                    stderr: stderr
                )
            }
        )
        return (code, transcript, bridge)
    }

    private static func runSyntheticCaptureSelfTests() async throws {
        // 9. >= 1 valid frame and no terminal error -> exit 0.
        do {
            let (sb1, surf1) = try makeIOSurfaceSampleBuffer(
                width: 640, height: 360, frameStatus: .complete, ptsSeconds: 10.0
            )
            let baseRetain = withExtendedLifetime(sb1) { CFGetRetainCount(surf1) }
            var producerTask: Task<Void, Never>?

            let result = try await runSyntheticScenario(
                label: "Synthetic Valid",
                start: { _, capture in
                    capture.handleSampleBuffer(sb1)
                    producerTask = Task {
                        if let (sb2, _) = try? makeSampleBuffer(
                            width: 640, height: 360, iosurfaceBacked: true, frameStatus: .complete, ptsSeconds: 10.02
                        ) {
                            capture.handleSampleBuffer(sb2)
                        }
                    }
                },
                stop: { capture in
                    await producerTask?.value
                    await capture.stop()
                }
            )
            try expect(result.exitCode == 0, "valid capture with >=1 frame must exit 0")
            let stdoutLines = result.transcript.filter { $0.stream == "stdout" }.map(\.line)
            let stderrLines = result.transcript.filter { $0.stream == "stderr" }.map(\.line)
            try expect(stdoutLines.count == 1, "valid capture must emit exactly 1 summary line")
            try expect(stdoutLines[0].contains("submitted=2") && (stdoutLines[0].contains("consumed=1") || stdoutLines[0].contains("consumed=2")) && stdoutLines[0].contains("released=2") && stdoutLines[0].contains("errors=0"),
                       "valid capture summary missing expected counts: \(stdoutLines[0])")
            try expect(stderrLines.isEmpty, "valid capture without errors must not write to stderr")
            let afterRetain = withExtendedLifetime(sb1) { CFGetRetainCount(surf1) }
            try expect(afterRetain == baseRetain, "valid capture must restore IOSurface retain count 1:1 (expected \(baseRetain), got \(afterRetain))")
            try expectBridgeClosed(result.bridge, "valid capture")
        }

        // 10a. 0 frames (empty capture window) -> non-zero exit with reason and counts after summary.
        do {
            let result = try await runSyntheticScenario(
                label: "Synthetic Empty",
                start: { _, _ in }
            )
            try expect(result.exitCode == 1, "zero-frame capture must exit non-zero")
            let summaryIdx = result.transcript.firstIndex { $0.stream == "stdout" && $0.line.contains("Live capture finished:") }
            let errorIdx = result.transcript.firstIndex { $0.stream == "stderr" && $0.line.hasPrefix("ERROR: capture failed:") }
            try expect(summaryIdx != nil && errorIdx != nil && summaryIdx! < errorIdx!,
                       "zero-frame capture must print summary before ERROR")
            let errLine = result.transcript[errorIdx!].line
            try expect(errLine.contains("no consumable frames") && errLine.contains("submitted=0") && errLine.contains("consumed=0"),
                       "zero-frame error must preserve reason and counts: \(errLine)")
            try expectBridgeClosed(result.bridge, "zero-frame capture")
        }

        // 10b. 0 valid frames (only incomplete skips) -> non-zero exit preserving skip count.
        do {
            let (idleSb, idleSurf) = try makeIOSurfaceSampleBuffer(
                width: 640, height: 360, frameStatus: .idle, ptsSeconds: 11.0
            )
            let (blankSb, blankSurf) = try makeIOSurfaceSampleBuffer(
                width: 640, height: 360, frameStatus: .blank, ptsSeconds: 11.1
            )
            let (suspSb, suspSurf) = try makeIOSurfaceSampleBuffer(
                width: 640, height: 360, frameStatus: .suspended, ptsSeconds: 11.2
            )
            let idleBase = withExtendedLifetime(idleSb) { CFGetRetainCount(idleSurf) }
            let blankBase = withExtendedLifetime(blankSb) { CFGetRetainCount(blankSurf) }
            let suspBase = withExtendedLifetime(suspSb) { CFGetRetainCount(suspSurf) }

            let result = try await runSyntheticScenario(
                label: "Synthetic SkipsOnly",
                start: { _, capture in
                    capture.handleSampleBuffer(idleSb)
                    capture.handleSampleBuffer(blankSb)
                    capture.handleSampleBuffer(suspSb)
                }
            )
            try expect(result.exitCode == 1, "skips-only capture with 0 valid frames must exit non-zero")
            let errLine = result.transcript.first { $0.stream == "stderr" && $0.line.hasPrefix("ERROR: capture failed:") }?.line ?? ""
            try expect(errLine.contains("no consumable frames") && errLine.contains("submitted=0") && errLine.contains("consumed=0") && errLine.contains("skipped=3"),
                       "skips-only error must preserve reason and counts: \(errLine)")
            let idleAfter = withExtendedLifetime(idleSb) { CFGetRetainCount(idleSurf) }
            let blankAfter = withExtendedLifetime(blankSb) { CFGetRetainCount(blankSurf) }
            let suspAfter = withExtendedLifetime(suspSb) { CFGetRetainCount(suspSurf) }
            try expect(idleAfter == idleBase && blankAfter == blankBase && suspAfter == suspBase,
                       "skips-only capture must not leak IOSurface retains (expected [\((idleBase, blankBase, suspBase))], got [\((idleAfter, blankAfter, suspAfter))])")
            try expectBridgeClosed(result.bridge, "skips-only capture")
        }

        // 10c. 0 valid frames (only recoverable sample errors) -> non-zero exit surfacing lastSampleError.
        do {
            let (cpuSb1, _) = try makeSampleBuffer(
                width: 640, height: 360, iosurfaceBacked: false, frameStatus: .complete, ptsSeconds: 12.0
            )
            let (cpuSb2, _) = try makeSampleBuffer(
                width: 640, height: 360, iosurfaceBacked: false, frameStatus: .complete, ptsSeconds: 12.1
            )
            let result = try await runSyntheticScenario(
                label: "Synthetic SampleErrorsOnly",
                start: { _, capture in
                    capture.handleSampleBuffer(cpuSb1)
                    capture.handleSampleBuffer(cpuSb2)
                }
            )
            try expect(result.exitCode == 1, "sample-errors-only capture with 0 valid frames must exit non-zero")
            let errLine = result.transcript.first { $0.stream == "stderr" && $0.line.hasPrefix("ERROR: capture failed:") }?.line ?? ""
            try expect(errLine.contains("no consumable frames") && errLine.contains("not IOSurface-backed") && errLine.contains("submitted=0") && errLine.contains("consumed=0") && errLine.contains("sampleErrors=2"),
                       "sample-errors-only error must preserve reason, sample diagnostic, and counts: \(errLine)")
            try expectBridgeClosed(result.bridge, "sample-errors-only capture")
        }

        // 11a. >= 1 frame consumed followed by terminal stream error -> non-zero exit early with reason & counts.
        do {
            let (sb1, surf1) = try makeIOSurfaceSampleBuffer(
                width: 640, height: 360, frameStatus: .complete, ptsSeconds: 13.0
            )
            let baseRetain = withExtendedLifetime(sb1) { CFGetRetainCount(surf1) }
            var stopTask: Task<Void, Never>?
            let startedAt = Date()

            let result = try await runSyntheticScenario(
                label: "Synthetic TerminalAfterFrame",
                duration: 5.0,
                pollIntervalNs: 2_000_000,
                start: { bridge, capture in
                    capture.handleSampleBuffer(sb1)
                    stopTask = Task {
                        for _ in 0..<1000 {
                            if let st = try? bridge.stats(), st.consumed_total >= 1 {
                                break
                            }
                            try? await Task.sleep(nanoseconds: 1_000_000)
                        }
                        capture.handleStreamStop(error: SyntheticStreamError.disconnected("display removed"))
                    }
                },
                stop: { capture in
                    await stopTask?.value
                    await capture.stop()
                }
            )
            let elapsed = Date().timeIntervalSince(startedAt)
            try expect(elapsed < 2.0, "terminal stream error must exit capture loop early (took \(elapsed)s)")
            try expect(result.exitCode == 1, "terminal stream error after valid frame must exit non-zero")
            let summaryIdx = result.transcript.firstIndex { $0.stream == "stdout" && $0.line.contains("Live capture finished:") }
            let errorIdx = result.transcript.firstIndex { $0.stream == "stderr" && $0.line.hasPrefix("ERROR: capture failed:") }
            try expect(summaryIdx != nil && errorIdx != nil && summaryIdx! < errorIdx!,
                       "terminal error must print summary before ERROR")
            let errLine = result.transcript[errorIdx!].line
            try expect(errLine.contains("display removed") && errLine.contains("submitted=1") && errLine.contains("consumed=1") && errLine.contains("released=1"),
                       "terminal error must preserve reason and frame counts: \(errLine)")
            let afterRetain = withExtendedLifetime(sb1) { CFGetRetainCount(surf1) }
            try expect(afterRetain == baseRetain, "terminal error capture must restore IOSurface retain count 1:1 (expected \(baseRetain), got \(afterRetain))")
            try expectBridgeClosed(result.bridge, "terminal error after frame")
        }

        // 11b. Recoverable sample error after terminal error must not overwrite terminal error.
        do {
            let (sb1, surf1) = try makeIOSurfaceSampleBuffer(
                width: 640, height: 360, frameStatus: .complete, ptsSeconds: 14.0
            )
            let (cpuSb, _) = try makeSampleBuffer(
                width: 640, height: 360, iosurfaceBacked: false, frameStatus: .complete, ptsSeconds: 14.1
            )
            let baseRetain = withExtendedLifetime(sb1) { CFGetRetainCount(surf1) }

            let result = try await runSyntheticScenario(
                label: "Synthetic TerminalPreserved",
                start: { _, capture in
                    capture.handleSampleBuffer(sb1)
                    capture.handleStreamStop(error: SyntheticStreamError.disconnected("window closed"))
                    capture.handleSampleBuffer(cpuSb)
                }
            )
            try expect(result.exitCode == 1, "terminal stream error followed by sample error must exit non-zero")
            let errLine = result.transcript.first { $0.stream == "stderr" && $0.line.hasPrefix("ERROR: capture failed:") }?.line ?? ""
            try expect(errLine.contains("window closed") && errLine.contains("submitted=1") && errLine.contains("consumed=1") && errLine.contains("sampleErrors=1"),
                       "terminal error must not be overwritten by later sample error: \(errLine)")
            let afterRetain = withExtendedLifetime(sb1) { CFGetRetainCount(surf1) }
            try expect(afterRetain == baseRetain, "terminal+sample error capture must restore IOSurface retain count 1:1 (expected \(baseRetain), got \(afterRetain))")
            try expectBridgeClosed(result.bridge, "terminal error preserved")
        }

        // 11c. 0 frames + terminal stream error -> non-zero exit preserving terminal root cause and zero counts.
        do {
            let result = try await runSyntheticScenario(
                label: "Synthetic TerminalZeroFrames",
                start: { _, capture in
                    capture.handleStreamStop(error: SyntheticStreamError.disconnected("permission revoked"))
                }
            )
            try expect(result.exitCode == 1, "terminal stream error with 0 frames must exit non-zero")
            let errLine = result.transcript.first { $0.stream == "stderr" && $0.line.hasPrefix("ERROR: capture failed:") }?.line ?? ""
            try expect(errLine.contains("permission revoked") && errLine.contains("submitted=0") && errLine.contains("consumed=0"),
                       "terminal error with 0 frames must preserve root cause and zero counts: \(errLine)")
            try expectBridgeClosed(result.bridge, "terminal error zero frames")
        }

        // 12a. Recoverable incomplete-frame skips alongside valid frames -> exit 0.
        do {
            let (idleSb, idleSurf) = try makeIOSurfaceSampleBuffer(
                width: 640, height: 360, frameStatus: .idle, ptsSeconds: 15.0
            )
            let (blankSb, blankSurf) = try makeIOSurfaceSampleBuffer(
                width: 640, height: 360, frameStatus: .blank, ptsSeconds: 15.1
            )
            let (valid1, validSurf1) = try makeIOSurfaceSampleBuffer(
                width: 640, height: 360, frameStatus: .complete, ptsSeconds: 15.2
            )
            let (suspSb, suspSurf) = try makeIOSurfaceSampleBuffer(
                width: 640, height: 360, frameStatus: .suspended, ptsSeconds: 15.3
            )
            let (valid2, validSurf2) = try makeIOSurfaceSampleBuffer(
                width: 640, height: 360, frameStatus: .complete, ptsSeconds: 15.4
            )
            let bases = [
                withExtendedLifetime(idleSb) { CFGetRetainCount(idleSurf) },
                withExtendedLifetime(blankSb) { CFGetRetainCount(blankSurf) },
                withExtendedLifetime(valid1) { CFGetRetainCount(validSurf1) },
                withExtendedLifetime(suspSb) { CFGetRetainCount(suspSurf) },
                withExtendedLifetime(valid2) { CFGetRetainCount(validSurf2) },
            ]

            let result = try await runSyntheticScenario(
                label: "Synthetic SkipsAndValid",
                start: { _, capture in
                    capture.handleSampleBuffer(idleSb)
                    capture.handleSampleBuffer(blankSb)
                    capture.handleSampleBuffer(valid1)
                    capture.handleSampleBuffer(suspSb)
                    capture.handleSampleBuffer(valid2)
                }
            )
            try expect(result.exitCode == 0, "incomplete-frame skips alongside valid frames must exit 0")
            let summaryLine = result.transcript.first { $0.stream == "stdout" }?.line ?? ""
            try expect(summaryLine.contains("submitted=2") && (summaryLine.contains("consumed=1") || summaryLine.contains("consumed=2")) && summaryLine.contains("released=2") && summaryLine.contains("skipped=3") && summaryLine.contains("sampleErrors=0") && summaryLine.contains("errors=0"),
                       "skips+valid summary mismatch: \(summaryLine)")
            try expect(result.transcript.filter { $0.stream == "stderr" }.isEmpty,
                       "skips+valid capture must not emit stderr")
            let after = [
                withExtendedLifetime(idleSb) { CFGetRetainCount(idleSurf) },
                withExtendedLifetime(blankSb) { CFGetRetainCount(blankSurf) },
                withExtendedLifetime(valid1) { CFGetRetainCount(validSurf1) },
                withExtendedLifetime(suspSb) { CFGetRetainCount(suspSurf) },
                withExtendedLifetime(valid2) { CFGetRetainCount(validSurf2) },
            ]
            try expect(after == bases, "skips+valid capture must restore all IOSurface retain counts 1:1 (expected \(bases), got \(after))")
            try expectBridgeClosed(result.bridge, "skips+valid capture")
        }

        // 12b. Recoverable sample error alongside valid frame with no terminal error -> exit 0.
        do {
            let (cpuSb, _) = try makeSampleBuffer(
                width: 640, height: 360, iosurfaceBacked: false, frameStatus: .complete, ptsSeconds: 16.0
            )
            let (validSb, validSurf) = try makeIOSurfaceSampleBuffer(
                width: 640, height: 360, frameStatus: .complete, ptsSeconds: 16.1
            )
            let baseRetain = withExtendedLifetime(validSb) { CFGetRetainCount(validSurf) }

            let result = try await runSyntheticScenario(
                label: "Synthetic RecoverableSampleError",
                start: { _, capture in
                    capture.handleSampleBuffer(cpuSb)
                    capture.handleSampleBuffer(validSb)
                }
            )
            try expect(result.exitCode == 0, "recoverable sample error alongside valid frame must exit 0")
            let summaryLine = result.transcript.first { $0.stream == "stdout" }?.line ?? ""
            let stderrLines = result.transcript.filter { $0.stream == "stderr" }.map(\.line)
            try expect(summaryLine.contains("submitted=1") && summaryLine.contains("consumed=1") && summaryLine.contains("sampleErrors=1") && summaryLine.contains("errors=1"),
                       "recoverable sample error summary mismatch: \(summaryLine)")
            try expect(stderrLines.contains { $0.contains("lastSampleError:") } && !stderrLines.contains { $0.hasPrefix("ERROR:") },
                       "recoverable sample error should log diagnostic without failing CLI")
            let afterRetain = withExtendedLifetime(validSb) { CFGetRetainCount(validSurf) }
            try expect(afterRetain == baseRetain, "recoverable sample error capture must restore IOSurface retain count 1:1 (expected \(baseRetain), got \(afterRetain))")
            try expectBridgeClosed(result.bridge, "recoverable sample error")
        }
    }

    private static func runSingleWindowLifecycleSelfTests() async throws {
        // 13a. Window catalog filtering excludes invisible, zero-size, blank-title, minimized,
        // cloaked, non-zero window layer (status bar / overlay), and system chrome apps.
        let catalog: [LumeMacWindowInfo] = [
            LumeMacWindowInfo(window_id: 0, pid: 10, title: "ZeroID", app_name: "Code", x: 0, y: 0, width: 800, height: 600),
            LumeMacWindowInfo(window_id: 11, pid: 11, title: "Offscreen", app_name: "Code", x: 0, y: 0, width: 800, height: 600, visible: false),
            LumeMacWindowInfo(window_id: 12, pid: 12, title: "ZeroW", app_name: "Code", x: 0, y: 0, width: 0, height: 600),
            LumeMacWindowInfo(window_id: 13, pid: 13, title: "   ", app_name: "Code", x: 0, y: 0, width: 800, height: 600),
            LumeMacWindowInfo(window_id: 14, pid: 14, title: "Minimized", app_name: "Safari", x: 0, y: 0, width: 800, height: 600, minimized: true),
            LumeMacWindowInfo(window_id: 15, pid: 15, title: "StatusBar", app_name: "MenuBar", x: 0, y: 0, width: 1920, height: 24, window_layer: 25),
            LumeMacWindowInfo(window_id: 16, pid: 16, title: "Control Center", app_name: "Control Center", x: 0, y: 0, width: 320, height: 480),
            LumeMacWindowInfo(window_id: 101, pid: 500, title: "LumeWorkspace — main.swift", app_name: "Xcode", x: 100, y: 80, width: 1440, height: 900, dpi: 144),
            LumeMacWindowInfo(window_id: 202, pid: 600, title: "Terminal — zsh", app_name: "Terminal", x: 40, y: 40, width: 1024, height: 768, dpi: 144),
        ]

        let filtered = LumeMacWindowCatalog.filterCapturable(catalog)
        try expect(filtered.count == 2, "expected 2 capturable macOS windows, got \(filtered.count)")
        try expect(filtered[0].window_id == 101 && filtered[1].window_id == 202, "unexpected filtered window IDs")

        // 13b. --list-windows JSON encoding excludes invalid windows and preserves schema.
        let jsonText = try LumeMacWindowCatalog.encodeJSON(catalog)
        try expect(jsonText.contains("\"window_id\":101") && jsonText.contains("\"window_id\":202"),
                   "encoded window JSON missing capturable windows")
        try expect(!jsonText.contains("StatusBar") && !jsonText.contains("Control Center") && !jsonText.contains("Offscreen"),
                   "encoded window JSON leaked filtered windows")

        // 13c. Selection by --window-id and --window-title (exact & substring, rejects uncapturable).
        try expect(LumeMacWindowCatalog.select(from: catalog, windowId: 15) == nil,
                   "status bar window must not be selectable by ID")
        try expect(LumeMacWindowCatalog.select(from: catalog, windowId: 101)?.app_name == "Xcode",
                   "selection by window ID failed")
        try expect(LumeMacWindowCatalog.select(from: catalog, titleQuery: "main.swift")?.window_id == 101,
                   "selection by title substring failed")
        try expect(LumeMacWindowCatalog.select(from: catalog, titleQuery: "terminal")?.window_id == 202,
                   "selection by app/title failed")

        // 13d. Single-window resize -> lume_direct_tile_reconfigure + updated tile.upsert,
        // followed by window close/interruption -> tile.upsert with single_window:true, online:false.
        let bridge = try LumeDirectTileBridge(
            tileId: 7,
            width: 1440,
            height: 900,
            label: "Xcode: main.swift",
            singleWindow: true
        )
        let resizeEvents = LockedArray<String>()
        bridge.setResizeHandler { _, _, upsert in
            resizeEvents.append(upsert)
        }
        let closedEvents = LockedArray<String>()
        let capture = LumeScreenCaptureStream(bridge: bridge) { offlineUpsert in
            closedEvents.append(offlineUpsert)
        }

        let (sbInitial, surfInitial) = try makeIOSurfaceSampleBuffer(
            width: 1440, height: 900, frameStatus: .complete, ptsSeconds: 20.0
        )
        let (sbResized, surfResized) = try makeIOSurfaceSampleBuffer(
            width: 1920, height: 1080, frameStatus: .complete, ptsSeconds: 20.1
        )
        let initBase = withExtendedLifetime(sbInitial) { CFGetRetainCount(surfInitial) }
        let resBase = withExtendedLifetime(sbResized) { CFGetRetainCount(surfResized) }

        capture.handleSampleBuffer(sbInitial)
        capture.handleSampleBuffer(sbResized)
        let dims = bridge.currentDimensions()
        try expect(dims.width == 1920 && dims.height == 1080 && dims.resizeCount == 1,
                   "single-window resize did not reconfigure bridge dimensions")
        let recordedResizes = resizeEvents.snapshot()
        try expect(recordedResizes.count == 1 &&
                   recordedResizes[0].contains("\"width\":1920") &&
                   recordedResizes[0].contains("\"height\":1080") &&
                   recordedResizes[0].contains("\"single_window\":true") &&
                   recordedResizes[0].contains("\"online\":true"),
                   "single-window resize did not emit expected tile.upsert: \(recordedResizes)")

        // Simulate window close / ScreenCaptureKit interruption -> offline tile.upsert.
        capture.handleStreamStop(error: SyntheticStreamError.disconnected("target window closed"))
        let recordedClosed = closedEvents.snapshot()
        try expect(recordedClosed.count == 1 &&
                   recordedClosed[0].contains("\"tile_id\":7") &&
                   recordedClosed[0].contains("\"single_window\":true") &&
                   recordedClosed[0].contains("\"online\":false"),
                   "window close did not emit single_window:true, online:false tile.upsert: \(recordedClosed)")

        let finalOffline = try bridge.emitOfflineUpsertAndClose()
        try expect(finalOffline.contains("\"single_window\":true") && finalOffline.contains("\"online\":false"),
                   "emitOfflineUpsertAndClose did not format offline single-window tile.upsert")
        try expectBridgeClosed(bridge, "single-window close lifecycle")

        let initAfter = withExtendedLifetime(sbInitial) { CFGetRetainCount(surfInitial) }
        let resAfter = withExtendedLifetime(sbResized) { CFGetRetainCount(surfResized) }
        try expect(initAfter == initBase && resAfter == resBase,
                   "single-window resize/close leaked IOSurface retains")

        // 13e. Invalid/non-finite/null/out-of-range CGRect bounds must not trap and are filtered out.
        let badRects: [CGRect] = [
            .null,
            .infinite,
            CGRect(x: CGFloat.nan, y: 0, width: 100, height: 100),
            CGRect(x: 0, y: CGFloat.infinity, width: 100, height: 100),
            CGRect(x: 0, y: 0, width: -10, height: 100),
            CGRect(x: 1e20, y: -1e20, width: 1e20, height: 100),
        ]
        for (idx, rect) in badRects.enumerated() {
            let info = LumeMacWindowCatalog.makeWindowInfo(
                windowId: UInt32(900 + idx),
                pid: 99,
                title: "BadRect \(idx)",
                appName: "TestApp",
                frame: rect,
                isOnScreen: true,
                windowLayer: 0,
                scaleFactor: 2.0
            )
            try expect(!LumeMacWindowCatalog.isCapturable(info) && info.width == 0 && info.height == 0,
                       "bad CGRect[\(idx)] was not rejected safely")
        }
        let scaledInfo = LumeMacWindowCatalog.makeWindowInfo(
            windowId: 950,
            pid: 99,
            title: "Retina Window",
            appName: "Xcode",
            frame: CGRect(x: 10, y: 20, width: 800, height: 600),
            isOnScreen: true,
            windowLayer: 0,
            scaleFactor: 2.0
        )
        try expect(scaledInfo.width == 1600 && scaledInfo.height == 1200 && scaledInfo.dpi == 144 && !scaledInfo.minimized,
                   "scaled window info geometry/DPI mismatch")

        // 13f. >128-byte UTF-8 Chinese/Emoji & worst-case JSON-escaped 128-byte labels + paused resize guard + lock safety.
        let longCnTitle = String(repeating: "中文窗口标题🚀", count: 20)
        let longWin = LumeMacWindowInfo(
            window_id: 951, pid: 100, title: longCnTitle, app_name: "LumeIDE",
            x: 0, y: 0, width: 1280, height: 720
        )
        let truncatedLabel = LumeMacWindowCatalog.tileLabel(for: longWin)
        try expect(!truncatedLabel.isEmpty && truncatedLabel.utf8.count <= Int(LUME_DIRECT_MAX_LABEL),
                   "UTF-8 tileLabel exceeded 128 bytes: \(truncatedLabel.utf8.count)")
        let longBridge = try LumeDirectTileBridge(
            tileId: 8, width: 1280, height: 720, label: truncatedLabel, singleWindow: true
        )
        let longUpsert = try longBridge.formatTileUpsertNDJSON(online: true)
        try expect(longUpsert.contains("\"tile_id\":8") && longUpsert.contains("\"single_window\":true"),
                   "truncated UTF-8 label tile.upsert failed")
        longBridge.close()

        // Worst-case 128-byte label with quotes/backslashes/control chars needs >512B buffer (now 1024B).
        let worstCaseLabel = String(repeating: "\u{0001}\"\\A", count: 32) // 128 bytes -> ~384+ escaped bytes
        try expect(worstCaseLabel.utf8.count == 128, "worst-case label setup mismatch")
        let escBridge = try LumeDirectTileBridge(
            tileId: 9, width: 800, height: 600, label: worstCaseLabel, singleWindow: true
        )
        let escResizeEvents = LockedArray<String>()
        escBridge.setResizeHandler { _, _, u in escResizeEvents.append(u) }
        // Paused bridge must return .paused without reconfiguring or invoking onResize.
        try escBridge.setVisibility(.hidden)
        let (sbWhilePaused, surfWhilePaused) = try makeIOSurfaceSampleBuffer(
            width: 1024, height: 768, frameStatus: .complete, ptsSeconds: 21.0
        )
        let pausedRetainBefore = withExtendedLifetime(sbWhilePaused) { CFGetRetainCount(surfWhilePaused) }
        let pausedRes = try escBridge.submitSampleBuffer(sbWhilePaused)
        try expect(pausedRes == .paused, "paused submit with different size must return .paused")
        try expect(escBridge.currentDimensions().width == 800 && escBridge.currentDimensions().resizeCount == 0 &&
                   escResizeEvents.snapshot().isEmpty,
                   "paused submit must not trigger reconfigure or onResize")
        let pausedRetainAfter = withExtendedLifetime(sbWhilePaused) { CFGetRetainCount(surfWhilePaused) }
        try expect(pausedRetainAfter == pausedRetainBefore, "paused submit leaked IOSurface retain")

        // Resume + reconfigure with worst-case escaped label succeeds and leaves lock unlocked.
        try escBridge.setVisibility(.focus)
        let escUpsert = try escBridge.reconfigure(width: 1024, height: 768)
        try expect(escUpsert.contains("\\u0001") && escUpsert.contains("\"width\":1024"),
                   "worst-case escaped label reconfigure failed")
        escBridge.close()
        // Throwing reconfigure after close must not leak NSLock (subsequent calls must not deadlock).
        var threwClosed = false
        do {
            _ = try escBridge.reconfigure(width: 640, height: 480)
        } catch LumeDirectMacError.closed {
            threwClosed = true
        }
        try expect(threwClosed, "reconfigure after close must throw .closed")
        _ = escBridge.currentDimensions() // Proves lock was released on throw.
    }

    private final class LockedArray<T: Sendable>: @unchecked Sendable {
        private let lock = NSLock()
        private var items: [T] = []
        func append(_ item: T) {
            lock.lock()
            items.append(item)
            lock.unlock()
        }
        func snapshot() -> [T] {
            lock.lock()
            defer { lock.unlock() }
            return items
        }
    }

    private static func listWindowsJSON(stdout: (String) -> Void = { print($0) }) async throws {
        let content = try await SCShareableContent.excludingDesktopWindows(true, onScreenWindowsOnly: true)
        let windows = content.windows.map { LumeMacWindowCatalog.fromSCWindow($0) }
        stdout(try LumeMacWindowCatalog.encodeJSON(windows))
    }

    private static func listDisplays() async throws {
        let content = try await SCShareableContent.excludingDesktopWindows(false, onScreenWindowsOnly: true)
        print("Displays (\(content.displays.count)):")
        for (i, d) in content.displays.enumerated() {
            print("  [\(i)] displayID=\(d.displayID) \(d.width)x\(d.height)")
        }
        let appWindows = content.windows.filter { $0.isOnScreen && ($0.title?.isEmpty == false) }
        print("On-screen titled windows (\(appWindows.count)):")
        for w in appWindows.prefix(12) {
            let app = w.owningApplication?.applicationName ?? "unknown"
            print("  windowID=\(w.windowID) app=\(app) \(Int(w.frame.width))x\(Int(w.frame.height))")
        }
    }

    private static func emitCaptureSummary(
        _ summary: LumeCaptureSummary,
        stdout: (String) -> Void = { print($0) },
        stderr: (String) -> Void = { fputs("\($0)\n", Darwin.stderr) }
    ) {
        stdout(summary.summaryLine)
        if let err = summary.metrics.terminalError {
            stderr("  terminalError: \(err)")
        }
        if let err = summary.metrics.lastSampleError {
            stderr("  lastSampleError: \(err)")
        }
    }

    @discardableResult
    private static func runCaptureSession(
        bridge: LumeDirectTileBridge,
        capture: LumeScreenCaptureStream,
        label: String,
        duration: TimeInterval,
        pollIntervalNs: UInt64 = 8_000_000,
        start: () async throws -> Void,
        stop: () async -> Void,
        stdout: (String) -> Void = { print($0) },
        stderr: (String) -> Void = { fputs("\($0)\n", Darwin.stderr) }
    ) async throws -> LumeCaptureSummary {
        defer { bridge.close() }
        try await start()

        var consumedCount: UInt64 = 0
        var loopError: Error?
        let deadline = Date().addingTimeInterval(duration)
        do {
            while Date() < deadline {
                if let frame = try bridge.consumeLatest() {
                    consumedCount += 1
                    try bridge.releaseFrame(frame.token)
                }
                if capture.metrics().terminalError != nil {
                    break
                }
                try await Task.sleep(nanoseconds: pollIntervalNs)
            }
        } catch {
            loopError = error
        }

        await stop()

        // Drain any remaining frame before collecting stats and closing.
        var drainError: Error?
        do {
            while let tail = try bridge.consumeLatest() {
                consumedCount += 1
                try bridge.releaseFrame(tail.token)
            }
        } catch {
            drainError = error
        }

        let st = try bridge.stats()
        let m = capture.metrics()
        bridge.close()

        let summary = LumeCaptureSummary(
            label: label,
            metrics: m,
            consumed: consumedCount,
            released: st.released_total,
            inFlight: st.in_flight,
            poolSubmitted: st.submitted_total
        )
        emitCaptureSummary(summary, stdout: stdout, stderr: stderr)

        if let err = loopError ?? drainError {
            throw err
        }
        try summary.validate()
        return summary
    }

    private static func runLiveCapture(
        displayIndex: Int,
        windowId: CGWindowID?,
        windowTitle: String?,
        fps: Int32,
        seconds: Int
    ) async throws {
        let content = try await SCShareableContent.excludingDesktopWindows(false, onScreenWindowsOnly: true)
        let filter: SCContentFilter
        let width: Int
        let height: Int
        let label: String
        let singleWindow: Bool

        if windowId != nil || windowTitle != nil {
            let infos = content.windows.map { LumeMacWindowCatalog.fromSCWindow($0) }
            guard let selected = LumeMacWindowCatalog.select(
                from: infos,
                windowId: windowId.map { UInt32($0) },
                titleQuery: windowTitle
            ),
            let win = content.windows.first(where: { UInt32($0.windowID) == selected.window_id }) else {
                let targetDesc = windowId.map { "windowID \($0)" } ?? "title \"\(windowTitle ?? "")\""
                throw LumeDirectMacError.captureUnavailable("capturable window (\(targetDesc)) not found")
            }
            filter = SCContentFilter(desktopIndependentWindow: win)
            width = max(1, Int(selected.width))
            height = max(1, Int(selected.height))
            label = LumeMacWindowCatalog.tileLabel(for: selected)
            singleWindow = true
        } else {
            guard displayIndex >= 0 && displayIndex < content.displays.count else {
                throw LumeDirectMacError.captureUnavailable("display index \(displayIndex) out of range (0..<\(content.displays.count))")
            }
            let disp = content.displays[displayIndex]
            filter = SCContentFilter(display: disp, excludingWindows: [])
            width = disp.width
            height = disp.height
            label = "Display \(disp.displayID)"
            singleWindow = false
        }

        let bridge = try LumeDirectTileBridge(
            tileId: 1,
            width: UInt32(width),
            height: UInt32(height),
            label: label,
            singleWindow: singleWindow
        )
        if singleWindow {
            print(try bridge.formatTileUpsertNDJSON(online: true))
            bridge.setResizeHandler { _, _, upsert in
                print(upsert)
            }
        }
        let capture = LumeScreenCaptureStream(bridge: bridge) { offlineUpsert in
            if singleWindow {
                print(offlineUpsert)
            }
        }
        _ = try await runCaptureSession(
            bridge: bridge,
            capture: capture,
            label: label,
            duration: TimeInterval(seconds),
            start: { try await capture.start(filter: filter, width: width, height: height, fps: fps) },
            stop: {
                await capture.stop()
                if singleWindow && capture.lastOfflineUpsert() == nil,
                   let offline = try? bridge.formatTileUpsertNDJSON(online: false) {
                    print(offline)
                }
            }
        )
    }
}
