// SPDX-License-Identifier: GPL-3.0-only

import Dispatch
import Foundation

/// Pure-Swift encoded Annex-B video access unit accepted by `LumeMediaSendPipeline`.
public struct LumeMediaAccessUnit: Equatable, Sendable {
    public let codec: LumeAUFraming.Codec
    public let annexB: Data
    public let isKeyFrame: Bool
    public let captureTimestampUS: UInt64

    public init(
        codec: LumeAUFraming.Codec,
        annexB: Data,
        isKeyFrame: Bool,
        captureTimestampUS: UInt64
    ) {
        self.codec = codec
        self.annexB = annexB
        self.isKeyFrame = isKeyFrame
        self.captureTimestampUS = captureTimestampUS
    }
}

/// Abstract asynchronous packet sink used by `LumeMediaSendPipeline`.
///
/// Production code wraps `NWConnection`; unit tests supply a controllable delayed/stalled sink.
public protocol LumeMediaTransportSink: AnyObject, Sendable {
    /// Enqueues a single wire packet (one TCP LAU1 message or one UDP LAU1 datagram).
    ///
    /// `completion(nil)` reports that local transport send processing succeeded
    /// (for example `NWConnection.SendCompletion.contentProcessed`). It does NOT
    /// prove remote receipt or remote display.
    func sendPacket(_ data: Data, completion: @escaping @Sendable (Error?) -> Void)

    /// Cancels the underlying transport immediately without waiting on stalled callbacks.
    func cancelTransport()
}

/// Bounded video-frame admission, LAU1 framing/fragmentation dispatch, completion accounting,
/// and overflow IDR recovery for `LumeAUMediaSender`.
///
/// Concurrency & memory invariants:
/// - Admission runs synchronously under leaf `stateLock` BEFORE any async dispatch to `sendQueue`,
///   strictly capping BOTH in-flight video frames AND in-flight wire bytes to protect the
///   ReplayKit Broadcast Upload Extension's ~50 MB memory budget.
/// - Overflow always drops whole encoded frames (never partial TCP messages or partial UDP
///   fragment sets) and gates recovery until a fresh IDR keyframe is admitted so the receiver's
///   first frame after recovery is decodable.
/// - `setPaused(_:)`, `stop()`, `snapshotStats()`, and `hasAdmissionHeadroom` only touch leaf
///   `stateLock` (never `sendQueue.sync`), preserving the acyclic hierarchy
///   `teardownQueue -> hubsession -> vtencoder -> ausender -> stateLock` and keeping `hidden`/`stop`
///   and the control channel responsive even under stalled links.
/// - Pipeline counters separate queued, send-completed (all fragments succeeded locally; NOT remote
///   receipt), failed, and dropped stages cleanly.
public final class LumeMediaSendPipeline: @unchecked Sendable {
    public struct Limits: Equatable, Sendable {
        /// Default cap on simultaneously in-flight encoded video frames.
        public static let defaultMaxInFlightFrames = 4

        /// Default cap on simultaneously in-flight wire bytes (4 MiB).
        /// Fits a worst-case 2 MiB LAU1 keyframe (~2.07 MiB with UDP headers) while staying
        /// well inside ReplayKit's ~50 MB Broadcast Upload Extension memory ceiling.
        public static let defaultMaxInFlightBytes = 4 * 1024 * 1024

        public let maxInFlightFrames: Int
        public let maxInFlightBytes: Int

        public init(
            maxInFlightFrames: Int = defaultMaxInFlightFrames,
            maxInFlightBytes: Int = defaultMaxInFlightBytes
        ) {
            self.maxInFlightFrames = max(1, maxInFlightFrames)
            self.maxInFlightBytes = max(1, maxInFlightBytes)
        }

        public static let `default` = Limits()
    }

    public struct Stats: Equatable, Sendable {
        /// Whole frames admitted into the bounded send pipeline.
        public let framesQueued: UInt64
        public let bytesQueued: UInt64
        public let keyFramesQueued: UInt64

        /// Whole frames whose local transport send callbacks all succeeded (all fragments on UDP).
        /// Indicates local send handoff completion, NOT remote receipt or remote rendering.
        public let framesCompleted: UInt64
        public let bytesCompleted: UInt64
        public let keyFramesCompleted: UInt64

        /// Whole frames for which at least one send callback failed (or framing failed).
        public let framesFailed: UInt64
        public let bytesFailed: UInt64

        /// Whole frames dropped before transport handoff (backpressure, awaiting IDR, or pause drop).
        public let framesDropped: UInt64
        public let bytesDropped: UInt64

        /// Live in-flight reservations bounded by `Limits`.
        public let inFlightFrames: Int
        public let inFlightBytes: Int

        /// Observed peak in-flight frames and bytes over this pipeline's lifetime.
        public let peakInFlightFrames: Int
        public let peakInFlightBytes: Int

        public static let zero = Stats(
            framesQueued: 0,
            bytesQueued: 0,
            keyFramesQueued: 0,
            framesCompleted: 0,
            bytesCompleted: 0,
            keyFramesCompleted: 0,
            framesFailed: 0,
            bytesFailed: 0,
            framesDropped: 0,
            bytesDropped: 0,
            inFlightFrames: 0,
            inFlightBytes: 0,
            peakInFlightFrames: 0,
            peakInFlightBytes: 0
        )
    }

    public enum EnqueueOutcome: Equatable, Sendable {
        case queued(seq: UInt64, wireBytes: Int, packetCount: Int)
        case ignoredInactive
        case droppedBackpressure(wireBytes: Int)
        case droppedAwaitingKeyFrame(wireBytes: Int)
        case rejectedInvalid(LumeAUFraming.FramingError)
    }

    private struct AdmittedItem {
        let frameID: UInt64
        let generation: UInt64
        let seq: UInt64
        let au: LumeMediaAccessUnit
    }

    private struct PendingFrame {
        let generation: UInt64
        let totalBytes: Int
        var remainingBytes: Int
        let fragmentCount: Int
        var remainingFragments: Int
        let isKeyFrame: Bool
        var dispatchedToTransport: Bool = false
        var hadFailure: Bool = false
        var didReportError: Bool = false

        // Duplicate-callback guard: inline bitmask for <= 64 fragments (zero heap allocation
        // for TCP and small UDP frames), overflow bitset for larger fragmented keyframes.
        private var inlineCompletedMask: UInt64 = 0
        private var overflowCompletedMask: [UInt64]? = nil

        init(
            generation: UInt64,
            totalBytes: Int,
            fragmentCount: Int,
            isKeyFrame: Bool
        ) {
            self.generation = generation
            self.totalBytes = totalBytes
            self.remainingBytes = totalBytes
            self.fragmentCount = fragmentCount
            self.remainingFragments = fragmentCount
            self.isKeyFrame = isKeyFrame
            if fragmentCount > 64 {
                let wordCount = (fragmentCount + 63) / 64
                self.overflowCompletedMask = Array(repeating: 0, count: wordCount)
            }
        }

        mutating func markFragmentCompletedIfNew(_ index: Int) -> Bool {
            guard index >= 0 && index < fragmentCount else { return false }
            if fragmentCount <= 64 {
                let bit = UInt64(1) << UInt64(index)
                if (inlineCompletedMask & bit) != 0 {
                    return false
                }
                inlineCompletedMask |= bit
                return true
            }
            let word = index >> 6
            let bit = UInt64(1) << UInt64(index & 63)
            guard var words = overflowCompletedMask, word < words.count else { return false }
            if (words[word] & bit) != 0 {
                return false
            }
            words[word] |= bit
            overflowCompletedMask = words
            return true
        }
    }

    public let transport: LumeAUTransport
    public let tileID: UInt32
    public let streamID: UInt32
    public let limits: Limits
    public let maxUDPFragmentPayload: UInt16

    private let sendQueue: DispatchQueue
    private let callbackQueue: DispatchQueue
    private let onNeedKeyFrame: (@Sendable () -> Void)?
    private let onSendError: (@Sendable (Error) -> Void)?
    private let onFramingError: (@Sendable (Error) -> Void)?

    private let stateLock = NSLock()
    private var transportSink: LumeMediaTransportSink?
    private var isPaused: Bool = true
    private var isStopped: Bool = false
    private var generation: UInt64 = 1
    private var seq: UInt64 = 0
    private var nextFrameID: UInt64 = 1

    private var dispatchQueue: [AdmittedItem] = []
    private var drainScheduled: Bool = false
    private var pendingFrames: [UInt64: PendingFrame] = [:]

    private var inFlightFrames: Int = 0
    private var inFlightBytes: Int = 0
    private var peakInFlightFrames: Int = 0
    private var peakInFlightBytes: Int = 0

    private var awaitingKeyFrame: Bool = false
    private var idrRequested: Bool = false

    private var framesQueued: UInt64 = 0
    private var bytesQueued: UInt64 = 0
    private var keyFramesQueued: UInt64 = 0
    private var framesCompleted: UInt64 = 0
    private var bytesCompleted: UInt64 = 0
    private var keyFramesCompleted: UInt64 = 0
    private var framesFailed: UInt64 = 0
    private var bytesFailed: UInt64 = 0
    private var framesDropped: UInt64 = 0
    private var bytesDropped: UInt64 = 0

    public init(
        transport: LumeAUTransport,
        tileID: UInt32,
        streamID: UInt32 = UInt32.random(in: 1...UInt32.max),
        limits: Limits = .default,
        maxUDPFragmentPayload: UInt16 = LumeAUFraming.defaultUDPFragmentSize,
        transportSink: LumeMediaTransportSink? = nil,
        sendQueue: DispatchQueue = DispatchQueue(label: "org.lumeworkspace.cast.ausender", qos: .userInteractive),
        callbackQueue: DispatchQueue = DispatchQueue(label: "org.lumeworkspace.cast.ausender.cb", qos: .userInitiated),
        onNeedKeyFrame: (@Sendable () -> Void)? = nil,
        onSendError: (@Sendable (Error) -> Void)? = nil,
        onFramingError: (@Sendable (Error) -> Void)? = nil
    ) {
        self.transport = transport
        self.tileID = max(1, tileID)
        self.streamID = streamID == 0 ? 1 : streamID
        self.limits = limits
        self.maxUDPFragmentPayload = maxUDPFragmentPayload
        self.transportSink = transportSink
        self.sendQueue = sendQueue
        self.callbackQueue = callbackQueue
        self.onNeedKeyFrame = onNeedKeyFrame
        self.onSendError = onSendError
        self.onFramingError = onFramingError
    }

    public var stopped: Bool {
        stateLock.lock()
        let v = isStopped
        stateLock.unlock()
        return v
    }

    /// Returns `true` when the pipeline is active and has headroom for at least one more frame
    /// (both in-flight frame count and byte count are strictly below configured limits).
    public var hasAdmissionHeadroom: Bool {
        stateLock.lock()
        let ok = !isStopped
            && !isPaused
            && transportSink != nil
            && inFlightFrames < limits.maxInFlightFrames
            && inFlightBytes < limits.maxInFlightBytes
        stateLock.unlock()
        return ok
    }

    /// Attaches the concrete transport sink once if the pipeline has not been stopped.
    /// Returns `false` if already stopped or if a sink is already attached.
    @discardableResult
    public func attachTransport(_ sink: LumeMediaTransportSink) -> Bool {
        stateLock.lock()
        defer { stateLock.unlock() }
        guard !isStopped, transportSink == nil else {
            return false
        }
        transportSink = sink
        return true
    }

    /// Detaches and cancels the current transport sink without permanently stopping the
    /// pipeline, bumping `generation` so late callbacks from the old socket are ignored
    /// and gating resumption on a fresh IDR keyframe.
    public func detachTransport() {
        let sinkToCancel: LumeMediaTransportSink?
        stateLock.lock()
        guard !isStopped else {
            stateLock.unlock()
            return
        }
        sinkToCancel = transportSink
        transportSink = nil
        generation &+= 1
        dispatchQueue.removeAll(keepingCapacity: true)
        pendingFrames.removeAll(keepingCapacity: true)
        inFlightFrames = 0
        inFlightBytes = 0
        awaitingKeyFrame = true
        idrRequested = false
        stateLock.unlock()

        sinkToCancel?.cancelTransport()
    }

    /// Pauses (`hidden`, strictly 0 bps) or resumes admission immediately under `stateLock`
    /// without waiting on `sendQueue` or stalled transport completion callbacks.
    public func setPaused(_ paused: Bool) {
        var shouldRequestIDR = false

        stateLock.lock()
        if isStopped {
            stateLock.unlock()
            return
        }
        isPaused = paused
        if paused {
            // Immediately release any admitted frames not yet handed off to the transport sink
            // so `hidden` emits 0 bps and frees memory immediately without waiting on `sendQueue`.
            dispatchQueue.removeAll(keepingCapacity: true)
            let notDispatchedIDs = pendingFrames.compactMap { id, entry in
                entry.dispatchedToTransport ? nil : id
            }
            for id in notDispatchedIDs {
                if let removed = pendingFrames.removeValue(forKey: id) {
                    inFlightFrames = max(0, inFlightFrames - 1)
                    inFlightBytes = max(0, inFlightBytes - removed.remainingBytes)
                    framesDropped &+= 1
                    bytesDropped &+= UInt64(removed.totalBytes)
                    awaitingKeyFrame = true
                }
            }
        } else {
            if awaitingKeyFrame
                && !idrRequested
                && inFlightFrames < limits.maxInFlightFrames
                && inFlightBytes < limits.maxInFlightBytes {
                idrRequested = true
                shouldRequestIDR = true
            }
        }
        stateLock.unlock()

        if shouldRequestIDR {
            emitNeedKeyFrameAsync()
        }
    }

    /// Records a raw frame skipped prior to hardware encoding while transport backpressure is full.
    /// Pre-encode skips do not break the encoded reference chain, so `awaitingKeyFrame` is unchanged.
    public func recordPreEncodeDrop() {
        stateLock.lock()
        if !isStopped && !isPaused {
            framesDropped &+= 1
        }
        stateLock.unlock()
    }

    /// Enforces bounded frame and byte admission synchronously BEFORE async video enqueue.
    @discardableResult
    public func enqueue(_ au: LumeMediaAccessUnit) -> EnqueueOutcome {
        let footprint: (packetCount: Int, wireBytes: Int)
        do {
            footprint = try LumeAUFraming.wireFootprint(
                transport: transport,
                codec: au.codec,
                annexBCount: au.annexB.count,
                maxFragmentPayload: maxUDPFragmentPayload
            )
        } catch let framingErr as LumeAUFraming.FramingError {
            emitFramingErrorAsync(framingErr)
            return .rejectedInvalid(framingErr)
        } catch {
            emitFramingErrorAsync(error)
            return .rejectedInvalid(.malformedPacket)
        }

        let wireBytes = footprint.wireBytes
        let packetCount = footprint.packetCount

        var outcome: EnqueueOutcome
        var shouldScheduleDrain = false
        var shouldRequestIDR = false

        stateLock.lock()
        if isStopped || isPaused || transportSink == nil {
            outcome = .ignoredInactive
        } else if awaitingKeyFrame && !au.isKeyFrame {
            // Prior drop/failure invalidated the decoder reference chain: drop whole P-frame
            // until a fresh decodable IDR arrives and fits.
            framesDropped &+= 1
            bytesDropped &+= UInt64(wireBytes)
            if !idrRequested
                && inFlightFrames < limits.maxInFlightFrames
                && inFlightBytes < limits.maxInFlightBytes {
                idrRequested = true
                shouldRequestIDR = true
            }
            outcome = .droppedAwaitingKeyFrame(wireBytes: wireBytes)
        } else if inFlightFrames + 1 > limits.maxInFlightFrames
                    || inFlightBytes + wireBytes > limits.maxInFlightBytes {
            // Bounded admission overflow: drop the whole encoded frame before async enqueue.
            framesDropped &+= 1
            bytesDropped &+= UInt64(wireBytes)
            awaitingKeyFrame = true
            if au.isKeyFrame {
                // Encoder just spent its pending forced IDR on a frame we could not admit;
                // clear `idrRequested` so we immediately request a fresh IDR once capacity drains
                // instead of spamming keyframes while completely saturated.
                idrRequested = false
            } else if !idrRequested {
                idrRequested = true
                shouldRequestIDR = true
            }
            outcome = .droppedBackpressure(wireBytes: wireBytes)
        } else {
            // Admitted: reserve in-flight frame + wire bytes before async dispatch.
            seq &+= 1
            let assignedSeq = seq
            let frameID = nextFrameID
            nextFrameID &+= 1
            let activeGen = generation

            inFlightFrames += 1
            inFlightBytes += wireBytes
            if inFlightFrames > peakInFlightFrames {
                peakInFlightFrames = inFlightFrames
            }
            if inFlightBytes > peakInFlightBytes {
                peakInFlightBytes = inFlightBytes
            }

            framesQueued &+= 1
            bytesQueued &+= UInt64(wireBytes)
            if au.isKeyFrame {
                keyFramesQueued &+= 1
                awaitingKeyFrame = false
                idrRequested = false
            }

            pendingFrames[frameID] = PendingFrame(
                generation: activeGen,
                totalBytes: wireBytes,
                fragmentCount: packetCount,
                isKeyFrame: au.isKeyFrame
            )
            dispatchQueue.append(
                AdmittedItem(
                    frameID: frameID,
                    generation: activeGen,
                    seq: assignedSeq,
                    au: au
                )
            )
            if !drainScheduled {
                drainScheduled = true
                shouldScheduleDrain = true
            }
            outcome = .queued(seq: assignedSeq, wireBytes: wireBytes, packetCount: packetCount)
        }
        stateLock.unlock()

        if shouldRequestIDR {
            emitNeedKeyFrameAsync()
        }
        if shouldScheduleDrain {
            sendQueue.async { [weak self] in
                self?.drainDispatchQueue()
            }
        }
        return outcome
    }

    public func snapshotStats() -> Stats {
        stateLock.lock()
        let snapshot = Stats(
            framesQueued: framesQueued,
            bytesQueued: bytesQueued,
            keyFramesQueued: keyFramesQueued,
            framesCompleted: framesCompleted,
            bytesCompleted: bytesCompleted,
            keyFramesCompleted: keyFramesCompleted,
            framesFailed: framesFailed,
            bytesFailed: bytesFailed,
            framesDropped: framesDropped,
            bytesDropped: bytesDropped,
            inFlightFrames: inFlightFrames,
            inFlightBytes: inFlightBytes,
            peakInFlightFrames: peakInFlightFrames,
            peakInFlightBytes: peakInFlightBytes
        )
        stateLock.unlock()
        return snapshot
    }

    /// Stops the pipeline immediately without waiting on `sendQueue` or stalled send completions,
    /// clears pending tracking state, and cancels the attached transport sink.
    public func stop() {
        stateLock.lock()
        isStopped = true
        isPaused = true
        generation &+= 1
        dispatchQueue.removeAll(keepingCapacity: false)
        pendingFrames.removeAll(keepingCapacity: false)
        inFlightFrames = 0
        inFlightBytes = 0
        let sink = transportSink
        transportSink = nil
        stateLock.unlock()

        sink?.cancelTransport()
    }

    // MARK: - Serialized Async Dispatch & Completion Accounting

    private func drainDispatchQueue() {
        while true {
            let nextItem: AdmittedItem?
            stateLock.lock()
            if dispatchQueue.isEmpty {
                drainScheduled = false
                stateLock.unlock()
                return
            }
            let candidate = dispatchQueue.removeFirst()
            if !isStopped,
               !isPaused,
               candidate.generation == generation,
               pendingFrames[candidate.frameID] != nil,
               transportSink != nil {
                nextItem = candidate
            } else {
                nextItem = nil
            }
            stateLock.unlock()

            guard let item = nextItem else {
                continue
            }
            dispatchAdmittedItem(item)
        }
    }

    private func dispatchAdmittedItem(_ item: AdmittedItem) {
        let packets: [Data]
        do {
            switch transport {
            case .tcp:
                let msg = try LumeAUFraming.encodeTCPMessage(
                    codec: item.au.codec,
                    isKeyFrame: item.au.isKeyFrame,
                    tileID: tileID,
                    streamID: streamID,
                    seq: item.seq,
                    captureTimestampUS: item.au.captureTimestampUS,
                    annexB: item.au.annexB
                )
                packets = [msg]
            case .udp:
                packets = try LumeAUFraming.encodeUDPDatagrams(
                    codec: item.au.codec,
                    isKeyFrame: item.au.isKeyFrame,
                    tileID: tileID,
                    streamID: streamID,
                    seq: item.seq,
                    captureTimestampUS: item.au.captureTimestampUS,
                    annexB: item.au.annexB,
                    maxFragmentPayload: maxUDPFragmentPayload
                )
            }
        } catch {
            var shouldReport = false
            var shouldRequestIDR = false
            stateLock.lock()
            if item.generation == generation,
               let removed = pendingFrames.removeValue(forKey: item.frameID) {
                inFlightFrames = max(0, inFlightFrames - 1)
                inFlightBytes = max(0, inFlightBytes - removed.remainingBytes)
                framesFailed &+= 1
                bytesFailed &+= UInt64(removed.totalBytes)
                awaitingKeyFrame = true
                shouldReport = true
                if !isStopped && !isPaused && !idrRequested {
                    idrRequested = true
                    shouldRequestIDR = true
                }
            }
            stateLock.unlock()
            if shouldReport {
                emitFramingErrorAsync(error)
            }
            if shouldRequestIDR {
                emitNeedKeyFrameAsync()
            }
            return
        }

        let activeSink: LumeMediaTransportSink?
        stateLock.lock()
        if !isStopped,
           !isPaused,
           item.generation == generation,
           var entry = pendingFrames[item.frameID],
           let sink = transportSink {
            entry.dispatchedToTransport = true
            pendingFrames[item.frameID] = entry
            activeSink = sink
        } else {
            activeSink = nil
        }
        stateLock.unlock()

        guard let sink = activeSink else {
            return
        }

        // Submit every fragment of this admitted whole frame. If `stop()` races mid-loop,
        // `isActiveGeneration` short-circuits immediately and cancels already dropped tracking.
        for (pktIndex, packet) in packets.enumerated() {
            if !isActiveGeneration(item.generation) {
                return
            }
            let packetBytes = packet.count
            let frameID = item.frameID
            let frameGen = item.generation
            sink.sendPacket(packet) { [weak self] sendError in
                self?.handlePacketCompletion(
                    frameID: frameID,
                    generation: frameGen,
                    packetIndex: pktIndex,
                    packetBytes: packetBytes,
                    error: sendError
                )
            }
        }
    }

    private func isActiveGeneration(_ expectedGen: UInt64) -> Bool {
        stateLock.lock()
        let active = !isStopped && generation == expectedGen
        stateLock.unlock()
        return active
    }

    private func handlePacketCompletion(
        frameID: UInt64,
        generation frameGen: UInt64,
        packetIndex: Int,
        packetBytes: Int,
        error: Error?
    ) {
        var shouldRequestIDR = false
        var errorToReport: Error? = nil

        stateLock.lock()
        guard !isStopped,
              generation == frameGen,
              var entry = pendingFrames[frameID] else {
            stateLock.unlock()
            return
        }

        guard entry.markFragmentCompletedIfNew(packetIndex) else {
            stateLock.unlock()
            return
        }

        let byteRelease = min(entry.remainingBytes, max(0, packetBytes))
        entry.remainingBytes -= byteRelease
        inFlightBytes = max(0, inFlightBytes - byteRelease)
        entry.remainingFragments = max(0, entry.remainingFragments - 1)

        if let error {
            entry.hadFailure = true
            awaitingKeyFrame = true
            if !entry.didReportError {
                entry.didReportError = true
                errorToReport = error
            }
            if !isPaused && !idrRequested {
                idrRequested = true
                shouldRequestIDR = true
            }
        }

        if entry.remainingFragments == 0 {
            pendingFrames.removeValue(forKey: frameID)
            if entry.remainingBytes > 0 {
                inFlightBytes = max(0, inFlightBytes - entry.remainingBytes)
            }
            inFlightFrames = max(0, inFlightFrames - 1)

            if entry.hadFailure {
                framesFailed &+= 1
                bytesFailed &+= UInt64(entry.totalBytes)
            } else {
                // Local send completion succeeded for EVERY fragment of this frame.
                framesCompleted &+= 1
                bytesCompleted &+= UInt64(entry.totalBytes)
                if entry.isKeyFrame {
                    keyFramesCompleted &+= 1
                }
            }

            // Capacity just freed up: if an earlier recovery IDR was itself dropped while
            // saturated, request a fresh IDR immediately on drain.
            if awaitingKeyFrame
                && !idrRequested
                && !isPaused
                && inFlightFrames < limits.maxInFlightFrames
                && inFlightBytes < limits.maxInFlightBytes {
                idrRequested = true
                shouldRequestIDR = true
            }
        } else {
            pendingFrames[frameID] = entry
        }
        stateLock.unlock()

        if let errorToReport {
            emitSendErrorAsync(errorToReport)
        }
        if shouldRequestIDR {
            emitNeedKeyFrameAsync()
        }
    }

    private func emitNeedKeyFrameAsync() {
        guard let cb = onNeedKeyFrame else { return }
        callbackQueue.async {
            cb()
        }
    }

    private func emitSendErrorAsync(_ error: Error) {
        guard let cb = onSendError else { return }
        callbackQueue.async {
            cb(error)
        }
    }

    private func emitFramingErrorAsync(_ error: Error) {
        guard let cb = onFramingError else { return }
        callbackQueue.async {
            cb(error)
        }
    }
}
