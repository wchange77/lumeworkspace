// SPDX-License-Identifier: GPL-3.0-only
//
// macOS Direct-Plug ScreenCaptureKit -> IOSurfaceRef -> Contract 1 FrameIngress bridge.
// Delivers zero-copy local display or single-window GPU surfaces directly into the
// bounded C11 LumeFramePool (<= 3 in-flight frames) without network encode/decode.

import CoreFoundation
import CoreMedia
import CoreVideo
import Dispatch
import Foundation
import IOSurface
import ScreenCaptureKit

public enum LumeDirectMacError: Error, CustomStringConvertible, Equatable {
    case invalidArgument(String)
    case cStatus(Int32, String)
    case unsupportedPixelBuffer(String)
    case closed
    case captureUnavailable(String)
    case captureFailed(String)

    public var description: String {
        switch self {
        case .invalidArgument(let msg): return "invalid argument: \(msg)"
        case .cStatus(let code, let op): return "\(op) failed with LumeDirectStatus(\(code))"
        case .unsupportedPixelBuffer(let msg): return "unsupported pixel buffer: \(msg)"
        case .closed: return "direct capture bridge is closed"
        case .captureUnavailable(let msg): return "ScreenCaptureKit unavailable: \(msg)"
        case .captureFailed(let msg): return "capture failed: \(msg)"
        }
    }
}

public struct LumeCaptureMetrics: Equatable, Sendable {
    public let submitted: UInt64
    public let skipped: UInt64
    public let sampleErrors: UInt64
    public let lastSampleError: String?
    public let terminalError: String?

    public init(
        submitted: UInt64 = 0,
        skipped: UInt64 = 0,
        sampleErrors: UInt64 = 0,
        lastSampleError: String? = nil,
        terminalError: String? = nil
    ) {
        self.submitted = submitted
        self.skipped = skipped
        self.sampleErrors = sampleErrors
        self.lastSampleError = lastSampleError
        self.terminalError = terminalError
    }

    public var errors: UInt64 {
        sampleErrors + (terminalError == nil ? 0 : 1)
    }

    public var lastError: String? {
        terminalError ?? lastSampleError
    }
}

public struct LumeCaptureSummary: Equatable, Sendable {
    public let label: String
    public let metrics: LumeCaptureMetrics
    public let consumed: UInt64
    public let released: UInt64
    public let inFlight: UInt32
    public let poolSubmitted: UInt64

    public init(
        label: String,
        metrics: LumeCaptureMetrics,
        consumed: UInt64,
        released: UInt64,
        inFlight: UInt32,
        poolSubmitted: UInt64
    ) {
        self.label = label
        self.metrics = metrics
        self.consumed = consumed
        self.released = released
        self.inFlight = inFlight
        self.poolSubmitted = poolSubmitted
    }

    public var summaryLine: String {
        "[direct/macos] Live capture finished: label=\"\(label)\" submitted=\(metrics.submitted) consumed=\(consumed) released=\(released) skipped=\(metrics.skipped) sampleErrors=\(metrics.sampleErrors) errors=\(metrics.errors)"
    }

    public func validate() throws {
        let counts = "label=\"\(label)\" submitted=\(metrics.submitted) consumed=\(consumed) released=\(released) skipped=\(metrics.skipped) sampleErrors=\(metrics.sampleErrors)"
        if let terminalError = metrics.terminalError {
            throw LumeDirectMacError.captureFailed(
                "stream stopped with error: \(terminalError) (\(counts))"
            )
        }
        if consumed == 0 || metrics.submitted == 0 {
            let detail = metrics.lastSampleError.map { "; lastSampleError=\($0)" } ?? ""
            throw LumeDirectMacError.captureFailed(
                "no consumable frames captured during window\(detail) (\(counts))"
            )
        }
        if inFlight != 0 || poolSubmitted != released {
            throw LumeDirectMacError.captureFailed(
                "frame pool accounting mismatch: inFlight=\(inFlight) poolSubmitted=\(poolSubmitted) released=\(released) (\(counts))"
            )
        }
    }
}

public enum LumeSubmitOutcome: Equatable, Sendable {
    case submitted(seq: UInt64)
    case skippedNonComplete
    case paused
}

public enum LumeDirectTileVisibility: Sendable {
    case focus
    case peripheral
    case hidden

    var cValue: LumeDirectVisibility {
        switch self {
        case .focus: return LUME_DIRECT_VIS_FOCUS
        case .peripheral: return LUME_DIRECT_VIS_PERIPHERAL
        case .hidden: return LUME_DIRECT_VIS_HIDDEN
        }
    }

    var targetFps: Int32 {
        switch self {
        case .focus: return 60
        case .peripheral: return 15
        case .hidden: return 1
        }
    }
}

public struct LumeConsumedSurface: @unchecked Sendable {
    public let descriptor: LumeFrameDescriptor
    public let token: LumeFrameToken
}

/// Thread-safe Swift owner of one Contract 1 direct-plug local capture tile backed
/// by Apple IOSurfaceRef retain/release hooks (`LUME_HANDLE_IOSURFACE = 3`).
public final class LumeDirectTileBridge: @unchecked Sendable {
    private let lock = NSLock()
    private var session: OpaquePointer?
    private let tileId: UInt32
    private var width: UInt32
    private var height: UInt32
    private var singleWindow: Bool
    private var format: LumePixelFormat
    private var closed = false

    public init(
        tileId: UInt32,
        width: UInt32,
        height: UInt32,
        label: String,
        singleWindow: Bool = false,
        format: LumePixelFormat = LUME_FMT_BGRA8,
        poolCapacity: UInt32 = 3
    ) throws {
        guard tileId > 0, width > 0, height > 0 else {
            throw LumeDirectMacError.invalidArgument("tileId, width, and height must be > 0")
        }
        guard poolCapacity >= 1 && poolCapacity <= 3 else {
            throw LumeDirectMacError.invalidArgument("poolCapacity must be in 1...3")
        }

        var rawSession: OpaquePointer?
        let createRc = lume_direct_session_create(&rawSession)
        guard createRc == LUME_DIRECT_OK, let created = rawSession else {
            throw LumeDirectMacError.cStatus(createRc.rawValue, "lume_direct_session_create")
        }

        let attachRc: LumeDirectStatus = label.withCString { cLabel in
            var cfg = LumeDirectTileConfig(
                tile_id: tileId,
                width: width,
                height: height,
                format: format,
                handle_kind: LUME_HANDLE_IOSURFACE,
                pool_capacity: poolCapacity,
                label: cLabel,
                single_window: singleWindow,
                hooks: lume_direct_iosurface_hooks()
            )
            return lume_direct_tile_attach(created, &cfg)
        }
        guard attachRc == LUME_DIRECT_OK else {
            lume_direct_session_destroy(created)
            throw LumeDirectMacError.cStatus(attachRc.rawValue, "lume_direct_tile_attach")
        }

        self.session = created
        self.tileId = tileId
        self.width = width
        self.height = height
        self.singleWindow = singleWindow
        self.format = format
    }

    deinit {
        close()
    }

    public func close() {
        lock.lock()
        defer { lock.unlock() }
        if !closed, let s = session {
            lume_direct_session_destroy(s)
            session = nil
            closed = true
        }
    }

    public func setVisibility(_ visibility: LumeDirectTileVisibility) throws {
        lock.lock()
        defer { lock.unlock() }
        guard !closed, let s = session else { throw LumeDirectMacError.closed }
        let rc = lume_direct_tile_set_visibility(s, tileId, visibility.cValue)
        guard rc == LUME_DIRECT_OK else {
            throw LumeDirectMacError.cStatus(rc.rawValue, "lume_direct_tile_set_visibility")
        }
    }

    /// Submits a raw IOSurfaceRef zero-copy into the tile's bounded LumeFramePool.
    /// Automatically reconfigures the tile (draining stale-resolution pending frames)
    /// when the display or window resizes.
    public func submitIOSurface(
        _ surface: IOSurfaceRef,
        captureTsUs: UInt64 = LumeDirectTileBridge.monotonicMicros()
    ) throws -> LumeSubmitOutcome {
        lock.lock()
        defer { lock.unlock() }
        guard !closed, let s = session else { throw LumeDirectMacError.closed }

        let surfW = IOSurfaceGetWidth(surface)
        let surfH = IOSurfaceGetHeight(surface)
        guard surfW > 0, surfH > 0, surfW <= Int(UInt32.max), surfH <= Int(UInt32.max) else {
            throw LumeDirectMacError.invalidArgument("IOSurface has zero or out-of-range dimensions")
        }
        let uW = UInt32(surfW)
        let uH = UInt32(surfH)
        if uW != width || uH != height {
            let reconfRc = lume_direct_tile_reconfigure(s, tileId, uW, uH, singleWindow)
            guard reconfRc == LUME_DIRECT_OK else {
                throw LumeDirectMacError.cStatus(reconfRc.rawValue, "lume_direct_tile_reconfigure")
            }
            width = uW
            height = uH
        }

        var seq: UInt64 = 0
        let rawPtr = Unmanaged.passUnretained(surface).toOpaque()
        let rc = lume_direct_iosurface_submit(s, tileId, rawPtr, captureTsUs, &seq)
        if rc == LUME_DIRECT_ERR_PAUSED {
            return .paused
        }
        guard rc == LUME_DIRECT_OK else {
            throw LumeDirectMacError.cStatus(rc.rawValue, "lume_direct_iosurface_submit")
        }
        return .submitted(seq: seq)
    }

    /// Hot path for ScreenCaptureKit `SCStreamOutput`: validates frame status, extracts
    /// the backing `IOSurfaceRef` without copying pixels, and submits into `LumeFramePool`.
    @available(macOS 13.0, *)
    public func submitSampleBuffer(_ sampleBuffer: CMSampleBuffer) throws -> LumeSubmitOutcome {
        if let attachments = CMSampleBufferGetSampleAttachmentsArray(sampleBuffer, createIfNecessary: false)
            as? [[SCStreamFrameInfo: Any]],
           let statusRaw = attachments.first?[.status] as? Int,
           let status = SCFrameStatus(rawValue: statusRaw),
           status != .complete {
            return .skippedNonComplete
        }

        guard let imageBuffer = CMSampleBufferGetImageBuffer(sampleBuffer) else {
            throw LumeDirectMacError.unsupportedPixelBuffer("CMSampleBuffer has no CVImageBuffer")
        }
        let pixelFmt = CVPixelBufferGetPixelFormatType(imageBuffer)
        let expectedFmt: OSType = (format == LUME_FMT_NV12)
            ? kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange
            : kCVPixelFormatType_32BGRA
        let isAllowedNV12 = (format == LUME_FMT_NV12) &&
            (pixelFmt == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
             pixelFmt == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange)
        if pixelFmt != expectedFmt && !isAllowedNV12 {
            throw LumeDirectMacError.unsupportedPixelBuffer("unexpected CVPixelFormat \(pixelFmt)")
        }

        guard let unmanagedSurf = CVPixelBufferGetIOSurface(imageBuffer) else {
            throw LumeDirectMacError.unsupportedPixelBuffer("CVPixelBuffer is not IOSurface-backed")
        }
        let surface = unmanagedSurf.takeUnretainedValue()
        let pts = CMSampleBufferGetPresentationTimeStamp(sampleBuffer)
        let tsUs: UInt64
        if pts.isValid && pts.isNumeric && pts.seconds >= 0 {
            tsUs = UInt64(pts.seconds * 1_000_000.0)
        } else {
            tsUs = LumeDirectTileBridge.monotonicMicros()
        }
        return try submitIOSurface(surface, captureTsUs: tsUs)
    }

    public func consumeLatest() throws -> LumeConsumedSurface? {
        lock.lock()
        defer { lock.unlock() }
        guard !closed, let s = session else { throw LumeDirectMacError.closed }
        var desc = LumeFrameDescriptor()
        var token: LumeFrameToken = 0
        let rc = lume_direct_consume_latest(s, tileId, &desc, &token)
        if rc == LUME_DIRECT_EMPTY {
            return nil
        }
        guard rc == LUME_DIRECT_OK else {
            throw LumeDirectMacError.cStatus(rc.rawValue, "lume_direct_consume_latest")
        }
        return LumeConsumedSurface(descriptor: desc, token: token)
    }

    public func releaseFrame(_ token: LumeFrameToken) throws {
        lock.lock()
        defer { lock.unlock() }
        guard !closed, let s = session else { throw LumeDirectMacError.closed }
        let rc = lume_direct_release_frame(s, tileId, token)
        guard rc == LUME_DIRECT_OK else {
            throw LumeDirectMacError.cStatus(rc.rawValue, "lume_direct_release_frame")
        }
    }

    public func stats() throws -> LumeFramePoolStats {
        lock.lock()
        defer { lock.unlock() }
        guard !closed, let s = session else { throw LumeDirectMacError.closed }
        var st = LumeFramePoolStats()
        let rc = lume_direct_tile_get_stats(s, tileId, &st)
        guard rc == LUME_DIRECT_OK else {
            throw LumeDirectMacError.cStatus(rc.rawValue, "lume_direct_tile_get_stats")
        }
        return st
    }

    public func formatTileUpsertNDJSON(online: Bool) throws -> String {
        lock.lock()
        defer { lock.unlock() }
        guard !closed, let s = session else { throw LumeDirectMacError.closed }
        var buf = [CChar](repeating: 0, count: 512)
        var outLen: Int = 0
        let rc = buf.withUnsafeMutableBufferPointer { ptr in
            lume_direct_format_tile_upsert_ndjson(s, tileId, online, ptr.baseAddress, ptr.count, &outLen)
        }
        guard rc == LUME_DIRECT_OK else {
            throw LumeDirectMacError.cStatus(rc.rawValue, "lume_direct_format_tile_upsert_ndjson")
        }
        let bytes = buf.prefix(outLen).map { UInt8(bitPattern: $0) }
        return String(decoding: bytes, as: UTF8.self)
    }

    public static func monotonicMicros() -> UInt64 {
        clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1_000
    }
}

/// Live macOS ScreenCaptureKit stream feeding GPU IOSurfaceRef frames straight into
/// `LumeDirectTileBridge` with zero CPU pixel copies.
@available(macOS 13.0, *)
public final class LumeScreenCaptureStream: NSObject, SCStreamOutput, SCStreamDelegate, @unchecked Sendable {
    private let bridge: LumeDirectTileBridge
    private let queue = DispatchQueue(label: "org.lumeworkspace.direct.sck", qos: .userInteractive)
    private let stateLock = NSLock()
    private var stream: SCStream?
    private var lastFilter: SCContentFilter?
    private var lastWidth: Int = 0
    private var lastHeight: Int = 0
    private var submittedCount: UInt64 = 0
    private var skippedCount: UInt64 = 0
    private var sampleErrorCount: UInt64 = 0
    private var lastSampleError: String?
    private var terminalError: String?

    public init(bridge: LumeDirectTileBridge) {
        self.bridge = bridge
        super.init()
    }

    public func start(filter: SCContentFilter, width: Int, height: Int, fps: Int32 = 60) async throws {
        let cfg = SCStreamConfiguration()
        cfg.width = max(1, width)
        cfg.height = max(1, height)
        cfg.pixelFormat = kCVPixelFormatType_32BGRA
        cfg.queueDepth = 3 // Matches Contract 1 LUME_FRAME_POOL_MAX_IN_FLIGHT.
        cfg.showsCursor = true
        cfg.minimumFrameInterval = CMTime(value: 1, timescale: max(1, fps))

        let newStream = SCStream(filter: filter, configuration: cfg, delegate: self)
        try newStream.addStreamOutput(self, type: .screen, sampleHandlerQueue: queue)
        stateLock.withLock {
            self.stream = newStream
            self.lastFilter = filter
            self.lastWidth = max(1, width)
            self.lastHeight = max(1, height)
        }
        do {
            try await newStream.startCapture()
        } catch {
            stateLock.withLock {
                if self.stream === newStream {
                    self.stream = nil
                }
            }
            throw error
        }
    }

    public func updateVisibility(_ visibility: LumeDirectTileVisibility) async throws {
        try bridge.setVisibility(visibility)
        let snapshot = stateLock.withLock { (self.stream, self.lastFilter, self.lastWidth, self.lastHeight) }
        if visibility == .hidden {
            if let activeStream = snapshot.0 {
                try await activeStream.stopCapture()
                stateLock.withLock { self.stream = nil }
            }
            return
        }
        if let activeStream = snapshot.0 {
            let cfg = SCStreamConfiguration()
            cfg.width = max(1, snapshot.2)
            cfg.height = max(1, snapshot.3)
            cfg.pixelFormat = kCVPixelFormatType_32BGRA
            cfg.queueDepth = 3
            cfg.showsCursor = true
            cfg.minimumFrameInterval = CMTime(value: 1, timescale: visibility.targetFps)
            try await activeStream.updateConfiguration(cfg)
        } else if let filter = snapshot.1 {
            try await start(filter: filter, width: snapshot.2, height: snapshot.3, fps: visibility.targetFps)
        }
    }

    public func stop() async {
        let activeStream = stateLock.withLock { () -> SCStream? in
            let s = self.stream
            self.stream = nil
            return s
        }
        if let activeStream {
            try? await activeStream.stopCapture()
        }
        // Flush any already-queued sample callbacks before callers drain/close the bridge.
        await withCheckedContinuation { (cont: CheckedContinuation<Void, Never>) in
            queue.async { cont.resume() }
        }
    }

    public func metrics() -> LumeCaptureMetrics {
        stateLock.withLock {
            LumeCaptureMetrics(
                submitted: submittedCount,
                skipped: skippedCount,
                sampleErrors: sampleErrorCount,
                lastSampleError: lastSampleError,
                terminalError: terminalError
            )
        }
    }

    /// Ingests a screen sample buffer into the tile bridge. Recoverable skips
    /// (incomplete/paused frames) and sample-level errors are tracked separately
    /// from terminal stream-stop errors.
    public func handleSampleBuffer(_ sampleBuffer: CMSampleBuffer) {
        do {
            let outcome = try bridge.submitSampleBuffer(sampleBuffer)
            stateLock.withLock {
                switch outcome {
                case .submitted:
                    submittedCount += 1
                case .skippedNonComplete, .paused:
                    skippedCount += 1
                }
            }
        } catch {
            stateLock.withLock {
                sampleErrorCount += 1
                lastSampleError = "\(error)"
            }
        }
    }

    /// Records a terminal stream-stop error without allowing subsequent sample
    /// errors to overwrite the root stream failure.
    public func handleStreamStop(error: Error) {
        stateLock.withLock {
            if terminalError == nil {
                terminalError = "\(error)"
            }
        }
    }

    public func stream(_ stream: SCStream, didOutputSampleBuffer sampleBuffer: CMSampleBuffer, of type: SCStreamOutputType) {
        guard type == .screen else { return }
        handleSampleBuffer(sampleBuffer)
    }

    public func stream(_ stream: SCStream, didStopWithError error: Error) {
        stateLock.withLock {
            if self.stream === stream {
                self.stream = nil
            }
            if terminalError == nil {
                terminalError = "\(error)"
            }
        }
    }
}
