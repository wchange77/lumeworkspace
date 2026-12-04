// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.cast.capture

import android.app.Activity
import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.content.pm.ServiceInfo
import android.hardware.display.DisplayManager
import android.hardware.display.VirtualDisplay
import android.media.projection.MediaProjection
import android.media.projection.MediaProjectionManager
import android.os.Build
import android.os.Handler
import android.os.IBinder
import android.os.Looper
import android.util.DisplayMetrics
import android.view.Display
import org.lumeworkspace.cast.MainActivity
import org.lumeworkspace.cast.R
import org.lumeworkspace.cast.MobileRotation
import org.lumeworkspace.cast.MobileTouchEvent
import org.lumeworkspace.cast.TouchAction
import org.lumeworkspace.cast.input.LumeAccessibilityService
import org.lumeworkspace.cast.net.AndroidKeyStoreEnvelope
import org.lumeworkspace.cast.net.ClipboardGuard
import org.lumeworkspace.cast.net.PairedHubRecord
import org.lumeworkspace.cast.net.PairedHubStore
import org.lumeworkspace.cast.net.PinnedTlsFactory
import org.lumeworkspace.cast.net.TileControlCallbacks
import org.lumeworkspace.cast.net.TileControlClient
import org.lumeworkspace.cast.net.TileVisibility
import java.io.File
import java.util.concurrent.Executors
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicLong
import java.util.concurrent.atomic.AtomicReference

/**
 * What the cast is doing, for the UI to put in words. [CastRuntimeStatus.statusText]
 * keeps the technical English detail for diagnostics.
 */
enum class CastPhase {
    IDLE,
    CONNECTING,
    OPENING_MEDIA,
    STREAMING,
    OUT_OF_VIEW,
    SCREEN_LOCKED,
    APP_HIDDEN,
    WAITING_FOR_BOX,
    RECONNECTING,
    STOPPED,
    PERMISSION_DENIED,
    NOT_PAIRED,
    HUB_REJECTED,
    FAILED,
}

data class CastRuntimeStatus(
    val active: Boolean = false,
    val statusText: String = "Idle",
    val phase: CastPhase = CastPhase.IDLE,
    val visibility: TileVisibility = TileVisibility.HIDDEN,
    val codec: VideoCodec = VideoCodec.H264,
    val width: Int = 0,
    val height: Int = 0,
    val rotationDegrees: Int = 0,
    val touchEnabled: Boolean = false,
    val touchPolicy: TouchInputPolicy = TouchInputPolicy.FULL_DISPLAY,
    val ausSent: Long = 0L,
    val idrCount: Long = 0L,
)

/**
 * Foreground MediaProjection service capturing the Android screen via public MediaCodec
 * hardware encoding (H.264 default, H.265 opt-in), streaming Annex-B AUs over LAU1, and
 * maintaining the TLS 1.3 mTLS Contract 3 control channel.
 *
 * Safety invariants:
 * - Duplicate ACTION_START cleanly tears down any existing session before starting a new one.
 * - Screen lock (ACTION_SCREEN_OFF) sets a strict lock gate blocking Hub QoS resume until
 *   ACTION_USER_PRESENT, preventing lock-screen capture and restoring IDR streaming on unlock.
 * - All encoder/VirtualDisplay rebuild & teardown runs off the Android main thread, always
 *   detaching VirtualDisplay.surface BEFORE releasing the old encoder Surface.
 */
class ScreenCastService : Service() {

    private val sessionLock = Any()
    private val qosLock = Any()
    private val sessionGen = AtomicLong(0L)
    private val stopping = AtomicBoolean(false)
    private val mainHandler = Handler(Looper.getMainLooper())
    private val captureExecutor = Executors.newSingleThreadExecutor { r ->
        Thread(r, "lume-capture-worker").apply { isDaemon = true }
    }

    @Volatile
    private var mediaProjection: MediaProjection? = null

    @Volatile
    private var projectionCallback: MediaProjection.Callback? = null

    @Volatile
    private var virtualDisplay: VirtualDisplay? = null

    @Volatile
    private var encoder: HardwareVideoEncoder? = null

    @Volatile
    private var lau1Sender: Lau1TransportSender? = null

    @Volatile
    private var mediaController: MediaSessionController? = null

    @Volatile
    private var controlClient: TileControlClient? = null

    @Volatile
    private var controlThread: Thread? = null

    private var displayManager: DisplayManager? = null
    private var displayListener: DisplayManager.DisplayListener? = null
    private var screenStateReceiver: BroadcastReceiver? = null

    @Volatile
    private var activeCodec: VideoCodec = VideoCodec.H264

    @Volatile
    private var activeFps: Int = HardwareVideoEncoder.DEFAULT_FPS

    @Volatile
    private var activeBitrateKbps: Int = HardwareVideoEncoder.DEFAULT_BITRATE_KBPS

    @Volatile
    private var activeMaxWidth: Int = 0

    @Volatile
    private var currentVisibility: TileVisibility = TileVisibility.HIDDEN

    @Volatile
    private var screenLocked: Boolean = false

    @Volatile
    private var capturedContentVisible: Boolean = true

    @Volatile
    private var currentTouchPolicy: TouchInputPolicy = TouchInputPolicy.FULL_DISPLAY

    @Volatile
    private var geometryCoordinator: CaptureGeometryCoordinator? = null

    private data class VisibleQoSState(
        val visibility: TileVisibility,
        val targetFps: Int,
        val maxWidth: Int,
        val maxBitrateKbps: Int,
    )

    private var desiredVisibleQoS: VisibleQoSState? = null

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        when (intent?.action) {
            ACTION_STOP -> {
                requestStop("Stopped by user", CastPhase.STOPPED)
                return START_NOT_STICKY
            }
            ACTION_START -> {
                val resultCode = intent.getIntExtra(EXTRA_RESULT_CODE, Activity.RESULT_CANCELED)
                val resultData = intent.getParcelableExtra(EXTRA_RESULT_DATA, Intent::class.java)
                val codecName = intent.getStringExtra(EXTRA_CODEC) ?: VideoCodec.H264.name
                val codec = runCatching { VideoCodec.valueOf(codecName) }.getOrDefault(VideoCodec.H264)
                if (resultCode != Activity.RESULT_OK || resultData == null) {
                    publishStatus(CastRuntimeStatus(active = false, statusText = "Screen capture permission denied", phase = CastPhase.PERMISSION_DENIED))
                    stopSelf()
                    return START_NOT_STICKY
                }
                startForegroundMediaProjection()
                val gen = sessionGen.incrementAndGet()
                captureExecutor.execute {
                    startCastSession(gen, resultCode, resultData, codec)
                }
                return START_NOT_STICKY
            }
            else -> {
                stopSelf()
                return START_NOT_STICKY
            }
        }
    }

    override fun onDestroy() {
        val gen = sessionGen.incrementAndGet()
        teardownActiveSession("Service destroyed", stopService = false)
        captureExecutor.shutdownNow()
        super.onDestroy()
        if (gen < 0) Unit
    }

    private fun startForegroundMediaProjection() {
        ensureNotificationChannel()
        val stopIntent = Intent(this, ScreenCastService::class.java).apply { action = ACTION_STOP }
        val stopPending = PendingIntent.getService(
            this,
            1,
            stopIntent,
            PendingIntent.FLAG_UPDATE_CURRENT or PendingIntent.FLAG_IMMUTABLE,
        )
        val openPending = PendingIntent.getActivity(
            this,
            0,
            Intent(this, MainActivity::class.java),
            PendingIntent.FLAG_UPDATE_CURRENT or PendingIntent.FLAG_IMMUTABLE,
        )
        val notification = Notification.Builder(this, CHANNEL_ID)
            .setContentTitle(getString(R.string.cast_notification_title))
            .setContentText(getString(R.string.cast_notification_text))
            .setSmallIcon(android.R.drawable.presence_video_online)
            .setOngoing(true)
            .setContentIntent(openPending)
            .addAction(Notification.Action.Builder(null, getString(R.string.cast_notification_stop), stopPending).build())
            .build()

        startForeground(
            NOTIFICATION_ID,
            notification,
            ServiceInfo.FOREGROUND_SERVICE_TYPE_MEDIA_PROJECTION,
        )
    }

    private fun startCastSession(gen: Long, resultCode: Int, resultData: Intent, codec: VideoCodec) {
        // Always tear down any previous active session cleanly before allocating new resources.
        teardownActiveSession("Replacing active cast session", stopService = false)
        if (sessionGen.get() != gen) return

        synchronized(qosLock) {
            stopping.set(false)
            screenLocked = false
            capturedContentVisible = true
            currentTouchPolicy = TouchInputPolicy.FULL_DISPLAY
            desiredVisibleQoS = null
            currentVisibility = TileVisibility.HIDDEN
            activeCodec = codec
            activeFps = HardwareVideoEncoder.DEFAULT_FPS
            activeBitrateKbps = HardwareVideoEncoder.DEFAULT_BITRATE_KBPS
            activeMaxWidth = 0
        }

        val store = PairedHubStore(File(filesDir, "lume_cast"), AndroidKeyStoreEnvelope())
        val hub: PairedHubRecord = try {
            store.loadPairedHub()
        } catch (_: Exception) {
            finishWithError("Paired Hub store error")
            return
        } ?: run {
            finishWithError("Pair with a Hub before casting", CastPhase.NOT_PAIRED)
            return
        }
        val identity = try {
            store.loadOrCreateIdentity()
        } catch (_: Exception) {
            finishWithError("Ed25519 identity unavailable on this device")
            return
        }

        val dm = getSystemService(Context.DISPLAY_SERVICE) as DisplayManager
        displayManager = dm
        val geom = readDefaultDisplayMetrics(dm)
        val coordinator = CaptureGeometryCoordinator(
            initialDisplay = geom,
            initialMaxWidth = activeMaxWidth,
            initialFps = activeFps,
        )
        geometryCoordinator = coordinator
        val initialSnap = coordinator.snapshot()
        currentTouchPolicy = initialSnap.touchPolicy
        LumeAccessibilityService.updateDisplayGeometryIfEnabled(
            geom.naturalWidth,
            geom.naturalHeight,
            geom.rotation,
        )

        val mpm = getSystemService(Context.MEDIA_PROJECTION_SERVICE) as MediaProjectionManager
        val projection = mpm.getMediaProjection(resultCode, resultData)
        if (projection == null) {
            finishWithError("Failed to acquire MediaProjection")
            return
        }
        mediaProjection = projection
        val projCb = createMediaProjectionCallback(gen, dm)
        projectionCallback = projCb
        projection.registerCallback(projCb, mainHandler)

        val encWidth = initialSnap.encodedSize.width
        val encHeight = initialSnap.encodedSize.height

        val mediaTls = if (hub.usesProtectedHubMedia) {
            PinnedTlsFactory(identity, hub.hubPin)
        } else {
            null
        }
        val mediaModeTag = if (hub.usesProtectedHubMedia) "Hub TLS" else hub.mediaTransport.wireName
        val sender = Lau1TransportSender(
            host = if (hub.usesProtectedHubMedia) hub.hubHost else hub.mediaHost,
            port = if (hub.usesProtectedHubMedia) hub.hubPort else hub.mediaPort,
            transport = hub.mediaTransport,
            tileId = hub.tileId,
            onKeyRequest = { encoder?.requestImmediateIdr() },
            tlsFactory = mediaTls,
        )
        lau1Sender = sender

        var mediaCtrlRef: MediaSessionController? = null
        val hwEncoder = HardwareVideoEncoder(
            codec = codec,
            onEncodedAccessUnit = { auBytes, isKey, captureTsUs ->
                handleEncodedAu(gen, sender, mediaCtrlRef, codec, auBytes, isKey, captureTsUs)
            },
            onEncoderError = {
                if (sessionGen.get() == gen) {
                    requestStop("Hardware encoder stopped")
                }
            },
        )
        encoder = hwEncoder

        val mediaCtrl = MediaSessionController(
            sender = sender,
            onRequireKeyFrame = { hwEncoder.requireKeyFrame() },
            onRequestImmediateIdr = { hwEncoder.requestImmediateIdr() },
            onTunnelConnected = {
                if (sessionGen.get() == gen && !stopping.get()) {
                    val visibleQoS = synchronized(qosLock) {
                        if (screenLocked || !capturedContentVisible) null else desiredVisibleQoS
                    }
                    if (visibleQoS != null) {
                        latestStatus.updateAndGet { cur ->
                            if (!cur.active) cur else cur.copy(
                                statusText = "Streaming (${visibleQoS.visibility.wireName} · ${visibleQoS.targetFps}fps · ${visibleQoS.maxBitrateKbps}kbps · $mediaModeTag)",
                                phase = CastPhase.STREAMING,
                                visibility = visibleQoS.visibility,
                                ausSent = sender.ausSent(),
                                idrCount = hwEncoder.emittedIdrCount(),
                            )
                        }.also { publishStatus(it) }
                    }
                }
            },
            onRetryScheduled = { attempt, httpStatus, _ ->
                if (sessionGen.get() == gen && !stopping.get()) {
                    val waitText = when (httpStatus) {
                        404 -> "Waiting for Box media bind (HTTP 404 · retry #$attempt)"
                        503 -> "Waiting for receiver (HTTP 503 · retry #$attempt)"
                        else -> "Reconnecting $mediaModeTag media (retry #$attempt)"
                    }
                    val waitPhase = if (httpStatus == 404 || httpStatus == 503) CastPhase.WAITING_FOR_BOX else CastPhase.RECONNECTING
                    latestStatus.updateAndGet { cur ->
                        if (!cur.active) cur else cur.copy(statusText = waitText, phase = waitPhase)
                    }.also { publishStatus(it) }
                }
            },
            onFatalError = { kind, reason ->
                if (sessionGen.get() == gen && !stopping.get()) {
                    val msg = when (kind) {
                        MediaFailureKind.AUTH_DENIED -> "Hub denied media ($reason)"
                        MediaFailureKind.TLS_UNTRUSTED -> "Untrusted Hub TLS media ($reason)"
                        MediaFailureKind.PROTOCOL_ERROR -> "Media protocol error ($reason)"
                        MediaFailureKind.RETRIES_EXHAUSTED -> "Media unavailable ($reason)"
                    }
                    val rejected = kind == MediaFailureKind.AUTH_DENIED || kind == MediaFailureKind.TLS_UNTRUSTED
                    requestStop(msg, if (rejected) CastPhase.HUB_REJECTED else CastPhase.FAILED)
                }
            },
        )
        mediaCtrlRef = mediaCtrl
        mediaController = mediaCtrl

        try {
            val surface = hwEncoder.start(encWidth, encHeight, activeFps, activeBitrateKbps)
            virtualDisplay = projection.createVirtualDisplay(
                "LumeCastDisplay",
                encWidth,
                encHeight,
                geom.densityDpi,
                DisplayManager.VIRTUAL_DISPLAY_FLAG_AUTO_MIRROR,
                surface,
                null,
                mainHandler,
            )
        } catch (e: Exception) {
            requestStop("Unable to start hardware capture: ${e.message ?: "encoder error"}")
            return
        }

        registerDisplayAndScreenObservers(gen, dm)

        val initialViewport = initialSnap.viewport
        val initialSize = initialSnap.encodedSize

        val client = TileControlClient(
            hub = hub,
            identity = identity,
            initialEncodedSize = initialSize,
            initialViewport = initialViewport,
            callbacks = object : TileControlCallbacks {
                override fun onAttached(tileId: Long) {
                    mediaCtrl.onControlAttached()
                    val snap = geometryCoordinator?.snapshot()
                    val policy = snap?.touchPolicy ?: currentTouchPolicy
                    publishStatus(
                        CastRuntimeStatus(
                            active = true,
                            statusText = "Connected (Tile #$tileId · Hidden/Paused)",
                            phase = CastPhase.OUT_OF_VIEW,
                            visibility = TileVisibility.HIDDEN,
                            codec = activeCodec,
                            width = hwEncoder.encodedWidth(),
                            height = hwEncoder.encodedHeight(),
                            rotationDegrees = snap?.display?.rotation?.degrees ?: 0,
                            touchEnabled = LumeAccessibilityService.isEnabled() && policy.allowsTouchInjection,
                            touchPolicy = policy,
                        ),
                    )
                }

                override fun onPauseVideoEncoder(): Boolean {
                    synchronized(qosLock) {
                        desiredVisibleQoS = null
                        currentVisibility = TileVisibility.HIDDEN
                    }
                    mediaCtrl.onHiddenOrPaused()
                    hwEncoder.pauseVideoOutput()
                    latestStatus.updateAndGet { cur ->
                        cur.copy(
                            active = true,
                            statusText = "Paused (Hidden · 0 bps)",
                            phase = CastPhase.OUT_OF_VIEW,
                            visibility = TileVisibility.HIDDEN,
                            ausSent = sender.ausSent(),
                            idrCount = hwEncoder.emittedIdrCount(),
                        )
                    }.also { publishStatus(it) }
                    return true
                }

                override fun onConfigureAndResumeVideo(
                    visibility: TileVisibility,
                    targetFps: Int,
                    maxWidth: Int,
                    maxBitrateKbps: Int,
                    requestImmediateIdr: Boolean,
                ): Boolean {
                    val safeFps = HardwareVideoEncoder.clampFps(targetFps)
                    val locked: Boolean
                    val contentVisible: Boolean
                    val needsReconfigure: Boolean
                    synchronized(qosLock) {
                        desiredVisibleQoS = VisibleQoSState(visibility, safeFps, maxWidth, maxBitrateKbps)
                        currentVisibility = visibility
                        activeFps = safeFps
                        activeBitrateKbps = maxBitrateKbps
                        activeMaxWidth = maxWidth
                        locked = screenLocked
                        contentVisible = capturedContentVisible
                        needsReconfigure = needsEncoderReconfigure(hwEncoder, maxWidth, safeFps)
                    }

                    if (locked || !contentVisible) {
                        // Strict privacy & visibility gate: refuse to resume video while locked or hidden.
                        mediaCtrl.onHiddenOrPaused()
                        hwEncoder.pauseVideoOutput()
                        latestStatus.updateAndGet { cur ->
                            cur.copy(
                                active = true,
                                statusText = if (locked) {
                                    "Paused (Screen locked · 0 bps)"
                                } else {
                                    "Paused (Captured app hidden · 0 bps)"
                                },
                                phase = if (locked) CastPhase.SCREEN_LOCKED else CastPhase.APP_HIDDEN,
                                visibility = visibility,
                                touchEnabled = LumeAccessibilityService.isEnabled() && currentTouchPolicy.allowsTouchInjection,
                                touchPolicy = currentTouchPolicy,
                            )
                        }.also { publishStatus(it) }
                        return true
                    }

                    // Ensure protected media tunnel is open asynchronously without stalling /v1/source acks.
                    mediaCtrl.onVisibleResume(requestIdr = requestImmediateIdr)

                    if (needsReconfigure) {
                        captureExecutor.execute {
                            if (sessionGen.get() == gen && !stopping.get()) {
                                reconfigureQoSLocked(gen, dm)
                            }
                        }
                    } else {
                        hwEncoder.resumeAndApplyQoS(maxBitrateKbps, requestImmediateIdr)
                        if (screenLocked || !capturedContentVisible) {
                            mediaCtrl.onHiddenOrPaused()
                            hwEncoder.pauseVideoOutput()
                        }
                        // Keep CaptureGeometryCoordinator's active QoS caps synced exclusively on captureExecutor.
                        captureExecutor.execute {
                            if (sessionGen.get() == gen && !stopping.get()) {
                                reconfigureQoSLocked(gen, dm)
                            }
                        }
                    }

                    val liveText = if (mediaCtrl.isTunnelOpen()) {
                        "Streaming (${visibility.wireName} · ${safeFps}fps · ${maxBitrateKbps}kbps · $mediaModeTag)"
                    } else {
                        "Opening $mediaModeTag media (${visibility.wireName})..."
                    }
                    val livePhase = if (mediaCtrl.isTunnelOpen()) CastPhase.STREAMING else CastPhase.OPENING_MEDIA
                    latestStatus.updateAndGet { cur ->
                        cur.copy(
                            active = true,
                            statusText = liveText,
                            phase = livePhase,
                            visibility = visibility,
                            touchEnabled = LumeAccessibilityService.isEnabled() && currentTouchPolicy.allowsTouchInjection,
                            touchPolicy = currentTouchPolicy,
                            ausSent = sender.ausSent(),
                            idrCount = hwEncoder.emittedIdrCount(),
                        )
                    }.also { publishStatus(it) }
                    return true
                }

                override fun onTouchEvent(event: MobileTouchEvent): Boolean {
                    if (event.action == TouchAction.CANCEL) {
                        LumeAccessibilityService.cancelIfEnabled()
                        return true
                    }
                    if (!currentTouchPolicy.allowsTouchInjection) {
                        return true
                    }
                    LumeAccessibilityService.dispatchOrViewOnly(event)
                    return true
                }

                override fun onClipboardSet(text: String, sensitive: Boolean): Boolean {
                    return ClipboardGuard.applyToAndroidClipboard(applicationContext, text, sensitive)
                }

                override fun onDisconnected(reason: String) {
                    LumeAccessibilityService.cancelIfEnabled()
                    mediaCtrl.onControlDetached()
                    hwEncoder.pauseVideoOutput()
                    if (sessionGen.get() == gen && !stopping.get()) {
                        requestStop("Disconnected: $reason", CastPhase.STOPPED)
                    }
                }
            },
        )
        controlClient = client

        publishStatus(
            CastRuntimeStatus(
                active = true,
                statusText = "Connecting to ${hub.hubHost}:${hub.hubPort} over TLS 1.3...",
                phase = CastPhase.CONNECTING,
                visibility = TileVisibility.HIDDEN,
                codec = codec,
                width = encWidth,
                height = encHeight,
                rotationDegrees = geom.rotation.degrees,
                touchEnabled = LumeAccessibilityService.isEnabled(),
            ),
        )

        controlThread = Thread({
            try {
                // Media tunnel is opened strictly by MediaSessionController AFTER source.attach succeeds
                // and visibility leaves hidden, so Hub tile-ownership & 0 bps hidden invariants hold.
                client.runSession()
            } catch (e: Exception) {
                if (sessionGen.get() == gen && !stopping.get()) {
                    requestStop("Control error: ${e.message ?: e.javaClass.simpleName}")
                }
            }
        }, "lume-control-session").apply {
            isDaemon = true
            start()
        }
    }

    private fun handleEncodedAu(
        gen: Long,
        sender: Lau1TransportSender,
        controller: MediaSessionController?,
        codec: VideoCodec,
        auBytes: ByteArray,
        isKey: Boolean,
        captureTsUs: Long,
    ) {
        if (sessionGen.get() != gen || stopping.get() || screenLocked || !capturedContentVisible) return
        val ctrl = controller ?: return
        if (ctrl.submitAccessUnit(codec, isKey, captureTsUs, auBytes)) {
            refreshMetricsOnly(sender)
        }
    }

    private fun createMediaProjectionCallback(gen: Long, dm: DisplayManager): MediaProjection.Callback {
        return if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.UPSIDE_DOWN_CAKE) {
            object : MediaProjection.Callback() {
                override fun onStop() {
                    if (sessionGen.get() == gen) {
                        requestStop("MediaProjection permission revoked", CastPhase.STOPPED)
                    }
                }

                override fun onCapturedContentResize(width: Int, height: Int) {
                    if (sessionGen.get() != gen || stopping.get()) return
                    captureExecutor.execute {
                        if (sessionGen.get() == gen && !stopping.get()) {
                            handleCapturedContentResizeLocked(gen, dm, width, height)
                        }
                    }
                }

                override fun onCapturedContentVisibilityChanged(isVisible: Boolean) {
                    if (sessionGen.get() != gen || stopping.get()) return
                    captureExecutor.execute {
                        if (sessionGen.get() == gen && !stopping.get()) {
                            handleCapturedContentVisibilityLocked(gen, dm, isVisible)
                        }
                    }
                }
            }
        } else {
            object : MediaProjection.Callback() {
                override fun onStop() {
                    if (sessionGen.get() == gen) {
                        requestStop("MediaProjection permission revoked", CastPhase.STOPPED)
                    }
                }
            }
        }
    }

    private fun registerDisplayAndScreenObservers(gen: Long, dm: DisplayManager) {
        val listener = object : DisplayManager.DisplayListener {
            override fun onDisplayAdded(displayId: Int) = Unit
            override fun onDisplayRemoved(displayId: Int) = Unit
            override fun onDisplayChanged(displayId: Int) {
                if (displayId != Display.DEFAULT_DISPLAY || sessionGen.get() != gen || stopping.get()) return
                captureExecutor.execute {
                    if (sessionGen.get() == gen && !stopping.get()) {
                        handleDisplayChangedLocked(gen, dm)
                    }
                }
            }
        }
        displayListener = listener
        dm.registerDisplayListener(listener, mainHandler)

        val receiver = object : BroadcastReceiver() {
            override fun onReceive(context: Context?, intent: Intent?) {
                if (sessionGen.get() != gen || stopping.get()) return
                when (intent?.action) {
                    Intent.ACTION_SCREEN_OFF -> handleScreenLocked()
                    Intent.ACTION_USER_PRESENT -> handleScreenUnlocked(gen, dm)
                }
            }
        }
        screenStateReceiver = receiver
        val filter = IntentFilter().apply {
            addAction(Intent.ACTION_SCREEN_OFF)
            addAction(Intent.ACTION_USER_PRESENT)
        }
        registerReceiver(receiver, filter, Context.RECEIVER_NOT_EXPORTED)
    }

    private fun handleScreenLocked() {
        synchronized(qosLock) {
            screenLocked = true
        }
        mediaController?.onHiddenOrPaused()
        encoder?.pauseVideoOutput()
        controlClient?.notifyLocalFocusLoss()
        LumeAccessibilityService.cancelIfEnabled()
        latestStatus.updateAndGet { cur ->
            if (!cur.active) cur else cur.copy(statusText = "Paused (Screen locked · 0 bps)", phase = CastPhase.SCREEN_LOCKED)
        }.also { publishStatus(it) }
    }

    private fun handleScreenUnlocked(gen: Long, dm: DisplayManager) {
        val resumeQoS: VisibleQoSState?
        val hwEnc = encoder
        val contentVisible: Boolean
        val needsReconfigure: Boolean
        synchronized(qosLock) {
            screenLocked = false
            resumeQoS = desiredVisibleQoS
            contentVisible = capturedContentVisible
            needsReconfigure = contentVisible && resumeQoS != null && hwEnc != null &&
                needsEncoderReconfigure(hwEnc, resumeQoS.maxWidth, resumeQoS.targetFps)
        }
        if (resumeQoS != null && contentVisible && !stopping.get()) {
            mediaController?.onVisibleResume(requestIdr = true)
            if (needsReconfigure) {
                captureExecutor.execute {
                    if (sessionGen.get() == gen && !stopping.get()) {
                        reconfigureQoSLocked(gen, dm)
                    }
                }
            } else {
                hwEnc?.resumeAndApplyQoS(
                    maxBitrateKbps = resumeQoS.maxBitrateKbps,
                    requestImmediateIdr = true,
                )
                if (screenLocked || !capturedContentVisible) {
                    mediaController?.onHiddenOrPaused()
                    hwEnc?.pauseVideoOutput()
                }
            }
            latestStatus.updateAndGet { cur ->
                if (!cur.active) cur else cur.copy(
                    statusText = "Streaming (${resumeQoS.visibility.wireName} · ${resumeQoS.targetFps}fps · ${resumeQoS.maxBitrateKbps}kbps)",
                    phase = liveOrPendingPhase(cur.phase),
                    visibility = resumeQoS.visibility,
                    touchEnabled = LumeAccessibilityService.isEnabled() && currentTouchPolicy.allowsTouchInjection,
                    touchPolicy = currentTouchPolicy,
                )
            }.also { publishStatus(it) }
        } else if (resumeQoS != null && !contentVisible && !stopping.get()) {
            latestStatus.updateAndGet { cur ->
                if (!cur.active) cur else cur.copy(
                    statusText = "Paused (Captured app hidden · 0 bps)",
                    phase = CastPhase.APP_HIDDEN,
                    visibility = resumeQoS.visibility,
                )
            }.also { publishStatus(it) }
        }
    }

    private fun needsEncoderReconfigure(
        hwEnc: HardwareVideoEncoder,
        maxWidth: Int,
        targetFps: Int,
    ): Boolean {
        val snap = geometryCoordinator?.snapshot()
        if (snap == null) {
            return HardwareVideoEncoder.clampFps(targetFps) != hwEnc.encodedFps()
        }
        return HardwareVideoEncoder.needsEncoderReconfigure(
            encodedWidth = hwEnc.encodedWidth(),
            encodedHeight = hwEnc.encodedHeight(),
            encodedFps = hwEnc.encodedFps(),
            logicalWidth = snap.captureWidth,
            logicalHeight = snap.captureHeight,
            maxWidth = maxWidth,
            targetFps = targetFps,
        )
    }

    private fun handleDisplayChangedLocked(gen: Long, dm: DisplayManager) {
        synchronized(sessionLock) {
            if (sessionGen.get() != gen || stopping.get()) return
            val coordinator = geometryCoordinator ?: return
            val plan = coordinator.onDisplayChanged(readDefaultDisplayMetrics(dm))
            applyCapturePlanLocked(gen, dm, plan, resumeIfPaused = false)
        }
    }

    private fun handleCapturedContentResizeLocked(gen: Long, dm: DisplayManager, width: Int, height: Int) {
        synchronized(sessionLock) {
            if (sessionGen.get() != gen || stopping.get()) return
            val coordinator = geometryCoordinator ?: return
            val plan = coordinator.onCapturedContentResize(width, height)
            applyCapturePlanLocked(gen, dm, plan, resumeIfPaused = false)
        }
    }

    private fun handleCapturedContentVisibilityLocked(gen: Long, dm: DisplayManager, isVisible: Boolean) {
        synchronized(sessionLock) {
            if (sessionGen.get() != gen || stopping.get()) return
            val coordinator = geometryCoordinator ?: return
            val plan = coordinator.onCapturedContentVisibilityChanged(isVisible)
            applyCapturePlanLocked(gen, dm, plan, resumeIfPaused = isVisible)
        }
    }

    private fun reconfigureQoSLocked(gen: Long, dm: DisplayManager) {
        synchronized(sessionLock) {
            if (sessionGen.get() != gen || stopping.get()) return
            val coordinator = geometryCoordinator ?: return
            val targetMaxWidth: Int
            val targetFps: Int
            synchronized(qosLock) {
                targetMaxWidth = activeMaxWidth
                targetFps = HardwareVideoEncoder.clampFps(activeFps)
            }
            val plan = coordinator.onQoSChanged(targetMaxWidth, targetFps)
            applyCapturePlanLocked(gen, dm, plan, resumeIfPaused = true)
        }
    }

    /**
     * Runs strictly on [captureExecutor] while holding [sessionLock] (never the main thread).
     * Detaches VirtualDisplay.surface BEFORE releasing the old encoder Surface and only reports
     * new geometry to [TileControlClient] if encoder/VirtualDisplay rebuild succeeded.
     */
    private fun applyCapturePlanLocked(
        gen: Long,
        dm: DisplayManager,
        plan: CaptureUpdatePlan,
        resumeIfPaused: Boolean,
    ) {
        if (sessionGen.get() != gen || stopping.get()) return
        val hwEnc = encoder ?: return
        val vd = virtualDisplay ?: return
        val snap = plan.snapshot

        if (plan.isNoOp) {
            if (resumeIfPaused) {
                maybeResumeVideoOutput(hwEnc)
            }
            return
        }

        // 1. Apply touch downgrade & cancel any active stroke BEFORE encoder/VD rebuild so no
        //    mis-mapped taps can be injected while single-app or hidden content is transitioning.
        if (!snap.touchPolicy.allowsTouchInjection) {
            currentTouchPolicy = snap.touchPolicy
            controlClient?.setTouchInputAllowed(false)
        }
        if (plan.cancelActiveTouchStroke) {
            LumeAccessibilityService.cancelIfEnabled()
            if (!plan.updateControlGeometry) {
                controlClient?.notifyLocalFocusLoss()
            }
        }
        if (plan.updateDisplayTouchGeometry) {
            LumeAccessibilityService.updateDisplayGeometryIfEnabled(
                snap.display.naturalWidth,
                snap.display.naturalHeight,
                snap.display.rotation,
            )
        }

        // 2. Enforce captured-content visibility gating (API 34+ onCapturedContentVisibilityChanged).
        if (plan.pauseForHiddenContent) {
            val locked: Boolean
            synchronized(qosLock) {
                capturedContentVisible = false
                locked = screenLocked
            }
            mediaController?.onHiddenOrPaused()
            hwEnc.pauseVideoOutput()
            latestStatus.updateAndGet { cur ->
                if (!cur.active) cur else cur.copy(
                    statusText = if (locked) {
                        "Paused (Screen locked · 0 bps)"
                    } else {
                        "Paused (Captured app hidden · 0 bps)"
                    },
                    phase = if (locked) CastPhase.SCREEN_LOCKED else CastPhase.APP_HIDDEN,
                    touchEnabled = false,
                    touchPolicy = snap.touchPolicy,
                )
            }.also { publishStatus(it) }
            return
        }
        if (plan.resumeFromHiddenContent) {
            synchronized(qosLock) {
                capturedContentVisible = true
            }
        }

        val targetBitrateKbps = synchronized(qosLock) { activeBitrateKbps }
        val encW = snap.encodedSize.width
        val encH = snap.encodedSize.height
        val encFps = snap.encodedFps

        // 3. Reuse existing MediaProjection & VirtualDisplay; detach surface BEFORE restarting codec.
        if (plan.reconfigureEncoder) {
            try {
                vd.surface = null
            } catch (_: Exception) {
            }

            val newSurface = try {
                hwEnc.start(encW, encH, encFps, targetBitrateKbps)
            } catch (e: Exception) {
                requestStop("Encoder reconfigure failed: ${e.message ?: e.javaClass.simpleName}")
                return
            }

            try {
                if (plan.resizeVirtualDisplay) {
                    vd.resize(encW, encH, snap.display.densityDpi)
                }
                vd.surface = newSurface
            } catch (e: Exception) {
                requestStop("VirtualDisplay resize failed: ${e.message ?: e.javaClass.simpleName}")
                return
            }
        } else if (plan.resizeVirtualDisplay) {
            try {
                vd.resize(encW, encH, snap.display.densityDpi)
            } catch (e: Exception) {
                requestStop("VirtualDisplay resize failed: ${e.message ?: e.javaClass.simpleName}")
                return
            }
        }

        // 4. Advertise geometry & touch policy to Hub AFTER encoder/VirtualDisplay rebuild succeeded.
        if (plan.updateControlGeometry) {
            controlClient?.updateGeometry(
                newEncodedSize = snap.encodedSize,
                newViewport = snap.viewport,
                touchInputAllowed = snap.touchPolicy.allowsTouchInjection,
            )
        }
        // Restore full-display touch only after encoder/VD rebuild and geometry update succeeded.
        currentTouchPolicy = snap.touchPolicy

        // 5. Resume with fresh IDR if visible & unlocked, or schedule follow-up if QoS changed mid-rebuild.
        val resumeQoS: VisibleQoSState?
        val locked: Boolean
        val contentVisible: Boolean
        val needsFollowUpReconfigure: Boolean
        synchronized(qosLock) {
            resumeQoS = desiredVisibleQoS
            locked = screenLocked
            contentVisible = capturedContentVisible
            needsFollowUpReconfigure = !locked && contentVisible && resumeQoS != null &&
                HardwareVideoEncoder.needsEncoderReconfigure(
                    encodedWidth = hwEnc.encodedWidth(),
                    encodedHeight = hwEnc.encodedHeight(),
                    encodedFps = hwEnc.encodedFps(),
                    logicalWidth = snap.captureWidth,
                    logicalHeight = snap.captureHeight,
                    maxWidth = resumeQoS.maxWidth,
                    targetFps = resumeQoS.targetFps,
                )
        }
        if (needsFollowUpReconfigure) {
            captureExecutor.execute {
                if (sessionGen.get() == gen && !stopping.get()) {
                    reconfigureQoSLocked(gen, dm)
                }
            }
        } else if (!locked && contentVisible && resumeQoS != null) {
            val wantIdr = plan.requestImmediateIdr || hwEnc.isPaused()
            mediaController?.onVisibleResume(requestIdr = wantIdr)
            if (hwEnc.isPaused() || plan.reconfigureEncoder || plan.resumeFromHiddenContent) {
                hwEnc.resumeAndApplyQoS(
                    maxBitrateKbps = resumeQoS.maxBitrateKbps,
                    requestImmediateIdr = wantIdr,
                )
            } else if (wantIdr) {
                hwEnc.requestImmediateIdr()
            }
            if (screenLocked || !capturedContentVisible) {
                mediaController?.onHiddenOrPaused()
                hwEnc.pauseVideoOutput()
            }
        }

        val updatedStatusText = when {
            locked -> "Paused (Screen locked · 0 bps)"
            !contentVisible -> "Paused (Captured app hidden · 0 bps)"
            resumeQoS != null ->
                "Streaming (${resumeQoS.visibility.wireName} · ${resumeQoS.targetFps}fps · ${resumeQoS.maxBitrateKbps}kbps)"
            else -> null
        }
        val updatedPhase = when {
            locked -> CastPhase.SCREEN_LOCKED
            !contentVisible -> CastPhase.APP_HIDDEN
            else -> null
        }
        latestStatus.updateAndGet { cur ->
            cur.copy(
                statusText = updatedStatusText ?: cur.statusText,
                phase = updatedPhase ?: if (resumeQoS != null) liveOrPendingPhase(cur.phase) else cur.phase,
                width = encW,
                height = encH,
                rotationDegrees = snap.display.rotation.degrees,
                touchEnabled = LumeAccessibilityService.isEnabled() && snap.touchPolicy.allowsTouchInjection,
                touchPolicy = snap.touchPolicy,
            )
        }.also { publishStatus(it) }
    }

    private fun maybeResumeVideoOutput(hwEnc: HardwareVideoEncoder) {
        val resumeQoS: VisibleQoSState?
        val locked: Boolean
        val contentVisible: Boolean
        synchronized(qosLock) {
            resumeQoS = desiredVisibleQoS
            locked = screenLocked
            contentVisible = capturedContentVisible
        }
        if (!locked && contentVisible && resumeQoS != null && hwEnc.isPaused()) {
            mediaController?.onVisibleResume(requestIdr = true)
            hwEnc.resumeAndApplyQoS(
                maxBitrateKbps = resumeQoS.maxBitrateKbps,
                requestImmediateIdr = true,
            )
            if (screenLocked || !capturedContentVisible) {
                mediaController?.onHiddenOrPaused()
                hwEnc.pauseVideoOutput()
            }
        }
    }

    /** Casting is only shown once video reaches the box; until then keep the connecting state. */
    private fun liveOrPendingPhase(current: CastPhase): CastPhase = when {
        mediaController?.isTunnelOpen() == true -> CastPhase.STREAMING
        current == CastPhase.SCREEN_LOCKED || current == CastPhase.APP_HIDDEN ||
            current == CastPhase.OUT_OF_VIEW || current == CastPhase.STREAMING -> CastPhase.OPENING_MEDIA
        else -> current
    }

    private fun requestStop(reason: String, phase: CastPhase = CastPhase.FAILED) {
        sessionGen.incrementAndGet()
        captureExecutor.execute {
            teardownActiveSession(reason, stopService = true, phase = phase)
        }
    }

    private fun finishWithError(reason: String, phase: CastPhase = CastPhase.FAILED) {
        publishStatus(CastRuntimeStatus(active = false, statusText = reason, phase = phase))
        stopForeground(STOP_FOREGROUND_REMOVE)
        stopSelf()
    }

    private fun teardownActiveSession(reason: String, stopService: Boolean, phase: CastPhase = CastPhase.FAILED) {
        synchronized(sessionLock) {
            stopping.set(true)
            synchronized(qosLock) {
                desiredVisibleQoS = null
                currentVisibility = TileVisibility.HIDDEN
                screenLocked = false
                capturedContentVisible = true
            }
            currentTouchPolicy = TouchInputPolicy.FULL_DISPLAY
            geometryCoordinator = null

            LumeAccessibilityService.cancelIfEnabled()

            displayListener?.let { listener ->
                try {
                    displayManager?.unregisterDisplayListener(listener)
                } catch (_: Exception) {
                }
            }
            displayListener = null

            screenStateReceiver?.let { receiver ->
                try {
                    unregisterReceiver(receiver)
                } catch (_: Exception) {
                }
            }
            screenStateReceiver = null

            // 1. Close control client (emits & dispatches CANCEL before releasing native state).
            val ctl = controlClient
            controlClient = null
            try {
                ctl?.close()
            } catch (_: Exception) {
            }
            val ctlThread = controlThread
            controlThread = null
            ctlThread?.interrupt()
            try {
                ctlThread?.join(500L)
            } catch (_: InterruptedException) {
                Thread.currentThread().interrupt()
            }

            // 2. Close media controller & LAU1 transport first so any in-flight write or backoff unblocks immediately.
            val mediaCtrl = mediaController
            mediaController = null
            try {
                mediaCtrl?.close()
            } catch (_: Exception) {
            }
            val sender = lau1Sender
            lau1Sender = null
            try {
                sender?.close()
            } catch (_: Exception) {
            }

            // 3. Release VirtualDisplay BEFORE releasing the encoder's Surface.
            val vd = virtualDisplay
            virtualDisplay = null
            try {
                vd?.surface = null
                vd?.release()
            } catch (_: Exception) {
            }

            val enc = encoder
            encoder = null
            try {
                enc?.close()
            } catch (_: Exception) {
            }

            val proj = mediaProjection
            mediaProjection = null
            val projCb = projectionCallback
            projectionCallback = null
            if (proj != null && projCb != null) {
                try {
                    proj.unregisterCallback(projCb)
                } catch (_: Exception) {
                }
            }
            try {
                proj?.stop()
            } catch (_: Exception) {
            }

            if (stopService) {
                publishStatus(
                    CastRuntimeStatus(
                        active = false,
                        statusText = reason,
                        phase = phase,
                        visibility = TileVisibility.HIDDEN,
                        codec = activeCodec,
                        touchEnabled = LumeAccessibilityService.isEnabled(),
                    ),
                )
                stopForeground(STOP_FOREGROUND_REMOVE)
                stopSelf()
            }
        }
    }

    /** Updates AU/IDR telemetry atomically without ever overwriting visibility state. */
    private fun refreshMetricsOnly(sender: Lau1TransportSender) {
        val aus = sender.ausSent()
        val idrs = encoder?.emittedIdrCount() ?: 0L
        val updated = latestStatus.updateAndGet { cur ->
            if (cur.ausSent == aus && cur.idrCount == idrs) cur
            else cur.copy(ausSent = aus, idrCount = idrs)
        }
        statusListener.get()?.invoke(updated)
    }

    private fun ensureNotificationChannel() {
        val nm = getSystemService(Context.NOTIFICATION_SERVICE) as NotificationManager
        if (nm.getNotificationChannel(CHANNEL_ID) == null) {
            nm.createNotificationChannel(
                NotificationChannel(
                    CHANNEL_ID,
                    getString(R.string.cast_notification_channel),
                    NotificationManager.IMPORTANCE_LOW,
                ),
            )
        }
    }

    private fun readDefaultDisplayMetrics(dm: DisplayManager): DisplayGeometry {
        val display = dm.getDisplay(Display.DEFAULT_DISPLAY)
        val metrics = DisplayMetrics()
        if (display != null) {
            @Suppress("DEPRECATION")
            display.getRealMetrics(metrics)
            val rot = MobileRotation.fromSurfaceRotation(display.rotation)
            return DisplayGeometry.fromLogical(
                logicalWidth = metrics.widthPixels,
                logicalHeight = metrics.heightPixels,
                densityDpi = metrics.densityDpi,
                rotation = rot,
            )
        }
        val res = resources.displayMetrics
        return DisplayGeometry.fromLogical(
            logicalWidth = res.widthPixels,
            logicalHeight = res.heightPixels,
            densityDpi = res.densityDpi,
            rotation = MobileRotation.DEG_0,
        )
    }

    companion object {
        const val ACTION_START = "org.lumeworkspace.cast.action.START_CAST"
        const val ACTION_STOP = "org.lumeworkspace.cast.action.STOP_CAST"
        const val EXTRA_RESULT_CODE = "result_code"
        const val EXTRA_RESULT_DATA = "result_data"
        const val EXTRA_CODEC = "video_codec"

        private const val CHANNEL_ID = "lumecast_media_projection"
        private const val NOTIFICATION_ID = 7701

        private val latestStatus = AtomicReference(CastRuntimeStatus())
        private val statusListener = AtomicReference<((CastRuntimeStatus) -> Unit)?>(null)

        fun currentStatus(): CastRuntimeStatus = latestStatus.get()

        fun setStatusListener(listener: ((CastRuntimeStatus) -> Unit)?) {
            statusListener.set(listener)
            listener?.invoke(latestStatus.get())
        }

        private fun publishStatus(status: CastRuntimeStatus) {
            latestStatus.set(status)
            statusListener.get()?.invoke(status)
        }
    }
}
