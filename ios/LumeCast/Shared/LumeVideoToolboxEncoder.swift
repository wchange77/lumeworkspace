// SPDX-License-Identifier: GPL-3.0-only

import CoreMedia
import CoreVideo
import Foundation
import VideoToolbox

/// Hardware `VTCompressionSession` encoder producing Annex-B access units for `LAU1`.
///
/// Key invariants:
/// - H.264 (`kCMVideoCodecType_H264`) by default; H.265 (`kCMVideoCodecType_HEVC`) opt-in.
/// - `RealTime = true`, `AllowFrameReordering = false` (zero B-frame latency).
/// - Strict 0 bps when paused (`hidden` visibility): incoming frames are dropped before
///   entering `VTCompressionSession`.
/// - Dynamic bitrate and FPS cap updates apply in-place; dimension or codec changes
///   reconfigure cleanly and emit an immediate IDR with prepended VPS/SPS/PPS.
/// - Bounded in-flight frame cap protects the ReplayKit Broadcast Upload Extension's
///   strict 50 MB memory budget alongside `LumeAUMediaSender`'s bounded transport admission.
public final class LumeVideoToolboxEncoder: @unchecked Sendable {
    public struct EncodedAccessUnit: Sendable {
        public let codec: LumeAUFraming.Codec
        public let annexB: Data
        public let isKeyFrame: Bool
        public let captureTimestampUS: UInt64
        public let width: Int
        public let height: Int
    }

    public enum EncoderError: Error, CustomStringConvertible {
        case unsupportedCodec
        case sessionCreationFailed(OSStatus)
        case propertyConfigurationFailed(String, OSStatus)
        case encodeFailed(OSStatus)
        case missingBlockBuffer
        case blockBufferCopyFailed(OSStatus)
        case missingFormatDescription

        public var description: String {
            switch self {
            case .unsupportedCodec:
                return "Unsupported video codec (expected H.264 or H.265)"
            case .sessionCreationFailed(let st):
                return "VTCompressionSessionCreate failed (OSStatus \(st))"
            case .propertyConfigurationFailed(let key, let st):
                return "VTSessionSetProperty(\(key)) failed (OSStatus \(st))"
            case .encodeFailed(let st):
                return "VTCompressionSessionEncodeFrame failed (OSStatus \(st))"
            case .missingBlockBuffer:
                return "Encoded CMSampleBuffer lacked a CMBlockBuffer"
            case .blockBufferCopyFailed(let st):
                return "CMBlockBufferCopyDataBytes failed (OSStatus \(st))"
            case .missingFormatDescription:
                return "Encoded CMSampleBuffer lacked a CMFormatDescription"
            }
        }
    }

    private static let maxInFlightFrames = 3
    private static let minBitrateKbps = 100
    private static let maxBitrateKbpsLimit = 50_000
    private static let minFPS = 1
    private static let maxFPSLimit = 120

    private let queue = DispatchQueue(label: "org.lumeworkspace.cast.vtencoder", qos: .userInteractive)
    private let callbackQueue = DispatchQueue(label: "org.lumeworkspace.cast.vtencoder.cb", qos: .userInitiated)
    private let stateLock = NSLock()
    private var inFlightCount = 0
    private var atomicStoppedOrPaused = true

    private var session: VTCompressionSession?
    private var codec: LumeAUFraming.Codec
    private var width: Int32 = 0
    private var height: Int32 = 0
    private var targetFPS: Int
    private var maxBitrateKbps: Int
    private var isPaused: Bool = true
    private var forceNextIDR: Bool = true
    private var lastEncodedPTSSeconds: Double?
    private var isInvalidated: Bool = false

    private let onAccessUnit: @Sendable (EncodedAccessUnit) -> Void
    private let onError: (@Sendable (Error) -> Void)?

    public init(
        codec: LumeAUFraming.Codec = .h264,
        targetFPS: Int = 60,
        maxBitrateKbps: Int = 8000,
        onAccessUnit: @escaping @Sendable (EncodedAccessUnit) -> Void,
        onError: (@Sendable (Error) -> Void)? = nil
    ) {
        self.codec = (codec == .h265) ? .h265 : .h264
        self.targetFPS = Self.clamp(targetFPS, min: Self.minFPS, max: Self.maxFPSLimit)
        self.maxBitrateKbps = Self.clamp(maxBitrateKbps, min: Self.minBitrateKbps, max: Self.maxBitrateKbpsLimit)
        self.onAccessUnit = onAccessUnit
        self.onError = onError
    }

    deinit {
        // Exclusive access during deinit: invalidate directly without dispatching onto `queue`
        // to avoid deadlocking if the final reference drops inside a `queue` callback.
        if let existing = session {
            session = nil
            VTCompressionSessionInvalidate(existing)
        }
    }

    public func setPaused(_ paused: Bool) {
        queue.sync {
            guard !isInvalidated else { return }
            if paused {
                isPaused = true
                lastEncodedPTSSeconds = nil
                setAtomicStoppedOrPaused(true)
            } else {
                let wasPaused = isPaused
                isPaused = false
                setAtomicStoppedOrPaused(false)
                if wasPaused {
                    forceNextIDR = true
                }
            }
        }
    }

    public func requestImmediateIDR() {
        queue.async { [weak self] in
            guard let self, !self.isInvalidated else { return }
            self.forceNextIDR = true
        }
    }

    public func updateQoS(targetFPS: Int, maxBitrateKbps: Int) {
        let clampedFPS = Self.clamp(targetFPS, min: Self.minFPS, max: Self.maxFPSLimit)
        let clampedKbps = Self.clamp(maxBitrateKbps, min: Self.minBitrateKbps, max: Self.maxBitrateKbpsLimit)
        queue.sync {
            guard !isInvalidated else { return }
            self.targetFPS = clampedFPS
            self.maxBitrateKbps = clampedKbps
            if let s = self.session {
                applyDynamicQoSProperties(session: s, fps: clampedFPS, bitrateKbps: clampedKbps)
            }
        }
    }

    public func reconfigure(width: Int32, height: Int32, codec: LumeAUFraming.Codec) throws {
        let evenW = Self.evenDimension(width)
        let evenH = Self.evenDimension(height)
        let normalizedCodec: LumeAUFraming.Codec = (codec == .h265) ? .h265 : .h264
        try queue.sync {
            guard !isInvalidated else { return }
            if session != nil && self.width == evenW && self.height == evenH && self.codec == normalizedCodec {
                return
            }
            teardownSessionLocked()
            self.width = evenW
            self.height = evenH
            self.codec = normalizedCodec
            self.forceNextIDR = true
            self.lastEncodedPTSSeconds = nil
            try createSessionLocked(width: evenW, height: evenH, codec: normalizedCodec)
        }
    }

    /// Encodes a ReplayKit video `CMSampleBuffer`. Returns immediately (0 bps) when paused
    /// or when the frame-rate cap / backpressure limit discards the frame.
    public func encode(sampleBuffer: CMSampleBuffer, targetWidth: Int32? = nil, targetHeight: Int32? = nil) {
        guard CMSampleBufferIsValid(sampleBuffer),
              let imageBuffer = CMSampleBufferGetImageBuffer(sampleBuffer) else {
            return
        }
        let pts = CMSampleBufferGetPresentationTimeStamp(sampleBuffer)
        let duration = CMSampleBufferGetDuration(sampleBuffer)
        let srcW = Int32(CVPixelBufferGetWidth(imageBuffer))
        let srcH = Int32(CVPixelBufferGetHeight(imageBuffer))
        let encW = Self.evenDimension(targetWidth ?? srcW)
        let encH = Self.evenDimension(targetHeight ?? srcH)

        queue.sync {
            guard !isInvalidated, !isPaused else { return }

            // Honor target_fps cap (with 10% jitter tolerance for ReplayKit cadence).
            let ptsSeconds = pts.isValid ? CMTimeGetSeconds(pts) : CACurrentMediaTimeFallback()
            if ptsSeconds.isFinite, let last = lastEncodedPTSSeconds {
                let minInterval = (1.0 / Double(targetFPS)) * 0.90
                if ptsSeconds >= last && (ptsSeconds - last) < minInterval {
                    return
                }
            }

            // Protect ReplayKit's 50 MB extension memory budget under encoder backpressure.
            guard tryAcquireInFlightSlot() else {
                return
            }

            if session == nil || self.width != encW || self.height != encH {
                do {
                    teardownSessionLocked()
                    self.width = encW
                    self.height = encH
                    self.forceNextIDR = true
                    try createSessionLocked(width: encW, height: encH, codec: self.codec)
                } catch {
                    releaseInFlightSlot()
                    emitErrorAsync(error)
                    return
                }
            }

            guard let activeSession = session else {
                releaseInFlightSlot()
                return
            }

            var frameProps: CFDictionary?
            let requestedIDR = forceNextIDR
            if requestedIDR {
                let dict: [CFString: Any] = [kVTEncodeFrameOptionKey_ForceKeyFrame: kCFBooleanTrue as Any]
                frameProps = dict as CFDictionary
                forceNextIDR = false
            }

            let activeCodec = self.codec
            let activeWidth = Int(self.width)
            let activeHeight = Int(self.height)
            let captureTSUS = Self.monotonicTimestampUS()
            let auCallback = self.onAccessUnit

            lastEncodedPTSSeconds = ptsSeconds

            var infoFlags = VTEncodeInfoFlags()
            let status = VTCompressionSessionEncodeFrame(
                activeSession,
                imageBuffer: imageBuffer,
                presentationTimeStamp: pts.isValid ? pts : CMTime(value: Int64(captureTSUS), timescale: 1_000_000),
                duration: duration.isValid ? duration : .invalid,
                frameProperties: frameProps,
                infoFlagsOut: &infoFlags
            ) { [weak self] encodeStatus, flags, encodedSampleBuffer in
                defer { self?.releaseInFlightSlot() }
                guard let self else { return }
                guard encodeStatus == noErr else {
                    if requestedIDR && !self.isCurrentlyPausedOrInvalidated() {
                        self.requestImmediateIDR()
                    }
                    self.emitErrorAsync(EncoderError.encodeFailed(encodeStatus))
                    return
                }
                guard !flags.contains(.frameDropped), let sample = encodedSampleBuffer else {
                    if requestedIDR && !self.isCurrentlyPausedOrInvalidated() {
                        self.requestImmediateIDR()
                    }
                    return
                }
                if self.isCurrentlyPausedOrInvalidated() {
                    return
                }
                do {
                    if let au = try Self.buildAccessUnit(
                        from: sample,
                        codec: activeCodec,
                        width: activeWidth,
                        height: activeHeight,
                        captureTimestampUS: captureTSUS
                    ) {
                        auCallback(au)
                    } else if requestedIDR {
                        self.requestImmediateIDR()
                    }
                } catch {
                    if requestedIDR && !self.isCurrentlyPausedOrInvalidated() {
                        self.requestImmediateIDR()
                    }
                    self.emitErrorAsync(error)
                }
            }

            if status != noErr {
                if requestedIDR {
                    forceNextIDR = true
                }
                releaseInFlightSlot()
                emitErrorAsync(EncoderError.encodeFailed(status))
            }
        }
    }

    private func emitErrorAsync(_ error: Error) {
        guard let cb = onError else { return }
        callbackQueue.async {
            cb(error)
        }
    }

    public func invalidate() {
        setAtomicStoppedOrPaused(true)
        queue.sync {
            guard !isInvalidated else { return }
            isInvalidated = true
            isPaused = true
            teardownSessionLocked()
        }
    }

    // MARK: - Private Helpers

    private func setAtomicStoppedOrPaused(_ value: Bool) {
        stateLock.lock()
        atomicStoppedOrPaused = value
        stateLock.unlock()
    }

    private func isCurrentlyPausedOrInvalidated() -> Bool {
        stateLock.lock()
        let v = atomicStoppedOrPaused
        stateLock.unlock()
        return v
    }

    private func tryAcquireInFlightSlot() -> Bool {
        stateLock.lock()
        defer { stateLock.unlock() }
        guard inFlightCount < Self.maxInFlightFrames else { return false }
        inFlightCount += 1
        return true
    }

    private func releaseInFlightSlot() {
        stateLock.lock()
        inFlightCount = max(0, inFlightCount - 1)
        stateLock.unlock()
    }

    private func createSessionLocked(width: Int32, height: Int32, codec: LumeAUFraming.Codec) throws {
        let cmCodec: CMVideoCodecType
        let profileLevel: CFString
        switch codec {
        case .h264:
            cmCodec = kCMVideoCodecType_H264
            profileLevel = kVTProfileLevel_H264_High_AutoLevel
        case .h265:
            cmCodec = kCMVideoCodecType_HEVC
            profileLevel = kVTProfileLevel_HEVC_Main_AutoLevel
        case .none:
            throw EncoderError.unsupportedCodec
        }

        var created: VTCompressionSession?
        let status = VTCompressionSessionCreate(
            allocator: kCFAllocatorDefault,
            width: width,
            height: height,
            codecType: cmCodec,
            encoderSpecification: nil,
            imageBufferAttributes: nil,
            compressedDataAllocator: nil,
            outputCallback: nil,
            refcon: nil,
            compressionSessionOut: &created
        )
        guard status == noErr, let s = created else {
            throw EncoderError.sessionCreationFailed(status)
        }

        let requiredProps: [(CFString, CFTypeRef)] = [
            (kVTCompressionPropertyKey_RealTime, kCFBooleanTrue),
            (kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse),
            (kVTCompressionPropertyKey_ProfileLevel, profileLevel),
            (kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration, NSNumber(value: 2.0)),
        ]
        for (key, value) in requiredProps {
            let st = VTSessionSetProperty(s, key: key, value: value)
            if st != noErr {
                VTCompressionSessionInvalidate(s)
                throw EncoderError.propertyConfigurationFailed(key as String, st)
            }
        }
        if codec == .h264 {
            _ = VTSessionSetProperty(
                s,
                key: kVTCompressionPropertyKey_H264EntropyMode,
                value: kVTH264EntropyMode_CABAC
            )
        }
        applyDynamicQoSProperties(session: s, fps: targetFPS, bitrateKbps: maxBitrateKbps)
        VTCompressionSessionPrepareToEncodeFrames(s)
        self.session = s
    }

    private func applyDynamicQoSProperties(session: VTCompressionSession, fps: Int, bitrateKbps: Int) {
        let avgBitsPerSecond = bitrateKbps * 1000
        let maxBytesPerSecond = max(16_384, (avgBitsPerSecond / 8) * 12 / 10)
        _ = VTSessionSetProperty(
            session,
            key: kVTCompressionPropertyKey_ExpectedFrameRate,
            value: NSNumber(value: fps)
        )
        _ = VTSessionSetProperty(
            session,
            key: kVTCompressionPropertyKey_AverageBitRate,
            value: NSNumber(value: avgBitsPerSecond)
        )
        let dataRateLimits: [NSNumber] = [NSNumber(value: maxBytesPerSecond), NSNumber(value: 1)]
        _ = VTSessionSetProperty(
            session,
            key: kVTCompressionPropertyKey_DataRateLimits,
            value: dataRateLimits as CFArray
        )
        _ = VTSessionSetProperty(
            session,
            key: kVTCompressionPropertyKey_MaxKeyFrameInterval,
            value: NSNumber(value: max(fps * 2, 30))
        )
    }

    private func teardownSessionLocked() {
        guard let existing = session else { return }
        session = nil
        VTCompressionSessionInvalidate(existing)
    }

    private static func buildAccessUnit(
        from sampleBuffer: CMSampleBuffer,
        codec: LumeAUFraming.Codec,
        width: Int,
        height: Int,
        captureTimestampUS: UInt64
    ) throws -> EncodedAccessUnit? {
        guard let blockBuffer = CMSampleBufferGetDataBuffer(sampleBuffer) else {
            throw EncoderError.missingBlockBuffer
        }
        let totalLength = CMBlockBufferGetDataLength(blockBuffer)
        guard totalLength > 0 else { return nil }

        guard let formatDesc = CMSampleBufferGetFormatDescription(sampleBuffer) else {
            throw EncoderError.missingFormatDescription
        }

        let isKeyFrame = sampleIsKeyFrame(sampleBuffer)
        let (nalLengthSize, parameterSets) = extractParameterSets(
            formatDescription: formatDesc,
            codec: codec,
            includeParameterSets: isKeyFrame
        )

        var avccData = Data(count: totalLength)
        let copyStatus: OSStatus = avccData.withUnsafeMutableBytes { rawBuf in
            guard let base = rawBuf.baseAddress else { return kCMBlockBufferBadPointerParameterErr }
            return CMBlockBufferCopyDataBytes(
                blockBuffer,
                atOffset: 0,
                dataLength: totalLength,
                destination: base
            )
        }
        guard copyStatus == kCMBlockBufferNoErr else {
            throw EncoderError.blockBufferCopyFailed(copyStatus)
        }

        let converted = try LumeAnnexB.convertLengthPrefixed(
            codec: codec,
            lengthFieldSize: nalLengthSize,
            payload: avccData,
            prependParameterSets: parameterSets
        )
        return EncodedAccessUnit(
            codec: codec,
            annexB: converted.annexB,
            isKeyFrame: converted.isKeyFrame || isKeyFrame,
            captureTimestampUS: captureTimestampUS,
            width: width,
            height: height
        )
    }

    private static func sampleIsKeyFrame(_ sampleBuffer: CMSampleBuffer) -> Bool {
        guard let attachments = CMSampleBufferGetSampleAttachmentsArray(sampleBuffer, createIfNecessary: false) as? [[CFString: Any]],
              let first = attachments.first else {
            return true
        }
        let notSync = (first[kCMSampleAttachmentKey_NotSync] as? Bool) ?? false
        return !notSync
    }

    private static func extractParameterSets(
        formatDescription: CMFormatDescription,
        codec: LumeAUFraming.Codec,
        includeParameterSets: Bool
    ) -> (lengthFieldSize: Int, parameterSets: [Data]) {
        var paramCount: Int = 0
        var nalLengthHeader: Int32 = 4

        switch codec {
        case .h264:
            let headerStatus = CMVideoFormatDescriptionGetH264ParameterSetAtIndex(
                formatDescription,
                parameterSetIndex: 0,
                parameterSetPointerOut: nil,
                parameterSetSizeOut: nil,
                parameterSetCountOut: &paramCount,
                nalUnitHeaderLengthOut: &nalLengthHeader
            )
            let lenSize = (headerStatus == noErr && (nalLengthHeader == 1 || nalLengthHeader == 2 || nalLengthHeader == 4))
                ? Int(nalLengthHeader) : 4
            guard includeParameterSets, headerStatus == noErr, paramCount > 0 else {
                return (lenSize, [])
            }
            var sets: [Data] = []
            sets.reserveCapacity(paramCount)
            for idx in 0..<paramCount {
                var ptr: UnsafePointer<UInt8>?
                var size: Int = 0
                let st = CMVideoFormatDescriptionGetH264ParameterSetAtIndex(
                    formatDescription,
                    parameterSetIndex: idx,
                    parameterSetPointerOut: &ptr,
                    parameterSetSizeOut: &size,
                    parameterSetCountOut: nil,
                    nalUnitHeaderLengthOut: nil
                )
                if st == noErr, let p = ptr, size > 0 {
                    sets.append(Data(bytes: p, count: size))
                }
            }
            return (lenSize, sets)

        case .h265:
            let headerStatus = CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(
                formatDescription,
                parameterSetIndex: 0,
                parameterSetPointerOut: nil,
                parameterSetSizeOut: nil,
                parameterSetCountOut: &paramCount,
                nalUnitHeaderLengthOut: &nalLengthHeader
            )
            let lenSize = (headerStatus == noErr && (nalLengthHeader == 1 || nalLengthHeader == 2 || nalLengthHeader == 4))
                ? Int(nalLengthHeader) : 4
            guard includeParameterSets, headerStatus == noErr, paramCount > 0 else {
                return (lenSize, [])
            }
            var sets: [Data] = []
            sets.reserveCapacity(paramCount)
            for idx in 0..<paramCount {
                var ptr: UnsafePointer<UInt8>?
                var size: Int = 0
                let st = CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(
                    formatDescription,
                    parameterSetIndex: idx,
                    parameterSetPointerOut: &ptr,
                    parameterSetSizeOut: &size,
                    parameterSetCountOut: nil,
                    nalUnitHeaderLengthOut: nil
                )
                if st == noErr, let p = ptr, size > 0 {
                    sets.append(Data(bytes: p, count: size))
                }
            }
            return (lenSize, sets)

        case .none:
            return (4, [])
        }
    }

    private static func evenDimension(_ value: Int32) -> Int32 {
        let clamped = max(2, min(value, 4096))
        return clamped & ~1
    }

    private static func clamp(_ v: Int, min lo: Int, max hi: Int) -> Int {
        Swift.max(lo, Swift.min(hi, v))
    }

    private static func monotonicTimestampUS() -> UInt64 {
        let ns = DispatchTime.now().uptimeNanoseconds
        return ns / 1_000
    }

    private func CACurrentMediaTimeFallback() -> Double {
        Double(DispatchTime.now().uptimeNanoseconds) / 1_000_000_000.0
    }
}
