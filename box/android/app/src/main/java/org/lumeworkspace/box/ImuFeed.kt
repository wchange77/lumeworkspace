// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.box

import android.hardware.Sensor
import android.hardware.SensorEvent
import android.hardware.SensorEventListener
import android.hardware.SensorManager
import android.os.Handler
import android.os.SystemClock
import android.view.Surface
import kotlin.math.atan2
import kotlin.math.sqrt

/** Generic Android sensors, including dynamic sensors exposed by a USB host driver. */
internal class ImuFeed(
    private val manager: SensorManager,
    private val handler: Handler,
    private val onMountingReset: () -> Unit = {},
    private val sample: (Float, Float, Float, Float, Float, Float, Long) -> Unit,
) : SensorEventListener {
    var rotation: Int = Surface.ROTATION_0
        set(value) {
            if (field != value) {
                field = value
                mounting.reset()
                defaultGravity.fill(0f)
                previousTime = 0L
            }
        }
    private var dynamicGyro: Sensor? = null
    private var secondaryGyro: Sensor? = null
    private var defaultGyro: Sensor? = null
    private var dynamicTilt: Sensor? = null
    private var secondaryTilt: Sensor? = null
    private var defaultTilt: Sensor? = null
    private val dynamicGravity = floatArrayOf(0f, 0f, 0f)
    private val secondaryGravity = floatArrayOf(0f, 0f, 0f)
    private val defaultGravity = floatArrayOf(0f, 0f, 0f)
    private val selector = GyroSourceSelector()
    private val matrix = FloatArray(9)
    private val previous = FloatArray(4)
    private val quaternion = FloatArray(4)
    private val mounting = MountingAlignment()
    private var previousTime = 0L
    private var clockDelta = 0L

    private val dynamic = object : SensorManager.DynamicSensorCallback() {
        override fun onDynamicSensorConnected(sensor: Sensor) = selectSensors()
        override fun onDynamicSensorDisconnected(sensor: Sensor) = selectSensors()
    }

    fun start() {
        clockDelta = System.nanoTime() - SystemClock.elapsedRealtimeNanos()
        if (manager.isDynamicSensorDiscoverySupported) {
            manager.registerDynamicSensorCallback(dynamic, handler)
        }
        selectSensors()
    }

    fun stop() {
        manager.unregisterListener(this)
        if (manager.isDynamicSensorDiscoverySupported) manager.unregisterDynamicSensorCallback(dynamic)
    }

    fun recenterTilt() {
        mounting.requestRecenter()
    }

    private fun selectSensors() {
        manager.unregisterListener(this)
        dynamicGyro = null
        secondaryGyro = null
        defaultGyro = null
        dynamicTilt = null
        secondaryTilt = null
        defaultTilt = null
        dynamicGravity.fill(0f)
        secondaryGravity.fill(0f)
        defaultGravity.fill(0f)
        selector.reset()
        mounting.reset()
        previousTime = 0

        val dynamicGyros = if (manager.isDynamicSensorDiscoverySupported) {
            manager.getDynamicSensorList(Sensor.TYPE_GYROSCOPE)
        } else {
            emptyList()
        }
        val staticGyros = manager.getSensorList(Sensor.TYPE_GYROSCOPE)
        val defaultStaticGyro = manager.getDefaultSensor(Sensor.TYPE_GYROSCOPE)
        val candidates = orderGyroCandidates(dynamicGyros, staticGyros, defaultStaticGyro) { it.isWakeUpSensor }

        // Always keep DEFAULT_STATIC active as a live baseline; DYNAMIC and SECONDARY_STATIC are
        // also registered when present and promoted only while they actively emit SensorEvents.
        dynamicGyro = candidates
            .asSequence()
            .filter { it.source == GyroCandidateSource.DYNAMIC }
            .map { it.sensor }
            .firstOrNull { manager.registerListener(this, it, 5_000, handler) }
        secondaryGyro = candidates
            .asSequence()
            .filter { it.source == GyroCandidateSource.SECONDARY_STATIC }
            .map { it.sensor }
            .firstOrNull { manager.registerListener(this, it, 5_000, handler) }
        defaultGyro = candidates
            .asSequence()
            .filter { it.source == GyroCandidateSource.DEFAULT_STATIC }
            .map { it.sensor }
            .firstOrNull { manager.registerListener(this, it, 5_000, handler) }

        if (dynamicGyro != null) {
            val dynamicTilts = manager.getDynamicSensorList(Sensor.TYPE_GRAVITY) +
                manager.getDynamicSensorList(Sensor.TYPE_ACCELEROMETER)
            dynamicTilt = dynamicTilts.firstOrNull { manager.registerListener(this, it, 5_000, handler) }
        }
        if (secondaryGyro != null) {
            val secondaryTilts = selectNonDefaultStaticSensors(
                manager.getSensorList(Sensor.TYPE_GRAVITY),
                manager.getDefaultSensor(Sensor.TYPE_GRAVITY),
            ) { it.isWakeUpSensor } +
                selectNonDefaultStaticSensors(
                    manager.getSensorList(Sensor.TYPE_ACCELEROMETER),
                    manager.getDefaultSensor(Sensor.TYPE_ACCELEROMETER),
                ) { it.isWakeUpSensor }
            secondaryTilt = secondaryTilts.firstOrNull { manager.registerListener(this, it, 5_000, handler) }
        }
        val defaultTilts = listOfNotNull(
            manager.getDefaultSensor(Sensor.TYPE_ROTATION_VECTOR),
            manager.getDefaultSensor(Sensor.TYPE_GRAVITY),
            manager.getDefaultSensor(Sensor.TYPE_ACCELEROMETER),
        )
        defaultTilt = defaultTilts.firstOrNull { manager.registerListener(this, it, 5_000, handler) }
    }

    override fun onAccuracyChanged(sensor: Sensor, accuracy: Int) {}

    override fun onSensorChanged(event: SensorEvent) {
        val v = event.values
        val timestamp = event.timestamp + clockDelta
        val nowNs = System.nanoTime()
        val sensor = event.sensor
        when (sensor) {
            dynamicGyro -> {
                if (selector.shouldEmit(GyroCandidateSource.DYNAMIC, nowNs)) {
                    send(GyroCandidateSource.DYNAMIC, v[0], v[1], v[2], dynamicGravity, timestamp)
                }
            }
            secondaryGyro -> {
                if (selector.shouldEmit(GyroCandidateSource.SECONDARY_STATIC, nowNs)) {
                    send(GyroCandidateSource.SECONDARY_STATIC, v[0], v[1], v[2], secondaryGravity, timestamp)
                }
            }
            defaultGyro -> {
                if (selector.shouldEmit(GyroCandidateSource.DEFAULT_STATIC, nowNs)) {
                    send(GyroCandidateSource.DEFAULT_STATIC, v[0], v[1], v[2], defaultGravity, timestamp)
                }
            }
            dynamicTilt -> {
                if (v.size >= 3) v.copyInto(dynamicGravity, endIndex = 3)
            }
            secondaryTilt -> {
                if (v.size >= 3) v.copyInto(secondaryGravity, endIndex = 3)
            }
            defaultTilt -> {
                when (sensor.type) {
                    Sensor.TYPE_ROTATION_VECTOR -> {
                        SensorManager.getRotationMatrixFromVector(matrix, v)
                        for (axis in 0..2) defaultGravity[axis] = matrix[6 + axis] * SensorManager.GRAVITY_EARTH
                        if (defaultGyro == null && selector.shouldEmit(GyroCandidateSource.DEFAULT_STATIC, nowNs)) {
                            rotationVelocity(v, timestamp)
                        }
                    }
                    Sensor.TYPE_ACCELEROMETER, Sensor.TYPE_GRAVITY -> {
                        if (v.size >= 3) v.copyInto(defaultGravity, endIndex = 3)
                        if (defaultGyro == null && selector.shouldEmit(GyroCandidateSource.DEFAULT_STATIC, nowNs)) {
                            send(GyroCandidateSource.DEFAULT_STATIC, 0f, 0f, 0f, defaultGravity, timestamp)
                        }
                    }
                }
            }
        }
    }

    private fun rotationVelocity(vector: FloatArray, timestamp: Long) {
        SensorManager.getQuaternionFromVector(quaternion, vector)
        val (w, x, y, z) = quaternion
        val (pw, px, py, pz) = previous
        val dt = timestamp - previousTime
        if (previousTime != 0L && dt in 1..100_000_000L) {
            val dw = pw * w + px * x + py * y + pz * z
            val dx = pw * x - px * w - py * z + pz * y
            val dy = pw * y - py * w - pz * x + px * z
            val dz = pw * z - pz * w - px * y + py * x
            val length = sqrt(dx * dx + dy * dy + dz * dz)
            if (length > 1e-6f) {
                val sign = if (dw < 0) -1f else 1f
                val rate = sign * 2f * atan2(length, kotlin.math.abs(dw)) / (length * dt * 1e-9f)
                send(GyroCandidateSource.DEFAULT_STATIC, dx * rate, dy * rate, dz * rate, defaultGravity, timestamp)
            } else {
                send(GyroCandidateSource.DEFAULT_STATIC, 0f, 0f, 0f, defaultGravity, timestamp)
            }
        }
        quaternion.copyInto(previous)
        previousTime = timestamp
    }

    private fun send(
        source: GyroCandidateSource,
        x: Float, y: Float, z: Float,
        gravityVec: FloatArray,
        timestamp: Long,
    ) {
        val external = source != GyroCandidateSource.DEFAULT_STATIC
        val ax = gravityVec[0]
        val ay = gravityVec[1]
        val az = gravityVec[2]
        toHeadAxes(rotation, external, x, y, z, ax, ay, az) { gx, gy, gz, hx, hy, hz ->
            mounting.align(external, gx, gy, gz, hx, hy, hz, timestamp, onMountingReset) {
                    agx, agy, agz, ahx, ahy, ahz ->
                sample(agx, agy, agz, ahx, ahy, ahz, timestamp)
            }
        }
    }
}

internal class GyroSourceSelector(
    private val promotionTimeoutNs: Long = 500_000_000L,
) {
    private var hasDynamic = false
    private var lastDynamicNs = 0L
    private var hasSecondary = false
    private var lastSecondaryNs = 0L

    fun reset() {
        hasDynamic = false
        lastDynamicNs = 0L
        hasSecondary = false
        lastSecondaryNs = 0L
    }

    fun shouldEmit(source: GyroCandidateSource, nowNs: Long): Boolean {
        val dynamicLive = isLive(hasDynamic, lastDynamicNs, nowNs)
        val secondaryLive = isLive(hasSecondary, lastSecondaryNs, nowNs)
        return when (source) {
            GyroCandidateSource.DYNAMIC -> {
                hasDynamic = true
                lastDynamicNs = nowNs
                true
            }
            GyroCandidateSource.SECONDARY_STATIC -> {
                if (dynamicLive) return false
                hasSecondary = true
                lastSecondaryNs = nowNs
                true
            }
            GyroCandidateSource.DEFAULT_STATIC -> !dynamicLive && !secondaryLive
        }
    }

    private fun isLive(seen: Boolean, lastNs: Long, nowNs: Long): Boolean =
        seen && nowNs >= lastNs && (nowNs - lastNs) <= promotionTimeoutNs
}

internal enum class GyroCandidateSource {
    DYNAMIC,
    SECONDARY_STATIC,
    DEFAULT_STATIC,
}

internal data class GyroCandidate<T>(
    val sensor: T,
    val source: GyroCandidateSource,
) {
    val isExternalHeadFrame: Boolean
        get() = source != GyroCandidateSource.DEFAULT_STATIC
}

internal fun <T> selectNonDefaultStaticSensors(
    allStaticSensors: List<T>,
    defaultSensor: T?,
    isWakeUp: (T) -> Boolean = { false },
): List<T> {
    val result = mutableListOf<T>()
    val seen = LinkedHashSet<T>()
    for (sensor in allStaticSensors) {
        if (sensor != defaultSensor && !isWakeUp(sensor) && seen.add(sensor)) {
            result.add(sensor)
        }
    }
    return result
}

internal fun <T> orderGyroCandidates(
    dynamicSensors: List<T>,
    allStaticSensors: List<T>,
    defaultSensor: T?,
    isWakeUp: (T) -> Boolean = { false },
): List<GyroCandidate<T>> {
    val result = mutableListOf<GyroCandidate<T>>()
    val seen = LinkedHashSet<T>()
    for (sensor in dynamicSensors) {
        if (seen.add(sensor)) {
            result.add(GyroCandidate(sensor, GyroCandidateSource.DYNAMIC))
        }
    }
    for (sensor in selectNonDefaultStaticSensors(allStaticSensors, defaultSensor, isWakeUp)) {
        if (seen.add(sensor)) {
            result.add(GyroCandidate(sensor, GyroCandidateSource.SECONDARY_STATIC))
        }
    }
    if (defaultSensor != null && seen.add(defaultSensor)) {
        result.add(GyroCandidate(defaultSensor, GyroCandidateSource.DEFAULT_STATIC))
    }
    return result
}

/**
 * Calibrates non-upright resting postures (e.g., an AR box lying flat on a desk where
 * internal accelerometer gravity is along +Z instead of +Y, or reclined seating after
 * Recenter) so the 3D workspace stays leveled straight ahead instead of pitching -90 deg
 * toward the floor. Automatically clears back to identity when the device is held upright.
 */
internal class MountingAlignment {
    private var qw = 1f
    private var qx = 0f
    private var qy = 0f
    private var qz = 0f
    private var calibrated = false
    private var forceRecenter = false
    private var hasUprightSince = false
    private var uprightSinceNs = 0L

    fun reset() {
        setIdentity()
        calibrated = false
        forceRecenter = false
        hasUprightSince = false
        uprightSinceNs = 0L
    }

    fun requestRecenter() {
        forceRecenter = true
        hasUprightSince = false
        uprightSinceNs = 0L
    }

    val isIdentity: Boolean
        get() = qw == 1f && qx == 0f && qy == 0f && qz == 0f

    fun align(
        external: Boolean,
        gx: Float, gy: Float, gz: Float,
        ax: Float, ay: Float, az: Float,
        timestampNs: Long,
        onBasisReset: () -> Unit,
        out: (Float, Float, Float, Float, Float, Float) -> Unit,
    ) {
        if (external) {
            out(gx, gy, gz, ax, ay, az)
            return
        }
        val mag = sqrt(ax * ax + ay * ay + az * az)
        if (mag in 7.8f..11.8f) {
            val inv = 1f / mag
            val ux = ax * inv
            val uy = ay * inv
            val uz = az * inv
            if (forceRecenter) {
                forceRecenter = false
                calibrated = true
                hasUprightSince = false
                uprightSinceNs = 0L
                if (uy >= RECENTER_IDENTITY_UY) setIdentity() else setShortestArcToUp(ux, uy, uz)
            } else if (!calibrated) {
                calibrated = true
                if (uy < AUTO_CALIBRATE_UY) setShortestArcToUp(ux, uy, uz) else setIdentity()
            } else if (!isIdentity) {
                // Strictly tighter than RECENTER_IDENTITY_UY so manual Recenter at tilted/reclined
                // angles is never auto-cancelled until the device is held genuinely upright.
                if (uy > UPRIGHT_RESTORE_UY) {
                    if (!hasUprightSince || timestampNs < uprightSinceNs) {
                        hasUprightSince = true
                        uprightSinceNs = timestampNs
                    } else if (timestampNs - uprightSinceNs >= UPRIGHT_RESTORE_NS) {
                        setIdentity()
                        hasUprightSince = false
                        uprightSinceNs = 0L
                        onBasisReset()
                    }
                } else {
                    hasUprightSince = false
                    uprightSinceNs = 0L
                }
            }
        } else {
            hasUprightSince = false
            uprightSinceNs = 0L
        }
        if (isIdentity) {
            out(gx, gy, gz, ax, ay, az)
            return
        }
        val rgx = rotateX(gx, gy, gz)
        val rgy = rotateY(gx, gy, gz)
        val rgz = rotateZ(gx, gy, gz)
        val rax = rotateX(ax, ay, az)
        val ray = rotateY(ax, ay, az)
        val raz = rotateZ(ax, ay, az)
        out(rgx, rgy, rgz, rax, ray, raz)
    }

    private fun setIdentity() {
        qw = 1f
        qx = 0f
        qy = 0f
        qz = 0f
    }

    private fun setShortestArcToUp(ux: Float, uy: Float, uz: Float) {
        if (uy > 0.99999f) {
            setIdentity()
            return
        }
        if (uy < -0.99999f) {
            qw = 0f
            qx = 1f
            qy = 0f
            qz = 0f
            return
        }
        // Shortest-arc quaternion from unit u to +Y=(0,1,0): cross(u, +Y) = (-uz, 0, ux), w = 1 + uy.
        val w = 1f + uy
        val x = -uz
        val y = 0f
        val z = ux
        val norm = sqrt(w * w + x * x + y * y + z * z)
        if (norm > 1e-6f) {
            val inv = 1f / norm
            qw = w * inv
            qx = x * inv
            qy = y * inv
            qz = z * inv
        } else {
            setIdentity()
        }
    }

    private fun rotateX(vx: Float, vy: Float, vz: Float): Float {
        val tx = 2f * (qy * vz - qz * vy)
        val ty = 2f * (qz * vx - qx * vz)
        val tz = 2f * (qx * vy - qy * vx)
        return vx + qw * tx + (qy * tz - qz * ty)
    }

    private fun rotateY(vx: Float, vy: Float, vz: Float): Float {
        val tx = 2f * (qy * vz - qz * vy)
        val ty = 2f * (qz * vx - qx * vz)
        val tz = 2f * (qx * vy - qy * vx)
        return vy + qw * ty + (qz * tx - qx * tz)
    }

    private fun rotateZ(vx: Float, vy: Float, vz: Float): Float {
        val tx = 2f * (qy * vz - qz * vy)
        val ty = 2f * (qz * vx - qx * vz)
        val tz = 2f * (qx * vy - qy * vx)
        return vz + qw * tz + (qx * ty - qy * tx)
    }

    companion object {
        private const val AUTO_CALIBRATE_UY = 0.70f
        private const val RECENTER_IDENTITY_UY = 0.96f
        private const val UPRIGHT_RESTORE_UY = 0.97f
        private const val UPRIGHT_RESTORE_NS = 400_000_000L
    }
}

internal inline fun toHeadAxes(
    rotation: Int,
    external: Boolean,
    x: Float, y: Float, z: Float,
    ax: Float, ay: Float, az: Float,
    sample: (Float, Float, Float, Float, Float, Float) -> Unit,
) {
    when (if (external) Surface.ROTATION_0 else rotation) {
        Surface.ROTATION_90 -> sample(-y, x, z, -ay, ax, az)
        Surface.ROTATION_180 -> sample(-x, -y, z, -ax, -ay, az)
        Surface.ROTATION_270 -> sample(y, -x, z, ay, -ax, az)
        else -> sample(x, y, z, ax, ay, az)
    }
}
