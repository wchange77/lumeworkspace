// SPDX-License-Identifier: GPL-3.0-only

import CoreMedia
import CoreVideo
import CryptoKit
import Foundation
import ImageIO
import ReplayKit

/// ReplayKit Broadcast Upload Extension (`com.apple.broadcast-services-upload`) for LumeCast.
///
/// Lifecycle & protocol invariants:
/// - Reads paired Hub config from App Group `group.org.lumeworkspace.cast` and Ed25519 key
///   from device-local Keychain (`kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly`).
/// - Starts strictly paused (`hidden` -> 0 bps) until the Hub sends a visible `tile.qos`.
/// - Tracks `RPVideoSampleOrientationKey` and pixel buffer size changes in place without
///   dropping the tile slot or focus, reporting updates via `source.ping` acks and forcing IDR.
/// - Tears down `VTCompressionSession`, `LumeAUMediaSender`, and `LumeHubSession` cleanly
///   on stop, disconnect, or heartbeat timeout (> 1.25 s).
final class SampleHandler: RPBroadcastSampleHandler, @unchecked Sendable {
    private static let errorDomain = "org.lumeworkspace.cast.broadcast"
    private static let telemetryIntervalNanos: UInt64 = 1_000_000_000

    private let stateLock = NSLock()
    private let teardownQueue = DispatchQueue(label: "org.lumeworkspace.cast.teardown", qos: .userInitiated)
    private let store = LumeSharedStore()

    private var config: LumePairedHubConfig?
    private var hubSession: LumeHubSession?
    private var encoder: LumeVideoToolboxEncoder?
    private var mediaSender: LumeAUMediaSender?

    private var visibility: LumeControlProtocol.Visibility = .hidden
    private var maxWidth: Int = 1920
    private var systemPaused: Bool = false
    private var isTornDown: Bool = false
    private var didFinishBroadcast: Bool = false

    private var lastSourceWidth: Int = 0
    private var lastSourceHeight: Int = 0
    private var lastEncodedWidth: Int = 1170
    private var lastEncodedHeight: Int = 2532
    private var lastRotation: Int = 0
    private var lastTelemetryNanos: UInt64 = 0

    override func broadcastStarted(withSetupInfo setupInfo: [String: NSObject]?) {
        _ = setupInfo
        stateLock.lock()
        isTornDown = false
        didFinishBroadcast = false
        visibility = .hidden
        systemPaused = false
        stateLock.unlock()

        guard let paired = store.loadPairedConfig() else {
            let err = makeUserError(
                code: 1001,
                message: "LumeCast is not paired with a LumeWorkspace Hub. Open LumeCast to pair first."
            )
            store.saveTelemetry(LumeBroadcastTelemetry(state: .error, lastError: err.localizedDescription))
            finishOnce(with: err)
            return
        }

        let clientIdentity: LumeSharedStore.ClientTLSIdentity
        do {
            guard let existingIdentity = try store.loadExistingClientTLSIdentity() else {
                let err = makeUserError(
                    code: 1002,
                    message: "Device TLS identity key not found in Keychain. Open LumeCast and re-pair with your Hub."
                )
                store.saveTelemetry(LumeBroadcastTelemetry(state: .error, lastError: err.localizedDescription))
                finishOnce(with: err)
                return
            }
            guard LumeCryptoIdentity.constantTimeEqual(Data(existingIdentity.deviceID.utf8), Data(paired.deviceID.utf8)) else {
                let err = makeUserError(
                    code: 1004,
                    message: "Device Keychain identity does not match paired Hub record. Open LumeCast and re-pair."
                )
                store.saveTelemetry(LumeBroadcastTelemetry(state: .error, lastError: err.localizedDescription))
                finishOnce(with: err)
                return
            }
            clientIdentity = existingIdentity
        } catch {
            let err = makeUserError(
                code: 1002,
                message: "Unable to read device Keychain identity: \(error)"
            )
            store.saveTelemetry(LumeBroadcastTelemetry(state: .error, lastError: err.localizedDescription))
            finishOnce(with: err)
            return
        }

        let vtEncoder = LumeVideoToolboxEncoder(
            codec: paired.codec.framingCodec,
            targetFPS: 60,
            maxBitrateKbps: 8000,
            onAccessUnit: { [weak self] au in
                self?.handleEncodedAccessUnit(au)
            },
            onError: { [weak self] err in
                self?.handleFatalError(err)
            }
        )
        // Strict hidden-on-attach invariant: 0 bps until Hub grants focus/peripheral.
        vtEncoder.setPaused(true)

        let session = LumeHubSession()

        stateLock.lock()
        self.config = paired
        self.encoder = vtEncoder
        self.hubSession = session
        let initW = self.lastEncodedWidth
        let initH = self.lastEncodedHeight
        let initRot = self.lastRotation
        stateLock.unlock()

        store.saveTelemetry(
            LumeBroadcastTelemetry(
                state: .connecting,
                visibility: .hidden,
                encodedWidth: initW,
                encodedHeight: initH,
                rotation: initRot,
                codec: paired.codec.rawValue
            )
        )

        session.start(
            config: paired,
            clientIdentity: clientIdentity,
            initialWidth: initW,
            initialHeight: initH,
            initialRotation: initRot,
            onAttached: { [weak self] connectedHost, connectedPort in
                self?.handleHubAttached(
                    host: connectedHost,
                    hubPort: connectedPort,
                    config: paired,
                    clientIdentity: clientIdentity
                )
            },
            onQoSUpdate: { [weak self] qos in
                self?.handleQoSUpdate(qos)
            },
            onDisconnect: { [weak self] err in
                self?.handleFatalError(err ?? LumeHubSessionError.connectionFailed("Hub disconnected"))
            }
        )
    }

    override func broadcastPaused() {
        let (enc, sender): (LumeVideoToolboxEncoder?, LumeAUMediaSender?)
        stateLock.lock()
        systemPaused = true
        enc = encoder
        sender = mediaSender
        stateLock.unlock()

        enc?.setPaused(true)
        sender?.setPaused(true)
        publishTelemetrySnapshot(force: true, overrideState: .pausedHidden, errorMessage: nil)
    }

    override func broadcastResumed() {
        let (shouldRun, enc, sender): (Bool, LumeVideoToolboxEncoder?, LumeAUMediaSender?)
        stateLock.lock()
        systemPaused = false
        shouldRun = !isTornDown && visibility != .hidden
        enc = encoder
        sender = mediaSender
        stateLock.unlock()

        if shouldRun {
            sender?.setPaused(false)
            enc?.setPaused(false)
            enc?.requestImmediateIDR()
            publishTelemetrySnapshot(force: true, overrideState: .streaming, errorMessage: nil)
        }
    }

    override func broadcastFinished() {
        teardownQueue.sync {
            teardown(finalState: .idle, errorMessage: nil)
        }
    }

    override func processSampleBuffer(_ sampleBuffer: CMSampleBuffer, with sampleBufferType: RPSampleBufferType) {
        guard sampleBufferType == .video else { return }
        guard CMSampleBufferIsValid(sampleBuffer),
              let pixelBuffer = CMSampleBufferGetImageBuffer(sampleBuffer) else {
            return
        }

        let srcW = CVPixelBufferGetWidth(pixelBuffer)
        let srcH = CVPixelBufferGetHeight(pixelBuffer)
        guard srcW > 0, srcH > 0 else { return }
        let rotation = Self.extractRotationDegrees(from: sampleBuffer)

        var shouldEncode = false
        var geometryChanged = false
        var targetEncW: Int32 = 2
        var targetEncH: Int32 = 2
        var activeEncoder: LumeVideoToolboxEncoder?
        var activeSession: LumeHubSession?
        var activeSender: LumeAUMediaSender?

        stateLock.lock()
        if !isTornDown {
            let (encW, encH) = Self.scaledDimensions(width: srcW, height: srcH, maxWidth: maxWidth)
            targetEncW = encW
            targetEncH = encH
            if srcW != lastSourceWidth ||
                srcH != lastSourceHeight ||
                rotation != lastRotation ||
                Int(encW) != lastEncodedWidth ||
                Int(encH) != lastEncodedHeight {
                lastSourceWidth = srcW
                lastSourceHeight = srcH
                lastEncodedWidth = Int(encW)
                lastEncodedHeight = Int(encH)
                lastRotation = rotation
                geometryChanged = true
            }
            shouldEncode = (visibility != .hidden) && !systemPaused
            activeEncoder = encoder
            activeSession = hubSession
            activeSender = mediaSender
        }
        stateLock.unlock()

        if geometryChanged {
            activeSession?.noteGeometryChange(
                width: Int(targetEncW),
                height: Int(targetEncH),
                rotation: rotation
            )
            if shouldEncode {
                activeEncoder?.requestImmediateIDR()
            }
        }

        // Strict 0 bps when hidden or paused: drop frame before touching VideoToolbox.
        guard shouldEncode, let activeEncoder else {
            return
        }
        // Extend transport backpressure before VideoToolbox encode to keep ReplayKit peak RAM low.
        if let activeSender, !activeSender.hasAdmissionHeadroom {
            activeSender.recordPreEncodeDrop()
            publishTelemetrySnapshot(force: false, overrideState: .streaming, errorMessage: nil)
            return
        }
        activeEncoder.encode(sampleBuffer: sampleBuffer, targetWidth: targetEncW, targetHeight: targetEncH)
    }

    // MARK: - Session & Media Callbacks

    private func handleHubAttached(
        host: String,
        hubPort: UInt16,
        config: LumePairedHubConfig,
        clientIdentity: LumeSharedStore.ClientTLSIdentity
    ) {
        let mode = config.mediaTransportMode
        let targetPort: UInt16 = (mode == .hubTLS) ? hubPort : config.auPort
        let sender = LumeAUMediaSender(
            host: host,
            port: targetPort,
            mode: mode,
            hubPin: (mode == .hubTLS) ? config.hubPin : nil,
            clientIdentity: (mode == .hubTLS) ? clientIdentity.secIdentity : nil,
            tileID: config.tileID,
            onKeyFrameRequest: { [weak self] _ in
                self?.requestIDRFromReceiver()
            },
            onNeedKeyFrame: { [weak self] in
                self?.requestIDRFromReceiver()
            },
            onError: { [weak self] err in
                self?.handleFatalError(err)
            }
        )

        let shouldPause: Bool
        stateLock.lock()
        if isTornDown {
            stateLock.unlock()
            sender.stop()
            return
        }
        let previous = mediaSender
        mediaSender = sender
        shouldPause = (visibility == .hidden) || systemPaused
        stateLock.unlock()

        previous?.stop()
        sender.setPaused(shouldPause)
        sender.start()
        publishTelemetrySnapshot(
            force: true,
            overrideState: shouldPause ? .pausedHidden : .streaming,
            errorMessage: nil
        )
    }

    private func handleQoSUpdate(_ qos: LumeHubSession.QoSUpdate) {
        let (enc, sender, pausedNow, resized): (LumeVideoToolboxEncoder?, LumeAUMediaSender?, Bool, Bool)
        stateLock.lock()
        guard !isTornDown else {
            stateLock.unlock()
            return
        }
        let oldMaxWidth = maxWidth
        visibility = qos.visibility
        maxWidth = max(2, qos.maxWidth)
        resized = (maxWidth != oldMaxWidth)
        pausedNow = (visibility == .hidden) || systemPaused
        enc = encoder
        sender = mediaSender
        stateLock.unlock()

        if pausedNow {
            // Hidden tile MUST emit strictly 0 bps while keeping the control link alive.
            enc?.setPaused(true)
            sender?.setPaused(true)
            publishTelemetrySnapshot(force: true, overrideState: .pausedHidden, errorMessage: nil)
        } else {
            enc?.updateQoS(targetFPS: qos.targetFPS, maxBitrateKbps: qos.maxBitrateKbps)
            sender?.setPaused(false)
            enc?.setPaused(false)
            if qos.requestImmediateIDR || resized {
                enc?.requestImmediateIDR()
            }
            publishTelemetrySnapshot(force: true, overrideState: .streaming, errorMessage: nil)
        }
    }

    private func requestIDRFromReceiver() {
        stateLock.lock()
        let enc = (!isTornDown && visibility != .hidden && !systemPaused) ? encoder : nil
        stateLock.unlock()
        enc?.requestImmediateIDR()
    }

    private func handleEncodedAccessUnit(_ au: LumeVideoToolboxEncoder.EncodedAccessUnit) {
        let sender: LumeAUMediaSender?
        stateLock.lock()
        if isTornDown || visibility == .hidden || systemPaused {
            stateLock.unlock()
            return
        }
        sender = mediaSender
        stateLock.unlock()

        sender?.send(au: au)
        publishTelemetrySnapshot(force: false, overrideState: .streaming, errorMessage: nil)
    }

    private func handleFatalError(_ error: Error) {
        let message = "\(error)"
        // Always hop onto dedicated `teardownQueue` so callers from component queues can never deadlock.
        teardownQueue.async { [weak self] in
            guard let self else { return }
            self.teardown(finalState: .error, errorMessage: message)
            self.finishOnce(with: self.makeUserError(code: 1003, message: message))
        }
    }

    private func teardown(finalState: LumeBroadcastTelemetry.State, errorMessage: String?) {
        let enc: LumeVideoToolboxEncoder?
        let sender: LumeAUMediaSender?
        let session: LumeHubSession?

        stateLock.lock()
        // Idempotent teardown: preserve the first terminal telemetry snapshot (e.g. `.error` + real counters)
        // when subsequent callbacks or `broadcastFinished()` arrive after an error.
        if isTornDown {
            stateLock.unlock()
            return
        }
        isTornDown = true
        visibility = .hidden
        enc = encoder
        sender = mediaSender
        session = hubSession
        encoder = nil
        mediaSender = nil
        hubSession = nil
        let width = lastEncodedWidth
        let height = lastEncodedHeight
        let rot = lastRotation
        let codecName = config?.codec.rawValue ?? LumePreferredCodec.h264.rawValue
        stateLock.unlock()

        enc?.invalidate()
        let finalStats = sender?.snapshotStats()
        sender?.stop()
        session?.stop()

        store.saveTelemetry(
            LumeBroadcastTelemetry(
                state: finalState,
                visibility: .hidden,
                encodedWidth: width,
                encodedHeight: height,
                rotation: rot,
                codec: codecName,
                framesQueued: finalStats?.framesQueued ?? 0,
                bytesQueued: finalStats?.bytesQueued ?? 0,
                framesCompleted: finalStats?.framesCompleted ?? 0,
                bytesCompleted: finalStats?.bytesCompleted ?? 0,
                keyFramesCompleted: finalStats?.keyFramesCompleted ?? 0,
                framesFailed: finalStats?.framesFailed ?? 0,
                framesDropped: finalStats?.framesDropped ?? 0,
                inFlightFrames: 0,
                inFlightBytes: 0,
                lastError: errorMessage
            )
        )
    }

    private func finishOnce(with error: NSError) {
        stateLock.lock()
        if didFinishBroadcast {
            stateLock.unlock()
            return
        }
        didFinishBroadcast = true
        stateLock.unlock()
        finishBroadcastWithError(error)
    }

    private func publishTelemetrySnapshot(
        force: Bool,
        overrideState: LumeBroadcastTelemetry.State,
        errorMessage: String?
    ) {
        let now = DispatchTime.now().uptimeNanoseconds
        stateLock.lock()
        if !force && (now &- lastTelemetryNanos) < Self.telemetryIntervalNanos {
            stateLock.unlock()
            return
        }
        lastTelemetryNanos = now
        let vis = visibility
        let w = lastEncodedWidth
        let h = lastEncodedHeight
        let rot = lastRotation
        let codecName = config?.codec.rawValue ?? LumePreferredCodec.h264.rawValue
        let sender = mediaSender
        stateLock.unlock()

        let stats = sender?.snapshotStats()
        store.saveTelemetry(
            LumeBroadcastTelemetry(
                state: overrideState,
                visibility: vis,
                encodedWidth: w,
                encodedHeight: h,
                rotation: rot,
                codec: codecName,
                framesQueued: stats?.framesQueued ?? 0,
                bytesQueued: stats?.bytesQueued ?? 0,
                framesCompleted: stats?.framesCompleted ?? 0,
                bytesCompleted: stats?.bytesCompleted ?? 0,
                keyFramesCompleted: stats?.keyFramesCompleted ?? 0,
                framesFailed: stats?.framesFailed ?? 0,
                framesDropped: stats?.framesDropped ?? 0,
                inFlightFrames: stats?.inFlightFrames ?? 0,
                inFlightBytes: stats?.inFlightBytes ?? 0,
                lastError: errorMessage
            )
        )
    }

    private func makeUserError(code: Int, message: String) -> NSError {
        NSError(
            domain: Self.errorDomain,
            code: code,
            userInfo: [NSLocalizedDescriptionKey: message]
        )
    }

    // MARK: - Geometry Helpers

    private static func extractRotationDegrees(from sampleBuffer: CMSampleBuffer) -> Int {
        guard let rawAttachment = CMGetAttachment(
            sampleBuffer,
            key: RPVideoSampleOrientationKey as CFString,
            attachmentModeOut: nil
        ) as? NSNumber else {
            return 0
        }
        guard let orientation = CGImagePropertyOrientation(rawValue: rawAttachment.uint32Value) else {
            return 0
        }
        switch orientation {
        case .up, .upMirrored: return 0
        case .right, .rightMirrored: return 90
        case .down, .downMirrored: return 180
        case .left, .leftMirrored: return 270
        }
    }

    private static func scaledDimensions(width: Int, height: Int, maxWidth: Int) -> (Int32, Int32) {
        let clampedW = max(2, min(width, 4096))
        let clampedH = max(2, min(height, 4096))
        let cap = max(2, min(maxWidth, 4096))
        let longer = max(clampedW, clampedH)
        let scale = longer > cap ? (Double(cap) / Double(longer)) : 1.0
        let outW = max(2, Int32((Double(clampedW) * scale).rounded()) & ~1)
        let outH = max(2, Int32((Double(clampedH) * scale).rounded()) & ~1)
        return (outW, outH)
    }
}
