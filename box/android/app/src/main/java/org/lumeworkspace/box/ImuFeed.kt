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
    private val sample: (Float, Float, Float, Float, Float, Float, Long) -> Unit,
) : SensorEventListener {
    var rotation = Surface.ROTATION_0
    private var gyro: Sensor? = null
    private val gravity = floatArrayOf(0f, 0f, 0f)
    private val matrix = FloatArray(9)
    private val previous = FloatArray(4)
    private val quaternion = FloatArray(4)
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

    private fun selectSensors() {
        manager.unregisterListener(this)
        gravity.fill(0f)
        previousTime = 0
        val external = manager.getDynamicSensorList(Sensor.TYPE_GYROSCOPE).firstOrNull()
            ?.takeIf { manager.registerListener(this, it, 5_000, handler) }
        gyro = external ?: manager.getDefaultSensor(Sensor.TYPE_GYROSCOPE)
            ?.takeIf { manager.registerListener(this, it, 5_000, handler) }
        val tilt = if (external != null) {
            manager.getDynamicSensorList(Sensor.TYPE_GRAVITY).firstOrNull()
                ?: manager.getDynamicSensorList(Sensor.TYPE_ACCELEROMETER).firstOrNull()
        } else {
            manager.getDefaultSensor(Sensor.TYPE_ROTATION_VECTOR)
                ?: manager.getDefaultSensor(Sensor.TYPE_GRAVITY)
                ?: manager.getDefaultSensor(Sensor.TYPE_ACCELEROMETER)
        }
        tilt?.let { manager.registerListener(this, it, 5_000, handler) }
    }

    override fun onAccuracyChanged(sensor: Sensor, accuracy: Int) {}

    override fun onSensorChanged(event: SensorEvent) {
        val v = event.values
        val timestamp = event.timestamp + clockDelta
        when (event.sensor.type) {
            Sensor.TYPE_GYROSCOPE -> send(v[0], v[1], v[2], timestamp)
            Sensor.TYPE_ROTATION_VECTOR -> {
                SensorManager.getRotationMatrixFromVector(matrix, v)
                for (axis in 0..2) gravity[axis] = matrix[6 + axis] * SensorManager.GRAVITY_EARTH
                if (gyro == null) rotationVelocity(v, timestamp)
            }
            Sensor.TYPE_ACCELEROMETER, Sensor.TYPE_GRAVITY -> {
                v.copyInto(gravity, endIndex = 3)
                if (gyro == null) send(0f, 0f, 0f, timestamp)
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
                send(dx * rate, dy * rate, dz * rate, timestamp)
            } else {
                send(0f, 0f, 0f, timestamp)
            }
        }
        quaternion.copyInto(previous)
        previousTime = timestamp
    }

    private fun send(x: Float, y: Float, z: Float, timestamp: Long) {
        val (ax, ay, az) = gravity
        toHeadAxes(rotation, gyro?.isDynamicSensor == true, x, y, z, ax, ay, az) { gx, gy, gz, hx, hy, hz ->
            sample(gx, gy, gz, hx, hy, hz, timestamp)
        }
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
