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
import android.os.Handler
import android.os.IBinder
import android.os.Looper
import android.util.DisplayMetrics
import android.view.Display
import org.lumeworkspace.cast.MainActivity
import org.lumeworkspace.cast.MobileRotation
import org.lumeworkspace.cast.MobileTouchEvent
import org.lumeworkspace.cast.MobileViewport
import org.lumeworkspace.cast.input.LumeAccessibilityService
import org.lumeworkspace.cast.net.AndroidKeyStoreEnvelope
import org.lumeworkspace.cast.net.ClipboardGuard
import org.lumeworkspace.cast.net.PairedHubRecord
import org.lumeworkspace.cast.net.PairedHubStore
import org.lumeworkspace.cast.net.TileControlCallbacks
import org.lumeworkspace.cast.net.TileControlClient
import org.lumeworkspace.cast.net.TileSize
import org.lumeworkspace.cast.net.TileVisibility
import java.io.File
import java.io.IOException
import java.util.concurrent.Executors
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicLong
import java.util.concurrent.atomic.AtomicReference

data class CastRuntimeStatus(
    val active: Boolean = false,
    val statusText: String = "Idle",
    val visibility: TileVisibility = TileVisibility.HIDDEN,
    val codec: VideoCodec = VideoCodec.H264,
    val width: Int = 0,
    val height: Int = 0,
    val rotationDegrees: Int = 0,
    val touchEnabled: Boolean = false,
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
    private val consecutiveMediaErrors = AtomicInteger(0)
    private val mainHandler = Handler(Looper.getMainLooper())
    private val captureExecutor = Executors.newSingleThreadExecutor { r ->
        Thread(r, "lume-capture-worker").apply { isDaemon = true }
    }

    @Volatile
    private var mediaProjection: MediaProjection? = null

    @Volatile
    private var virtualDisplay: VirtualDisplay? = null

    @Volatile
    private var encoder: HardwareVideoEncoder? = null

    @Volatile
    private var lau1Sender: Lau1TransportSender? = null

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
    private var lastDisplayGeom: DisplayGeometry? = null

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
                requestStop("Stopped by user")
                return START_NOT_STICKY
            }
            ACTION_START -> {
                val resultCode = intent.getIntExtra(EXTRA_RESULT_CODE, Activity.RESULT_CANCELED)
                val resultData = intent.getParcelableExtra(EXTRA_RESULT_DATA, Intent::class.java)
                val codecName = intent.getStringExtra(EXTRA_CODEC) ?: VideoCodec.H264.name
                val codec = runCatching { VideoCodec.valueOf(codecName) }.getOrDefault(VideoCodec.H264)
                if (resultCode != Activity.RESULT_OK || resultData == null) {
                    publishStatus(CastRuntimeStatus(active = false, statusText = "Screen capture permission denied"))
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
            .setContentTitle("LumeCast Active")
            .setContentText("Casting screen over pinned TLS 1.3")
            .setSmallIcon(android.R.drawable.presence_video_online)
            .setOngoing(true)
            .setContentIntent(openPending)
            .addAction(Notification.Action.Builder(null, "Stop", stopPending).build())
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
            desiredVisibleQoS = null
            currentVisibility = TileVisibility.HIDDEN
            activeCodec = codec
            activeFps = HardwareVideoEncoder.DEFAULT_FPS
            activeBitrateKbps = HardwareVideoEncoder.DEFAULT_BITRATE_KBPS
            activeMaxWidth = 0
            consecutiveMediaErrors.set(0)
        }

        val store = PairedHubStore(File(filesDir, "lume_cast"), AndroidKeyStoreEnvelope())
        val hub: PairedHubRecord = try {
            store.loadPairedHub()
        } catch (_: Exception) {
            finishWithError("Paired Hub store error")
            return
        } ?: run {
            finishWithError("Pair with a Hub before casting")
            return
        }
        val identity = try {
            store.loadOrCreateIdentity()
        } catch (_: Exception) {
            finishWithError("Ed25519 identity unavailable on this device")
            return
        }

        val mpm = getSystemService(Context.MEDIA_PROJECTION_SERVICE) as MediaProjectionManager
        val projection = mpm.getMediaProjection(resultCode, resultData)
        if (projection == null) {
            finishWithError("Failed to acquire MediaProjection")
            return
        }
        mediaProjection = projection
        projection.registerCallback(
            object : MediaProjection.Callback() {
                override fun onStop() {
                    if (sessionGen.get() == gen) {
                        requestStop("MediaProjection permission revoked")
                    }
                }
            },
            mainHandler,
        )

        val dm = getSystemService(Context.DISPLAY_SERVICE) as DisplayManager
        displayManager = dm
        val geom = readDefaultDisplayMetrics(dm)
        lastDisplayGeom = geom
        LumeAccessibilityService.updateDisplayGeometryIfEnabled(
            geom.naturalWidth,
            geom.naturalHeight,
            geom.rotation,
        )

        val (encWidth, encHeight) = HardwareVideoEncoder.computeScaledDimensions(
            geom.logicalWidth,
            geom.logicalHeight,
            activeMaxWidth,
        )

        val sender = Lau1TransportSender(
            host = hub.mediaHost,
            port = hub.mediaPort,
            transport = hub.mediaTransport,
            tileId = hub.tileId,
            onKeyRequest = { encoder?.requestImmediateIdr() },
        )
        lau1Sender = sender

        val hwEncoder = HardwareVideoEncoder(
            codec = codec,
            onEncodedAccessUnit = { auBytes, isKey, captureTsUs ->
                handleEncodedAu(gen, sender, codec, auBytes, isKey, captureTsUs)
            },
            onEncoderError = {
                if (sessionGen.get() == gen) {
                    requestStop("Hardware encoder stopped")
                }
            },
        )
        encoder = hwEncoder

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

        val initialViewport = MobileViewport(geom.naturalWidth, geom.naturalHeight, geom.rotation)
        val initialSize = TileSize(encWidth, encHeight)

        val client = TileControlClient(
            hub = hub,
            identity = identity,
            initialEncodedSize = initialSize,
            initialViewport = initialViewport,
            callbacks = object : TileControlCallbacks {
                override fun onAttached(tileId: Long) {
                    publishStatus(
                        CastRuntimeStatus(
                            active = true,
                            statusText = "Connected (Tile #$tileId · Hidden/Paused)",
                            visibility = TileVisibility.HIDDEN,
                            codec = activeCodec,
                            width = hwEncoder.encodedWidth(),
                            height = hwEncoder.encodedHeight(),
                            rotationDegrees = lastDisplayGeom?.rotation?.degrees ?: 0,
                            touchEnabled = LumeAccessibilityService.isEnabled(),
                        ),
                    )
                }

                override fun onPauseVideoEncoder(): Boolean {
                    synchronized(qosLock) {
                        desiredVisibleQoS = null
                        currentVisibility = TileVisibility.HIDDEN
                    }
                    hwEncoder.pauseVideoOutput()
                    latestStatus.updateAndGet { cur ->
                        cur.copy(
                            active = true,
                            statusText = "Paused (Hidden · 0 bps)",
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
                    val needsReconfigure: Boolean
                    synchronized(qosLock) {
                        desiredVisibleQoS = VisibleQoSState(visibility, safeFps, maxWidth, maxBitrateKbps)
                        currentVisibility = visibility
                        activeFps = safeFps
                        activeBitrateKbps = maxBitrateKbps
                        activeMaxWidth = maxWidth
                        locked = screenLocked
                        needsReconfigure = needsEncoderReconfigure(hwEncoder, maxWidth, safeFps)
                    }

                    if (locked) {
                        // Strict lock-screen privacy gate: refuse to resume video while screen is locked.
                        hwEncoder.pauseVideoOutput()
                        latestStatus.updateAndGet { cur ->
                            cur.copy(
                                active = true,
                                statusText = "Paused (Screen locked · 0 bps)",
                                visibility = visibility,
                            )
                        }.also { publishStatus(it) }
                        return true
                    }

                    if (needsReconfigure) {
                        captureExecutor.execute {
                            if (sessionGen.get() == gen && !stopping.get()) {
                                reconfigureCaptureLocked(gen, dm, forceReconfigure = true)
                            }
                        }
                    } else {
                        hwEncoder.resumeAndApplyQoS(maxBitrateKbps, requestImmediateIdr)
                        if (screenLocked) {
                            hwEncoder.pauseVideoOutput()
                        }
                    }

                    latestStatus.updateAndGet { cur ->
                        cur.copy(
                            active = true,
                            statusText = "Streaming (${visibility.wireName} · ${safeFps}fps · ${maxBitrateKbps}kbps)",
                            visibility = visibility,
                            touchEnabled = LumeAccessibilityService.isEnabled(),
                            ausSent = sender.ausSent(),
                            idrCount = hwEncoder.emittedIdrCount(),
                        )
                    }.also { publishStatus(it) }
                    return true
                }

                override fun onTouchEvent(event: MobileTouchEvent): Boolean {
                    LumeAccessibilityService.dispatchOrViewOnly(event)
                    return true
                }

                override fun onClipboardSet(text: String, sensitive: Boolean): Boolean {
                    return ClipboardGuard.applyToAndroidClipboard(applicationContext, text, sensitive)
                }

                override fun onDisconnected(reason: String) {
                    LumeAccessibilityService.cancelIfEnabled()
                    hwEncoder.pauseVideoOutput()
                    if (sessionGen.get() == gen && !stopping.get()) {
                        requestStop("Disconnected: $reason")
                    }
                }
            },
        )
        controlClient = client

        publishStatus(
            CastRuntimeStatus(
                active = true,
                statusText = "Connecting to ${hub.hubHost}:${hub.hubPort} over TLS 1.3...",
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
                try {
                    sender.open()
                } catch (_: Exception) {
                    // Control session still attaches; handleEncodedAu performs bounded media reconnect when visible.
                }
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
        codec: VideoCodec,
        auBytes: ByteArray,
        isKey: Boolean,
        captureTsUs: Long,
    ) {
        if (sessionGen.get() != gen || stopping.get() || screenLocked) return
        try {
            sender.sendAccessUnit(codec, isKey, captureTsUs, auBytes)
            consecutiveMediaErrors.set(0)
            refreshMetricsOnly(sender)
        } catch (_: IOException) {
            val errCount = consecutiveMediaErrors.incrementAndGet()
            if (errCount > MAX_MEDIA_RECONNECT_ATTEMPTS) {
                requestStop("Media transport lost after $MAX_MEDIA_RECONNECT_ATTEMPTS errors")
                return
            }
            try {
                sender.reconnect()
                encoder?.requestImmediateIdr()
            } catch (_: IOException) {
                if (errCount >= MAX_MEDIA_RECONNECT_ATTEMPTS) {
                    requestStop("Media transport reconnect failed")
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
                        reconfigureCaptureLocked(gen, dm, forceReconfigure = false)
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
        encoder?.pauseVideoOutput()
        controlClient?.notifyLocalFocusLoss()
        LumeAccessibilityService.cancelIfEnabled()
        latestStatus.updateAndGet { cur ->
            if (!cur.active) cur else cur.copy(statusText = "Paused (Screen locked · 0 bps)")
        }.also { publishStatus(it) }
    }

    private fun handleScreenUnlocked(gen: Long, dm: DisplayManager) {
        val resumeQoS: VisibleQoSState?
        val hwEnc = encoder
        val needsReconfigure: Boolean
        synchronized(qosLock) {
            screenLocked = false
            resumeQoS = desiredVisibleQoS
            needsReconfigure = resumeQoS != null && hwEnc != null &&
                needsEncoderReconfigure(hwEnc, resumeQoS.maxWidth, resumeQoS.targetFps)
        }
        if (resumeQoS != null && !stopping.get()) {
            if (needsReconfigure) {
                captureExecutor.execute {
                    if (sessionGen.get() == gen && !stopping.get()) {
                        reconfigureCaptureLocked(gen, dm, forceReconfigure = true)
                    }
                }
            } else {
                hwEnc?.resumeAndApplyQoS(
                    maxBitrateKbps = resumeQoS.maxBitrateKbps,
                    requestImmediateIdr = true,
                )
                if (screenLocked) {
                    hwEnc?.pauseVideoOutput()
                }
            }
            latestStatus.updateAndGet { cur ->
                if (!cur.active) cur else cur.copy(
                    statusText = "Streaming (${resumeQoS.visibility.wireName} · ${resumeQoS.targetFps}fps · ${resumeQoS.maxBitrateKbps}kbps)",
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
        val g = lastDisplayGeom
        if (g == null) {
            return HardwareVideoEncoder.clampFps(targetFps) != hwEnc.encodedFps()
        }
        return HardwareVideoEncoder.needsEncoderReconfigure(
            encodedWidth = hwEnc.encodedWidth(),
            encodedHeight = hwEnc.encodedHeight(),
            encodedFps = hwEnc.encodedFps(),
            logicalWidth = g.logicalWidth,
            logicalHeight = g.logicalHeight,
            maxWidth = maxWidth,
            targetFps = targetFps,
        )
    }

    /**
     * Runs strictly on [captureExecutor] (never the main thread).
     * Detaches VirtualDisplay.surface BEFORE releasing the old encoder Surface and only reports
     * new geometry to [TileControlClient] if encoder restart succeeded.
     */
    private fun reconfigureCaptureLocked(gen: Long, dm: DisplayManager, forceReconfigure: Boolean) {
        synchronized(sessionLock) {
            if (sessionGen.get() != gen || stopping.get()) return
            val geom = readDefaultDisplayMetrics(dm)
            val prev = lastDisplayGeom
            val geomChanged = prev == null ||
                geom.logicalWidth != prev.logicalWidth ||
                geom.logicalHeight != prev.logicalHeight ||
                geom.rotation != prev.rotation

            val hwEnc = encoder ?: return
            val vd = virtualDisplay ?: return

            val targetMaxWidth: Int
            val targetFps: Int
            val targetBitrateKbps: Int
            val initialResumeQoS: VisibleQoSState?
            val initialLocked: Boolean
            synchronized(qosLock) {
                targetMaxWidth = activeMaxWidth
                targetFps = HardwareVideoEncoder.clampFps(activeFps)
                targetBitrateKbps = activeBitrateKbps
                initialResumeQoS = desiredVisibleQoS
                initialLocked = screenLocked
            }

            val (encW, encH) = HardwareVideoEncoder.computeScaledDimensions(
                geom.logicalWidth,
                geom.logicalHeight,
                targetMaxWidth,
            )
            val encSizeChanged = encW != hwEnc.encodedWidth() || encH != hwEnc.encodedHeight()
            val encFpsChanged = targetFps != hwEnc.encodedFps()
            if (!geomChanged && !(forceReconfigure && (encSizeChanged || encFpsChanged))) {
                if (forceReconfigure && !initialLocked && initialResumeQoS != null && hwEnc.isPaused()) {
                    hwEnc.resumeAndApplyQoS(
                        maxBitrateKbps = initialResumeQoS.maxBitrateKbps,
                        requestImmediateIdr = true,
                    )
                    if (screenLocked) {
                        hwEnc.pauseVideoOutput()
                    }
                }
                return
            }

            lastDisplayGeom = geom
            if (geomChanged) {
                LumeAccessibilityService.updateDisplayGeometryIfEnabled(
                    geom.naturalWidth,
                    geom.naturalHeight,
                    geom.rotation,
                )
            }

            // 1. Detach VirtualDisplay producer BEFORE stopping/releasing old encoder Surface.
            try {
                vd.surface = null
            } catch (_: Exception) {
            }

            // 2. Restart hardware encoder with new dimensions and pre-encode KEY_MAX_FPS_TO_ENCODER.
            val newSurface = try {
                hwEnc.start(encW, encH, targetFps, targetBitrateKbps)
            } catch (e: Exception) {
                requestStop("Encoder reconfigure failed: ${e.message ?: e.javaClass.simpleName}")
                return
            }

            // 3. Re-attach VirtualDisplay and resume with immediate IDR if visible and unlocked.
            try {
                if (geomChanged || encSizeChanged) {
                    vd.resize(encW, encH, geom.densityDpi)
                }
                vd.surface = newSurface
            } catch (e: Exception) {
                requestStop("VirtualDisplay resize failed: ${e.message ?: e.javaClass.simpleName}")
                return
            }

            val resumeQoS: VisibleQoSState?
            val locked: Boolean
            val needsFollowUpReconfigure: Boolean
            synchronized(qosLock) {
                resumeQoS = desiredVisibleQoS
                locked = screenLocked
                needsFollowUpReconfigure = !locked && resumeQoS != null &&
                    HardwareVideoEncoder.needsEncoderReconfigure(
                        encodedWidth = encW,
                        encodedHeight = encH,
                        encodedFps = targetFps,
                        logicalWidth = geom.logicalWidth,
                        logicalHeight = geom.logicalHeight,
                        maxWidth = resumeQoS.maxWidth,
                        targetFps = resumeQoS.targetFps,
                    )
            }
            if (needsFollowUpReconfigure) {
                captureExecutor.execute {
                    if (sessionGen.get() == gen && !stopping.get()) {
                        reconfigureCaptureLocked(gen, dm, forceReconfigure = true)
                    }
                }
            } else if (!locked && resumeQoS != null) {
                hwEnc.resumeAndApplyQoS(
                    maxBitrateKbps = resumeQoS.maxBitrateKbps,
                    requestImmediateIdr = true,
                )
                if (screenLocked) {
                    hwEnc.pauseVideoOutput()
                }
            }

            // 4. Only advertise geometry to Hub AFTER encoder/VirtualDisplay rebuild succeeded.
            if (geomChanged || encSizeChanged) {
                controlClient?.updateGeometry(
                    newEncodedSize = TileSize(encW, encH),
                    newViewport = MobileViewport(geom.naturalWidth, geom.naturalHeight, geom.rotation),
                )
            }
            latestStatus.updateAndGet { cur ->
                cur.copy(width = encW, height = encH, rotationDegrees = geom.rotation.degrees)
            }.also { publishStatus(it) }
        }
    }

    private fun requestStop(reason: String) {
        sessionGen.incrementAndGet()
        captureExecutor.execute {
            teardownActiveSession(reason, stopService = true)
        }
    }

    private fun finishWithError(reason: String) {
        publishStatus(CastRuntimeStatus(active = false, statusText = reason))
        stopForeground(STOP_FOREGROUND_REMOVE)
        stopSelf()
    }

    private fun teardownActiveSession(reason: String, stopService: Boolean) {
        synchronized(sessionLock) {
            stopping.set(true)
            synchronized(qosLock) {
                desiredVisibleQoS = null
                currentVisibility = TileVisibility.HIDDEN
                screenLocked = false
            }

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

            // 2. Abort LAU1 transport first so any in-flight write in drainLoop unblocks immediately.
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
            try {
                proj?.stop()
            } catch (_: Exception) {
            }

            if (stopService) {
                publishStatus(
                    CastRuntimeStatus(
                        active = false,
                        statusText = reason,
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
                    "LumeCast Screen Capture",
                    NotificationManager.IMPORTANCE_LOW,
                ),
            )
        }
    }

    private data class DisplayGeometry(
        val logicalWidth: Int,
        val logicalHeight: Int,
        val naturalWidth: Int,
        val naturalHeight: Int,
        val densityDpi: Int,
        val rotation: MobileRotation,
    )

    private fun readDefaultDisplayMetrics(dm: DisplayManager): DisplayGeometry {
        val display = dm.getDisplay(Display.DEFAULT_DISPLAY)
        val metrics = DisplayMetrics()
        if (display != null) {
            @Suppress("DEPRECATION")
            display.getRealMetrics(metrics)
            val rot = MobileRotation.fromSurfaceRotation(display.rotation)
            val logicalW = metrics.widthPixels.coerceAtLeast(320)
            val logicalH = metrics.heightPixels.coerceAtLeast(320)
            val (natW, natH) = when (rot) {
                MobileRotation.DEG_0, MobileRotation.DEG_180 -> logicalW to logicalH
                MobileRotation.DEG_90, MobileRotation.DEG_270 -> logicalH to logicalW
            }
            return DisplayGeometry(
                logicalWidth = logicalW,
                logicalHeight = logicalH,
                naturalWidth = natW,
                naturalHeight = natH,
                densityDpi = metrics.densityDpi.coerceAtLeast(160),
                rotation = rot,
            )
        }
        val res = resources.displayMetrics
        val w = res.widthPixels.coerceAtLeast(320)
        val h = res.heightPixels.coerceAtLeast(320)
        return DisplayGeometry(
            logicalWidth = w,
            logicalHeight = h,
            naturalWidth = w,
            naturalHeight = h,
            densityDpi = res.densityDpi.coerceAtLeast(160),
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
        private const val MAX_MEDIA_RECONNECT_ATTEMPTS = 3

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
