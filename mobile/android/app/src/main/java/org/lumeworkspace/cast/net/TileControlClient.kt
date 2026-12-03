// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.cast.net

import org.lumeworkspace.cast.MobileTouchBridge
import org.lumeworkspace.cast.MobileTouchEvent
import org.lumeworkspace.cast.MobileViewport
import org.lumeworkspace.cast.TouchBridgeBackend
import java.io.BufferedInputStream
import java.io.IOException
import java.io.OutputStream
import java.nio.charset.StandardCharsets
import java.util.concurrent.atomic.AtomicBoolean
import javax.net.ssl.SSLSocket

/**
 * Listener invoked synchronously on the control loop thread BEFORE an `ack` is returned to the Hub
 * so the Hub knows each QoS pause/IDR, touch action, or clipboard update was actually applied.
 */
interface TileControlCallbacks {
    fun onAttached(tileId: Long) {}
    fun onPauseVideoEncoder(): Boolean
    fun onConfigureAndResumeVideo(
        visibility: TileVisibility,
        targetFps: Int,
        maxWidth: Int,
        maxBitrateKbps: Int,
        requestImmediateIdr: Boolean,
    ): Boolean

    fun onTouchEvent(event: MobileTouchEvent): Boolean
    fun onClipboardSet(text: String, sensitive: Boolean): Boolean
    fun onDisconnected(reason: String) {}
}

/**
 * Contract 3 (`TileControlBus` NDJSON v1) remote Android source session over TLS 1.3 mTLS
 * (`GET /v1/source` with `Upgrade: lume-source-v1`).
 *
 * Enforces:
 * - Zero-trust pinned Ed25519 TLS 1.3 mTLS (no plaintext fallback).
 * - Heartbeat read timeout (`IDLE_TIMEOUT_MS`) so severed links trigger local LUME_TOUCH_CANCEL.
 * - Live in-place width/height/rotation updates via `source.ping` ack without dropping tile slot.
 * - Race-free [close] that always emits & dispatches LUME_TOUCH_CANCEL before releasing native
 *   state, while keeping concurrent main-thread geometry/focus callbacks crash-free.
 */
class TileControlClient(
    private val hub: PairedHubRecord,
    private val identity: Ed25519Identity,
    initialEncodedSize: TileSize,
    initialViewport: MobileViewport,
    private val callbacks: TileControlCallbacks,
    private val touchBackend: TouchBridgeBackend = MobileTouchBridge.defaultBackend(),
    private val idleTimeoutMs: Int = DEFAULT_IDLE_TIMEOUT_MS,
) : AutoCloseable {

    private val stateMachine = TileSessionStateMachine(
        tileId = hub.tileId,
        initialEncodedSize = initialEncodedSize,
        initialViewport = initialViewport,
        backend = touchBackend,
    )
    private val stopped = AtomicBoolean(false)

    @Volatile
    private var activeSocket: SSLSocket? = null

    fun snapshot(): SessionSnapshot = stateMachine.snapshot()

    /**
     * Reports a live rotation, resolution, or single-app content resize from Android
     * DisplayManager / MediaProjection. Immediately emits LUME_TOUCH_CANCEL if a finger drag
     * is active, enforces safe view-only mode when [touchInputAllowed] is false, and schedules
     * updated size + mobile_viewport on the next `source.ping` ack without changing tile_id.
     * Safe after [close].
     */
    fun updateGeometry(
        newEncodedSize: TileSize,
        newViewport: MobileViewport,
        touchInputAllowed: Boolean? = null,
    ) {
        val effects = if (touchInputAllowed != null) {
            stateMachine.onLocalGeometryChanged(newEncodedSize, newViewport, touchInputAllowed)
        } else {
            stateMachine.onLocalGeometryChanged(newEncodedSize, newViewport)
        }
        for (effect in effects) {
            if (effect is SessionEffect.DispatchTouch) {
                callbacks.onTouchEvent(effect.event)
            }
        }
    }

    /**
     * Switches touch injection between enabled (full-display capture) and view-only (partial
     * single-app or hidden content capture), cancelling any active stroke before downgrading.
     * Safe after [close].
     */
    fun setTouchInputAllowed(allowed: Boolean) {
        val effects = stateMachine.setTouchInputAllowed(allowed)
        for (effect in effects) {
            if (effect is SessionEffect.DispatchTouch) {
                callbacks.onTouchEvent(effect.event)
            }
        }
    }

    /** Triggers local focus-loss / screen-off safety cancellation. Safe after [close]. */
    fun notifyLocalFocusLoss() {
        val effects = stateMachine.onFocusLossOrReset()
        for (effect in effects) {
            if (effect is SessionEffect.DispatchTouch) {
                callbacks.onTouchEvent(effect.event)
            }
        }
    }

    /**
     * Runs one authenticated source session blocking until stopped, revoked, or disconnected.
     * Always pauses video and cancels any held touch stroke before returning.
     */
    @Throws(IOException::class)
    fun runSession() {
        val tls = PinnedTlsFactory(identity, hub.hubPin)
        var disconnectReason = "closed"
        var socket: SSLSocket? = null
        try {
            if (stopped.get()) {
                disconnectReason = "stopped"
                return
            }
            socket = tls.connect(
                host = hub.hubHost,
                port = hub.hubPort,
                connectTimeoutMs = PinnedTlsFactory.DEFAULT_CONNECT_TIMEOUT_MS,
                readTimeoutMs = HANDSHAKE_TIMEOUT_MS,
            )
            activeSocket = socket
            if (stopped.get()) {
                disconnectReason = "stopped"
                return
            }

            val input = BufferedInputStream(socket.inputStream, 8192)
            val output = socket.outputStream
            performSourceUpgrade(input, output)

            val snap = stateMachine.snapshot()
            val attachJson = ControlProtocol.encodeSourceAttach(
                tileId = hub.tileId,
                label = hub.label,
                size = snap.encodedSize,
                viewport = snap.viewport,
            )
            writeFrame(output, attachJson)

            val attachAck = ControlProtocol.parseAck(ControlProtocol.readBoundedLine(input))
            if (!attachAck.ok) {
                throw IOException("Hub rejected source.attach: ${attachAck.errorCode ?: attachAck.error ?: "denied"}")
            }
            callbacks.onAttached(hub.tileId)

            socket.soTimeout = idleTimeoutMs
            while (!stopped.get()) {
                val line = ControlProtocol.readBoundedLine(input)
                val cmd = ControlProtocol.parseCommand(line, hub.tileId, touchBackend)
                val ackFrame = handleCommand(cmd)
                writeFrame(output, ackFrame)
            }
            disconnectReason = "stopped"
        } catch (e: Exception) {
            disconnectReason = if (stopped.get()) "stopped" else (e.message ?: e.javaClass.simpleName)
            if (!stopped.get()) {
                throw if (e is IOException) e else IOException(disconnectReason, e)
            }
        } finally {
            activeSocket = null
            try {
                socket?.close()
            } catch (_: Exception) {
            }
            // Idempotent: dispatches PauseVideoEncoder + LUME_TOUCH_CANCEL if not already emitted by close().
            val teardownEffects = stateMachine.closeAndCollectTeardown()
            applyEffects(teardownEffects)
            callbacks.onDisconnected(disconnectReason)
        }
    }

    /**
     * Stops the active session and guarantees LUME_TOUCH_CANCEL + encoder pause are emitted and
     * dispatched before releasing the native touch bridge handle. Safe to call from any thread.
     */
    override fun close() {
        stopped.set(true)
        try {
            activeSocket?.close()
        } catch (_: Exception) {
        }
        val teardownEffects = stateMachine.closeAndCollectTeardown()
        applyEffects(teardownEffects)
    }

    private fun performSourceUpgrade(input: BufferedInputStream, output: OutputStream) {
        val hostHeader = PairingClient.formatHostHeader(hub.hubHost, hub.hubPort)
        val req = buildString {
            append("GET /v1/source HTTP/1.1\r\n")
            append("Host: ").append(hostHeader).append("\r\n")
            append("Connection: Upgrade\r\n")
            append("Upgrade: ").append(ControlProtocol.SOURCE_UPGRADE_PROTOCOL).append("\r\n")
            append("\r\n")
        }.toByteArray(StandardCharsets.US_ASCII)
        output.write(req)
        output.flush()

        val (status, headers) = PairingClient.readHttpHeaders(input)
        val upgrade = headers["upgrade"]
        if (status != 101 || !ControlProtocol.SOURCE_UPGRADE_PROTOCOL.equals(upgrade, ignoreCase = true)) {
            throw IOException("Hub rejected /v1/source upgrade (HTTP $status)")
        }
    }

    private fun handleCommand(cmd: IncomingHubCommand): String {
        return when (cmd) {
            is IncomingHubCommand.SourcePing -> {
                val payload = stateMachine.onSourcePing()
                ControlProtocol.encodeAck(
                    ok = true,
                    size = payload.size,
                    viewport = payload.viewport,
                )
            }
            is IncomingHubCommand.SourceReset -> {
                val ok = applyEffects(stateMachine.onFocusLossOrReset())
                ControlProtocol.encodeAck(ok = ok, errorCode = if (ok) null else "source_unavailable")
            }
            is IncomingHubCommand.TileQoS -> {
                val ok = applyEffects(stateMachine.onQoS(cmd))
                ControlProtocol.encodeAck(ok = ok, errorCode = if (ok) null else "source_unavailable")
            }
            is IncomingHubCommand.MobileTouch -> {
                val ok = applyEffects(stateMachine.onHubMobileTouch(cmd.event))
                ControlProtocol.encodeAck(ok = ok, errorCode = if (ok) null else "source_unavailable")
            }
            is IncomingHubCommand.RawInputEvent -> {
                val ok = applyEffects(stateMachine.onRawInputEvent(cmd))
                ControlProtocol.encodeAck(ok = ok, errorCode = if (ok) null else "source_unavailable")
            }
            is IncomingHubCommand.ClipboardSet -> {
                val ok = applyEffects(stateMachine.onClipboardSet(cmd))
                ControlProtocol.encodeAck(ok = ok, errorCode = if (ok) null else "source_unavailable")
            }
        }
    }

    private fun applyEffects(effects: List<SessionEffect>): Boolean {
        var allOk = true
        for (effect in effects) {
            val ok = when (effect) {
                is SessionEffect.PauseVideoEncoder -> callbacks.onPauseVideoEncoder()
                is SessionEffect.ConfigureAndResumeVideo -> callbacks.onConfigureAndResumeVideo(
                    visibility = effect.visibility,
                    targetFps = effect.targetFps,
                    maxWidth = effect.maxWidth,
                    maxBitrateKbps = effect.maxBitrateKbps,
                    requestImmediateIdr = effect.requestImmediateIdr,
                )
                is SessionEffect.DispatchTouch -> callbacks.onTouchEvent(effect.event)
                is SessionEffect.ApplyClipboard -> callbacks.onClipboardSet(effect.text, effect.sensitive)
            }
            if (!ok) allOk = false
        }
        return allOk
    }

    private fun writeFrame(output: OutputStream, ndjsonLine: String) {
        output.write(ndjsonLine.toByteArray(StandardCharsets.UTF_8))
        output.flush()
    }

    companion object {
        const val HANDSHAKE_TIMEOUT_MS = 2_000
        const val DEFAULT_IDLE_TIMEOUT_MS = 1_500
    }
}
