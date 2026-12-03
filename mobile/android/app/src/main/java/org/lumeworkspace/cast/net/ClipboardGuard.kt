// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.cast.net

import android.content.ClipData
import android.content.ClipDescription
import android.content.ClipboardManager
import android.content.Context
import android.os.Build
import android.os.PersistableBundle
import org.lumeworkspace.cast.MobileTouchBridge
import org.lumeworkspace.cast.TouchBridgeBackend
import java.nio.charset.StandardCharsets

/**
 * Enforces mobile/PROTOCOL.md section 4 clipboard hygiene:
 * - Strictly caps payloads at 64 KiB UTF-8 via MobileTouchBridge.validateClipboard.
 * - Marks sensitive clipboard items with ClipDescription.EXTRA_IS_SENSITIVE so Android's
 *   clipboard overlay masks passwords/OTPs.
 * - Never logs clipboard contents.
 */
object ClipboardGuard {
    const val EXTRA_IS_SENSITIVE_COMPAT = "android.content.extra.IS_SENSITIVE"

    fun isValidPayload(
        text: String,
        sensitive: Boolean,
        backend: TouchBridgeBackend = MobileTouchBridge.defaultBackend(),
    ): Boolean {
        val bytes = text.toByteArray(StandardCharsets.UTF_8)
        return MobileTouchBridge.validateClipboard(bytes, sensitive, backend) == MobileTouchBridge.STATUS_OK
    }

    fun applyToAndroidClipboard(
        context: Context,
        text: String,
        sensitive: Boolean,
        backend: TouchBridgeBackend = MobileTouchBridge.defaultBackend(),
    ): Boolean {
        if (!isValidPayload(text, sensitive, backend)) {
            return false
        }
        val cm = context.getSystemService(Context.CLIPBOARD_SERVICE) as? ClipboardManager ?: return false
        val clip = ClipData.newPlainText("LumeCast", text)
        if (sensitive) {
            val extras = PersistableBundle().apply {
                val key = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
                    ClipDescription.EXTRA_IS_SENSITIVE
                } else {
                    EXTRA_IS_SENSITIVE_COMPAT
                }
                putBoolean(key, true)
            }
            clip.description.extras = extras
        }
        cm.setPrimaryClip(clip)
        return true
    }
}
