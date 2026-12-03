// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.box

import android.app.Activity
import android.app.AlertDialog
import android.content.ActivityNotFoundException
import android.content.ClipData
import android.content.ClipboardManager
import android.content.Intent
import android.content.res.ColorStateList
import android.graphics.Color
import android.graphics.Typeface
import android.graphics.drawable.GradientDrawable
import android.graphics.drawable.StateListDrawable
import android.hardware.SensorManager
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.text.TextUtils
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
import java.time.Instant
import java.util.concurrent.Executors
import java.util.concurrent.RejectedExecutionException

class MainActivity : Activity(), SurfaceHolder.Callback {
    private lateinit var renderer: RenderHost
    private lateinit var hub: HubSession
    private lateinit var airplay: AirPlaySession
    private lateinit var surfaceView: SurfaceView
    private lateinit var stereoOverlay: StereoOverlayFrame
    private lateinit var overlayColumn: LinearLayout
    private lateinit var hubText: TextView
    private lateinit var pairingText: TextView
    private lateinit var pairingFeedbackText: TextView
    private lateinit var tilesText: TextView
    private lateinit var airplayText: TextView
    private lateinit var renderText: TextView
    private lateinit var profileText: TextView
    private lateinit var displayModeButton: Button
    private lateinit var resetProfileButton: Button
    private lateinit var retryHubButton: Button
    private lateinit var pairingButton: Button
    private lateinit var copyPairingButton: Button
    private lateinit var airplayButton: Button
    private lateinit var airplayPinButton: Button
    private lateinit var licenseButton: Button

    private val documents = Executors.newSingleThreadExecutor()
    private val mainHandler = Handler(Looper.getMainLooper())
    private val buttonRows = mutableListOf<LinearLayout>()

    private var buttonRowsStacked = false
    private var visible = false
    private var localVideo = false
    private var dualRow = false
    private var airplayEnabled = true
    private var airplayPinRequired = false
    private var displayMode = BoxDisplayMode.STEREO_SBS
    private var surfaceWidth = 0
    private var surfaceHeight = 0
    private var surfaceRefreshHz = 60f
    private var externalProfileActive = false
    private var externalProfileLoading = false
    private var externalProfileJson: String? = null
    private var pairingInFlight = false
    private var hubRetryInFlight = false
    private var licenseLoading = false
    private var pairingTickerRunning = false
    private var pairingRequestSeq = 0L
    private var hubRetrySeq = 0L
    private var profileRequestSeq = 0L
    private var hubStatus = HubStatus("Starting Hub")
    private var receivers = emptyMap<Int, Int>()
    private var licenseDialog: AlertDialog? = null
    @Volatile private var cachedLicenseNotice: String? = null

    private val pairingTicker = object : Runnable {
        override fun run() {
            if (!visible || isDestroyed) {
                stopPairingTicker()
                return
            }
            val activePairing = hubStatus.pairing
            if (activePairing == null) {
                stopPairingTicker()
                return
            }
            renderPairingDetails(activePairing)
            if (pairingRemainingSeconds(activePairing.expires, Instant.now()) > 0L) {
                mainHandler.postDelayed(this, PAIRING_TICK_MS)
            } else {
                stopPairingTicker()
            }
        }
    }

    private val clearFeedbackRunnable = Runnable {
        if (!isDestroyed) {
            pairingFeedbackText.text = ""
            pairingFeedbackText.visibility = View.GONE
        }
    }

    override fun onCreate(state: Bundle?) {
        super.onCreate(state)
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        window.attributes = window.attributes.apply {
            layoutInDisplayCutoutMode = WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES
        }
        val prefs = getSharedPreferences(PREFS_NAME, MODE_PRIVATE)
        displayMode = BoxDisplayMode.fromPref(prefs.getString(PREF_DISPLAY_MODE, null))
        airplayEnabled = prefs.getBoolean(PREF_AIRPLAY_ENABLED, true)
        airplayPinRequired = prefs.getBoolean(PREF_AIRPLAY_PIN, false)
        surfaceView = SurfaceView(this)
        val root = FrameLayout(this).apply {
            setBackgroundColor(Palette.CANVAS_BG)
            addView(surfaceView, FrameLayout.LayoutParams(-1, -1))
        }
        addControls(root)
        hub = HubSession(this) { update ->
            runOnUiThread {
                if (visible && !isDestroyed) updateHub(update)
            }
        }
        airplay = AirPlaySession(this, hub) { update ->
            runOnUiThread {
                if (visible && !isDestroyed) updateAirPlay(update)
            }
        }
        renderer = RenderHost(getSystemService(SensorManager::class.java), hub) { text, ports ->
            runOnUiThread {
                if (visible && !isDestroyed) {
                    setRenderStatus(text)
                    receivers = ports
                    airplay.setMediaPort(ports[AIRPLAY_TILE_ID] ?: 0)
                    showTiles()
                }
            }
        }
        updateAirPlayControls(
            AirPlayStatus(
                available = airplay.isAvailable,
                enabled = airplayEnabled && airplay.isAvailable,
                pinRequired = airplayPinRequired,
                message = if (airplay.isAvailable) "AirPlay ready on start" else "AirPlay receiver not bundled",
            ),
        )
        val initialProfile = buildCurrentDisplayProfile()
        stereoOverlay.stereoMode = initialProfile.overlayMode
        setProfileStatus(initialProfile.summary, isError = false)
        @Suppress("DEPRECATION")
        val initialRotation = windowManager.defaultDisplay.rotation
        renderer.setInitialProfile(initialProfile.json, initialRotation)
        surfaceView.holder.addCallback(this)
        setContentView(root)
        root.requestApplyInsets()
        immerse()
    }

    override fun onStart() {
        super.onStart()
        visible = true
        pairingInFlight = false
        hubRetryInFlight = false
        updateHub(HubStatus("Starting Hub"))
        renderer.resume()
        airplay.configure(airplayEnabled, airplayPinRequired)
    }

    override fun onResume() {
        super.onResume()
        val activePairing = hubStatus.pairing
        if (visible && activePairing != null) {
            renderPairingDetails(activePairing)
            if (pairingRemainingSeconds(activePairing.expires, Instant.now()) > 0L) {
                startPairingTicker()
            }
        }
    }

    override fun onPause() {
        stopPairingTicker()
        super.onPause()
    }

    override fun onStop() {
        visible = false
        stopPairingTicker()
        clearPairingFeedback()
        pairingRequestSeq++
        hubRetrySeq++
        profileRequestSeq++
        externalProfileLoading = false
        displayModeButton.isEnabled = true
        resetProfileButton.isEnabled = true
        pairingInFlight = false
        hubRetryInFlight = false
        receivers = emptyMap()
        airplay.setMediaPort(0)
        airplay.stop()
        renderer.pause()
        super.onStop()
    }

    override fun onDestroy() {
        stopPairingTicker()
        mainHandler.removeCallbacksAndMessages(null)
        licenseDialog?.dismiss()
        licenseDialog = null
        documents.shutdownNow()
        surfaceView.holder.removeCallback(this)
        airplay.close()
        renderer.close()
        hub.close()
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
        surfaceWidth = width
        surfaceHeight = height
        surfaceRefreshHz = display.refreshRate
        if (externalProfileLoading) {
            // Preserve an in-flight document-picker load returning through onActivityResult -> surfaceChanged.
            renderer.setSurface(holder.surface, display.refreshRate, display.rotation, null)
            return
        }
        profileRequestSeq++
        displayModeButton.isEnabled = true
        resetProfileButton.isEnabled = true
        if (!externalProfileActive) {
            val builtIn = resolveBuiltInProfile(displayMode, width, height, display.refreshRate)
            stereoOverlay.stereoMode = builtIn.overlayMode
            setProfileStatus(builtIn.summary, isError = false)
            renderer.setSurface(holder.surface, display.refreshRate, display.rotation, builtIn.json)
        } else {
            val external = externalProfileJson
            stereoOverlay.stereoMode = detectOverlayStereoMode(external.orEmpty(), width, height)
            renderer.setSurface(holder.surface, display.refreshRate, display.rotation, external)
        }
    }

    override fun surfaceDestroyed(holder: SurfaceHolder) {
        renderer.clearSurface()
    }

    private fun addControls(root: FrameLayout) {
        val density = resources.displayMetrics.density
        val initialAvailablePx = (resources.displayMetrics.widthPixels - dp(20)).coerceAtLeast(0)
        val initialPanelWidthPx = computeOverlayPanelWidthPx(initialAvailablePx, density)
        val initialPanelWidthDp = if (density > 0f) initialPanelWidthPx / density else DEFAULT_PANEL_MAX_WIDTH_DP.toFloat()
        buttonRowsStacked = shouldStackButtonRow(resources.configuration.fontScale, initialPanelWidthDp)

        val content = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(dp(16), dp(14), dp(16), dp(16))
        }
        val panel = ScrollView(this).apply {
            addView(content)
            background = GradientDrawable().apply {
                shape = GradientDrawable.RECTANGLE
                setColor(Palette.PANEL_SURFACE)
                setStroke(dp(1), Palette.PANEL_BORDER)
                cornerRadius = dp(14).toFloat()
            }
        }

        val toggleButton = button("Hide controls") {}.apply {
            setOnClickListener {
                val show = panel.visibility != View.VISIBLE
                panel.visibility = if (show) View.VISIBLE else View.GONE
                text = if (show) "Hide controls" else "Show controls"
            }
        }

        overlayColumn = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            addView(
                toggleButton,
                LinearLayout.LayoutParams(
                    LinearLayout.LayoutParams.WRAP_CONTENT,
                    LinearLayout.LayoutParams.WRAP_CONTENT,
                ).apply {
                    gravity = Gravity.END
                    bottomMargin = dp(8)
                },
            )
            addView(
                panel,
                LinearLayout.LayoutParams(
                    LinearLayout.LayoutParams.MATCH_PARENT,
                    0,
                    1f,
                ),
            )
        }

        val overlayFrame = FrameLayout(this).apply {
            setPadding(dp(10), dp(8), dp(10), dp(10))
            addView(
                overlayColumn,
                FrameLayout.LayoutParams(
                    initialPanelWidthPx,
                    FrameLayout.LayoutParams.MATCH_PARENT,
                    Gravity.END,
                ),
            )
        }
        overlayFrame.setOnApplyWindowInsetsListener { view, insets ->
            val left: Int
            val top: Int
            val right: Int
            val bottom: Int
            if (Build.VERSION.SDK_INT >= 30) {
                val safe = insets.getInsets(WindowInsets.Type.systemBars() or WindowInsets.Type.displayCutout())
                left = safe.left
                top = safe.top
                right = safe.right
                bottom = safe.bottom
            } else {
                @Suppress("DEPRECATION")
                val cutout = insets.displayCutout
                @Suppress("DEPRECATION")
                left = maxOf(insets.systemWindowInsetLeft, cutout?.safeInsetLeft ?: 0)
                @Suppress("DEPRECATION")
                top = maxOf(insets.systemWindowInsetTop, cutout?.safeInsetTop ?: 0)
                @Suppress("DEPRECATION")
                right = maxOf(insets.systemWindowInsetRight, cutout?.safeInsetRight ?: 0)
                @Suppress("DEPRECATION")
                bottom = maxOf(insets.systemWindowInsetBottom, cutout?.safeInsetBottom ?: 0)
            }
            view.setPadding(left + dp(10), top + dp(8), right + dp(10), bottom + dp(10))
            updateOverlayGeometry(view)
            insets
        }
        overlayFrame.addOnLayoutChangeListener { view, left, _, right, _, oldLeft, _, oldRight, _ ->
            if ((right - left) != (oldRight - oldLeft)) {
                if (view.isInLayout) view.post { updateOverlayGeometry(view) } else updateOverlayGeometry(view)
            }
        }
        stereoOverlay = StereoOverlayFrame(this).apply {
            addView(overlayFrame, FrameLayout.LayoutParams(-1, -1))
        }
        root.addView(stereoOverlay, FrameLayout.LayoutParams(-1, -1))

        content.addView(label("LumeBox", 20, bold = true))

        content.addView(sectionHeader("Display & Profile", withDivider = false))
        renderText = label("Preparing display", color = Palette.TEXT_SECONDARY)
        profileText = label("Preparing display mode...", color = Palette.TEXT_SECONDARY)
        content.addView(renderText)
        content.addView(profileText)
        displayModeButton = button(displayMode.buttonLabel) { toggleDisplayMode() }
        content.addView(
            displayModeButton,
            LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                LinearLayout.LayoutParams.WRAP_CONTENT,
            ).apply {
                topMargin = dp(6)
                bottomMargin = dp(4)
            },
        )
        resetProfileButton = button("Reset profile") { resetProfile() }
        content.addView(buttonRow(button("Open profile") { chooseProfile() }, resetProfileButton))

        content.addView(sectionHeader("Workspace"))
        val layoutButton = button("Layout · Theater arc") {}
        layoutButton.setOnClickListener {
            dualRow = !dualRow
            renderer.setLayout(if (dualRow) LumeBox.DUAL_ROW else LumeBox.THEATER_ARC)
            layoutButton.text = if (dualRow) "Layout · Dual row" else "Layout · Theater arc"
        }
        content.addView(buttonRow(layoutButton, button("Recenter") { renderer.recenter() }))
        content.addView(
            Switch(this).apply {
                text = "Local video via ADB"
                textSize = 14f
                setTextColor(Palette.TEXT_PRIMARY)
                minHeight = dp(48)
                minimumHeight = dp(48)
                isFocusable = true
                background = focusRingBackground()
                setPadding(dp(8), dp(8), dp(8), dp(8))
                setOnCheckedChangeListener { _, checked ->
                    localVideo = checked
                    renderer.setDiagnostics(checked)
                    showTiles()
                }
            },
            LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                LinearLayout.LayoutParams.WRAP_CONTENT,
            ).apply {
                topMargin = dp(6)
            },
        )

        content.addView(sectionHeader("Hub & Pairing"))
        hubText = label("Starting Hub", color = Palette.TEXT_SECONDARY)
        content.addView(hubText)
        retryHubButton = button("Retry Hub", emphasized = true) { retryHub() }.apply {
            visibility = View.GONE
        }
        content.addView(
            retryHubButton,
            LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                LinearLayout.LayoutParams.WRAP_CONTENT,
            ).apply {
                topMargin = dp(6)
                bottomMargin = dp(4)
            },
        )
        pairingButton = button("Open pairing", emphasized = true) { togglePairing() }
        copyPairingButton = button("Copy pairing URI") { copyPairingUri() }.apply {
            isEnabled = false
        }
        content.addView(buttonRow(pairingButton, copyPairingButton))
        pairingFeedbackText = label("", size = 13, color = Palette.TEXT_SUCCESS).apply {
            visibility = View.GONE
        }
        content.addView(pairingFeedbackText)
        pairingText = label("Pairing is off", color = Palette.TEXT_SECONDARY).apply {
            setTextIsSelectable(true)
            fontFeatureSettings = "tnum"
        }
        tilesText = label("No connected tiles", color = Palette.TEXT_SECONDARY).apply {
            setTextIsSelectable(true)
        }
        content.addView(pairingText)
        content.addView(tilesText)

        content.addView(sectionHeader("AirPlay Mirroring"))
        airplayText = label("Starting AirPlay...", color = Palette.TEXT_SECONDARY).apply {
            fontFeatureSettings = "tnum"
        }
        content.addView(airplayText)
        airplayButton = button("AirPlay · On") { toggleAirPlay() }
        airplayPinButton = button("PIN · Off") { toggleAirPlayPin() }
        content.addView(buttonRow(airplayButton, airplayPinButton))

        content.addView(sectionHeader("About"))
        licenseButton = button("About and license") { showLicense() }
        content.addView(
            licenseButton,
            LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                LinearLayout.LayoutParams.WRAP_CONTENT,
            ).apply {
                topMargin = dp(6)
            },
        )
    }

    private fun updateOverlayGeometry(overlayFrame: View) {
        val rawWidth = if (overlayFrame.width > 0) overlayFrame.width else resources.displayMetrics.widthPixels
        val availableWidth = (rawWidth - overlayFrame.paddingLeft - overlayFrame.paddingRight).coerceAtLeast(0)
        val density = resources.displayMetrics.density
        val panelWidthPx = computeOverlayPanelWidthPx(availableWidth, density)
        val params = overlayColumn.layoutParams as FrameLayout.LayoutParams
        if (panelWidthPx > 0 && params.width != panelWidthPx) {
            params.width = panelWidthPx
            overlayColumn.layoutParams = params
        }
        val panelWidthDp = if (density > 0f) panelWidthPx / density else DEFAULT_PANEL_MAX_WIDTH_DP.toFloat()
        val shouldStack = shouldStackButtonRow(resources.configuration.fontScale, panelWidthDp)
        if (shouldStack != buttonRowsStacked) {
            buttonRowsStacked = shouldStack
            for (row in buttonRows) {
                applyButtonRowOrientation(row, shouldStack)
            }
        }
    }

    private fun updateHub(state: HubStatus) {
        val wasReady = hubStatus.ready
        hubStatus = state
        hubText.text = state.message
        val hubColor = when {
            state.failed || state.message.startsWith("Pairing is unavailable") ||
                state.message.startsWith("Could not close pairing") -> Palette.TEXT_ERROR
            state.ready -> Palette.TEXT_PRIMARY
            else -> Palette.TEXT_SECONDARY
        }
        hubText.setTextColor(hubColor)
        updateRetryControls()
        updatePairingControls()
        showTiles()
        renderer.setTiles(if (state.ready) state.tiles else emptyList())
        if (state.ready && !wasReady) {
            airplay.onHubReady()
        } else if (!state.ready && wasReady) {
            airplay.onHubLost()
        }
    }

    private fun toggleAirPlay() {
        if (!airplay.isAvailable) return
        airplayEnabled = !airplayEnabled
        getSharedPreferences(PREFS_NAME, MODE_PRIVATE).edit()
            .putBoolean(PREF_AIRPLAY_ENABLED, airplayEnabled)
            .apply()
        airplayButton.text = if (airplayEnabled) "AirPlay · On" else "AirPlay · Off"
        airplay.configure(airplayEnabled, airplayPinRequired)
    }

    private fun toggleAirPlayPin() {
        if (!airplay.isAvailable) return
        airplayPinRequired = !airplayPinRequired
        getSharedPreferences(PREFS_NAME, MODE_PRIVATE).edit()
            .putBoolean(PREF_AIRPLAY_PIN, airplayPinRequired)
            .apply()
        airplayPinButton.text = if (airplayPinRequired) "PIN · On" else "PIN · Off"
        airplay.configure(airplayEnabled, airplayPinRequired)
    }

    private fun updateAirPlay(status: AirPlayStatus) {
        updateAirPlayControls(status)
    }

    private fun updateAirPlayControls(status: AirPlayStatus) {
        airplayButton.isEnabled = status.available
        airplayPinButton.isEnabled = status.available
        airplayButton.text = if (airplayEnabled && status.available) "AirPlay · On" else "AirPlay · Off"
        airplayPinButton.text = if (airplayPinRequired) "PIN · On" else "PIN · Off"
        airplayText.text = status.message
        val color = when {
            status.failed -> Palette.TEXT_ERROR
            !status.pinCode.isNullOrBlank() || status.connected -> Palette.TEXT_SUCCESS
            status.running -> Palette.TEXT_PRIMARY
            else -> Palette.TEXT_SECONDARY
        }
        airplayText.setTextColor(color)
        airplayText.setTypeface(null, if (!status.pinCode.isNullOrBlank()) Typeface.BOLD else Typeface.NORMAL)
    }

    private fun updateRetryControls() {
        val showRetry = hubStatus.failed || hubRetryInFlight
        retryHubButton.visibility = if (showRetry) View.VISIBLE else View.GONE
        retryHubButton.isEnabled = hubStatus.failed && !hubRetryInFlight
        retryHubButton.text = if (hubRetryInFlight) "Retrying Hub..." else "Retry Hub"
    }

    private fun updatePairingControls() {
        val activePairing = hubStatus.pairing
        pairingButton.isEnabled = hubStatus.ready && !pairingInFlight
        pairingButton.text = when {
            pairingInFlight && activePairing == null -> "Opening pairing..."
            pairingInFlight -> "Closing pairing..."
            activePairing == null -> "Open pairing"
            else -> "Close pairing"
        }
        if (activePairing != null) {
            renderPairingDetails(activePairing)
            pairingText.setTextColor(Palette.TEXT_PRIMARY)
            if (visible && pairingRemainingSeconds(activePairing.expires, Instant.now()) > 0L) {
                startPairingTicker()
            } else {
                stopPairingTicker()
            }
        } else {
            stopPairingTicker()
            clearPairingFeedback()
            copyPairingButton.isEnabled = false
            pairingText.setTextColor(Palette.TEXT_SECONDARY)
            pairingText.text = "Pairing is off"
        }
    }

    private fun renderPairingDetails(pairing: Pairing) {
        val now = Instant.now()
        val remaining = pairingRemainingSeconds(pairing.expires, now)
        val countdown = formatPairingCountdown(pairing.expires, now)
        val address = pairing.uri?.toString() ?: "Connect to a LAN to share a pairing URI."
        pairingText.text = "Code ${pairing.code}  ·  $countdown\n$address"
        copyPairingButton.isEnabled = pairing.uri != null && remaining > 0L && !pairingInFlight
    }

    private fun startPairingTicker() {
        if (pairingTickerRunning || !visible || isDestroyed || hubStatus.pairing == null) return
        pairingTickerRunning = true
        mainHandler.postDelayed(pairingTicker, PAIRING_TICK_MS)
    }

    private fun stopPairingTicker() {
        pairingTickerRunning = false
        mainHandler.removeCallbacks(pairingTicker)
    }

    private fun retryHub() {
        if (hubRetryInFlight || !hubStatus.failed) return
        val seq = ++hubRetrySeq
        hubRetryInFlight = true
        updateRetryControls()
        hub.retry {
            runOnUiThread {
                if (!isDestroyed && seq == hubRetrySeq) {
                    hubRetryInFlight = false
                    updateRetryControls()
                }
            }
        }
    }

    private fun togglePairing() {
        if (pairingInFlight || !hubStatus.ready) return
        val seq = ++pairingRequestSeq
        pairingInFlight = true
        updatePairingControls()
        val onComplete = {
            runOnUiThread {
                if (!isDestroyed && seq == pairingRequestSeq) {
                    pairingInFlight = false
                    updatePairingControls()
                }
            }
        }
        if (hubStatus.pairing == null) hub.openPairing(onComplete) else hub.closePairing(onComplete)
    }

    private fun copyPairingUri() {
        val uri = hubStatus.pairing?.uri?.toString() ?: return
        val clipboard = getSystemService(ClipboardManager::class.java)
        if (clipboard == null) {
            showPairingFeedback("Clipboard is unavailable", isError = true)
            return
        }
        try {
            clipboard.setPrimaryClip(ClipData.newPlainText("LumeBox pairing URI", uri))
            showPairingFeedback("Pairing URI copied", isError = false)
        } catch (_: Exception) {
            showPairingFeedback("Could not copy pairing URI", isError = true)
        }
    }

    private fun showPairingFeedback(message: String, isError: Boolean) {
        mainHandler.removeCallbacks(clearFeedbackRunnable)
        pairingFeedbackText.text = message
        pairingFeedbackText.setTextColor(if (isError) Palette.TEXT_ERROR else Palette.TEXT_SUCCESS)
        pairingFeedbackText.visibility = View.VISIBLE
        mainHandler.postDelayed(clearFeedbackRunnable, FEEDBACK_CLEAR_MS)
    }

    private fun clearPairingFeedback() {
        mainHandler.removeCallbacks(clearFeedbackRunnable)
        pairingFeedbackText.text = ""
        pairingFeedbackText.visibility = View.GONE
    }

    private fun showTiles() {
        val summary = hubStatus.tiles.joinToString("\n") {
            val connection = if (it.online) "connected" else "offline"
            val port = if (localVideo) receivers[it.id]?.let { port -> " · 127.0.0.1:$port" }.orEmpty() else ""
            "Tile ${it.wireId} · $connection$port"
        }
        if (summary.isEmpty()) {
            tilesText.setTextColor(Palette.TEXT_SECONDARY)
            tilesText.text = "No connected tiles"
        } else {
            tilesText.setTextColor(Palette.TEXT_PRIMARY)
            tilesText.text = summary
        }
    }

    private fun setRenderStatus(message: String) {
        val isError = message.contains("unavailable", ignoreCase = true) ||
            message.contains("stopped", ignoreCase = true) ||
            message.contains("could not", ignoreCase = true) ||
            message.contains("invalid", ignoreCase = true)
        renderText.setTextColor(if (isError) Palette.TEXT_ERROR else Palette.TEXT_PRIMARY)
        renderText.text = message
    }

    private fun setProfileStatus(message: String, isError: Boolean, muted: Boolean = false) {
        val color = when {
            isError -> Palette.TEXT_ERROR
            muted -> Palette.TEXT_SECONDARY
            else -> Palette.TEXT_PRIMARY
        }
        profileText.setTextColor(color)
        profileText.text = message
    }

    private fun buildDisplayProfile(mode: BoxDisplayMode): BuiltInDisplayProfile {
        val w = if (surfaceWidth > 0) surfaceWidth else resources.displayMetrics.widthPixels
        val h = if (surfaceHeight > 0) surfaceHeight else resources.displayMetrics.heightPixels
        return resolveBuiltInProfile(mode, w, h, surfaceRefreshHz)
    }

    private fun buildCurrentDisplayProfile(): BuiltInDisplayProfile = buildDisplayProfile(displayMode)

    private fun toggleDisplayMode() {
        if (!displayModeButton.isEnabled) return
        applyBuiltInDisplayMode(displayMode.toggled(), commitDisplayMode = true)
    }

    private fun applyBuiltInDisplayMode(targetMode: BoxDisplayMode, commitDisplayMode: Boolean) {
        val builtIn = buildDisplayProfile(targetMode)
        externalProfileLoading = false
        val seq = ++profileRequestSeq
        displayModeButton.isEnabled = false
        resetProfileButton.isEnabled = false
        setProfileStatus("Applying ${builtIn.summary}...", isError = false, muted = true)
        renderer.useProfile(builtIn.json) { ok ->
            runOnUiThread {
                if (isDestroyed || isFinishing || seq != profileRequestSeq) return@runOnUiThread
                displayModeButton.isEnabled = true
                resetProfileButton.isEnabled = true
                if (ok) {
                    if (commitDisplayMode) {
                        displayMode = targetMode
                        getSharedPreferences(PREFS_NAME, MODE_PRIVATE).edit()
                            .putString(PREF_DISPLAY_MODE, targetMode.prefValue)
                            .apply()
                        displayModeButton.text = targetMode.buttonLabel
                    }
                    externalProfileActive = false
                    externalProfileJson = null
                    stereoOverlay.stereoMode = builtIn.overlayMode
                    setProfileStatus(builtIn.summary, isError = false)
                } else {
                    setProfileStatus("Could not apply display mode", isError = true)
                }
            }
        }
    }

    private fun resetProfile() {
        if (!resetProfileButton.isEnabled) return
        applyBuiltInDisplayMode(displayMode, commitDisplayMode = false)
    }

    @Suppress("DEPRECATION")
    private fun chooseProfile() {
        val intent = Intent(Intent.ACTION_OPEN_DOCUMENT).apply {
            addCategory(Intent.CATEGORY_OPENABLE)
            type = "*/*"
            putExtra(
                Intent.EXTRA_MIME_TYPES,
                arrayOf("application/json", "text/plain", "application/octet-stream"),
            )
        }
        try {
            startActivityForResult(intent, PICK_PROFILE)
        } catch (_: ActivityNotFoundException) {
            setProfileStatus("No document picker is available", isError = true)
        }
    }

    @Deprecated("Uses the platform document picker on API 28 and later.")
    override fun onActivityResult(requestCode: Int, resultCode: Int, data: Intent?) {
        super.onActivityResult(requestCode, resultCode, data)
        val uri = data?.data
        if (requestCode != PICK_PROFILE || resultCode != RESULT_OK || uri == null) return
        val seq = ++profileRequestSeq
        externalProfileLoading = true
        val queued = runOnDocuments {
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
            runOnUiThread {
                if (!isDestroyed && !isFinishing && seq == profileRequestSeq) {
                    if (json == null) {
                        externalProfileLoading = false
                        setProfileStatus("Choose a UTF-8 JSON profile up to 4 KiB", isError = true)
                    } else {
                        renderer.useProfile(json) { ok ->
                            runOnUiThread {
                                if (!isDestroyed && !isFinishing && seq == profileRequestSeq) {
                                    externalProfileLoading = false
                                    if (ok) {
                                        externalProfileActive = true
                                        externalProfileJson = json
                                        val w = if (surfaceWidth > 0) surfaceWidth else resources.displayMetrics.widthPixels
                                        val h = if (surfaceHeight > 0) surfaceHeight else resources.displayMetrics.heightPixels
                                        stereoOverlay.stereoMode = detectOverlayStereoMode(json, w, h)
                                        setProfileStatus("External profile loaded", isError = false)
                                    } else {
                                        setProfileStatus("Invalid GlassesProfile", isError = true)
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
        if (!queued) {
            externalProfileLoading = false
        }
    }

    private fun showLicense() {
        if (licenseLoading || licenseDialog?.isShowing == true) return
        val cached = cachedLicenseNotice
        if (cached != null) {
            presentLicenseDialog(cached)
            return
        }
        licenseLoading = true
        licenseButton.isEnabled = false
        licenseButton.text = "Loading license..."
        val queued = runOnDocuments {
            val loaded = try {
                "LumeBox 0.4.4  ·  GPL-3.0-only\n\n" +
                    assets.open("LICENSE").bufferedReader().use { it.readText() } + "\n\n" +
                    assets.open("THIRD_PARTY_NOTICES.md").bufferedReader().use { it.readText() }
            } catch (_: Exception) {
                null
            }
            if (loaded != null) cachedLicenseNotice = loaded
            runOnUiThread {
                licenseLoading = false
                if (isDestroyed || isFinishing) return@runOnUiThread
                licenseButton.isEnabled = true
                licenseButton.text = "About and license"
                presentLicenseDialog(
                    loaded ?: "LumeBox 0.4.4  ·  GPL-3.0-only\n\nCould not read license files.",
                )
            }
        }
        if (!queued) {
            licenseLoading = false
            licenseButton.isEnabled = true
            licenseButton.text = "About and license"
        }
    }

    private fun presentLicenseDialog(body: String) {
        if (isDestroyed || isFinishing) return
        val notice = label(body).apply {
            setPadding(dp(18), dp(8), dp(18), dp(8))
            setTextIsSelectable(true)
        }
        licenseDialog?.dismiss()
        licenseDialog = AlertDialog.Builder(this)
            .setTitle("About LumeBox")
            .setView(ScrollView(this).apply { addView(notice) })
            .setPositiveButton("Close", null)
            .setOnDismissListener { licenseDialog = null }
            .show()
    }

    private fun runOnDocuments(task: () -> Unit): Boolean {
        if (documents.isShutdown) return false
        return try {
            documents.execute(task)
            true
        } catch (_: RejectedExecutionException) {
            false
        }
    }

    private fun sectionHeader(title: String, withDivider: Boolean = true): View = LinearLayout(this).apply {
        orientation = LinearLayout.VERTICAL
        if (withDivider) {
            addView(
                View(this@MainActivity).apply {
                    setBackgroundColor(Palette.SECTION_DIVIDER)
                },
                LinearLayout.LayoutParams(
                    LinearLayout.LayoutParams.MATCH_PARENT,
                    dp(1),
                ).apply {
                    topMargin = dp(12)
                    bottomMargin = dp(10)
                },
            )
        }
        addView(
            TextView(this@MainActivity).apply {
                text = title
                textSize = 13f
                setTextColor(Palette.TEXT_SECONDARY)
                setTypeface(typeface, Typeface.BOLD)
                setPadding(0, if (withDivider) 0 else dp(8), 0, dp(4))
            },
        )
    }

    private fun button(title: String, emphasized: Boolean = false, action: () -> Unit) = Button(this).apply {
        text = title
        textSize = 14f
        isAllCaps = false
        isFocusable = true
        gravity = Gravity.CENTER
        maxLines = 2
        ellipsize = TextUtils.TruncateAt.END
        minHeight = dp(48)
        minimumHeight = dp(48)
        minWidth = dp(48)
        minimumWidth = dp(48)
        setPadding(dp(14), dp(10), dp(14), dp(10))
        setTextColor(buttonTextColors())
        background = buttonBackground(emphasized)
        stateListAnimator = null
        setOnClickListener { action() }
    }

    private fun buttonRow(first: View, second: View): LinearLayout = LinearLayout(this).apply {
        isBaselineAligned = false
        addView(first)
        addView(second)
        layoutParams = LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.MATCH_PARENT,
            LinearLayout.LayoutParams.WRAP_CONTENT,
        ).apply {
            topMargin = dp(6)
            bottomMargin = dp(4)
        }
        applyButtonRowOrientation(this, buttonRowsStacked)
        buttonRows.add(this)
    }

    private fun applyButtonRowOrientation(row: LinearLayout, stacked: Boolean) {
        row.orientation = if (stacked) LinearLayout.VERTICAL else LinearLayout.HORIZONTAL
        val first = row.getChildAt(0) ?: return
        val second = row.getChildAt(1) ?: return
        if (stacked) {
            first.layoutParams = LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                LinearLayout.LayoutParams.WRAP_CONTENT,
            ).apply {
                bottomMargin = dp(8)
            }
            second.layoutParams = LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                LinearLayout.LayoutParams.WRAP_CONTENT,
            )
        } else {
            first.layoutParams = LinearLayout.LayoutParams(
                0,
                LinearLayout.LayoutParams.MATCH_PARENT,
                1f,
            ).apply {
                marginEnd = dp(8)
            }
            second.layoutParams = LinearLayout.LayoutParams(
                0,
                LinearLayout.LayoutParams.MATCH_PARENT,
                1f,
            )
        }
    }

    private fun buttonTextColors(): ColorStateList = ColorStateList(
        arrayOf(
            intArrayOf(-android.R.attr.state_enabled),
            intArrayOf(),
        ),
        intArrayOf(
            Palette.TEXT_DISABLED,
            Palette.TEXT_PRIMARY,
        ),
    )

    private fun buttonBackground(emphasized: Boolean): StateListDrawable {
        val defaultFill = if (emphasized) Palette.ACCENT_DEFAULT else Palette.BUTTON_DEFAULT
        val defaultBorder = if (emphasized) Palette.ACCENT_BORDER else Palette.BUTTON_BORDER
        val pressedFill = if (emphasized) Palette.ACCENT_PRESSED else Palette.BUTTON_PRESSED
        val pressedBorder = if (emphasized) Palette.ACCENT_FOCUS_RING else Palette.BUTTON_PRESSED_BORDER
        val focusedFill = if (emphasized) Palette.ACCENT_FOCUSED else Palette.BUTTON_FOCUSED
        val focusRing = if (emphasized) Palette.ACCENT_FOCUS_RING else Palette.FOCUS_RING

        return StateListDrawable().apply {
            addState(
                intArrayOf(-android.R.attr.state_enabled),
                roundedRect(Palette.BUTTON_DISABLED, Palette.BUTTON_DISABLED_BORDER, 1, 10),
            )
            addState(
                intArrayOf(android.R.attr.state_focused, android.R.attr.state_pressed),
                roundedRect(pressedFill, focusRing, 3, 10),
            )
            addState(
                intArrayOf(android.R.attr.state_pressed),
                roundedRect(pressedFill, pressedBorder, 2, 10),
            )
            addState(
                intArrayOf(android.R.attr.state_focused),
                roundedRect(focusedFill, focusRing, 3, 10),
            )
            addState(
                intArrayOf(),
                roundedRect(defaultFill, defaultBorder, 1, 10),
            )
        }
    }

    private fun focusRingBackground(): StateListDrawable = StateListDrawable().apply {
        addState(
            intArrayOf(android.R.attr.state_focused),
            roundedRect(Palette.SWITCH_FOCUSED_BG, Palette.FOCUS_RING, 2, 8),
        )
        addState(
            intArrayOf(android.R.attr.state_pressed),
            roundedRect(Palette.SWITCH_PRESSED_BG, Palette.PANEL_BORDER, 1, 8),
        )
        addState(
            intArrayOf(),
            roundedRect(Color.TRANSPARENT, Color.TRANSPARENT, 0, 8),
        )
    }

    private fun roundedRect(fillColor: Int, strokeColor: Int, strokeWidthDp: Int, radiusDp: Int) =
        GradientDrawable().apply {
            shape = GradientDrawable.RECTANGLE
            cornerRadius = dp(radiusDp).toFloat()
            setColor(fillColor)
            if (strokeWidthDp > 0) setStroke(dp(strokeWidthDp), strokeColor)
        }

    private fun label(
        value: String,
        size: Int = 14,
        bold: Boolean = false,
        color: Int = Palette.TEXT_PRIMARY,
    ) = TextView(this).apply {
        text = value
        textSize = size.toFloat()
        setTextColor(color)
        if (bold) setTypeface(typeface, Typeface.BOLD)
        setPadding(0, dp(3), 0, dp(5))
    }

    private fun dp(value: Int) = (value * resources.displayMetrics.density + 0.5f).toInt()

    private object Palette {
        val CANVAS_BG = Color.rgb(9, 16, 28)
        val PANEL_SURFACE = Color.rgb(21, 31, 46)
        val PANEL_BORDER = Color.rgb(45, 62, 86)
        val SECTION_DIVIDER = Color.rgb(38, 52, 74)

        val TEXT_PRIMARY = Color.rgb(231, 238, 246)
        val TEXT_SECONDARY = Color.rgb(166, 184, 206)
        val TEXT_DISABLED = Color.rgb(112, 128, 148)
        val TEXT_ERROR = Color.rgb(255, 168, 168)
        val TEXT_SUCCESS = Color.rgb(142, 230, 184)

        val BUTTON_DEFAULT = Color.rgb(34, 49, 71)
        val BUTTON_BORDER = Color.rgb(66, 89, 120)
        val BUTTON_PRESSED = Color.rgb(49, 72, 104)
        val BUTTON_PRESSED_BORDER = Color.rgb(110, 182, 248)
        val BUTTON_FOCUSED = Color.rgb(42, 63, 94)
        val BUTTON_DISABLED = Color.rgb(25, 36, 52)
        val BUTTON_DISABLED_BORDER = Color.rgb(43, 57, 77)

        val ACCENT_DEFAULT = Color.rgb(28, 92, 148)
        val ACCENT_BORDER = Color.rgb(66, 144, 212)
        val ACCENT_PRESSED = Color.rgb(38, 114, 178)
        val ACCENT_FOCUSED = Color.rgb(35, 108, 170)

        val FOCUS_RING = Color.rgb(120, 206, 255)
        val ACCENT_FOCUS_RING = Color.rgb(154, 224, 255)
        val SWITCH_FOCUSED_BG = Color.rgb(32, 48, 72)
        val SWITCH_PRESSED_BG = Color.rgb(29, 43, 64)
    }

    companion object {
        private const val PICK_PROFILE = 1
        private const val PAIRING_TICK_MS = 1000L
        private const val FEEDBACK_CLEAR_MS = 4000L
        private const val PREFS_NAME = "lumebox_prefs"
        private const val PREF_DISPLAY_MODE = "display_stereo_mode"
        private const val PREF_AIRPLAY_ENABLED = "airplay_enabled"
        private const val PREF_AIRPLAY_PIN = "airplay_pin"
    }
}
