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
        let args = Array(CommandLine.arguments.dropFirst())
        if args.isEmpty || args.contains("--help") || args.contains("-h") {
            printUsage()
            return
        }

        do {
            if args.contains("--self-test") {
                try runSelfTest()
                print("[direct/macos] SELF-TEST PASSED — CMSampleBuffer -> IOSurfaceRef -> LumeFramePool 1:1 verified.")
                return
            }
            if args.contains("--list-displays") {
                try await listDisplays()
                return
            }
            if let idx = args.firstIndex(of: "--capture-display") {
                let displayIdx = (idx + 1 < args.count) ? (Int(args[idx + 1]) ?? 0) : 0
                let fps = parseIntArg(args, flag: "--fps", defaultVal: 60)
                let seconds = parseIntArg(args, flag: "--seconds", defaultVal: 3)
                try await runLiveCapture(displayIndex: displayIdx, windowId: nil, fps: Int32(fps), seconds: seconds)
                return
            }
            if let idx = args.firstIndex(of: "--capture-window"), idx + 1 < args.count,
               let winId = CGWindowID(args[idx + 1]) {
                let fps = parseIntArg(args, flag: "--fps", defaultVal: 60)
                let seconds = parseIntArg(args, flag: "--seconds", defaultVal: 3)
                try await runLiveCapture(displayIndex: 0, windowId: winId, fps: Int32(fps), seconds: seconds)
                return
            }
            fputs("Unknown arguments: \(args.joined(separator: " "))\n", stderr)
            printUsage()
            exit(2)
        } catch {
            fputs("ERROR: \(error)\n", stderr)
            exit(1)
        }
    }

    private static func printUsage() {
        print("""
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
                let key = Unmanaged.passUnretained(SCStreamFrameInfo.status.rawValue as CFString).toOpaque()
                let val = Unmanaged.passUnretained(NSNumber(value: frameStatus.rawValue)).toOpaque()
                CFDictionarySetValue(rawDict, key, val)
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

    private static func runSelfTest() throws {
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
        try await capture.start(filter: filter, width: width, height: height, fps: fps)

        let deadline = Date().addingTimeInterval(TimeInterval(seconds))
        var consumedCount: UInt64 = 0
        while Date() < deadline {
            if let frame = try bridge.consumeLatest() {
                consumedCount += 1
                try bridge.releaseFrame(frame.token)
            }
            try await Task.sleep(nanoseconds: 8_000_000)
        }

        await capture.stop()
        // Drain any remaining frame before closing.
        if let tail = try bridge.consumeLatest() {
            consumedCount += 1
            try bridge.releaseFrame(tail.token)
        }
        let st = try bridge.stats()
        let m = capture.metrics()
        bridge.close()
        print("[direct/macos] Live capture finished: label=\"\(label)\" submitted=\(m.submitted) consumed=\(consumedCount) released=\(st.released_total) skipped=\(m.skipped) errors=\(m.errors)")
        if let err = m.lastError {
            fputs("  lastError: \(err)\n", stderr)
        }
    }
}
