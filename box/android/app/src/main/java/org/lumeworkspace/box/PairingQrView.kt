// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.box

import android.content.Context
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.view.View

/**
 * Draws a [QrCode] as a square on white with the standard four-module quiet zone.
 * Modules snap to whole pixels so edges stay sharp when the stereo overlay copies
 * the panel into each eye.
 */
internal class PairingQrView(context: Context) : View(context) {
    private val dark = Paint().apply {
        color = DARK_MODULE
        isAntiAlias = false
        style = Paint.Style.FILL
    }

    var code: QrCode? = null
        set(value) {
            if (field !== value) {
                field = value
                invalidate()
            }
        }

    override fun onMeasure(widthMeasureSpec: Int, heightMeasureSpec: Int) {
        val width = MeasureSpec.getSize(widthMeasureSpec)
        val side = if (MeasureSpec.getMode(widthMeasureSpec) == MeasureSpec.UNSPECIFIED) suggestedMinimumWidth else width
        setMeasuredDimension(side, side)
    }

    override fun onDraw(canvas: Canvas) {
        val qr = code ?: return
        val side = minOf(width, height)
        val modulesAcross = qr.size + QUIET_ZONE * 2
        val module = side / modulesAcross
        if (module <= 0) return
        val drawn = module * modulesAcross
        val left = (width - drawn) / 2
        val top = (height - drawn) / 2
        dark.color = Color.WHITE
        canvas.drawRect(left.toFloat(), top.toFloat(), (left + drawn).toFloat(), (top + drawn).toFloat(), dark)
        dark.color = DARK_MODULE
        val origin = QUIET_ZONE * module
        for (y in 0 until qr.size) {
            var x = 0
            while (x < qr.size) {
                if (!qr[x, y]) {
                    x++
                    continue
                }
                val start = x
                while (x < qr.size && qr[x, y]) x++
                // One rectangle per horizontal run keeps the draw call count low.
                canvas.drawRect(
                    (left + origin + start * module).toFloat(),
                    (top + origin + y * module).toFloat(),
                    (left + origin + x * module).toFloat(),
                    (top + origin + (y + 1) * module).toFloat(),
                    dark,
                )
            }
        }
    }

    private companion object {
        const val QUIET_ZONE = 4
        val DARK_MODULE = Color.rgb(0x0B, 0x0F, 0x14)
    }
}
