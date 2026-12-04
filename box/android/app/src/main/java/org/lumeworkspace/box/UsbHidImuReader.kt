// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.box

import android.app.PendingIntent
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.hardware.usb.UsbDevice
import android.hardware.usb.UsbDeviceConnection
import android.hardware.usb.UsbEndpoint
import android.hardware.usb.UsbInterface
import android.hardware.usb.UsbManager
import android.os.Build
import android.os.Process
import android.util.Log
import java.security.SecureRandom
import java.util.Locale
import java.util.concurrent.atomic.AtomicBoolean

internal enum class UsbImuState {
    NO_DEVICE,
    PERMISSION_NEEDED,
    ACTIVE,
    FAILED,
}

/**
 * Direct Android USB-host HID IMU reader for AR glasses connected over USB-C.
 *
 * Discovers compatible HID IMU devices by descriptor signature, requests standard Android
 * USB permission when needed, enables AGM streaming on the command interface, releases the
 * command interface immediately so system audio/display controls stay free, and streams
 * head-frame samples into [RenderHost].
 */
internal class UsbHidImuReader(
    context: Context,
    private val nanoClock: () -> Long = System::nanoTime,
    private val onStateChange: (UsbImuState) -> Unit = {},
    private val onSample: (
        gx: Float, gy: Float, gz: Float,
        ax: Float, ay: Float, az: Float,
        sampleNs: Long, recvNs: Long, flags: Int,
    ) -> Unit,
) {
    private val appContext = context.applicationContext
    private val usbManager: UsbManager? = appContext.getSystemService(UsbManager::class.java)
    private val permissionAction = "${appContext.packageName}.USB_HID_IMU_PERMISSION"
    private val permissionNonce = SecureRandom().nextLong()

    private val lifecycleLock = Any()
    // Serializes actual USB device open/claim/transfer/release/close across reader sessions
    // so rapid stop/start/detach transitions can never contend for the same usbfs interface.
    private val usbIoLock = Any()
    private var started = false
    private var receiverRegistered = false
    private var activeDeviceId: Int? = null
    private var permissionRequestedDeviceId: Int? = null
    private var sessionToken = 0L
    private var currentRunning: AtomicBoolean? = null
    private var readerThread: Thread? = null
    @Volatile var currentState: UsbImuState = UsbImuState.NO_DEVICE
        private set
    private var commandSequence = 1

    private val receiver = object : BroadcastReceiver() {
        override fun onReceive(context: Context, intent: Intent) {
            val action = intent.action ?: return
            val device = extractUsbDevice(intent)
            when (action) {
                permissionAction -> {
                    if (intent.getLongExtra(EXTRA_PERMISSION_NONCE, 0L) != permissionNonce) {
                        return
                    }
                    val granted = intent.getBooleanExtra(UsbManager.EXTRA_PERMISSION_GRANTED, false)
                    handlePermissionResult(device, granted)
                }
                UsbManager.ACTION_USB_DEVICE_ATTACHED -> {
                    synchronized(lifecycleLock) {
                        if (!started) return
                        if (device != null && device.deviceId == permissionRequestedDeviceId) {
                            permissionRequestedDeviceId = null
                        }
                    }
                    scanAndConnect(forcePermissionPrompt = false)
                }
                UsbManager.ACTION_USB_DEVICE_DETACHED -> {
                    if (device != null) {
                        handleDetached(device)
                    }
                }
            }
        }
    }

    fun start() {
        val manager = usbManager ?: return
        synchronized(lifecycleLock) {
            if (started) return
            started = true
            registerReceiverLocked()
        }
        scanAndConnect(manager = manager, forcePermissionPrompt = false)
    }

    fun stop() {
        val prevThread: Thread?
        val prevRunning: AtomicBoolean?
        val stateUpdate: UsbImuState?
        synchronized(lifecycleLock) {
            if (!started && readerThread == null) return
            started = false
            sessionToken++
            activeDeviceId = null
            prevRunning = currentRunning
            currentRunning = null
            prevThread = readerThread
            readerThread = null
            unregisterReceiverLocked()
            stateUpdate = transitionStateLocked(UsbImuState.NO_DEVICE)
        }
        notifyState(stateUpdate)
        prevRunning?.set(false)
        prevThread?.interrupt()
        if (prevThread != null && prevThread !== Thread.currentThread()) {
            try {
                prevThread.join(STOP_JOIN_TIMEOUT_MS)
            } catch (_: InterruptedException) {
                Thread.currentThread().interrupt()
            }
        }
    }

    /** Re-scans attached USB devices and prompts for USB permission if a glasses IMU is present. */
    fun retry() {
        val manager = usbManager ?: return
        synchronized(lifecycleLock) {
            if (!started) return
            permissionRequestedDeviceId = null
        }
        scanAndConnect(manager = manager, forcePermissionPrompt = true)
    }

    private fun handlePermissionResult(device: UsbDevice?, granted: Boolean) {
        val manager = usbManager ?: return
        if (device == null) {
            if (granted) scanAndConnect(manager = manager, forcePermissionPrompt = false)
            return
        }
        val binding = matchDevice(device) ?: return
        if (!isDeviceStillAttached(manager, device.deviceId)) {
            val stateUpdate = synchronized(lifecycleLock) {
                if (permissionRequestedDeviceId == device.deviceId) {
                    permissionRequestedDeviceId = null
                }
                if (started && activeDeviceId == null) transitionStateLocked(UsbImuState.NO_DEVICE) else null
            }
            notifyState(stateUpdate)
            return
        }
        val permitted = granted && hasPermissionSafe(manager, device)
        val stateUpdate: UsbImuState?
        synchronized(lifecycleLock) {
            if (!started) return
            if (activeDeviceId == device.deviceId && currentRunning?.get() == true) {
                return
            }
            stateUpdate = if (permitted) {
                startSessionLocked(manager, device, binding)
                null
            } else if (permissionRequestedDeviceId == device.deviceId) {
                transitionStateLocked(UsbImuState.PERMISSION_NEEDED)
            } else {
                null
            }
        }
        notifyState(stateUpdate)
    }

    private fun handleDetached(device: UsbDevice) {
        var shouldRescan = false
        val stoppedRunning: AtomicBoolean?
        val stoppedThread: Thread?
        var stateUpdate: UsbImuState? = null
        synchronized(lifecycleLock) {
            if (permissionRequestedDeviceId == device.deviceId) {
                permissionRequestedDeviceId = null
            }
            if (activeDeviceId != device.deviceId) {
                if (started && currentState != UsbImuState.ACTIVE && matchDevice(device) != null) {
                    shouldRescan = true
                }
                stoppedRunning = null
                stoppedThread = null
            } else {
                sessionToken++
                activeDeviceId = null
                stoppedRunning = currentRunning
                currentRunning = null
                stoppedThread = readerThread
                readerThread = null
                shouldRescan = started
                stateUpdate = transitionStateLocked(UsbImuState.NO_DEVICE)
            }
        }
        notifyState(stateUpdate)
        stoppedRunning?.set(false)
        stoppedThread?.interrupt()
        if (shouldRescan) {
            scanAndConnect(forcePermissionPrompt = false)
        }
    }

    private fun scanAndConnect(
        manager: UsbManager? = usbManager,
        forcePermissionPrompt: Boolean,
    ) {
        if (manager == null) return
        val devices = try {
            manager.deviceList.values.toList()
        } catch (_: RuntimeException) {
            return
        }
        var matchedDevice: UsbDevice? = null
        var matchedBinding: HidImuBinding? = null
        for (device in devices) {
            val binding = matchDevice(device)
            if (binding != null) {
                matchedDevice = device
                matchedBinding = binding
                break
            }
        }
        if (matchedDevice == null || matchedBinding == null) {
            val stateUpdate = synchronized(lifecycleLock) {
                if (started && activeDeviceId == null) {
                    transitionStateLocked(UsbImuState.NO_DEVICE)
                } else {
                    null
                }
            }
            notifyState(stateUpdate)
            return
        }
        val device = matchedDevice
        val binding = matchedBinding
        val permitted = hasPermissionSafe(manager, device)
        var shouldPrompt = false
        val stateUpdate: UsbImuState?
        synchronized(lifecycleLock) {
            if (!started) return
            if (activeDeviceId == device.deviceId && currentRunning?.get() == true) {
                return
            }
            if (permitted) {
                startSessionLocked(manager, device, binding)
                return
            }
            stateUpdate = transitionStateLocked(UsbImuState.PERMISSION_NEEDED)
            if (forcePermissionPrompt || permissionRequestedDeviceId != device.deviceId) {
                permissionRequestedDeviceId = device.deviceId
                shouldPrompt = true
            }
        }
        notifyState(stateUpdate)
        if (shouldPrompt) {
            requestPermission(manager, device)
        }
    }

    private fun requestPermission(manager: UsbManager, device: UsbDevice) {
        val intent = Intent(permissionAction)
            .setPackage(appContext.packageName)
            .putExtra(EXTRA_PERMISSION_NONCE, permissionNonce)
        val flags = PendingIntent.FLAG_UPDATE_CURRENT or
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) PendingIntent.FLAG_MUTABLE else 0
        val pending = PendingIntent.getBroadcast(appContext, 0, intent, flags)
        try {
            manager.requestPermission(device, pending)
        } catch (err: RuntimeException) {
            Log.w(TAG, "Unable to request USB HID IMU permission", err)
        }
    }

    private fun startSessionLocked(
        manager: UsbManager,
        device: UsbDevice,
        binding: HidImuBinding,
    ) {
        val previousRunning = currentRunning
        val previousThread = readerThread
        previousRunning?.set(false)
        previousThread?.interrupt()

        val token = ++sessionToken
        val runningFlag = AtomicBoolean(true)
        activeDeviceId = device.deviceId
        currentRunning = runningFlag
        val thread = Thread(
            {
                runReaderLoop(
                    manager = manager,
                    device = device,
                    binding = binding,
                    token = token,
                    runningFlag = runningFlag,
                )
            },
            "LumeBox USB HID IMU",
        ).apply {
            isDaemon = true
        }
        readerThread = thread
        thread.start()
    }

    private fun runReaderLoop(
        manager: UsbManager,
        device: UsbDevice,
        binding: HidImuBinding,
        token: Long,
        runningFlag: AtomicBoolean,
    ) {
        if (!runningFlag.get()) return
        try {
            Process.setThreadPriority(Process.THREAD_PRIORITY_DISPLAY)
        } catch (_: Throwable) {
        }
        synchronized(usbIoLock) {
            if (!runningFlag.get() || Thread.currentThread().isInterrupted) return
            runReaderLoopLocked(manager, device, binding, token, runningFlag)
        }
    }

    private fun runReaderLoopLocked(
        manager: UsbManager,
        device: UsbDevice,
        binding: HidImuBinding,
        token: Long,
        runningFlag: AtomicBoolean,
    ) {
        if (binding.imuInterfaceIndex >= device.interfaceCount ||
            binding.cmdInterfaceIndex >= device.interfaceCount
        ) {
            finishSession(token, UsbImuState.FAILED)
            return
        }
        val imuInterface = device.getInterface(binding.imuInterfaceIndex)
        val cmdInterface = device.getInterface(binding.cmdInterfaceIndex)
        if (binding.imuInEndpointIndex >= imuInterface.endpointCount ||
            binding.cmdInEndpointIndex >= cmdInterface.endpointCount ||
            binding.cmdOutEndpointIndex >= cmdInterface.endpointCount
        ) {
            finishSession(token, UsbImuState.FAILED)
            return
        }
        val imuInEndpoint = imuInterface.getEndpoint(binding.imuInEndpointIndex)
        val cmdInEndpoint = cmdInterface.getEndpoint(binding.cmdInEndpointIndex)
        val cmdOutEndpoint = cmdInterface.getEndpoint(binding.cmdOutEndpointIndex)

        val connection = try {
            manager.openDevice(device)
        } catch (_: SecurityException) {
            finishSession(token, UsbImuState.PERMISSION_NEEDED)
            return
        } catch (_: RuntimeException) {
            finishSession(token, UsbImuState.FAILED)
            return
        }
        if (connection == null) {
            val state = when {
                !isDeviceStillAttached(manager, device.deviceId) -> UsbImuState.NO_DEVICE
                !hasPermissionSafe(manager, device) -> UsbImuState.PERMISSION_NEEDED
                else -> UsbImuState.FAILED
            }
            finishSession(token, state)
            return
        }

        var imuClaimed = false
        var terminalState = UsbImuState.NO_DEVICE
        try {
            imuClaimed = connection.claimInterface(imuInterface, true)
            if (!imuClaimed) {
                Log.w(TAG, "Failed to claim USB HID IMU interface")
                terminalState = UsbImuState.FAILED
                return
            }
            if (!enableAgmStreaming(connection, cmdInterface, cmdOutEndpoint, cmdInEndpoint, runningFlag)) {
                if (runningFlag.get()) {
                    Log.w(TAG, "Failed to enable AGM streaming on USB HID IMU")
                    terminalState = if (isDeviceStillAttached(manager, device.deviceId)) {
                        UsbImuState.FAILED
                    } else {
                        UsbImuState.NO_DEVICE
                    }
                }
                return
            }
            if (!runningFlag.get()) return

            val decoder = UsbHidAgmDecoder()
            val readLen = maxOf(HID_AGM_PACKET_BYTES, imuInEndpoint.maxPacketSize)
            val buffer = ByteArray(readLen)
            var consecutiveReadErrors = 0
            var consecutiveDecodeFailures = 0
            var reEnableFailures = 0
            var activated = false
            var waitingForResume = false
            var lastDiagLogNs = 0L
            var diagSamplesSinceLog = 0L

            while (runningFlag.get() && !Thread.currentThread().isInterrupted) {
                val count = try {
                    connection.bulkTransfer(imuInEndpoint, buffer, readLen, STREAM_READ_TIMEOUT_MS)
                } catch (_: RuntimeException) {
                    -1
                }
                if (!runningFlag.get()) break
                if (count >= HID_AGM_PACKET_BYTES) {
                    consecutiveReadErrors = 0
                    reEnableFailures = 0
                    val recvNs = nanoClock()
                    val decoded = decoder.decodeUnboxed(buffer, count, recvNs = recvNs) { gx, gy, gz, ax, ay, az, sampleNs, rawTs ->
                        if (!runningFlag.get()) return@decodeUnboxed
                        diagSamplesSinceLog++
                        val streamStart = !activated || waitingForResume
                        if (streamStart) {
                            val resumed = waitingForResume
                            activated = true
                            waitingForResume = false
                            markSessionActive(token)
                            val pitchDeg = UsbHidImuCodec.headGravityPitchDeg(ax, ay, az)
                            val rollDeg = UsbHidImuCodec.headGravityRollDeg(ax, ay)
                            Log.i(
                                TAG,
                                String.format(
                                    Locale.US,
                                    "USB HID IMU %s (%s, csum=%b, ts=%d): rawAccel=(%.2f, %.2f, %.2f) m/s^2 rawGyro=(%.2f, %.2f, %.2f) dps rawMag=(%.1f, %.1f, %.1f) -> headAccel=(%.2f, %.2f, %.2f) headGyro=(%.3f, %.3f, %.3f) rad/s tilt=(pitch=%.1f, roll=%.1f deg)",
                                    if (resumed) "resumed" else "streaming",
                                    decoder.detectedByteOrder,
                                    decoder.isChecksumEnforced,
                                    rawTs,
                                    decoder.lastRawAxMps2, decoder.lastRawAyMps2, decoder.lastRawAzMps2,
                                    decoder.lastRawGxDps, decoder.lastRawGyDps, decoder.lastRawGzDps,
                                    decoder.lastRawMx, decoder.lastRawMy, decoder.lastRawMz,
                                    ax, ay, az, gx, gy, gz,
                                    pitchDeg, rollDeg,
                                ),
                            )
                            lastDiagLogNs = recvNs
                            diagSamplesSinceLog = 0L
                        } else if (Log.isLoggable(TAG, Log.DEBUG) && (recvNs - lastDiagLogNs) >= DIAG_LOG_INTERVAL_NS) {
                            val dtSec = (recvNs - lastDiagLogNs).coerceAtLeast(1L) / 1e9
                            val hz = diagSamplesSinceLog / dtSec
                            val pitchDeg = UsbHidImuCodec.headGravityPitchDeg(ax, ay, az)
                            val rollDeg = UsbHidImuCodec.headGravityRollDeg(ax, ay)
                            Log.d(
                                TAG,
                                String.format(
                                    Locale.US,
                                    "IMU diag (%.0f Hz, clk=%.0fkHz, ts=%d): rawA=(%.2f,%.2f,%.2f) rawG=(%.2f,%.2f,%.2f)dps headA=(%.2f,%.2f,%.2f) headG=(%.3f,%.3f,%.3f) tilt=(P=%.1f,R=%.1f)",
                                    hz,
                                    decoder.estimatedTickRateHz / 1_000.0,
                                    rawTs,
                                    decoder.lastRawAxMps2, decoder.lastRawAyMps2, decoder.lastRawAzMps2,
                                    decoder.lastRawGxDps, decoder.lastRawGyDps, decoder.lastRawGzDps,
                                    ax, ay, az, gx, gy, gz,
                                    pitchDeg, rollDeg,
                                ),
                            )
                            lastDiagLogNs = recvNs
                            diagSamplesSinceLog = 0L
                        }
                        val flags = if (streamStart) EXTERNAL_POSE_FLAG_STREAM_START else 0
                        onSample(gx, gy, gz, ax, ay, az, sampleNs, recvNs, flags)
                    }
                    if (decoded) {
                        consecutiveDecodeFailures = 0
                    } else {
                        consecutiveDecodeFailures++
                        if (consecutiveDecodeFailures == DECODE_WARN_STREAK ||
                            (consecutiveDecodeFailures > DECODE_WARN_STREAK && consecutiveDecodeFailures % DECODE_WARN_REPEAT == 0)
                        ) {
                            Log.w(TAG, "USB HID IMU skipped $consecutiveDecodeFailures undecodable packets; stream stays open")
                        }
                    }
                } else if (count > 0) {
                    // Short or foreign HID report proves the endpoint is still alive; skip without faulting.
                    consecutiveReadErrors = 0
                } else {
                    consecutiveReadErrors++
                    if (consecutiveReadErrors >= MAX_CONSECUTIVE_READ_ERRORS) {
                        if (!isDeviceStillAttached(manager, device.deviceId)) {
                            terminalState = UsbImuState.NO_DEVICE
                            break
                        }
                        if (!hasPermissionSafe(manager, device)) {
                            terminalState = UsbImuState.PERMISSION_NEEDED
                            break
                        }
                        // Glasses commonly pause HID IMU traffic during proximity sleep or brief
                        // power-save intervals; re-arm AGM streaming while still attached instead
                        // of permanently failing the session.
                        if (!waitingForResume) {
                            Log.i(TAG, "USB HID IMU stream idle after $consecutiveReadErrors reads (last=$count); waiting to resume")
                            waitingForResume = true
                        }
                        consecutiveReadErrors = 0
                        decoder.reset()
                        try {
                            Thread.sleep(IDLE_REARM_BACKOFF_MS)
                        } catch (_: InterruptedException) {
                            Thread.currentThread().interrupt()
                            break
                        }
                        if (!runningFlag.get()) break
                        if (!isDeviceStillAttached(manager, device.deviceId)) {
                            terminalState = UsbImuState.NO_DEVICE
                            break
                        }
                        if (!hasPermissionSafe(manager, device)) {
                            terminalState = UsbImuState.PERMISSION_NEEDED
                            break
                        }
                        if (enableAgmStreaming(connection, cmdInterface, cmdOutEndpoint, cmdInEndpoint, runningFlag)) {
                            reEnableFailures = 0
                        } else {
                            reEnableFailures++
                            if (reEnableFailures >= MAX_REENABLE_FAILURES) {
                                Log.w(TAG, "USB HID IMU re-enable failed $reEnableFailures times; stopping stream")
                                terminalState = if (isDeviceStillAttached(manager, device.deviceId)) {
                                    UsbImuState.FAILED
                                } else {
                                    UsbImuState.NO_DEVICE
                                }
                                break
                            }
                        }
                    }
                }
            }
        } finally {
            if (imuClaimed) {
                try {
                    connection.releaseInterface(imuInterface)
                } catch (_: RuntimeException) {
                }
            }
            try {
                connection.close()
            } catch (_: RuntimeException) {
            }
            finishSession(token, terminalState)
        }
    }

    private fun enableAgmStreaming(
        connection: UsbDeviceConnection,
        cmdInterface: UsbInterface,
        cmdOut: UsbEndpoint,
        cmdIn: UsbEndpoint,
        runningFlag: AtomicBoolean,
    ): Boolean {
        if (!runningFlag.get() || Thread.currentThread().isInterrupted) return false
        val claimed = try {
            connection.claimInterface(cmdInterface, true)
        } catch (_: RuntimeException) {
            false
        }
        if (!claimed) return false
        try {
            if (!runningFlag.get() || Thread.currentThread().isInterrupted) return false
            val seq = synchronized(lifecycleLock) {
                val next = commandSequence
                commandSequence = if (commandSequence >= 255) 1 else commandSequence + 1
                next
            }
            val cmd = UsbHidImuCodec.buildEnableAgmCommand(seq)
            val written = try {
                connection.bulkTransfer(cmdOut, cmd, cmd.size, CMD_TIMEOUT_MS)
            } catch (_: RuntimeException) {
                -1
            }
            if (written < cmd.size) return false

            val reply = ByteArray(HID_CMD_PACKET_SIZE)
            repeat(2) { attempt ->
                if (!runningFlag.get() || Thread.currentThread().isInterrupted) return false
                val timeout = if (attempt == 0) CMD_TIMEOUT_MS else CMD_FLUSH_TIMEOUT_MS
                val read = try {
                    connection.bulkTransfer(cmdIn, reply, reply.size, timeout)
                } catch (_: RuntimeException) {
                    -1
                }
                if (read > 0 && UsbHidImuCodec.isEnableAgmAck(reply, read)) {
                    return true
                }
            }
            return false
        } finally {
            try {
                connection.releaseInterface(cmdInterface)
            } catch (_: RuntimeException) {
            }
        }
    }

    private fun hasPermissionSafe(manager: UsbManager, device: UsbDevice): Boolean = try {
        manager.hasPermission(device)
    } catch (_: RuntimeException) {
        false
    }

    private fun isDeviceStillAttached(manager: UsbManager, deviceId: Int): Boolean = try {
        manager.deviceList.values.any { it.deviceId == deviceId }
    } catch (_: RuntimeException) {
        false
    }

    private fun markSessionActive(token: Long) {
        val stateUpdate = synchronized(lifecycleLock) {
            if (started && token == sessionToken) {
                transitionStateLocked(UsbImuState.ACTIVE)
            } else {
                null
            }
        }
        notifyState(stateUpdate)
    }

    private fun finishSession(token: Long, terminalState: UsbImuState) {
        val stateUpdate = synchronized(lifecycleLock) {
            if (token != sessionToken) return
            activeDeviceId = null
            currentRunning = null
            readerThread = null
            if (started) {
                transitionStateLocked(terminalState)
            } else {
                null
            }
        }
        notifyState(stateUpdate)
    }

    private fun registerReceiverLocked() {
        if (receiverRegistered) return
        val filter = IntentFilter().apply {
            addAction(permissionAction)
            addAction(UsbManager.ACTION_USB_DEVICE_ATTACHED)
            addAction(UsbManager.ACTION_USB_DEVICE_DETACHED)
        }
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            appContext.registerReceiver(receiver, filter, Context.RECEIVER_NOT_EXPORTED)
        } else {
            @Suppress("UnspecifiedRegisterReceiverFlag")
            appContext.registerReceiver(receiver, filter)
        }
        receiverRegistered = true
    }

    private fun unregisterReceiverLocked() {
        if (!receiverRegistered) return
        receiverRegistered = false
        try {
            appContext.unregisterReceiver(receiver)
        } catch (_: IllegalArgumentException) {
        }
    }

    private fun transitionStateLocked(state: UsbImuState): UsbImuState? {
        if (state == currentState) return null
        currentState = state
        return state
    }

    private fun notifyState(state: UsbImuState?) {
        if (state != null) {
            onStateChange(state)
        }
    }

    private fun matchDevice(device: UsbDevice): HidImuBinding? {
        val count = device.interfaceCount
        if (count < 2) return null
        val descriptors = ArrayList<HidInterfaceDescriptor>(count)
        for (i in 0 until count) {
            val iface = device.getInterface(i)
            val epCount = iface.endpointCount
            val endpoints = ArrayList<HidEndpointDescriptor>(epCount)
            for (e in 0 until epCount) {
                val ep = iface.getEndpoint(e)
                endpoints.add(
                    HidEndpointDescriptor(
                        address = ep.address,
                        direction = ep.direction,
                        type = ep.type,
                        maxPacketSize = ep.maxPacketSize,
                        interval = ep.interval,
                    ),
                )
            }
            descriptors.add(
                HidInterfaceDescriptor(
                    index = i,
                    id = iface.id,
                    interfaceClass = iface.interfaceClass,
                    interfaceSubclass = iface.interfaceSubclass,
                    interfaceProtocol = iface.interfaceProtocol,
                    endpoints = endpoints,
                ),
            )
        }
        return UsbHidImuCodec.matchInterfaces(descriptors)
    }

    private fun extractUsbDevice(intent: Intent): UsbDevice? = try {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            intent.getParcelableExtra(UsbManager.EXTRA_DEVICE, UsbDevice::class.java)
        } else {
            @Suppress("DEPRECATION")
            intent.getParcelableExtra<UsbDevice>(UsbManager.EXTRA_DEVICE)
        }
    } catch (_: RuntimeException) {
        null
    }

    companion object {
        private const val TAG = "LumeBoxUsbImu"
        private const val EXTRA_PERMISSION_NONCE = "org.lumeworkspace.box.extra.USB_PERMISSION_NONCE"
        private const val CMD_TIMEOUT_MS = 400
        private const val CMD_FLUSH_TIMEOUT_MS = 200
        private const val STREAM_READ_TIMEOUT_MS = 50
        private const val MAX_CONSECUTIVE_READ_ERRORS = 60
        private const val IDLE_REARM_BACKOFF_MS = 1000L
        private const val MAX_REENABLE_FAILURES = 10
        private const val DIAG_LOG_INTERVAL_NS = 500_000_000L
        private const val DECODE_WARN_STREAK = 200
        private const val DECODE_WARN_REPEAT = 1000
        private const val STOP_JOIN_TIMEOUT_MS = 350L
    }
}
