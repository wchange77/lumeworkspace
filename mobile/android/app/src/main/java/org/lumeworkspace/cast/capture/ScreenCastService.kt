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
import java.util.concurrent.atomic.AtomicBoolean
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
 * Cleans up immediately on MediaProjection revocation, screen-off, focus loss, or user stop.
 */
class ScreenCastService : Service() {

    private val stopping = AtomicBoolean(false)
    private val mainHandler = Handler(Looper.getMainLooper())

    private var mediaProjection: MediaProjection? = null
    private var virtualDisplay: VirtualDisplay? = null
    private var encoder: HardwareVideoEncoder? = null
    private var lau1Sender: Lau1TransportSender? = null
    private var controlClient: TileControlClient? = null
    private var controlThread: Thread? = null
    private var displayManager: DisplayManager? = null
    private var displayListener: DisplayManager.DisplayListener? = null
    private var screenOffReceiver: BroadcastReceiver? = null

    private var activeCodec: VideoCodec = VideoCodec.H264
    private var activeFps: Int = HardwareVideoEncoder.DEFAULT_FPS
    private var activeBitrateKbps: Int = HardwareVideoEncoder.DEFAULT_BITRATE_KBPS
    private var activeMaxWidth: Int = 0
    private var lastRotation: MobileRotation = MobileRotation.DEG_0
    private var lastDisplayWidth: Int = 0
    private var lastDisplayHeight: Int = 0

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        when (intent?.action) {
            ACTION_STOP -> {
                stopCast("Stopped by user")
                return START_NOT_STICKY
            }
            ACTION_START -> {
                val resultCode = intent.getIntExtra(EXTRA_RESULT_CODE, Activity.RESULT_CANCELED)
                val resultData = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
                    intent.getParcelableExtra(EXTRA_RESULT_DATA, Intent::class.java)
                } else {
                    @Suppress("DEPRECATION")
                    intent.getParcelableExtra(EXTRA_RESULT_DATA)
                }
                val codecName = intent.getStringExtra(EXTRA_CODEC) ?: VideoCodec.H264.name
                val codec = runCatching { VideoCodec.valueOf(codecName) }.getOrDefault(VideoCodec.H264)
                if (resultCode != Activity.RESULT_OK || resultData == null) {
                    publishStatus(CastRuntimeStatus(active = false, statusText = "Screen capture permission denied"))
                    stopSelf()
                    return START_NOT_STICKY
                }
                startForegroundMediaProjection()
                startCastSession(resultCode, resultData, codec)
                return START_NOT_STICKY
            }
            else -> {
                stopSelf()
                return START_NOT_STICKY
            }
        }
    }

    override fun onDestroy() {
        stopCast("Service destroyed")
        super.onDestroy()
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
            .addAction(
                Notification.Action.Builder(null, "Stop", stopPending).build(),
            )
            .build()

        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            startForeground(
                NOTIFICATION_ID,
                notification,
                ServiceInfo.FOREGROUND_SERVICE_TYPE_MEDIA_PROJECTION,
            )
        } else {
            startForeground(NOTIFICATION_ID, notification)
        }
    }

    private fun startCastSession(resultCode: Int, resultData: Intent, codec: VideoCodec) {
        stopping.set(false)
        activeCodec = codec

        val store = PairedHubStore(File(filesDir, "lume_cast"), AndroidKeyStoreEnvelope())
        val hub: PairedHubRecord = try {
            store.loadPairedHub()
        } catch (e: Exception) {
            publishStatus(CastRuntimeStatus(active = false, statusText = "Paired Hub store error"))
            stopSelf()
            return
        } ?: run {
            publishStatus(CastRuntimeStatus(active = false, statusText = "Pair with a Hub before casting"))
            stopSelf()
            return
        }
        val identity = try {
            store.loadOrCreateIdentity()
        } catch (e: Exception) {
            publishStatus(CastRuntimeStatus(active = false, statusText = "Ed25519 identity unavailable on this device"))
            stopSelf()
            return
        }

        val mpm = getSystemService(Context.MEDIA_PROJECTION_SERVICE) as MediaProjectionManager
        val projection = mpm.getMediaProjection(resultCode, resultData)
        if (projection == null) {
            publishStatus(CastRuntimeStatus(active = false, statusText = "Failed to acquire MediaProjection"))
            stopSelf()
            return
        }
        mediaProjection = projection
        projection.registerCallback(
            object : MediaProjection.Callback() {
                override fun onStop() {
                    stopCast("MediaProjection permission revoked")
                }
            },
            mainHandler,
        )

        val dm = getSystemService(Context.DISPLAY_SERVICE) as DisplayManager
        displayManager = dm
        val geom = readDefaultDisplayMetrics(dm)
        lastDisplayWidth = geom.logicalWidth
        lastDisplayHeight = geom.logicalHeight
        lastRotation = geom.rotation
        LumeAccessibilityService.updateDisplayGeometryIfEnabled(
            geom.naturalWidth,
            geom.naturalHeight,
            geom.rotation,
        )

        val encWidth = HardwareVideoEncoder.alignDimension(geom.logicalWidth)
        val encHeight = HardwareVideoEncoder.alignDimension(geom.logicalHeight)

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
                try {
                    sender.sendAccessUnit(codec, isKey, captureTsUs, auBytes)
                    refreshMetrics(TileVisibility.FOCUS)
                } catch (_: Exception) {
                }
            },
            onEncoderError = {
                stopCast("Hardware encoder stopped")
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
            stopCast("Unable to start hardware capture: ${e.message ?: "encoder error"}")
            return
        }

        registerDisplayAndScreenObservers(dm)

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
                            width = encWidth,
                            height = encHeight,
                            rotationDegrees = lastRotation.degrees,
                            touchEnabled = LumeAccessibilityService.isEnabled(),
                        ),
                    )
                }

                override fun onPauseVideoEncoder(): Boolean {
                    hwEncoder.pauseVideoOutput()
                    publishStatus(
                        latestStatus.get().copy(
                            active = true,
                            statusText = "Paused (Hidden · 0 bps)",
                            visibility = TileVisibility.HIDDEN,
                            ausSent = sender.ausSent(),
                            idrCount = hwEncoder.emittedIdrCount(),
                        ),
                    )
                    return true
                }

                override fun onConfigureAndResumeVideo(
                    visibility: TileVisibility,
                    targetFps: Int,
                    maxWidth: Int,
                    maxBitrateKbps: Int,
                    requestImmediateIdr: Boolean,
                ): Boolean {
                    activeFps = targetFps
                    activeBitrateKbps = maxBitrateKbps
                    activeMaxWidth = maxWidth
                    hwEncoder.resumeAndApplyQoS(targetFps, maxBitrateKbps, requestImmediateIdr)
                    publishStatus(
                        latestStatus.get().copy(
                            active = true,
                            statusText = "Streaming (${visibility.wireName} · ${targetFps}fps · ${maxBitrateKbps}kbps)",
                            visibility = visibility,
                            touchEnabled = LumeAccessibilityService.isEnabled(),
                            ausSent = sender.ausSent(),
                            idrCount = hwEncoder.emittedIdrCount(),
                        ),
                    )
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
                    if (!stopping.get()) {
                        stopCast("Disconnected: $reason")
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
                    // Control session can still attach and pause/resume; media socket errors surface safely.
                }
                client.runSession()
            } catch (e: Exception) {
                if (!stopping.get()) {
                    stopCast("Control error: ${e.message ?: e.javaClass.simpleName}")
                }
            }
        }, "lume-control-session").apply {
            isDaemon = true
            start()
        }
    }

    private fun registerDisplayAndScreenObservers(dm: DisplayManager) {
        val listener = object : DisplayManager.DisplayListener {
            override fun onDisplayAdded(displayId: Int) = Unit
            override fun onDisplayRemoved(displayId: Int) = Unit
            override fun onDisplayChanged(displayId: Int) {
                if (displayId != Display.DEFAULT_DISPLAY || stopping.get()) return
                handleDisplayGeometryChange(dm)
            }
        }
        displayListener = listener
        dm.registerDisplayListener(listener, mainHandler)

        val receiver = object : BroadcastReceiver() {
            override fun onReceive(context: Context?, intent: Intent?) {
                if (intent?.action == Intent.ACTION_SCREEN_OFF) {
                    encoder?.pauseVideoOutput()
                    controlClient?.notifyLocalFocusLoss()
                    LumeAccessibilityService.cancelIfEnabled()
                }
            }
        }
        screenOffReceiver = receiver
        val filter = IntentFilter(Intent.ACTION_SCREEN_OFF)
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            registerReceiver(receiver, filter, Context.RECEIVER_NOT_EXPORTED)
        } else {
            @Suppress("UnspecifiedRegisterReceiverFlag")
            registerReceiver(receiver, filter)
        }
    }

    private fun handleDisplayGeometryChange(dm: DisplayManager) {
        val geom = readDefaultDisplayMetrics(dm)
        if (geom.logicalWidth == lastDisplayWidth &&
            geom.logicalHeight == lastDisplayHeight &&
            geom.rotation == lastRotation
        ) {
            return
        }
        lastDisplayWidth = geom.logicalWidth
        lastDisplayHeight = geom.logicalHeight
        lastRotation = geom.rotation
        LumeAccessibilityService.updateDisplayGeometryIfEnabled(
            geom.naturalWidth,
            geom.naturalHeight,
            geom.rotation,
        )

        val targetW = if (activeMaxWidth > 0) minOf(geom.logicalWidth, activeMaxWidth) else geom.logicalWidth
        val scale = targetW.toDouble() / geom.logicalWidth.toDouble()
        val encW = HardwareVideoEncoder.alignDimension(targetW)
        val encH = HardwareVideoEncoder.alignDimension((geom.logicalHeight * scale).toInt())

        val hwEnc = encoder
        val vd = virtualDisplay
        if (hwEnc != null && vd != null) {
            val wasPaused = hwEnc.isPaused()
            try {
                val newSurface = hwEnc.start(encW, encH, activeFps, activeBitrateKbps)
                vd.resize(encW, encH, geom.densityDpi)
                vd.surface = newSurface
                if (!wasPaused) {
                    hwEnc.resumeAndApplyQoS(activeFps, activeBitrateKbps, requestImmediateIdr = true)
                }
            } catch (_: Exception) {
            }
        }

        controlClient?.updateGeometry(
            newEncodedSize = TileSize(encW, encH),
            newViewport = MobileViewport(geom.naturalWidth, geom.naturalHeight, geom.rotation),
        )
        publishStatus(
            latestStatus.get().copy(
                width = encW,
                height = encH,
                rotationDegrees = geom.rotation.degrees,
            ),
        )
    }

    private fun stopCast(reason: String) {
        if (!stopping.compareAndSet(false, true)) return

        LumeAccessibilityService.cancelIfEnabled()
        displayListener?.let { listener ->
            try {
                displayManager?.unregisterDisplayListener(listener)
            } catch (_: Exception) {
            }
        }
        displayListener = null

        screenOffReceiver?.let { receiver ->
            try {
                unregisterReceiver(receiver)
            } catch (_: Exception) {
            }
        }
        screenOffReceiver = null

        try {
            controlClient?.close()
        } catch (_: Exception) {
        }
        controlClient = null
        controlThread?.interrupt()
        controlThread = null

        try {
            virtualDisplay?.release()
        } catch (_: Exception) {
        }
        virtualDisplay = null

        try {
            encoder?.close()
        } catch (_: Exception) {
        }
        encoder = null

        try {
            lau1Sender?.close()
        } catch (_: Exception) {
        }
        lau1Sender = null

        try {
            mediaProjection?.stop()
        } catch (_: Exception) {
        }
        mediaProjection = null

        publishStatus(
            CastRuntimeStatus(
                active = false,
                statusText = reason,
                visibility = TileVisibility.HIDDEN,
                codec = activeCodec,
                touchEnabled = LumeAccessibilityService.isEnabled(),
            ),
        )
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.N) {
            stopForeground(STOP_FOREGROUND_REMOVE)
        } else {
            @Suppress("DEPRECATION")
            stopForeground(true)
        }
        stopSelf()
    }

    private fun refreshMetrics(fallbackVisibility: TileVisibility) {
        val current = latestStatus.get()
        val aus = lau1Sender?.ausSent() ?: current.ausSent
        val idrs = encoder?.emittedIdrCount() ?: current.idrCount
        if (aus == current.ausSent && idrs == current.idrCount) return
        publishStatus(
            current.copy(
                visibility = if (current.visibility == TileVisibility.HIDDEN) fallbackVisibility else current.visibility,
                ausSent = aus,
                idrCount = idrs,
            ),
        )
    }

    private fun ensureNotificationChannel() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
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
