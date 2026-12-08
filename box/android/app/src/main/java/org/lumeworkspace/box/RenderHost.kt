// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.box

import android.content.Context
import android.hardware.SensorManager
import android.os.Handler
import android.os.HandlerThread
import android.util.Log
import android.view.Choreographer
import android.view.Surface
import java.util.Locale
import java.util.concurrent.FutureTask
import kotlin.math.roundToLong

internal class RenderHost(
    context: Context,
    sensors: SensorManager,
    private val hub: HubSession,
    private var profile: String? = null,
    onUsbImuState: (UsbImuState) -> Unit = {},
    private val report: (RenderReport) -> Unit,
) {
    private val thread = HandlerThread("LumeBox render").apply { start() }
    private val handler = Handler(thread.looper)
    private val frames by lazy { Choreographer.getInstance() }
    private var box: LumeBox? = null
    private var retiring: LumeBox? = null
    private var closing = false
    private val retryClose = object : Runnable {
        override fun run() {
            val runtime = retiring ?: return
            if (closeOnce(runtime)) {
                retiring = null
                if (closing) thread.quitSafely() else startSurface()
            } else {
                handler.postDelayed(this, 100)
            }
        }
    }
    private var surface: Surface? = null
    @Volatile private var active = false
    private var drawing = false
    private var framePeriod = 16_666_667L
    private var vsync = 0L
    private val imuArbiter = ImuStreamArbiter()
    private val externalAlignment = ExternalHeadAlignment()
    private var pendingExternalStreamStart = false
    private var pendingSceneRecenter = false
    private var layout = LumeBox.THEATER_ARC
    private var workspaceDistanceM = DEFAULT_WORKSPACE_DISTANCE_M
    private var workspaceScale = DEFAULT_WORKSPACE_SCALE
    private var displayHFovDeg = DEFAULT_HORIZONTAL_FOV_DEG
    private var displayVFovDeg = 23.51
    private var lastRawTiles = emptyList<HubTile>()
    private var connected = emptyList<HubTile>()
    private var slotLimit = DEFAULT_SLOT_LIMIT
    private var diagnostics = false
    private var hubAttached = false
    private val activeStandbyIds = linkedSetOf<Int>()
    private var receivers: PairedReceivers? = null
    private val stats = LongArray(LumeBox.PRESENTATION_FIELDS)
    private val externalQueueLock = Any()
    private val extGx = FloatArray(EXTERNAL_QUEUE_CAPACITY)
    private val extGy = FloatArray(EXTERNAL_QUEUE_CAPACITY)
    private val extGz = FloatArray(EXTERNAL_QUEUE_CAPACITY)
    private val extAx = FloatArray(EXTERNAL_QUEUE_CAPACITY)
    private val extAy = FloatArray(EXTERNAL_QUEUE_CAPACITY)
    private val extAz = FloatArray(EXTERNAL_QUEUE_CAPACITY)
    private val extSampleNs = LongArray(EXTERNAL_QUEUE_CAPACITY)
    private val extRecvNs = LongArray(EXTERNAL_QUEUE_CAPACITY)
    private var extReadIndex = 0
    private var extWriteIndex = 0
    private var extCount = 0
    private var extDrainScheduled = false
    private var extStreamStartQueued = false
    private var internalImuRunning = false
    @Volatile private var lastUsbHidSampleNs = 0L
    private val drainExternalImu = Runnable { drainExternalSamples() }
    private val usbHidImu = UsbHidImuReader(
        context = context,
        onStateChange = { state ->
            val usbActive = state == UsbImuState.ACTIVE
            imuArbiter.setExternalHardwareAttached(usbActive)
            handler.post { syncInternalImuFeed(usbActive) }
            onUsbImuState(state)
        },
        onSample = ::enqueueUsbHidSample,
    )
    private val externalPose = ExternalPoseBridge(onSample = ::enqueueLoopbackPoseSample)
    private val imu = ImuFeed(
        manager = sensors,
        handler = handler,
        onMountingReset = {
            if (!imuArbiter.isExternalActive(System.nanoTime())) {
                safely { box?.recenter() }
            }
        },
    ) { gx, gy, gz, ax, ay, az, time ->
        val runtime = box ?: return@ImuFeed
        val ts = imuArbiter.acceptInternal(gx, gy, gz, ax, ay, az, time, System.nanoTime()) ?: return@ImuFeed
        pushImuSample(runtime, gx, gy, gz, ax, ay, az, ts)
    }
    private val renderFrame = Runnable { draw() }
    private val frameClock = Choreographer.FrameCallback { time ->
        vsync = time + framePeriod
        val delay = ((vsync - System.nanoTime() - 2_000_000) / 1_000_000).coerceAtLeast(0)
        handler.postDelayed(renderFrame, delay)
    }

    fun resume() = handler.post {
        if (!active) {
            hub.start()
            active = true
            externalPose.start()
            usbHidImu.start()
            val usbActive = usbHidImu.currentState == UsbImuState.ACTIVE
            imuArbiter.setExternalHardwareAttached(usbActive)
            syncInternalImuFeed(usbActive)
            startSurface()
        }
    }

    private fun syncInternalImuFeed(usbActive: Boolean) {
        if (!active) return
        if (usbActive) {
            if (internalImuRunning) {
                imu.stop()
                internalImuRunning = false
            }
        } else if (!internalImuRunning) {
            imu.start()
            internalImuRunning = true
        }
    }

    fun pause() = handler.post {
        try {
            pauseOnRenderThread()
        } finally {
            hub.stop()
        }
    }

    private fun pauseOnRenderThread() {
        if (active) {
            active = false
            usbHidImu.stop()
            externalPose.stop()
            lastUsbHidSampleNs = 0L
            clearExternalQueue()
            handler.removeCallbacks(drainExternalImu)
            if (internalImuRunning) {
                imu.stop()
                internalImuRunning = false
            }
            imuArbiter.reset()
            externalAlignment.reset()
            pendingExternalStreamStart = false
            pendingSceneRecenter = false
            stopBox()
        }
    }

    fun setSurface(
        value: Surface,
        refreshRate: Float,
        rotation: Int,
        profileJson: String? = null,
        horizontalFovDeg: Double = displayHFovDeg,
        verticalFovDeg: Double = displayVFovDeg,
    ) = handler.post {
        surface = value
        val hz = refreshRate.takeIf { it.isFinite() && it >= 20 } ?: 60f
        framePeriod = (1e9 / hz).roundToLong()
        imu.rotation = rotation
        if (profileJson != null) {
            profile = profileJson
            updateDisplayFov(horizontalFovDeg, verticalFovDeg)
        }
        stopBox()
        startSurface()
    }

    // SurfaceHolder requires all render-thread access to end before surfaceDestroyed returns.
    fun clearSurface() = sync {
        surface = null
        stopBox()
    }

    fun setInitialProfile(
        json: String,
        initialRotation: Int,
        horizontalFovDeg: Double = DEFAULT_HORIZONTAL_FOV_DEG,
        verticalFovDeg: Double = 23.51,
    ) = handler.post {
        imu.rotation = initialRotation
        if (profile != null) return@post
        profile = json
        updateDisplayFov(horizontalFovDeg, verticalFovDeg)
        startSurface()
    }

    fun useProfile(
        json: String,
        horizontalFovDeg: Double = displayHFovDeg,
        verticalFovDeg: Double = displayVFovDeg,
        onResult: (Boolean) -> Unit,
    ) = handler.post {
        val candidate = try {
            LumeBox.create(json)
        } catch (_: IllegalArgumentException) {
            onResult(false)
            return@post
        } catch (_: IllegalStateException) {
            onResult(false)
            return@post
        }
        stopBox()
        profile = json
        updateDisplayFov(horizontalFovDeg, verticalFovDeg)
        startSurface(candidate)
        onResult(true)
    }

    fun setLayout(value: Int) = handler.post {
        layout = value
        syncAlignmentGeometry()
        safely { box?.setWorkspace(layout, workspaceDistanceM, workspaceScale) }
    }

    fun setWorkspace(layoutValue: Int, distanceM: Float, scale: Float) = handler.post {
        if (!distanceM.isFinite() || distanceM !in 0.25f..16.0f ||
            !scale.isFinite() || scale !in 0.25f..3.0f
        ) {
            return@post
        }
        layout = layoutValue
        workspaceDistanceM = distanceM
        workspaceScale = scale
        syncAlignmentGeometry()
        safely { box?.setWorkspace(layout, workspaceDistanceM, workspaceScale) }
    }

    fun recenter() = handler.post {
        if (imuArbiter.isExternalActive(System.nanoTime())) {
            externalAlignment.requestRecenter()
            pendingSceneRecenter = true
        } else {
            imu.recenterTilt()
            safely { box?.recenter() }
        }
    }

    val usbImuState: UsbImuState
        get() = usbHidImu.currentState

    fun retryUsbImu() = handler.post {
        if (active) {
            usbHidImu.retry()
        }
    }

    fun setTiles(tiles: List<HubTile>) = handler.post {
        lastRawTiles = tiles
        connected = tiles.filter { it.pairedSource && it.online && it.width in 1..8192 && it.height in 1..8192 }.take(slotLimit)
        safely { box?.let { syncTiles(it) } }
    }

    fun setSlotLimit(limit: Int) = handler.post {
        val clamped = limit.coerceIn(1, MAX_VIDEO_SOURCES)
        if (clamped == slotLimit) return@post
        slotLimit = clamped
        connected = lastRawTiles.filter { it.pairedSource && it.online && it.width in 1..8192 && it.height in 1..8192 }.take(slotLimit)
        safely { box?.let { syncTiles(it) } }
    }

    fun setDiagnostics(enabled: Boolean) = handler.post {
        diagnostics = enabled
        safely { box?.setStageTiming(enabled) }
    }

    private fun startSurface(prepared: LumeBox? = null) {
        val window = surface
        val activeProfile = profile
        if (!active || retiring != null || window?.isValid != true || (prepared == null && activeProfile == null)) {
            prepared?.close()
            return
        }
        try {
            val runtime = prepared ?: LumeBox.create(activeProfile!!)
            box = runtime
            runtime.setSurface(window)
            runtime.setWorkspace(layout, workspaceDistanceM, workspaceScale)
            runtime.setStageTiming(diagnostics)
            receivers = PairedReceivers(
                open = { tile -> runtime.openLoopbackReceiver(tile.id, tile.width, tile.height) },
                bind = hub::bindMedia,
                close = { id -> runtime.bindRtcTile(id, 0) },
            )
            val initialImuNs = System.nanoTime()
            imuArbiter.onRuntimeReset(initialImuNs)
            externalAlignment.onRuntimeReset()
            pendingSceneRecenter = true
            runtime.pushImu(0f, 0f, 0f, 0f, SensorManager.GRAVITY_EARTH, 0f, initialImuNs)
            syncTiles(runtime)
            drawing = true
            frames.postFrameCallback(frameClock)
        } catch (_: IllegalArgumentException) {
            fail(RenderState.INVALID_PROFILE)
        } catch (_: IllegalStateException) {
            fail(RenderState.VULKAN_UNAVAILABLE)
        }
    }

    private fun draw() {
        if (!drawing) return
        safely {
            val now = System.nanoTime()
            try {
                val runtime = box ?: return@safely
                val checkRecenter = pendingSceneRecenter
                val beforeSubmitted = if (checkRecenter) {
                    runtime.getPresentationStats(stats)
                    stats[LumeBox.SCENE_SUBMITTED]
                } else {
                    0L
                }
                runtime.frame(now, vsync)
                if (checkRecenter && pendingSceneRecenter) {
                    runtime.getPresentationStats(stats)
                    if (stats[LumeBox.SCENE_SUBMITTED] != beforeSubmitted) {
                        pendingSceneRecenter = false
                        runtime.recenter()
                        externalAlignment.syncYawCenter()
                    }
                }
                if (hubAttached) removeOfflineReceivers(runtime)
            } catch (_: LumeBox.HubDisconnectedException) {
                connected = emptyList()
                box?.let { syncTiles(it) }
            }
            frames.postFrameCallback(frameClock)
        }
    }

    private fun removeOfflineReceivers(runtime: LumeBox) {
        var lost = runtime.takeOfflineTile()
        if (lost == 0L) return
        do {
            connected = connected.filterNot { it.wireId == lost }
            lost = runtime.takeOfflineTile()
        } while (lost != 0L)
        syncTiles(runtime)
    }

    private fun syncTiles(runtime: LumeBox) {
        val media = receivers ?: return
        if (connected.isEmpty() && hubAttached) {
            media.update(emptyList())
            if (media.ports.isNotEmpty()) {
                report(RenderReport(RenderState.RELEASING_MEDIA, emptyMap()))
                return
            }
            runtime.detachHub()
            hubAttached = false
            activeStandbyIds.clear()
        } else if (connected.isNotEmpty() && !hubAttached) {
            hubAttached = hub.attachScene(runtime)
            if (hubAttached) {
                activeStandbyIds.clear()
                if (imuArbiter.isExternalActive(System.nanoTime())) {
                    externalAlignment.requestRecenter()
                    pendingSceneRecenter = true
                } else {
                    imu.recenterTilt()
                    runtime.recenter()
                }
            }
        }
        reconcileStandbyTiles(runtime)
        syncAlignmentGeometry()
        val video = hubAttached && runtime.supportsVideo()
        media.update(if (video) connected else emptyList())
        val ports = media.ports
        val state = when {
            connected.isEmpty() -> RenderState.PREVIEW
            !hubAttached -> RenderState.AUTHENTICATING
            !video -> RenderState.VIDEO_UNAVAILABLE
            ports.size < connected.size -> RenderState.RECEIVER_FAILED
            !media.forwarding -> RenderState.FORWARDING_UNAVAILABLE
            else -> RenderState.WORKSPACE
        }
        val counts = if (diagnostics) {
            runtime.getPresentationStats(stats)
            PresentationCounts(stats[LumeBox.SCENE_SUBMITTED], stats[LumeBox.PRESENT_ACCEPTED], stats[LumeBox.DISPLAY_SKIPPED])
        } else {
            null
        }
        report(RenderReport(state, ports, counts))
    }

    private fun enqueueUsbHidSample(
        gx: Float, gy: Float, gz: Float,
        ax: Float, ay: Float, az: Float,
        sampleNs: Long, recvNs: Long, flags: Int,
    ) {
        if (!active) return
        lastUsbHidSampleNs = recvNs
        enqueueExternalSample(gx, gy, gz, ax, ay, az, sampleNs, recvNs, flags)
    }

    private fun enqueueLoopbackPoseSample(
        gx: Float, gy: Float, gz: Float,
        ax: Float, ay: Float, az: Float,
        sampleNs: Long, recvNs: Long, flags: Int,
    ) {
        if (!active) return
        val lastUsb = lastUsbHidSampleNs
        if (lastUsb != 0L && (recvNs < lastUsb || (recvNs - lastUsb) <= EXTERNAL_POSE_TIMEOUT_NS)) {
            return
        }
        enqueueExternalSample(gx, gy, gz, ax, ay, az, sampleNs, recvNs, flags)
    }

    private fun enqueueExternalSample(
        gx: Float, gy: Float, gz: Float,
        ax: Float, ay: Float, az: Float,
        sampleNs: Long, recvNs: Long, flags: Int,
    ) {
        val streamStart = (flags and EXTERNAL_POSE_FLAG_STREAM_START) != 0
        val schedule: Boolean
        synchronized(externalQueueLock) {
            if (streamStart) {
                extStreamStartQueued = true
            }
            if (extCount == EXTERNAL_QUEUE_CAPACITY) {
                extReadIndex = (extReadIndex + 1) % EXTERNAL_QUEUE_CAPACITY
                extCount--
            }
            val slot = extWriteIndex
            extGx[slot] = gx
            extGy[slot] = gy
            extGz[slot] = gz
            extAx[slot] = ax
            extAy[slot] = ay
            extAz[slot] = az
            extSampleNs[slot] = sampleNs
            extRecvNs[slot] = recvNs
            extWriteIndex = (slot + 1) % EXTERNAL_QUEUE_CAPACITY
            extCount++
            schedule = !extDrainScheduled
            extDrainScheduled = true
        }
        if (schedule && !handler.post(drainExternalImu)) {
            synchronized(externalQueueLock) {
                extDrainScheduled = false
            }
        }
    }

    private fun drainExternalSamples() {
        var processed = 0
        while (processed < EXTERNAL_QUEUE_CAPACITY) {
            val gx: Float
            val gy: Float
            val gz: Float
            val ax: Float
            val ay: Float
            val az: Float
            val sampleNs: Long
            val recvNs: Long
            val dequeuedStreamStart: Boolean
            synchronized(externalQueueLock) {
                if (extCount == 0) {
                    extDrainScheduled = false
                    return
                }
                val slot = extReadIndex
                gx = extGx[slot]
                gy = extGy[slot]
                gz = extGz[slot]
                ax = extAx[slot]
                ay = extAy[slot]
                az = extAz[slot]
                sampleNs = extSampleNs[slot]
                recvNs = extRecvNs[slot]
                dequeuedStreamStart = extStreamStartQueued
                extStreamStartQueued = false
                extReadIndex = (slot + 1) % EXTERNAL_QUEUE_CAPACITY
                extCount--
            }
            if (dequeuedStreamStart) {
                pendingExternalStreamStart = true
            }
            processed++
            if (!active) continue
            val runtime = box ?: continue
            // External glasses IMU arrives directly in head-frame coordinates (external = true),
            // bypassing display-rotation remapping and internal box MountingAlignment.
            val ts = imuArbiter.acceptExternal(gx, gy, gz, ax, ay, az, sampleNs, recvNs, System.nanoTime())
                ?: continue
            val streamStart = pendingExternalStreamStart
            pendingExternalStreamStart = false
            var shouldRecenter = false
            externalAlignment.align(gx, gy, gz, ax, ay, az, ts, streamStart) {
                    agx, agy, agz, aax, aay, aaz, recenter ->
                shouldRecenter = recenter
                pushImuSample(runtime, agx, agy, agz, aax, aay, aaz, ts)
            }
            if (shouldRecenter && box === runtime) {
                Log.i(
                    USB_IMU_LOG_TAG,
                    String.format(
                        Locale.US,
                        "Auto-recentered external 3DoF workspace (refTilt=%.1f deg, yawLimit=+/-%.1f deg, pitchHalf=%.1f deg)",
                        externalAlignment.pitchOffsetDeg,
                        externalAlignment.maxYawDeg,
                        externalAlignment.pitchHalfDeg,
                    ),
                )
                pendingSceneRecenter = true
            }
        }
        val repost = synchronized(externalQueueLock) {
            if (active && extCount > 0) {
                true
            } else {
                extDrainScheduled = false
                false
            }
        }
        if (repost && !handler.post(drainExternalImu)) {
            synchronized(externalQueueLock) {
                extDrainScheduled = false
            }
        }
    }

    private fun clearExternalQueue() {
        synchronized(externalQueueLock) {
            extReadIndex = 0
            extWriteIndex = 0
            extCount = 0
            extDrainScheduled = false
            extStreamStartQueued = false
        }
    }

    private fun pushImuSample(
        runtime: LumeBox,
        gx: Float, gy: Float, gz: Float,
        ax: Float, ay: Float, az: Float,
        timestampNs: Long,
    ) {
        try {
            runtime.pushImu(gx, gy, gz, ax, ay, az, timestampNs)
        } catch (_: IllegalStateException) {
            fail(RenderState.IMU_STOPPED)
        }
    }

    private fun safely(operation: () -> Unit) {
        try {
            operation()
        } catch (_: IllegalStateException) {
            fail(RenderState.RENDERER_STOPPED)
        }
    }

    private fun fail(state: RenderState) {
        stopBox()
        report(RenderReport(state, emptyMap()))
    }

    private fun stopBox() {
        if (drawing) {
            drawing = false
            frames.removeFrameCallback(frameClock)
            handler.removeCallbacks(renderFrame)
        }
        val runtime = box
        box = null
        try {
            receivers?.update(emptyList())
        } catch (_: IllegalStateException) {
            report(RenderReport(RenderState.RECEIVER_CLOSE_FAILED, emptyMap()))
        } finally {
            if (receivers?.ports?.isNotEmpty() == true) hub.stopMediaOwner()
            receivers = null
            activeStandbyIds.clear()
            hubAttached = false
            if (runtime != null && !closeOnce(runtime)) {
                retiring = runtime
                handler.postDelayed(retryClose, 100)
                try {
                    runtime.setSurface(null)
                } catch (_: IllegalStateException) {
                    report(RenderReport(RenderState.DETACH_FAILED, emptyMap()))
                }
            }
        }
    }

    private fun closeOnce(runtime: LumeBox): Boolean = try {
        runtime.tryClose()
    } catch (_: IllegalStateException) {
        report(RenderReport(RenderState.RELEASE_FAILED, emptyMap()))
        true // Every terminal destroy result consumes the native handle.
    }

    private fun sync(action: () -> Unit) {
        val task = FutureTask(action, Unit)
        if (handler.post(task)) task.get()
    }

    fun close() {
        sync {
            closing = true
            pauseOnRenderThread()
            if (retiring == null) thread.quitSafely()
        }
    }

    private fun updateDisplayFov(horizontalFovDeg: Double, verticalFovDeg: Double) {
        if (horizontalFovDeg.isFinite() && horizontalFovDeg in 10.0..170.0) {
            displayHFovDeg = horizontalFovDeg
        }
        if (verticalFovDeg.isFinite() && verticalFovDeg in 5.0..150.0) {
            displayVFovDeg = verticalFovDeg
        }
        syncAlignmentGeometry()
    }

    private fun desiredStandbys(): List<HubTile> {
        if (!hubAttached) return PREVIEW
        val base = when (connected.size) {
            0 -> PREVIEW
            1 -> listOf(PREVIEW[0], PREVIEW[2])
            2 -> listOf(PREVIEW[0])
            else -> emptyList()
        }
        if (base.isEmpty()) return emptyList()
        val liveIds = connected.mapTo(HashSet(connected.size)) { it.id }
        return base.filterNot { it.id in liveIds }
    }

    private fun reconcileStandbyTiles(runtime: LumeBox) {
        val desired = desiredStandbys()
        val desiredIds = desired.mapTo(HashSet(desired.size)) { it.id }
        val toRemove = activeStandbyIds.filterNot { it in desiredIds }
        for (id in toRemove) {
            if (tryStandbyOp(hubAttached) { runtime.removeTile(id) }) {
                activeStandbyIds.remove(id)
            } else {
                // Hub now owns this tile ID; drop our standby tracking without failing render.
                activeStandbyIds.remove(id)
            }
        }
        for (tile in desired) {
            if (tile.id !in activeStandbyIds &&
                tryStandbyOp(hubAttached) { runtime.setTile(tile.id, tile.width, tile.height) }
            ) {
                activeStandbyIds.add(tile.id)
            }
        }
    }

    private inline fun tryStandbyOp(allowBusySkip: Boolean, op: () -> Unit): Boolean = try {
        op()
        true
    } catch (error: IllegalStateException) {
        if (allowBusySkip && error.message == LUME_BOX_BUSY_MESSAGE) {
            false
        } else {
            throw error
        }
    }

    private fun syncAlignmentGeometry() {
        val orderedWidths = if (hubAttached && connected.isNotEmpty()) {
            val standbys = desiredStandbys().filter { it.id in activeStandbyIds }
            val leftStandbys = (standbys.size + 1) / 2
            val total = standbys.size + connected.size
            FloatArray(total).also { out ->
                var idx = 0
                for (i in 0 until leftStandbys) {
                    val t = standbys[i]
                    out[idx++] = ExternalHeadAlignment.tileSlotWidthM(t.width, t.height)
                }
                for (t in connected) {
                    out[idx++] = ExternalHeadAlignment.tileSlotWidthM(t.width, t.height)
                }
                for (i in leftStandbys until standbys.size) {
                    val t = standbys[i]
                    out[idx++] = ExternalHeadAlignment.tileSlotWidthM(t.width, t.height)
                }
            }
        } else {
            FloatArray(PREVIEW.size) { i ->
                ExternalHeadAlignment.tileSlotWidthM(PREVIEW[i].width, PREVIEW[i].height)
            }
        }
        externalAlignment.setWorkspaceGeometry(
            tiles = orderedWidths.size,
            scale = workspaceScale,
            distanceM = workspaceDistanceM,
            horizontalFovDeg = displayHFovDeg,
            verticalFovDeg = displayVFovDeg,
            dualRowLayout = layout == LumeBox.DUAL_ROW && orderedWidths.size > 1,
            slotWidthsM = orderedWidths,
        )
    }

    companion object {
        private const val USB_IMU_LOG_TAG = "LumeBoxUsbImu"
        private const val LUME_BOX_BUSY_MESSAGE = "LumeBox status -3"
        private const val EXTERNAL_QUEUE_CAPACITY = 256
        // Three 16:9 curved screens wrapping straight ahead (Left, Center, Right) matching the
        // surround glasses ring layout before live devices attach.
        private val PREVIEW = listOf(
            HubTile(Int.MAX_VALUE - 2, 1920, 1080, true),
            HubTile(Int.MAX_VALUE - 1, 1920, 1080, true),
            HubTile(Int.MAX_VALUE, 1920, 1080, true),
        )
    }
}
