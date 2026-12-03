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
        liveCapture: (Int, CGWindowID?, Int32, Int) async throws -> Void = runLiveCapture
    ) async -> Int32 {
        if args.isEmpty || args.contains("--help") || args.contains("-h") {
            printUsage(stdout: stdout)
            return 0
        }

        do {
            if args.contains("--self-test") {
                try await runSelfTest()
                stdout("[direct/macos] SELF-TEST PASSED — CMSampleBuffer -> IOSurfaceRef -> LumeFramePool & capture exit paths verified.")
                return 0
            }
            if args.contains("--list-displays") {
                try await listDisplays()
                return 0
            }
            if let idx = args.firstIndex(of: "--capture-display") {
                let displayIdx = (idx + 1 < args.count) ? (Int(args[idx + 1]) ?? 0) : 0
                let fps = parseIntArg(args, flag: "--fps", defaultVal: 60)
                let seconds = parseIntArg(args, flag: "--seconds", defaultVal: 3)
                try await liveCapture(displayIdx, nil, Int32(fps), seconds)
                return 0
            }
            if let idx = args.firstIndex(of: "--capture-window"), idx + 1 < args.count,
               let winId = CGWindowID(args[idx + 1]) {
                let fps = parseIntArg(args, flag: "--fps", defaultVal: 60)
                let seconds = parseIntArg(args, flag: "--seconds", defaultVal: 3)
                try await liveCapture(0, winId, Int32(fps), seconds)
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
          --self-test                           Headless CMSampleBuffer -> IOSurfaceRef -> LumeFramePool test (no screen permission required)
          --list-displays                       List ScreenCaptureKit shareable displays & windows
          --capture-display <index> [--fps 60] [--seconds 3]
                                                Live zero-copy display capture into LumeFramePool
          --capture-window <windowID> [--fps 60] [--seconds 3]
                                                Live zero-copy single-window capture into LumeFramePool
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
        let (idleSb, idleSurf) = try makeSampleBuffer(
            width: 1920, height: 1080, iosurfaceBacked: true, frameStatus: .idle, ptsSeconds: 1.0
        )
        let idleBefore = CFGetRetainCount(idleSurf!)
        let idleOutcome = try bridge.submitSampleBuffer(idleSb)
        try expect(idleOutcome == .skippedNonComplete, "idle frame must return .skippedNonComplete")
        try expect(CFGetRetainCount(idleSurf!) == idleBefore, "skipped frame must not leak IOSurface retain")

        // 3. Complete IOSurface-backed CMSampleBuffer -> 1:1 retain/release accounting.
        let (sb1, surf1Opt) = try makeSampleBuffer(
            width: 1920, height: 1080, iosurfaceBacked: true, frameStatus: .complete, ptsSeconds: 2.5
        )
        let surf1 = surf1Opt!
        let baseRetain = CFGetRetainCount(surf1)
        let out1 = try bridge.submitSampleBuffer(sb1)
        try expect(out1 == .submitted(seq: 1), "first frame seq must be 1")
        try expect(CFGetRetainCount(surf1) == baseRetain + 1, "pool must retain IOSurfaceRef by +1")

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
        try expect(CFGetRetainCount(surf1) == baseRetain, "releaseFrame must restore IOSurfaceRef retain count 1:1")

        // 4. Dynamic display/window resize automatically triggers reconfigure & drains stale frames.
        let (sbResize, surfResizeOpt) = try makeSampleBuffer(
            width: 1280, height: 720, iosurfaceBacked: true, frameStatus: .complete, ptsSeconds: 3.0
        )
        let surfResize = surfResizeOpt!
        let resizeBase = CFGetRetainCount(surfResize)
        let outResize = try bridge.submitSampleBuffer(sbResize)
        try expect(outResize == .submitted(seq: 2), "resized frame seq must advance monotonically")
        let consumedResize = try bridge.consumeLatest()
        try expect(consumedResize?.descriptor.width == 1280 && consumedResize?.descriptor.height == 720, "reconfigured size mismatch")
        try bridge.releaseFrame(consumedResize!.token)
        try expect(CFGetRetainCount(surfResize) == resizeBase, "resized surface retain must return 1:1")

        // 5. Hidden visibility pauses pool and rejects submissions cleanly without leaking retains.
        try bridge.setVisibility(.hidden)
        let (sbPaused, surfPausedOpt) = try makeSampleBuffer(
            width: 1280, height: 720, iosurfaceBacked: true, frameStatus: .complete, ptsSeconds: 4.0
        )
        let surfPaused = surfPausedOpt!
        let pausedBase = CFGetRetainCount(surfPaused)
        let pausedOutcome = try bridge.submitSampleBuffer(sbPaused)
        try expect(pausedOutcome == .paused, "hidden tile must return .paused")
        try expect(CFGetRetainCount(surfPaused) == pausedBase, "paused rejection must not leak retain")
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
        let (sbOld, surfOldOpt) = try makeSampleBuffer(
            width: 1280, height: 720, iosurfaceBacked: true, frameStatus: .complete, ptsSeconds: 6.0
        )
        let (sbNew, surfNewOpt) = try makeSampleBuffer(
            width: 1280, height: 720, iosurfaceBacked: true, frameStatus: .complete, ptsSeconds: 6.1
        )
        let surfOld = surfOldOpt!
        let surfNew = surfNewOpt!
        let oldBase = CFGetRetainCount(surfOld)
        let newBase = CFGetRetainCount(surfNew)
        _ = try bridge.submitSampleBuffer(sbOld)
        try expect(CFGetRetainCount(surfOld) == oldBase + 1, "pending frame must be retained")
        _ = try bridge.submitSampleBuffer(sbNew)
        try expect(CFGetRetainCount(surfOld) == oldBase, "superseded pending frame must release immediately")
        try expect(CFGetRetainCount(surfNew) == newBase + 1, "newest frame must be retained")
        let consumedNew = try bridge.consumeLatest()
        try expect(consumedNew?.descriptor.capture_ts_us == 6_100_000, "consumeLatest must yield newest frame")
        try bridge.releaseFrame(consumedNew!.token)
        try expect(CFGetRetainCount(surfNew) == newBase, "newest frame retain must return 1:1")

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
            liveCapture: { _, _, _, _ in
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
            let (sb1, surf1Opt) = try makeSampleBuffer(
                width: 640, height: 360, iosurfaceBacked: true, frameStatus: .complete, ptsSeconds: 10.0
            )
            let surf1 = surf1Opt!
            let baseRetain = CFGetRetainCount(surf1)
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
            try expect(CFGetRetainCount(surf1) == baseRetain, "valid capture must restore IOSurface retain count 1:1")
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
            let (idleSb, idleSurfOpt) = try makeSampleBuffer(
                width: 640, height: 360, iosurfaceBacked: true, frameStatus: .idle, ptsSeconds: 11.0
            )
            let (blankSb, blankSurfOpt) = try makeSampleBuffer(
                width: 640, height: 360, iosurfaceBacked: true, frameStatus: .blank, ptsSeconds: 11.1
            )
            let (suspSb, suspSurfOpt) = try makeSampleBuffer(
                width: 640, height: 360, iosurfaceBacked: true, frameStatus: .suspended, ptsSeconds: 11.2
            )
            let idleBase = CFGetRetainCount(idleSurfOpt!)
            let blankBase = CFGetRetainCount(blankSurfOpt!)
            let suspBase = CFGetRetainCount(suspSurfOpt!)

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
            try expect(CFGetRetainCount(idleSurfOpt!) == idleBase && CFGetRetainCount(blankSurfOpt!) == blankBase && CFGetRetainCount(suspSurfOpt!) == suspBase,
                       "skips-only capture must not leak IOSurface retains")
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
            let (sb1, surf1Opt) = try makeSampleBuffer(
                width: 640, height: 360, iosurfaceBacked: true, frameStatus: .complete, ptsSeconds: 13.0
            )
            let surf1 = surf1Opt!
            let baseRetain = CFGetRetainCount(surf1)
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
            try expect(CFGetRetainCount(surf1) == baseRetain, "terminal error capture must restore IOSurface retain count 1:1")
            try expectBridgeClosed(result.bridge, "terminal error after frame")
        }

        // 11b. Recoverable sample error after terminal error must not overwrite terminal error.
        do {
            let (sb1, surf1Opt) = try makeSampleBuffer(
                width: 640, height: 360, iosurfaceBacked: true, frameStatus: .complete, ptsSeconds: 14.0
            )
            let (cpuSb, _) = try makeSampleBuffer(
                width: 640, height: 360, iosurfaceBacked: false, frameStatus: .complete, ptsSeconds: 14.1
            )
            let surf1 = surf1Opt!
            let baseRetain = CFGetRetainCount(surf1)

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
            try expect(CFGetRetainCount(surf1) == baseRetain, "terminal+sample error capture must restore IOSurface retain count 1:1")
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
            let (idleSb, idleSurfOpt) = try makeSampleBuffer(
                width: 640, height: 360, iosurfaceBacked: true, frameStatus: .idle, ptsSeconds: 15.0
            )
            let (blankSb, blankSurfOpt) = try makeSampleBuffer(
                width: 640, height: 360, iosurfaceBacked: true, frameStatus: .blank, ptsSeconds: 15.1
            )
            let (valid1, validSurf1Opt) = try makeSampleBuffer(
                width: 640, height: 360, iosurfaceBacked: true, frameStatus: .complete, ptsSeconds: 15.2
            )
            let (suspSb, suspSurfOpt) = try makeSampleBuffer(
                width: 640, height: 360, iosurfaceBacked: true, frameStatus: .suspended, ptsSeconds: 15.3
            )
            let (valid2, validSurf2Opt) = try makeSampleBuffer(
                width: 640, height: 360, iosurfaceBacked: true, frameStatus: .complete, ptsSeconds: 15.4
            )
            let bases = [
                CFGetRetainCount(idleSurfOpt!),
                CFGetRetainCount(blankSurfOpt!),
                CFGetRetainCount(validSurf1Opt!),
                CFGetRetainCount(suspSurfOpt!),
                CFGetRetainCount(validSurf2Opt!),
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
                CFGetRetainCount(idleSurfOpt!),
                CFGetRetainCount(blankSurfOpt!),
                CFGetRetainCount(validSurf1Opt!),
                CFGetRetainCount(suspSurfOpt!),
                CFGetRetainCount(validSurf2Opt!),
            ]
            try expect(after == bases, "skips+valid capture must restore all IOSurface retain counts 1:1")
            try expectBridgeClosed(result.bridge, "skips+valid capture")
        }

        // 12b. Recoverable sample error alongside valid frame with no terminal error -> exit 0.
        do {
            let (cpuSb, _) = try makeSampleBuffer(
                width: 640, height: 360, iosurfaceBacked: false, frameStatus: .complete, ptsSeconds: 16.0
            )
            let (validSb, validSurfOpt) = try makeSampleBuffer(
                width: 640, height: 360, iosurfaceBacked: true, frameStatus: .complete, ptsSeconds: 16.1
            )
            let validSurf = validSurfOpt!
            let baseRetain = CFGetRetainCount(validSurf)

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
            try expect(CFGetRetainCount(validSurf) == baseRetain, "recoverable sample error capture must restore IOSurface retain count 1:1")
            try expectBridgeClosed(result.bridge, "recoverable sample error")
        }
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

    private static func runLiveCapture(displayIndex: Int, windowId: CGWindowID?, fps: Int32, seconds: Int) async throws {
        let content = try await SCShareableContent.excludingDesktopWindows(false, onScreenWindowsOnly: true)
        let filter: SCContentFilter
        let width: Int
        let height: Int
        let label: String
        let singleWindow: Bool

        if let windowId {
            guard let win = content.windows.first(where: { $0.windowID == windowId }) else {
                throw LumeDirectMacError.captureUnavailable("windowID \(windowId) not found")
            }
            filter = SCContentFilter(desktopIndependentWindow: win)
            width = max(1, Int(win.frame.width))
            height = max(1, Int(win.frame.height))
            label = win.owningApplication?.applicationName ?? "Window \(windowId)"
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
        let capture = LumeScreenCaptureStream(bridge: bridge)
        _ = try await runCaptureSession(
            bridge: bridge,
            capture: capture,
            label: label,
            duration: TimeInterval(seconds),
            start: { try await capture.start(filter: filter, width: width, height: height, fps: fps) },
            stop: { await capture.stop() }
        )
    }
}
