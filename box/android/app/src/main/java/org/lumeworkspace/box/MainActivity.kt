// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.box

import android.app.Activity
import android.app.AlertDialog
import android.content.ActivityNotFoundException
import android.content.Intent
import android.graphics.Color
import android.graphics.Typeface
import android.graphics.drawable.GradientDrawable
import android.hardware.SensorManager
import android.os.Build
import android.os.Bundle
import android.view.Gravity
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.View
import android.view.WindowInsets
import android.view.WindowInsetsController
import android.view.WindowManager
import android.widget.Button
import android.widget.FrameLayout
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.Switch
import android.widget.TextView
import java.nio.ByteBuffer
import java.util.concurrent.Executors

class MainActivity : Activity(), SurfaceHolder.Callback {
    private lateinit var renderer: RenderHost
    private lateinit var hub: HubSession
    private lateinit var surfaceView: SurfaceView
    private lateinit var hubText: TextView
    private lateinit var pairingText: TextView
    private lateinit var tilesText: TextView
    private lateinit var renderText: TextView
    private lateinit var profileText: TextView
    private lateinit var pairingButton: Button
    private val documents = Executors.newSingleThreadExecutor()
    private var visible = false
    private var localVideo = false
    private var dualRow = false
    private var hubStatus = HubStatus("Starting Hub")
    private var receivers = emptyMap<Int, Int>()

    override fun onCreate(state: Bundle?) {
        super.onCreate(state)
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        val preview = assets.open("preview.json").bufferedReader().use { it.readText() }
        surfaceView = SurfaceView(this)
        val root = FrameLayout(this).apply {
            setBackgroundColor(Color.rgb(9, 16, 28))
            addView(surfaceView, FrameLayout.LayoutParams(-1, -1))
        }
        addControls(root, preview)
        renderer = RenderHost(getSystemService(SensorManager::class.java), preview) { text, ports ->
            runOnUiThread {
                if (visible) {
                    renderText.text = text
                    receivers = ports
                    showTiles()
                }
            }
        }
        hub = HubSession(this) { update ->
            runOnUiThread {
                if (visible) updateHub(update)
            }
        }
        surfaceView.holder.addCallback(this)
        setContentView(root)
        immerse()
    }

    override fun onStart() {
        super.onStart()
        visible = true
        updateHub(HubStatus("Starting Hub"))
        hub.start()
        renderer.resume()
    }

    override fun onStop() {
        visible = false
        hub.stop()
        renderer.pause()
        super.onStop()
    }

    override fun onDestroy() {
        documents.shutdownNow()
        hub.close()
        surfaceView.holder.removeCallback(this)
        renderer.close()
        super.onDestroy()
    }

    override fun onWindowFocusChanged(hasFocus: Boolean) {
        super.onWindowFocusChanged(hasFocus)
        if (hasFocus) immerse()
    }

    @Suppress("DEPRECATION")
    private fun immerse() {
        if (Build.VERSION.SDK_INT >= 30) {
            window.insetsController?.apply {
                systemBarsBehavior = WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
                hide(WindowInsets.Type.systemBars())
            }
        } else {
            window.decorView.systemUiVisibility =
                View.SYSTEM_UI_FLAG_FULLSCREEN or View.SYSTEM_UI_FLAG_HIDE_NAVIGATION or
                    View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY
        }
    }

    override fun surfaceCreated(holder: SurfaceHolder) {}

    @Suppress("DEPRECATION")
    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {
        val display = windowManager.defaultDisplay
        renderer.setSurface(holder.surface, display.refreshRate, display.rotation)
    }

    override fun surfaceDestroyed(holder: SurfaceHolder) {
        renderer.clearSurface()
    }

    private fun addControls(root: FrameLayout, preview: String) {
        val content = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(dp(16), dp(10), dp(16), dp(12))
        }
        val panel = ScrollView(this).apply {
            addView(content)
            background = GradientDrawable().apply {
                setColor(Color.rgb(21, 31, 46))
                cornerRadius = dp(14).toFloat()
            }
        }
        root.addView(panel, FrameLayout.LayoutParams(dp(340), -1, Gravity.END).apply {
            setMargins(dp(10), dp(58), dp(10), dp(10))
        })
        root.addView(Button(this).apply {
            text = "Hide controls"
            setOnClickListener {
                panel.visibility = if (panel.visibility == View.VISIBLE) View.GONE else View.VISIBLE
                text = if (panel.visibility == View.VISIBLE) "Hide controls" else "Show controls"
            }
        }, FrameLayout.LayoutParams(-2, -2, Gravity.TOP or Gravity.END).apply {
            setMargins(dp(8), dp(6), dp(10), 0)
        })

        content.addView(label("LumeBox", 22, bold = true))
        renderText = label("Preparing display")
        profileText = label("Generic preview profile")
        content.addView(renderText)
        content.addView(profileText)
        content.addView(row(button("Open profile") { chooseProfile() }, button("Reset profile") {
            renderer.useProfile(preview) { ok ->
                runOnUiThread { if (ok) profileText.text = "Generic preview profile" }
            }
        }))
        val layout = button("Layout · Theater arc") {}
        layout.setOnClickListener {
            dualRow = !dualRow
            renderer.setLayout(if (dualRow) LumeBox.DUAL_ROW else LumeBox.THEATER_ARC)
            layout.text = if (dualRow) "Layout · Dual row" else "Layout · Theater arc"
        }
        content.addView(row(layout, button("Recenter") { renderer.recenter() }))

        hubText = label("Starting Hub")
        pairingText = label("Pairing is off").apply { setTextIsSelectable(true) }
        tilesText = label("No connected tiles").apply { setTextIsSelectable(true) }
        content.addView(hubText)
        pairingButton = button("Open pairing") {
            if (hubStatus.pairing == null) hub.openPairing() else hub.closePairing()
        }
        content.addView(pairingButton)
        content.addView(pairingText)
        content.addView(tilesText)
        content.addView(Switch(this).apply {
            text = "Local video via ADB"
            minHeight = dp(48)
            setOnCheckedChangeListener { _, checked ->
                localVideo = checked
                renderer.setTiles(hubStatus.tiles, localVideo)
            }
        })
        content.addView(button("About and license") { showLicense() })
    }

    private fun updateHub(state: HubStatus) {
        hubStatus = state
        hubText.text = state.message
        pairingButton.isEnabled = state.ready
        pairingButton.text = if (state.pairing == null) "Open pairing" else "Close pairing"
        pairingText.text = state.pairing?.let {
            val address = it.uri?.toString() ?: "Connect to a LAN to share a pairing URI."
            "Pairing code  ${it.code}\n$address"
        } ?: "Pairing is off"
        showTiles()
        renderer.setTiles(state.tiles, localVideo)
    }

    private fun showTiles() {
        tilesText.text = hubStatus.tiles.joinToString("\n") {
            val connection = if (it.online) "connected" else "offline"
            val port = receivers[it.id]?.let { port -> " · TCP $port" }.orEmpty()
            "Tile ${it.id} · $connection$port"
        }.ifEmpty { "No connected tiles" }
    }

    @Suppress("DEPRECATION")
    private fun chooseProfile() {
        val intent = Intent(Intent.ACTION_OPEN_DOCUMENT).apply {
            addCategory(Intent.CATEGORY_OPENABLE)
            type = "application/json"
        }
        try {
            startActivityForResult(intent, PICK_PROFILE)
        } catch (_: ActivityNotFoundException) {
            profileText.text = "No document picker is available"
        }
    }

    @Deprecated("Uses the platform document picker on API 28 and later.")
    override fun onActivityResult(requestCode: Int, resultCode: Int, data: Intent?) {
        super.onActivityResult(requestCode, resultCode, data)
        val uri = data?.data
        if (requestCode != PICK_PROFILE || resultCode != RESULT_OK || uri == null) return
        documents.execute {
            val json = try {
                contentResolver.openInputStream(uri)?.use { input ->
                    val bytes = ByteArray(4097)
                    var size = 0
                    while (size < bytes.size) {
                        val count = input.read(bytes, size, bytes.size - size)
                        if (count <= 0) break
                        size += count
                    }
                    if (size > 4096) null else Charsets.UTF_8.newDecoder().decode(ByteBuffer.wrap(bytes, 0, size)).toString()
                }
            } catch (_: Exception) {
                null
            }
            if (json == null) {
                runOnUiThread { profileText.text = "Choose a UTF-8 JSON profile up to 4 KiB" }
            } else {
                renderer.useProfile(json) { ok ->
                    runOnUiThread {
                        profileText.text = if (ok) "External profile loaded" else "Invalid GlassesProfile"
                    }
                }
            }
        }
    }

    private fun showLicense() {
        val notice = label("LumeBox 0.3.0  ·  GPL-3.0-only\n\n" +
            assets.open("LICENSE").bufferedReader().use { it.readText() } + "\n\n" +
            assets.open("THIRD_PARTY_NOTICES.md").bufferedReader().use { it.readText() }).apply {
            setPadding(dp(18), dp(8), dp(18), dp(8))
            setTextIsSelectable(true)
        }
        AlertDialog.Builder(this).setTitle("About LumeBox")
            .setView(ScrollView(this).apply { addView(notice) })
            .setPositiveButton("Close", null).show()
    }

    private fun button(title: String, action: () -> Unit) = Button(this).apply {
        text = title
        isAllCaps = false
        setOnClickListener { action() }
    }

    private fun row(first: View, second: View) = LinearLayout(this).apply {
        addView(first, LinearLayout.LayoutParams(0, -2, 1f))
        addView(second, LinearLayout.LayoutParams(0, -2, 1f))
    }

    private fun label(value: String, size: Int = 14, bold: Boolean = false) = TextView(this).apply {
        text = value
        textSize = size.toFloat()
        setTextColor(Color.rgb(231, 238, 246))
        if (bold) setTypeface(typeface, Typeface.BOLD)
        setPadding(0, dp(3), 0, dp(5))
    }

    private fun dp(value: Int) = (value * resources.displayMetrics.density + 0.5f).toInt()

    companion object {
        private const val PICK_PROFILE = 1
    }
}
