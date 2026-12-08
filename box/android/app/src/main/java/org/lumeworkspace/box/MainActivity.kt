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
import android.graphics.drawable.ClipDrawable
import android.graphics.drawable.GradientDrawable
import android.graphics.drawable.LayerDrawable
import android.graphics.drawable.StateListDrawable
import android.hardware.SensorManager
import android.media.AudioManager
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.os.SystemClock
import android.text.TextUtils
import android.view.Gravity
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.View
import android.view.ViewGroup
import android.view.WindowInsets
import android.view.WindowInsetsController
import android.view.WindowManager
import android.widget.Button
import android.widget.FrameLayout
import android.widget.LinearLayout
import android.widget.ProgressBar
import android.widget.ScrollView
import android.widget.Switch
import android.widget.TextView
import java.io.File
import java.nio.ByteBuffer
import java.time.Instant
import java.util.Locale
import java.util.concurrent.Executors
import java.util.concurrent.RejectedExecutionException

class MainActivity : Activity(), SurfaceHolder.Callback {
    private lateinit var renderer: RenderHost
    private lateinit var hub: HubSession
    private lateinit var airplay: AirPlaySession
    private lateinit var boxAudio: BoxAudio
    private lateinit var surfaceView: SurfaceView
    private lateinit var stereoOverlay: StereoOverlayFrame
    private lateinit var overlayColumn: LinearLayout
    private lateinit var hudCapsule: Button
    private lateinit var hideButton: Button
    private lateinit var panel: ScrollView
    private lateinit var hubText: TextView
    private lateinit var retryHubButton: Button
    private lateinit var pairingButton: Button
    private lateinit var pairingHint: TextView
    private lateinit var pairingCard: LinearLayout
    private lateinit var showFullscreenCodeButton: Button
    private lateinit var qrView: PairingQrView
    private lateinit var qrNote: TextView
    private lateinit var codeText: TextView
    private lateinit var countdownBar: ProgressBar
    private lateinit var countdownText: TextView
    private lateinit var pairingFeedbackText: TextView
    private lateinit var hubPairingOverlay: FrameLayout
    private lateinit var hubPairingCard: LinearLayout
    private lateinit var hubPairingCodeText: TextView
    private lateinit var hubPairingMetaText: TextView
    private lateinit var hubPairingCountdownBar: ProgressBar
    private lateinit var hubPairingCountdownText: TextView
    private lateinit var hubPairingHideButton: Button
    private lateinit var hubPairingStopButton: Button
    private lateinit var screensList: LinearLayout
    private lateinit var slotLimitButton: Button
    private lateinit var renderText: TextView
    private lateinit var displayModeButton: Button
    private lateinit var displayModeHelp: TextView
    private lateinit var zoomOutButton: Button
    private lateinit var zoomLabelButton: Button
    private lateinit var zoomInButton: Button
    private lateinit var audioRouteButton: Button
    private lateinit var workspaceToast: TextView
    private lateinit var tileControlBanner: TextView
    private lateinit var usbImuText: TextView
    private lateinit var usbImuButton: Button
    private lateinit var openStreamOskButton: Button
    private lateinit var streamFavoritesList: LinearLayout
    private lateinit var rememberedDevicesList: LinearLayout
    private lateinit var advancedButton: Button
    private lateinit var advancedContent: LinearLayout
    private lateinit var diagnosticsText: TextView
    private lateinit var profileText: TextView
    private lateinit var resetProfileButton: Button
    private lateinit var pairingLinkText: TextView
    private lateinit var copyPairingButton: Button
    private lateinit var airplaySwitch: Switch
    private lateinit var airplayPinSwitch: Switch
    private lateinit var airplayText: TextView
    private lateinit var airplayPinOverlay: FrameLayout
    private lateinit var airplayPinCard: LinearLayout
    private lateinit var airplayPinCodeText: TextView
    private lateinit var airplayPinCountdownText: TextView
    private lateinit var airplayPinDismissButton: Button
    private lateinit var licenseButton: Button
    private lateinit var consentOverlay: FrameLayout
    private lateinit var consentCard: LinearLayout
    private lateinit var consentProtocolBadge: TextView
    private lateinit var consentPeerText: TextView
    private lateinit var consentQueueText: TextView
    private lateinit var consentAcceptButton: Button
    private lateinit var consentRememberButton: Button
    private lateinit var consentRejectButton: Button
    private lateinit var oskOverlay: FrameLayout
    private lateinit var oskCard: LinearLayout
    private lateinit var oskInputText: TextView
    private lateinit var oskErrorText: TextView

    private val documents = Executors.newSingleThreadExecutor()
    private val mainHandler = Handler(Looper.getMainLooper())
    private val buttonRows = mutableListOf<LinearLayout>()
    private val oskKeyButtons = mutableListOf<List<Button>>()
    private val inputStateMachine = BoxInputStateMachine()
    private lateinit var consentGate: ConsentGateController
    private val dpadKeyboard = DpadKeyboardModel()
    private lateinit var streamFavorites: StreamFavoritesStore
    private val evictionTracker = FifoEvictionTracker()
    private val airplayConsent = AirPlayHubConsentCoordinator()
    private val rememberedPeers = LinkedHashMap<Pair<String, String>, RememberedPeer>()
    private var focusedSourceId: Int? = null
        set(value) {
            field = value
            boxAudio.setFocusedTile(value)
        }
    private var latestAirPlayStatus = AirPlayStatus()

    private var buttonRowsStacked = false
    private var visible = false
    private var localVideo = false
    private var dualRow = false
    private var panelOpen = true
    private var advancedOpen = false
    private var lastInteractionMs = 0L
    private var airplayEnabled = true
    private var airplayPinRequired = false
    private var updatingAirPlaySwitches = false
    private var airplayPinActive = false
    private var activeAirPlayPinSeq = 0L
    private var airplayPinExpiresUptimeMs = 0L
    private var airplayPinTickerRunning = false
    private var dismissedAirPlayPinOnBackDown = false
    private var displayMode = BoxDisplayMode.MONO_2D
    private var hasExplicitDisplayModePref = false
    private var workspaceZoom = WorkspaceZoomController()
    private var canvasDownX = 0f
    private var canvasDownY = 0f
    private var canvasDownMs = 0L
    private var canvasTapEligible = false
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
    private var swallowPairingBackUp = false
    private var pairingRequestSeq = 0L
    private var hubRetrySeq = 0L
    private var profileRequestSeq = 0L
    private var hubStatus = HubStatus(HubPhase.STARTING)
    private var render = RenderReport(RenderState.PREVIEW, emptyMap())
    private var renderReported = false
    private var shownSources: Triple<List<SourceStatus>, Map<Int, Int>, Pair<Boolean, Int?>>? = null
    private var qrSource: String? = null
    private var qrCode: QrCode? = null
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

    private val clearWorkspaceToastRunnable = Runnable {
        if (!isDestroyed) {
            workspaceToast.text = ""
            workspaceToast.visibility = View.GONE
        }
    }

    private val autoCollapse = Runnable { maybeAutoCollapse() }

    private val backLongPressRunnable = Runnable {
        if (visible && !isDestroyed) {
            val effects = inputStateMachine.onTick(SystemClock.uptimeMillis())
            syncBackLongPressTimer()
            if (effects.isNotEmpty()) {
                applyInputEffects(effects)
            }
        }
    }

    override fun onCreate(state: Bundle?) {
        super.onCreate(state)
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            if (Build.VERSION.SDK_INT <= Build.VERSION_CODES.UPSIDE_DOWN_CAKE) {
                @Suppress("DEPRECATION")
                window.isStatusBarContrastEnforced = false
            }
            window.isNavigationBarContrastEnforced = false
        }
        if (Build.VERSION.SDK_INT in Build.VERSION_CODES.R..Build.VERSION_CODES.UPSIDE_DOWN_CAKE) {
            // Match Android 15 (SDK 35) enforced edge-to-edge on API 30..34 so the
            // full-screen 3-screen Vulkan SurfaceView never shifts when system bars toggle.
            @Suppress("DEPRECATION")
            window.setDecorFitsSystemWindows(false)
        }
        window.attributes = window.attributes.apply {
            layoutInDisplayCutoutMode = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_ALWAYS
            } else {
                WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES
            }
        }
        val prefs = getSharedPreferences(PREFS_NAME, MODE_PRIVATE)
        val savedDisplayMode = prefs.getString(PREF_DISPLAY_MODE, null)
        hasExplicitDisplayModePref = BoxDisplayMode.entries.any { it.prefValue == savedDisplayMode }
        displayMode = BoxDisplayMode.fromPref(
            savedDisplayMode,
            resources.displayMetrics.widthPixels,
            resources.displayMetrics.heightPixels,
        )
        val savedV4Scale = prefs.getString(PREF_CANVAS_SCALE, null)
        val savedV3Scale = if (WorkspaceZoomController.fromPrefOrNull(savedV4Scale) == null) {
            prefs.getString(PREF_CANVAS_SCALE_V3, null)
        } else {
            null
        }
        workspaceZoom = WorkspaceZoomController(
            WorkspaceZoomController.migrateFromLegacyPref(savedV4Scale, savedV3Scale),
        )
        if (WorkspaceZoomController.fromPrefOrNull(savedV4Scale) == null &&
            WorkspaceZoomController.fromPrefOrNull(savedV3Scale) != null
        ) {
            prefs.edit().putString(PREF_CANVAS_SCALE, workspaceZoom.prefValue()).apply()
        }
        airplayEnabled = prefs.getBoolean(PREF_AIRPLAY_ENABLED, true)
        airplayPinRequired = prefs.getBoolean(PREF_AIRPLAY_PIN, false)
        consentGate = ConsentGateController()
        for (peer in decodeRememberedPeersJson(prefs.getString(PREF_REMEMBERED_PEERS, null))) {
            rememberedPeers[peer.protocol.lowercase(Locale.US) to peer.peerId] = peer
        }
        streamFavorites = StreamFavoritesStore(decodeStreamFavoritesJson(prefs.getString(PREF_STREAM_FAVORITES, null)))
        surfaceView = SurfaceView(this).apply {
            setOnGenericMotionListener { _, event ->
                if (event.actionMasked == MotionEvent.ACTION_SCROLL) {
                    val vscroll = event.getAxisValue(MotionEvent.AXIS_VSCROLL)
                    if (vscroll != 0f) {
                        handleZoomScroll(vscroll)
                        return@setOnGenericMotionListener true
                    }
                }
                false
            }
            @Suppress("ClickableViewAccessibility")
            setOnTouchListener { view, event ->
                handleCanvasTouch(view, event)
            }
        }
        val root = FrameLayout(this).apply {
            setBackgroundColor(Palette.CANVAS_BG)
            addView(surfaceView, FrameLayout.LayoutParams(-1, -1))
        }
        addControls(root)
        inputStateMachine.syncHudPanelOpen(panelOpen)
        renderStreamFavorites()
        renderRememberedDevices()
        updateSlotLimitButton()
        updateAudioRouteButton()
        // Before the Hub: its updates move the focused source, which BoxAudio follows.
        boxAudio = BoxAudio(File(getDir("audio", MODE_PRIVATE), "airplay.sock"))
        hub = HubSession(this) { update ->
            runOnUiThread {
                if (visible && !isDestroyed) updateHub(update)
            }
        }
        airplay = AirPlaySession(
            context = this,
            hub = hub,
            onVideoUrl = { event ->
                runOnUiThread {
                    if (visible && !isDestroyed) handleAirPlayVideoUrl(event)
                }
            },
        ) { update ->
            runOnUiThread {
                if (visible && !isDestroyed) updateAirPlay(update)
            }
        }
        renderer = RenderHost(
            context = this,
            sensors = getSystemService(SensorManager::class.java),
            hub = hub,
            onUsbImuState = { _ ->
                runOnUiThread {
                    if (visible && !isDestroyed) updateUsbImuStatus(renderer.usbImuState)
                }
            },
        ) { report ->
            runOnUiThread {
                if (visible && !isDestroyed) {
                    render = report
                    renderReported = true
                    airplay.setMediaPort(report.ports[AIRPLAY_TILE_ID] ?: 0)
                    showRenderStatus()
                    showSources()
                    scheduleAutoCollapse()
                }
            }
        }
        updateAirPlayControls(
            AirPlayStatus(
                available = airplay.isAvailable,
                enabled = airplayEnabled && airplay.isAvailable,
                pinRequired = airplayPinRequired,
                phase = if (!airplay.isAvailable) AirPlayPhase.UNAVAILABLE else if (airplayEnabled) AirPlayPhase.STARTING else AirPlayPhase.OFF,
            ),
        )
        val initialProfile = buildCurrentDisplayProfile()
        stereoOverlay.stereoMode = initialProfile.overlayMode
        setProfileStatus(profileSummary(initialProfile), isError = false)
        val initialRotation = activeDisplay().rotation
        renderer.setInitialProfile(
            initialProfile.json,
            initialRotation,
            initialProfile.horizontalFovDeg,
            initialProfile.verticalFovDeg,
        )
        renderer.setWorkspace(currentLayout(), DEFAULT_WORKSPACE_DISTANCE_M, workspaceZoom.scale)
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
        lastInteractionMs = SystemClock.uptimeMillis()
        val syncEffects = inputStateMachine.syncHudPanelOpen(panelOpen)
        if (syncEffects.isNotEmpty()) applyInputEffects(syncEffects)
        updateModalFocusIsolation()
        updateHub(HubStatus(HubPhase.STARTING))
        updateUsbImuStatus(renderer.usbImuState)
        renderer.resume()
        // The receiver gets the socket only when there is an audio output behind it.
        airplay.setAudioSocket(boxAudio.start())
        airplay.configure(airplayEnabled, airplayPinRequired)
    }

    override fun onResume() {
        super.onResume()
        immerse()
        if (currentFocus == null) {
            window.decorView.requestFocus()
        }
        val activePairing = hubStatus.pairing
        if (visible && activePairing != null) {
            renderPairingDetails(activePairing)
            if (pairingRemainingSeconds(activePairing.expires, Instant.now()) > 0L) {
                startPairingTicker()
            }
        }
        if (visible && airplayPinActive) {
            syncAirPlayPinOverlay()
        }
    }

    override fun onPause() {
        stopPairingTicker()
        stopAirPlayPinTicker()
        releaseTransientInputFocus()
        super.onPause()
    }

    override fun onStop() {
        visible = false
        stopPairingTicker()
        stopAirPlayPinTicker()
        mainHandler.removeCallbacks(autoCollapse)
        mainHandler.removeCallbacks(backLongPressRunnable)
        val resetEffects = inputStateMachine.reset()
        if (resetEffects.isNotEmpty()) applyInputEffects(resetEffects)
        hideOskOverlay(returnToHud = false)
        hideAirPlayPinOverlay()
        hideHubPairingOverlay(restoreFocus = false)
        swallowPairingBackUp = false
        updateTileControlBanner(null)
        clearWorkspaceToast()
        clearPairingFeedback()
        pairingRequestSeq++
        hubRetrySeq++
        profileRequestSeq++
        externalProfileLoading = false
        displayModeButton.isEnabled = true
        resetProfileButton.isEnabled = true
        pairingInFlight = false
        hubRetryInFlight = false
        render = RenderReport(RenderState.PREVIEW, emptyMap())
        applyAirPlayConsentEffects(airplayConsent.onActivityStopped(hubStatus.ready))
        latestAirPlayStatus = AirPlayStatus()
        airplay.setMediaPort(0)
        airplay.stop()
        boxAudio.stop()
        renderer.pause()
        super.onStop()
    }

    override fun onDestroy() {
        stopPairingTicker()
        stopAirPlayPinTicker()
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
        if (hasFocus) {
            immerse()
        } else {
            releaseTransientInputFocus()
        }
    }

    // Any touch, key, remote or pointer input counts as activity and postpones the auto-fold.
    override fun dispatchTouchEvent(ev: MotionEvent): Boolean {
        noteUserActivity()
        return super.dispatchTouchEvent(ev)
    }

    override fun dispatchKeyEvent(event: KeyEvent): Boolean {
        noteUserActivity()
        if (licenseDialog?.isShowing == true) {
            return super.dispatchKeyEvent(event)
        }
        if (inputStateMachine.layer != BoxInputLayer.CONSENT_CARD &&
            inputStateMachine.layer != BoxInputLayer.ON_SCREEN_KEYBOARD
        ) {
            val isPinDismissKey = event.keyCode == KeyEvent.KEYCODE_BACK ||
                event.keyCode == KeyEvent.KEYCODE_ESCAPE ||
                event.keyCode == KeyEvent.KEYCODE_DPAD_CENTER ||
                event.keyCode == KeyEvent.KEYCODE_ENTER
            if (isPinDismissKey) {
                if (event.action == KeyEvent.ACTION_DOWN &&
                    event.repeatCount == 0 &&
                    ::airplayPinOverlay.isInitialized &&
                    airplayPinOverlay.visibility == View.VISIBLE
                ) {
                    dismissedAirPlayPinOnBackDown = true
                    dismissAirPlayPinOverlay()
                    return true
                }
                if ((event.action == KeyEvent.ACTION_UP || event.isCanceled) && dismissedAirPlayPinOnBackDown) {
                    dismissedAirPlayPinOnBackDown = false
                    return true
                }
                if (::airplayPinOverlay.isInitialized && airplayPinOverlay.visibility == View.VISIBLE) {
                    return event.action != KeyEvent.ACTION_UP
                }
            } else if (::airplayPinOverlay.isInitialized && airplayPinOverlay.visibility == View.VISIBLE) {
                // Only swallow presses while the PIN overlay is shown; let key-up pass through so
                // any key held just before the overlay appeared cannot get stuck on a remote tile.
                if (event.action != KeyEvent.ACTION_UP) {
                    return true
                }
            }
        }
        val layerBefore = inputStateMachine.layer
        val isModalLayer = layerBefore == BoxInputLayer.CONSENT_CARD ||
            layerBefore == BoxInputLayer.ON_SCREEN_KEYBOARD
        val boxAction = mapHardwareKey(event.keyCode, event.scanCode)
        if (swallowPairingBackUp && boxAction == BoxAction.BACK) {
            when {
                event.action == KeyEvent.ACTION_UP || event.isCanceled -> {
                    swallowPairingBackUp = false
                    return true
                }
                event.action == KeyEvent.ACTION_DOWN && event.repeatCount > 0 -> return true
                else -> swallowPairingBackUp = false
            }
        }
        val pairingOverlayTopmost = !isModalLayer &&
            ::hubPairingOverlay.isInitialized &&
            hubPairingOverlay.visibility == View.VISIBLE
        if (pairingOverlayTopmost) {
            when (boxAction) {
                BoxAction.RECENTER_3DOF,
                BoxAction.VOLUME_UP,
                BoxAction.VOLUME_DOWN,
                -> Unit // Fall through to inputStateMachine like CONSENT_CARD / OSK.
                BoxAction.BACK -> {
                    if (event.action == KeyEvent.ACTION_DOWN && event.repeatCount == 0) {
                        hideHubPairingOverlay(restoreFocus = true)
                        swallowPairingBackUp = true
                    }
                    return true
                }
                BoxAction.HOME_WORKSPACE -> {
                    if (event.action == KeyEvent.ACTION_DOWN && event.repeatCount == 0) {
                        hideHubPairingOverlay(restoreFocus = false)
                    }
                }
                BoxAction.NAV_UP,
                BoxAction.NAV_DOWN,
                BoxAction.NAV_LEFT,
                BoxAction.NAV_RIGHT,
                BoxAction.CONFIRM,
                -> {
                    if (event.action == KeyEvent.ACTION_DOWN && !hubPairingOverlay.hasFocus()) {
                        hubPairingHideButton.requestFocus()
                    }
                    if (!isStandardAndroidNavKeyCode(event.keyCode)) {
                        val standardKeyCode = toStandardAndroidNavKeyCode(boxAction)
                        if (standardKeyCode != null) {
                            val remapped = KeyEvent(
                                event.downTime,
                                event.eventTime,
                                event.action,
                                standardKeyCode,
                                event.repeatCount,
                                event.metaState,
                            )
                            return super.dispatchKeyEvent(remapped)
                        }
                    }
                    return super.dispatchKeyEvent(event)
                }
                else -> return true
            }
        }
        if ((layerBefore == BoxInputLayer.BOX_NAV || layerBefore == BoxInputLayer.HUD_MENU) &&
            handleDesktopShortcutKey(event)
        ) {
            return true
        }
        if (boxAction != null) {
            val nowMs = SystemClock.uptimeMillis()
            val result = when (event.action) {
                KeyEvent.ACTION_DOWN -> inputStateMachine.onKeyDown(boxAction, nowMs, isRepeat = event.repeatCount > 0)
                KeyEvent.ACTION_UP -> inputStateMachine.onKeyUp(boxAction, nowMs)
                else -> KeyDispatchResult(consumed = false)
            }
            syncBackLongPressTimer()
            if (result.effects.isNotEmpty()) {
                applyInputEffects(result.effects)
            }
            if (result.consumed) return true
            if (inputStateMachine.layer == BoxInputLayer.HUD_MENU && !isStandardAndroidNavKeyCode(event.keyCode)) {
                val standardKeyCode = toStandardAndroidNavKeyCode(boxAction)
                if (standardKeyCode != null) {
                    val remapped = KeyEvent(
                        event.downTime,
                        event.eventTime,
                        event.action,
                        standardKeyCode,
                        event.repeatCount,
                        event.metaState,
                    )
                    return super.dispatchKeyEvent(remapped)
                }
            }
        }
        if (isModalLayer ||
            inputStateMachine.layer == BoxInputLayer.CONSENT_CARD ||
            inputStateMachine.layer == BoxInputLayer.ON_SCREEN_KEYBOARD
        ) {
            return true
        }
        return super.dispatchKeyEvent(event)
    }

    override fun dispatchGenericMotionEvent(ev: MotionEvent): Boolean {
        noteUserActivity()
        if (ev.actionMasked == MotionEvent.ACTION_SCROLL && (ev.metaState and KeyEvent.META_CTRL_ON) != 0) {
            val vscroll = ev.getAxisValue(MotionEvent.AXIS_VSCROLL)
            if (vscroll != 0f) {
                handleZoomScroll(vscroll)
                return true
            }
        }
        return super.dispatchGenericMotionEvent(ev)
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

    @Suppress("DEPRECATION")
    private fun activeDisplay() =
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            display ?: windowManager.defaultDisplay
        } else {
            windowManager.defaultDisplay
        }

    override fun surfaceCreated(holder: SurfaceHolder) {}

    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {
        val display = activeDisplay()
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
            if (!hasExplicitDisplayModePref) {
                val resolvedMode = BoxDisplayMode.defaultForSurface(width, height)
                if (resolvedMode != displayMode) {
                    displayMode = resolvedMode
                    displayModeButton.text = displayModeLabel(displayMode)
                }
            }
            showDisplayModeHelp(error = null)
            val builtIn = resolveBuiltInProfile(displayMode, width, height, display.refreshRate)
            stereoOverlay.stereoMode = builtIn.overlayMode
            setProfileStatus(profileSummary(builtIn), isError = false)
            renderer.setSurface(
                holder.surface,
                display.refreshRate,
                display.rotation,
                builtIn.json,
                builtIn.horizontalFovDeg,
                builtIn.verticalFovDeg,
            )
        } else {
            val external = externalProfileJson
            val extFov = external?.let(::extractProfileFovDeg)
            stereoOverlay.stereoMode = detectOverlayStereoMode(external.orEmpty(), width, height)
            if (extFov != null) {
                renderer.setSurface(
                    holder.surface,
                    display.refreshRate,
                    display.rotation,
                    external,
                    extFov.first,
                    extFov.second,
                )
            } else {
                renderer.setSurface(holder.surface, display.refreshRate, display.rotation, external)
            }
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
        panel = ScrollView(this).apply {
            addView(content)
            background = roundedRect(Palette.PANEL_SURFACE, Palette.PANEL_BORDER, 1, 14)
        }

        // Shown only while the panel is folded away; the panel header has its own hide button.
        hudCapsule = button(getString(R.string.hud_show)) { setPanelOpen(true) }.apply {
            background = capsuleBackground()
            visibility = View.GONE
        }

        overlayColumn = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            addView(
                hudCapsule,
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

        workspaceToast = TextView(this).apply {
            textSize = 14f
            typeface = Typeface.create(Typeface.DEFAULT, Typeface.BOLD)
            fontFeatureSettings = "tnum"
            setTextColor(Palette.TEXT_PRIMARY)
            setPadding(dp(14), dp(7), dp(14), dp(7))
            background = roundedRect(Palette.CAPSULE_FOCUSED, Palette.PANEL_BORDER, 1, 18)
            visibility = View.GONE
            isFocusable = false
            isClickable = false
        }
        tileControlBanner = TextView(this).apply {
            textSize = 13f
            typeface = Typeface.create(Typeface.DEFAULT, Typeface.BOLD)
            setTextColor(Palette.TEXT_PRIMARY)
            setPadding(dp(16), dp(8), dp(16), dp(8))
            background = roundedRect(Palette.CAPSULE_FOCUSED, Palette.ACCENT_BRIGHT, 1, 18)
            visibility = View.GONE
            isFocusable = false
            isClickable = false
        }
        airplayPinOverlay = buildAirPlayPinOverlay()
        hubPairingOverlay = buildHubPairingOverlay()
        consentOverlay = buildConsentOverlay()
        oskOverlay = buildOskOverlay()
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
            addView(
                workspaceToast,
                FrameLayout.LayoutParams(
                    FrameLayout.LayoutParams.WRAP_CONTENT,
                    FrameLayout.LayoutParams.WRAP_CONTENT,
                    Gravity.TOP or Gravity.CENTER_HORIZONTAL,
                ),
            )
            addView(
                tileControlBanner,
                FrameLayout.LayoutParams(
                    FrameLayout.LayoutParams.WRAP_CONTENT,
                    FrameLayout.LayoutParams.WRAP_CONTENT,
                    Gravity.BOTTOM or Gravity.CENTER_HORIZONTAL,
                ).apply {
                    bottomMargin = dp(8)
                },
            )
            addView(
                hubPairingOverlay,
                FrameLayout.LayoutParams(
                    FrameLayout.LayoutParams.MATCH_PARENT,
                    FrameLayout.LayoutParams.MATCH_PARENT,
                ),
            )
            addView(
                airplayPinOverlay,
                FrameLayout.LayoutParams(
                    FrameLayout.LayoutParams.MATCH_PARENT,
                    FrameLayout.LayoutParams.MATCH_PARENT,
                ),
            )
            addView(
                oskOverlay,
                FrameLayout.LayoutParams(
                    FrameLayout.LayoutParams.MATCH_PARENT,
                    FrameLayout.LayoutParams.MATCH_PARENT,
                ),
            )
            addView(
                consentOverlay,
                FrameLayout.LayoutParams(
                    FrameLayout.LayoutParams.MATCH_PARENT,
                    FrameLayout.LayoutParams.MATCH_PARENT,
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

        // Title and Hub state: the line a returning user reads first, beside the hide button.
        val titleColumn = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            addView(label(getString(R.string.app_name), 20, bold = true).apply { setPadding(0, 0, 0, 0) })
            hubText = label(getString(R.string.hub_starting), color = Palette.TEXT_SECONDARY).apply { setPadding(0, dp(2), 0, 0) }
            addView(hubText)
        }
        hideButton = button(getString(R.string.hud_hide)) { setPanelOpen(false) }.apply {
            contentDescription = getString(R.string.hud_hide_description)
        }
        content.addView(
            LinearLayout(this).apply {
                orientation = LinearLayout.HORIZONTAL
                gravity = Gravity.CENTER_VERTICAL
                addView(titleColumn, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f).apply {
                    marginEnd = dp(8)
                })
                addView(hideButton, LinearLayout.LayoutParams(
                    LinearLayout.LayoutParams.WRAP_CONTENT,
                    LinearLayout.LayoutParams.WRAP_CONTENT,
                ))
            },
            fullWidth(),
        )
        retryHubButton = button(getString(R.string.hub_retry), emphasized = true) { retryHub() }.apply {
            visibility = View.GONE
        }
        content.addView(retryHubButton, fullWidth(top = 6, bottom = 4))

        // Pairing comes first: it is the only task a new box has.
        content.addView(sectionHeader(getString(R.string.section_pair)))
        pairingButton = button(getString(R.string.pairing_open), emphasized = true) { togglePairing() }
        content.addView(pairingButton, fullWidth(top = 4, bottom = 4))
        pairingHint = label(getString(R.string.pairing_off_hint), size = 13, color = Palette.TEXT_SECONDARY)
        content.addView(pairingHint)
        pairingFeedbackText = label("", size = 13, color = Palette.TEXT_SUCCESS).apply {
            visibility = View.GONE
        }
        content.addView(pairingFeedbackText)
        pairingCard = buildPairingCard()
        content.addView(pairingCard, fullWidth(top = 6))

        content.addView(sectionHeader(getString(R.string.section_screens)))
        screensList = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
        content.addView(screensList)
        slotLimitButton = button(getString(R.string.slot_limit_3)) { toggleSlotLimit() }
        content.addView(slotLimitButton, fullWidth(top = 6, bottom = 2))

        content.addView(sectionHeader(getString(R.string.section_streams)))
        openStreamOskButton = button(getString(R.string.streams_enter_url), emphasized = true) {
            openStreamOsk()
        }
        content.addView(openStreamOskButton, fullWidth(top = 4, bottom = 4))
        streamFavoritesList = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
        content.addView(streamFavoritesList)

        content.addView(sectionHeader(getString(R.string.section_display)))
        renderText = label(getString(R.string.render_preparing), size = 13, color = Palette.TEXT_SECONDARY).apply {
            visibility = View.GONE
        }
        content.addView(renderText)
        displayModeButton = button(displayModeLabel(displayMode)) { toggleDisplayMode() }
        content.addView(displayModeButton, fullWidth(top = 4, bottom = 2))
        displayModeHelp = label(displayModeHelpText(displayMode), size = 13, color = Palette.TEXT_SECONDARY)
        content.addView(displayModeHelp)
        zoomOutButton = button("−") { stepWorkspaceZoom(-1) }.apply {
            contentDescription = getString(R.string.canvas_zoom_out)
        }
        zoomLabelButton = button(zoomLabelText()) { resetWorkspaceZoom() }
        zoomInButton = button("+") { stepWorkspaceZoom(1) }.apply {
            contentDescription = getString(R.string.canvas_zoom_in)
        }
        val zoomRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            addView(
                zoomOutButton,
                LinearLayout.LayoutParams(dp(56), LinearLayout.LayoutParams.WRAP_CONTENT).apply {
                    marginEnd = dp(6)
                },
            )
            addView(
                zoomLabelButton,
                LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f).apply {
                    marginEnd = dp(6)
                },
            )
            addView(
                zoomInButton,
                LinearLayout.LayoutParams(dp(56), LinearLayout.LayoutParams.WRAP_CONTENT),
            )
        }
        content.addView(zoomRow, fullWidth(top = 4, bottom = 2))
        updateZoomControls()
        val layoutButton = button(getString(R.string.layout_arc)) {}
        layoutButton.setOnClickListener {
            dualRow = !dualRow
            renderer.setWorkspace(currentLayout(), DEFAULT_WORKSPACE_DISTANCE_M, workspaceZoom.scale)
            layoutButton.text = getString(if (dualRow) R.string.layout_rows else R.string.layout_arc)
        }
        content.addView(buttonRow(layoutButton, button(getString(R.string.recenter)) { performRecenter() }))
        audioRouteButton = button(getString(R.string.audio_route_focus)) { cycleAudioRoute() }
        content.addView(audioRouteButton, fullWidth(top = 4, bottom = 2))
        usbImuText = label("", size = 13, color = Palette.TEXT_SECONDARY).apply {
            visibility = View.GONE
        }
        content.addView(usbImuText)
        usbImuButton = button(getString(R.string.usb_imu_enable), emphasized = true) {
            renderer.retryUsbImu()
        }.apply {
            visibility = View.GONE
        }
        content.addView(usbImuButton, fullWidth(top = 4, bottom = 2))

        content.addView(sectionHeader(getString(R.string.section_airplay)))
        airplaySwitch = switch(getString(R.string.airplay_switch)) { checked ->
            if (!updatingAirPlaySwitches) setAirPlayEnabled(checked)
        }
        content.addView(airplaySwitch, fullWidth())
        airplayPinSwitch = switch(getString(R.string.airplay_pin_switch)) { checked ->
            if (!updatingAirPlaySwitches) setAirPlayPinRequired(checked)
        }
        content.addView(airplayPinSwitch, fullWidth())
        airplayText = label(getString(R.string.airplay_starting), size = 13, color = Palette.TEXT_SECONDARY).apply {
            fontFeatureSettings = "tnum"
        }
        content.addView(airplayText)
        content.addView(label(getString(R.string.section_remembered_devices), size = 13, bold = true, color = Palette.TEXT_SECONDARY).apply {
            setPadding(0, dp(8), 0, dp(2))
        })
        rememberedDevicesList = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
        content.addView(rememberedDevicesList)

        content.addView(sectionHeader(""))
        advancedButton = button(getString(R.string.advanced_show)) { setAdvancedOpen(!advancedOpen) }
        content.addView(advancedButton, fullWidth())
        advancedContent = buildAdvancedContent()
        content.addView(advancedContent, fullWidth(top = 6))

        licenseButton = button(getString(R.string.about_button)) { showLicense() }
        content.addView(licenseButton, fullWidth(top = 8))

        showSources()
    }

    private fun buildPairingCard(): LinearLayout = LinearLayout(this).apply {
        orientation = LinearLayout.VERTICAL
        gravity = Gravity.CENTER_HORIZONTAL
        visibility = View.GONE
        codeText = TextView(this@MainActivity).apply {
            textSize = 34f
            typeface = Typeface.create(Typeface.MONOSPACE, Typeface.BOLD)
            fontFeatureSettings = "tnum"
            letterSpacing = 0.06f
            setTextColor(Palette.TEXT_PRIMARY)
            gravity = Gravity.CENTER_HORIZONTAL
        }
        addView(codeText, fullWidth())
        countdownBar = ProgressBar(this@MainActivity, null, android.R.attr.progressBarStyleHorizontal).apply {
            max = 1000
            isIndeterminate = false
            progressDrawable = countdownDrawable()
            importantForAccessibility = View.IMPORTANT_FOR_ACCESSIBILITY_NO
        }
        addView(countdownBar, LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, dp(6)).apply {
            topMargin = dp(6)
        })
        countdownText = label("", size = 13, color = Palette.TEXT_SECONDARY).apply {
            fontFeatureSettings = "tnum"
            gravity = Gravity.CENTER_HORIZONTAL
        }
        addView(countdownText, fullWidth(bottom = 4))
        showFullscreenCodeButton = button(getString(R.string.pairing_show_fullscreen), emphasized = true) {
            showHubPairingOverlay()
        }
        addView(showFullscreenCodeButton, fullWidth(top = 4))
    }

    private fun buildHubPairingOverlay(): FrameLayout {
        val card = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            gravity = Gravity.CENTER_HORIZONTAL
            setPadding(dp(24), dp(20), dp(24), dp(20))
            background = roundedRect(Palette.MODAL_CARD_BG, Palette.ACCENT_BRIGHT, 2, 18)
            isClickable = true
        }
        hubPairingCard = card
        card.addView(
            label(getString(R.string.pairing_overlay_title), size = 18, bold = true).apply {
                gravity = Gravity.CENTER_HORIZONTAL
                isAccessibilityHeading = true
            },
            fullWidth(),
        )
        card.addView(
            label(getString(R.string.pairing_scan_hint), size = 14, color = Palette.TEXT_SECONDARY).apply {
                gravity = Gravity.CENTER_HORIZONTAL
            },
            fullWidth(top = 2, bottom = 8),
        )
        hubPairingCodeText = TextView(this).apply {
            textSize = 48f
            typeface = Typeface.create(Typeface.MONOSPACE, Typeface.BOLD)
            fontFeatureSettings = "tnum"
            letterSpacing = 0.08f
            setTextColor(Palette.TEXT_PRIMARY)
            gravity = Gravity.CENTER_HORIZONTAL
            setPadding(0, dp(4), 0, dp(4))
        }
        card.addView(hubPairingCodeText, fullWidth())
        hubPairingMetaText = TextView(this).apply {
            textSize = 14f
            typeface = Typeface.MONOSPACE
            fontFeatureSettings = "tnum"
            setTextColor(Palette.TEXT_SECONDARY)
            gravity = Gravity.CENTER_HORIZONTAL
            setPadding(0, dp(2), 0, dp(8))
            visibility = View.GONE
        }
        card.addView(hubPairingMetaText, fullWidth())
        hubPairingCountdownBar = ProgressBar(this, null, android.R.attr.progressBarStyleHorizontal).apply {
            max = 1000
            isIndeterminate = false
            progressDrawable = countdownDrawable()
            importantForAccessibility = View.IMPORTANT_FOR_ACCESSIBILITY_NO
        }
        card.addView(
            hubPairingCountdownBar,
            LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, dp(6)).apply {
                topMargin = dp(4)
            },
        )
        hubPairingCountdownText = label("", size = 13, color = Palette.TEXT_SECONDARY).apply {
            fontFeatureSettings = "tnum"
            gravity = Gravity.CENTER_HORIZONTAL
        }
        card.addView(hubPairingCountdownText, fullWidth(top = 4, bottom = 10))

        val hideId = View.generateViewId()
        val stopId = View.generateViewId()
        hubPairingHideButton = button(getString(R.string.pairing_overlay_hide), emphasized = true) {
            hideHubPairingOverlay(restoreFocus = true)
        }.apply {
            id = hideId
            nextFocusLeftId = stopId
            nextFocusRightId = stopId
            nextFocusUpId = stopId
            nextFocusDownId = stopId
        }
        hubPairingStopButton = button(getString(R.string.pairing_close)) {
            stopPairingFromOverlay()
        }.apply {
            id = stopId
            nextFocusLeftId = hideId
            nextFocusRightId = hideId
            nextFocusUpId = hideId
            nextFocusDownId = hideId
        }
        card.addView(buttonRow(hubPairingHideButton, hubPairingStopButton))

        return FrameLayout(this).apply {
            setBackgroundColor(Palette.MODAL_SCRIM)
            visibility = View.GONE
            isClickable = true
            isFocusable = false
            addView(
                card,
                FrameLayout.LayoutParams(dp(500), FrameLayout.LayoutParams.WRAP_CONTENT, Gravity.CENTER).apply {
                    marginStart = dp(20)
                    marginEnd = dp(20)
                },
            )
        }
    }

    private fun buildAdvancedContent(): LinearLayout = LinearLayout(this).apply {
        orientation = LinearLayout.VERTICAL
        visibility = View.GONE
        diagnosticsText = label(getString(R.string.render_preparing), size = 13, color = Palette.TEXT_SECONDARY).apply {
            fontFeatureSettings = "tnum"
        }
        addView(diagnosticsText)
        profileText = label("", size = 13, color = Palette.TEXT_SECONDARY)
        addView(profileText)
        resetProfileButton = button(getString(R.string.profile_reset)) { resetProfile() }
        addView(buttonRow(button(getString(R.string.profile_open)) { chooseProfile() }, resetProfileButton))
        addView(
            switch(getString(R.string.local_video)) { checked ->
                localVideo = checked
                renderer.setDiagnostics(checked)
                showSources()
            },
            fullWidth(top = 6),
        )
        addView(label(getString(R.string.pairing_link_title), size = 13, bold = true, color = Palette.TEXT_SECONDARY).apply {
            setPadding(0, dp(10), 0, dp(2))
        })
        qrView = PairingQrView(this@MainActivity).apply {
            contentDescription = getString(R.string.pairing_qr_description)
            minimumWidth = dp(QR_SIDE_DP)
            visibility = View.GONE
        }
        addView(
            qrView,
            LinearLayout.LayoutParams(dp(QR_SIDE_DP), dp(QR_SIDE_DP)).apply {
                gravity = Gravity.CENTER_HORIZONTAL
                topMargin = dp(6)
                bottomMargin = dp(4)
            },
        )
        qrNote = label("", size = 13, color = Palette.TEXT_WARNING).apply {
            gravity = Gravity.CENTER_HORIZONTAL
            visibility = View.GONE
        }
        addView(qrNote, fullWidth())
        pairingLinkText = label(getString(R.string.pairing_link_none), size = 13, color = Palette.TEXT_SECONDARY).apply {
            setTextIsSelectable(true)
        }
        addView(pairingLinkText)
        copyPairingButton = button(getString(R.string.pairing_copy)) { copyPairingUri() }.apply {
            isEnabled = false
        }
        addView(copyPairingButton, fullWidth(top = 4))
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
        if (::airplayPinCard.isInitialized && availableWidth > 0) {
            val targetPinW = minOf(dp(440), (availableWidth - dp(24)).coerceAtLeast(dp(240)))
            val lp = airplayPinCard.layoutParams as FrameLayout.LayoutParams
            if (lp.width != targetPinW) {
                lp.width = targetPinW
                airplayPinCard.layoutParams = lp
            }
        }
        if (::hubPairingCard.isInitialized && availableWidth > 0) {
            val targetPairingW = minOf(dp(500), (availableWidth - dp(24)).coerceAtLeast(dp(240)))
            val lp = hubPairingCard.layoutParams as FrameLayout.LayoutParams
            if (lp.width != targetPairingW) {
                lp.width = targetPairingW
                hubPairingCard.layoutParams = lp
            }
        }
        if (::consentCard.isInitialized && availableWidth > 0) {
            val targetConsentW = minOf(dp(500), (availableWidth - dp(24)).coerceAtLeast(dp(240)))
            val lp = consentCard.layoutParams as FrameLayout.LayoutParams
            if (lp.width != targetConsentW) {
                lp.width = targetConsentW
                consentCard.layoutParams = lp
            }
        }
        if (::oskCard.isInitialized && availableWidth > 0) {
            val targetOskW = minOf(dp(640), (availableWidth - dp(24)).coerceAtLeast(dp(260)))
            val lp = oskCard.layoutParams as FrameLayout.LayoutParams
            if (lp.width != targetOskW) {
                lp.width = targetOskW
                oskCard.layoutParams = lp
            }
        }
    }

    private fun updateHub(state: HubStatus) {
        val wasReady = hubStatus.ready
        val prevPairing = hubStatus.pairing
        val pairingStartedOrChanged = state.pairing != null &&
            (prevPairing == null || prevPairing.code != state.pairing.code || prevPairing.opened != state.pairing.opened)
        val pairingEnded = prevPairing != null && state.pairing == null
        val newlyFailed = state.failed && !hubStatus.failed
        hubStatus = state
        if (!state.ready && wasReady) {
            evictionTracker.reset()
        }
        // Give the new screen a full idle period on show before the panel folds.
        if (pairingEnded) lastInteractionMs = SystemClock.uptimeMillis()
        // A folded panel hides the Hub error and its retry button.
        if (newlyFailed && !panelOpen) setPanelOpen(true)
        // A failed pairing request is feedback on that tap; the status line keeps the Hub's state.
        val pairingFailure = state.phase == HubPhase.PAIRING_UNAVAILABLE || state.phase == HubPhase.PAIRING_CLOSE_FAILED
        val shownPhase = when {
            !pairingFailure -> state.phase
            state.ready -> HubPhase.RUNNING
            else -> HubPhase.WAITING
        }
        hubText.text = getString(hubPhaseText(shownPhase))
        hubText.setTextColor(
            when {
                shownPhase.isError -> Palette.TEXT_ERROR
                state.ready -> Palette.TEXT_PRIMARY
                else -> Palette.TEXT_SECONDARY
            },
        )
        reconcileFocusedSource(if (state.ready) state.sources else emptyList())
        updateSlotLimitButton()
        updateAudioRouteButton()
        boxAudio.setRoute(state.audioRoute)
        updateRetryControls()
        updatePairingControls(clearFeedback = pairingEnded)
        if (pairingEnded) {
            hideHubPairingOverlay(restoreFocus = true)
        } else if (pairingStartedOrChanged) {
            showHubPairingOverlay()
        }
        if (pairingFailure) showPairingFeedback(getString(hubPhaseText(state.phase)), isError = true)
        showSources()
        updateHudToggle()
        scheduleAutoCollapse()
        renderer.setSlotLimit(state.slotLimit)
        renderer.setTiles(if (state.ready) state.tiles else emptyList())
        if (state.ready) {
            val eviction = evictionTracker.accept(state.lastEviction)
            if (eviction != null) {
                val detachEffects = inputStateMachine.onTileDetached(eviction.tileId)
                if (detachEffects.isNotEmpty()) applyInputEffects(detachEffects)
                applyAirPlayConsentEffects(
                    airplayConsent.onSourceEvicted(eviction.tileId, state.ready),
                )
                val toastMessage = if (eviction.label.isNotEmpty()) {
                    getString(R.string.fifo_eviction_toast, eviction.label)
                } else {
                    getString(R.string.fifo_eviction_toast_generic, eviction.tileId)
                }
                showWorkspaceToast(toastMessage, FIFO_EVICTION_TOAST_MS)
            }
        }
        val hadPendingConsent = consentGate.hasPending
        consentGate.reconcileHubPending(if (state.ready) state.pendingRequests else emptyList())
        syncConsentOverlay(hadPendingConsent)
        if (state.ready && !wasReady) {
            airplay.onHubReady()
            applyAirPlayConsentEffects(
                airplayConsent.onHubReadyChanged(
                    hubReady = true,
                    latestAirPlayStatus = latestAirPlayStatus,
                    defaultLabel = getString(R.string.source_kind_ios),
                ),
            )
        } else if (!state.ready && wasReady) {
            airplay.onHubLost()
            applyAirPlayConsentEffects(
                airplayConsent.onHubReadyChanged(
                    hubReady = false,
                    latestAirPlayStatus = latestAirPlayStatus,
                    defaultLabel = getString(R.string.source_kind_ios),
                ),
            )
        }
    }

    private fun setAirPlayEnabled(enabled: Boolean) {
        if (!airplay.isAvailable) return
        airplayEnabled = enabled
        getSharedPreferences(PREFS_NAME, MODE_PRIVATE).edit()
            .putBoolean(PREF_AIRPLAY_ENABLED, airplayEnabled)
            .apply()
        airplay.configure(airplayEnabled, airplayPinRequired)
    }

    private fun setAirPlayPinRequired(required: Boolean) {
        if (!airplay.isAvailable) return
        airplayPinRequired = required
        getSharedPreferences(PREFS_NAME, MODE_PRIVATE).edit()
            .putBoolean(PREF_AIRPLAY_PIN, airplayPinRequired)
            .apply()
        airplay.configure(airplayEnabled, airplayPinRequired)
    }

    private fun updateAirPlay(status: AirPlayStatus) {
        latestAirPlayStatus = status
        val hadPin = airplayPinActive
        val pinCode = status.pinCode?.trim()?.ifEmpty { null }
        airplayPinActive = pinCode != null
        if (airplayPinActive) {
            if (!hadPin || status.pinSeq != activeAirPlayPinSeq) {
                activeAirPlayPinSeq = status.pinSeq
                airplayPinExpiresUptimeMs = SystemClock.uptimeMillis() + AIRPLAY_PIN_LIFETIME_MS
            }
        } else {
            activeAirPlayPinSeq = 0L
            airplayPinExpiresUptimeMs = 0L
            if (hadPin) {
                lastInteractionMs = SystemClock.uptimeMillis()
            }
        }
        handleAirPlayConsent(status)
        updateAirPlayControls(status)
        syncAirPlayPinOverlay()
        scheduleAutoCollapse()
    }

    private fun handleAirPlayVideoUrl(event: AirPlayEvent.VideoUrl) {
        // v0.6.0: nothing plays an AirPlay video link, so say that instead of "Opening stream".
        if (event.action == "play" && event.url.isNotBlank()) {
            showWorkspaceToast(getString(R.string.airplay_video_url_not_enabled_toast))
        }
    }

    private fun updateAirPlayControls(status: AirPlayStatus) {
        updatingAirPlaySwitches = true
        try {
            airplaySwitch.isEnabled = status.available
            airplaySwitch.isChecked = status.available && airplayEnabled
            airplayPinSwitch.isEnabled = status.available
            airplayPinSwitch.isChecked = status.available && airplayPinRequired
        } finally {
            updatingAirPlaySwitches = false
        }
        val client = status.clientName?.ifBlank { null } ?: getString(R.string.source_kind_ios)
        airplayText.text = when (status.phase) {
            AirPlayPhase.UNAVAILABLE -> getString(R.string.airplay_unavailable)
            AirPlayPhase.OFF -> getString(R.string.airplay_off)
            AirPlayPhase.STARTING -> getString(R.string.airplay_starting)
            AirPlayPhase.PAUSED -> getString(R.string.airplay_paused)
            AirPlayPhase.READY -> getString(
                if (status.pinRequired) R.string.airplay_ready_pin else R.string.airplay_ready,
                status.displayName,
            )
            AirPlayPhase.PIN_PROMPT -> getString(R.string.airplay_pin_code, status.pinCode.orEmpty())
            AirPlayPhase.CONNECTING -> getString(R.string.airplay_connecting, client)
            AirPlayPhase.CONNECTED -> getString(R.string.airplay_connected, client)
            AirPlayPhase.STREAMING -> getString(R.string.airplay_streaming, client, status.width, status.height)
            AirPlayPhase.START_FAILED -> getString(R.string.airplay_failed_start)
            AirPlayPhase.STOPPED -> getString(R.string.airplay_stopped)
        }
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
        retryHubButton.text = getString(if (hubRetryInFlight) R.string.hub_retrying else R.string.hub_retry)
    }

    private fun updatePairingControls(clearFeedback: Boolean = false) {
        val activePairing = hubStatus.pairing
        pairingButton.isEnabled = hubStatus.ready && !pairingInFlight
        pairingButton.text = getString(
            when {
                pairingInFlight && activePairing == null -> R.string.pairing_opening
                pairingInFlight -> R.string.pairing_closing
                activePairing == null -> R.string.pairing_open
                else -> R.string.pairing_close
            },
        )
        if (activePairing != null) {
            hubPairingStopButton.isEnabled = hubStatus.ready && !pairingInFlight
            hubPairingStopButton.text = getString(
                if (pairingInFlight) R.string.pairing_closing else R.string.pairing_close,
            )
            renderPairingDetails(activePairing)
            if (visible && pairingRemainingSeconds(activePairing.expires, Instant.now()) > 0L) {
                startPairingTicker()
            } else {
                stopPairingTicker()
            }
        } else {
            stopPairingTicker()
            if (clearFeedback) clearPairingFeedback()
            pairingCard.visibility = View.GONE
            qrView.code = null
            qrView.visibility = View.GONE
            qrNote.text = ""
            qrNote.visibility = View.GONE
            hideHubPairingOverlay(restoreFocus = false)
            pairingHint.text = getString(R.string.pairing_off_hint)
            copyPairingButton.isEnabled = false
            pairingLinkText.text = getString(R.string.pairing_link_none)
        }
    }

    private fun renderPairingDetails(pairing: Pairing) {
        val now = Instant.now()
        val remaining = pairingRemainingSeconds(pairing.expires, now)
        val uri = pairing.uri?.toString()
        pairingCard.visibility = View.VISIBLE
        pairingHint.text = getString(R.string.pairing_scan_hint)

        val qr = if (uri == null) null else qrFor(uri)
        qrView.code = if (remaining > 0L) qr else null
        qrView.visibility = if (qr != null && remaining > 0L) View.VISIBLE else View.GONE
        val note = when {
            remaining <= 0L -> null
            uri == null -> getString(R.string.pairing_no_lan)
            qr == null -> getString(R.string.pairing_qr_too_long)
            else -> null
        }
        qrNote.text = note.orEmpty()
        qrNote.visibility = if (note == null) View.GONE else View.VISIBLE

        val grouped = groupPairingCode(pairing.code)
        val codeDescription = getString(R.string.pairing_code_description, pairing.code.toCharArray().joinToString(" "))
        val codeColor = if (remaining > 0L) Palette.TEXT_PRIMARY else Palette.TEXT_DISABLED
        val progress = pairingProgressPermille(pairing.opened, pairing.expires, now)
        val countdownLabel = if (remaining > 0L) {
            getString(R.string.pairing_expires_in, formatCountdownClock(remaining))
        } else {
            getString(R.string.pairing_expired)
        }
        val countdownColor = if (remaining > 0L) Palette.TEXT_SECONDARY else Palette.TEXT_WARNING

        codeText.text = grouped
        codeText.contentDescription = codeDescription
        codeText.setTextColor(codeColor)
        countdownBar.progress = progress
        countdownText.text = countdownLabel
        countdownText.setTextColor(countdownColor)

        hubPairingCodeText.text = grouped
        hubPairingCodeText.contentDescription = codeDescription
        hubPairingCodeText.setTextColor(codeColor)
        val metaText = formatPairingMetadata(pairing.pinPrefix, selectPrimaryPairingAddress(pairing.addresses))
        hubPairingMetaText.text = metaText
        hubPairingMetaText.visibility = if (metaText.isEmpty()) View.GONE else View.VISIBLE
        hubPairingCountdownBar.progress = progress
        hubPairingCountdownText.text = countdownLabel
        hubPairingCountdownText.setTextColor(countdownColor)

        pairingLinkText.text = uri ?: getString(R.string.pairing_no_lan)
        copyPairingButton.isEnabled = uri != null && remaining > 0L && !pairingInFlight
    }

    private fun isConsentOrOskVisible(): Boolean =
        (::consentOverlay.isInitialized && consentOverlay.visibility == View.VISIBLE) ||
            (::oskOverlay.isInitialized && oskOverlay.visibility == View.VISIBLE)

    private fun showHubPairingOverlay() {
        val activePairing = hubStatus.pairing ?: return
        if (!::hubPairingOverlay.isInitialized) return
        renderPairingDetails(activePairing)
        hubPairingOverlay.visibility = View.VISIBLE
        updateModalFocusIsolation()
        if (!isConsentOrOskVisible()) {
            hubPairingHideButton.requestFocus()
            hubPairingHideButton.post {
                if (!isDestroyed && hubPairingOverlay.visibility == View.VISIBLE && !isConsentOrOskVisible()) {
                    hubPairingHideButton.requestFocus()
                }
            }
        }
        scheduleAutoCollapse()
    }

    private fun hideHubPairingOverlay(restoreFocus: Boolean) {
        if (!::hubPairingOverlay.isInitialized || hubPairingOverlay.visibility != View.VISIBLE) return
        hubPairingOverlay.visibility = View.GONE
        updateModalFocusIsolation()
        if (restoreFocus && panelOpen && !isConsentOrOskVisible()) {
            if (hubStatus.pairing != null && ::showFullscreenCodeButton.isInitialized && pairingCard.visibility == View.VISIBLE) {
                showFullscreenCodeButton.requestFocus()
            } else if (::pairingButton.isInitialized) {
                pairingButton.requestFocus()
            }
        }
        scheduleAutoCollapse()
    }

    private fun stopPairingFromOverlay() {
        if (pairingInFlight || !hubStatus.ready || hubStatus.pairing == null) return
        togglePairing()
    }

    /**
     * Encodes once per pairing link; the ticker redraws every second. Tries the first
     * three addresses, then fewer, so the code stays coarse enough to scan off the glasses.
     */
    private fun qrFor(uri: String): QrCode? {
        if (qrSource != uri) {
            qrSource = uri
            qrCode = (QR_MAX_ADDRESSES downTo 1).asSequence()
                .mapNotNull { pairingUriWithAddressLimit(uri, it) }
                .mapNotNull { QrCode.encode(it, QrCode.Ecl.M, maxVersion = MAX_QR_VERSION) }
                .firstOrNull()
                // A link with other parameters is encoded as is.
                ?: QrCode.encode(uri, QrCode.Ecl.M, maxVersion = MAX_QR_VERSION)
        }
        return qrCode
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
            showPairingFeedback(getString(R.string.clipboard_unavailable), isError = true)
            return
        }
        try {
            clipboard.setPrimaryClip(ClipData.newPlainText(getString(R.string.pairing_link_title), uri))
            showPairingFeedback(getString(R.string.pairing_copied), isError = false)
        } catch (_: Exception) {
            showPairingFeedback(getString(R.string.pairing_copy_failed), isError = true)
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

    private fun showSources() {
        val sources = if (hubStatus.ready) hubStatus.sources else emptyList()
        // The Hub reports every second; rebuild the rows only when what they show has changed.
        val key = Triple(sources, render.ports, localVideo to focusedSourceId)
        if (key == shownSources) return
        shownSources = key
        screensList.removeAllViews()
        if (sources.isEmpty()) {
            screensList.addView(label(getString(R.string.screens_empty), size = 13, color = Palette.TEXT_SECONDARY))
            return
        }
        for (source in sources) {
            val port = render.ports[source.id]
            val canReceive = !render.state.isError && render.ports.size < hubStatus.slotLimit
            val state = sourceState(source, receiving = port != null, canReceive = canReceive)
            val baseName = source.label.ifEmpty { getString(sourceKindText(source.kind)) }
            val name = if (source.slotIndex >= 0) {
                getString(R.string.source_slot_badge, source.slotIndex + 1, baseName)
            } else {
                baseName
            }
            var stateText = getString(sourceStateText(state))
            if (localVideo && port != null) stateText = getString(R.string.source_port, stateText, port)
            val isFocusedSlot = source.online && source.id == focusedSourceId
            val row = LinearLayout(this).apply {
                orientation = LinearLayout.VERTICAL
                minimumHeight = dp(48)
                gravity = Gravity.CENTER_VERTICAL
                setPadding(dp(8), dp(4), dp(8), dp(4))
                isFocusable = source.online
                isClickable = source.online
                background = if (isFocusedSlot) {
                    roundedRect(Palette.BUTTON_PRESSED, Palette.ACCENT_BRIGHT, 1, 8)
                } else {
                    focusRingBackground()
                }
                contentDescription = getString(R.string.source_row, name, stateText)
                if (source.online) {
                    setOnClickListener {
                        focusedSourceId = source.id
                        inputStateMachine.updateFocusedTile(source.id)
                        hub.focusTile(source.id)
                        showSources()
                        showWorkspaceToast(getString(R.string.source_focus_toast, baseName))
                    }
                }
            }
            row.addView(label(name, color = Palette.TEXT_PRIMARY).apply {
                maxLines = 2
                ellipsize = TextUtils.TruncateAt.END
                setPadding(0, 0, 0, 0)
            })
            row.addView(label(stateText, size = 13, color = sourceStateColor(state)).apply {
                fontFeatureSettings = "tnum"
                setPadding(0, 0, 0, 0)
            })
            screensList.addView(row)
        }
    }

    private fun showRenderStatus() {
        val state = render.state
        val text = getString(renderStateText(state))
        renderText.text = text
        renderText.setTextColor(if (state.isError) Palette.TEXT_ERROR else Palette.TEXT_SECONDARY)
        renderText.visibility = if (state.showInPanel) View.VISIBLE else View.GONE
        val counts = render.counts
        diagnosticsText.text = if (counts == null) {
            text
        } else {
            text + "\n" + getString(R.string.render_counts, counts.scenes, counts.presents, counts.skipped)
        }
        diagnosticsText.setTextColor(if (state.isError) Palette.TEXT_ERROR else Palette.TEXT_SECONDARY)
    }

    private fun updateUsbImuStatus(state: UsbImuState) {
        when (state) {
            UsbImuState.NO_DEVICE -> {
                usbImuText.visibility = View.GONE
                usbImuButton.visibility = View.GONE
            }
            UsbImuState.ACTIVE -> {
                usbImuText.text = getString(R.string.usb_imu_active)
                usbImuText.setTextColor(Palette.TEXT_SUCCESS)
                usbImuText.visibility = View.VISIBLE
                usbImuButton.visibility = View.GONE
                scheduleAutoCollapse()
            }
            UsbImuState.PERMISSION_NEEDED -> {
                usbImuText.text = getString(R.string.usb_imu_permission_needed)
                usbImuText.setTextColor(Palette.TEXT_WARNING)
                usbImuText.visibility = View.VISIBLE
                usbImuButton.visibility = View.VISIBLE
            }
            UsbImuState.FAILED -> {
                usbImuText.text = getString(R.string.usb_imu_failed)
                usbImuText.setTextColor(Palette.TEXT_ERROR)
                usbImuText.visibility = View.VISIBLE
                usbImuButton.visibility = View.VISIBLE
            }
        }
    }

    private fun streamingCount(): Int =
        if (hubStatus.ready) hubStatus.sources.count { it.online } else 0

    private fun noteUserActivity() {
        lastInteractionMs = SystemClock.uptimeMillis()
        scheduleAutoCollapse()
    }

    private fun workspaceOverlayActive(): Boolean =
        !hubStatus.failed && !render.state.isError &&
            (streamingCount() > 0 || (::renderer.isInitialized && renderer.usbImuState == UsbImuState.ACTIVE))

    private fun isModalOverlayActive(): Boolean =
        (::consentGate.isInitialized && consentGate.hasPending) ||
            (::hubPairingOverlay.isInitialized && hubPairingOverlay.visibility == View.VISIBLE) ||
            inputStateMachine.layer == BoxInputLayer.CONSENT_CARD ||
            inputStateMachine.layer == BoxInputLayer.ON_SCREEN_KEYBOARD ||
            inputStateMachine.layer == BoxInputLayer.TILE_CONTROL

    private fun scheduleAutoCollapse() {
        mainHandler.removeCallbacks(autoCollapse)
        if (!visible || !panelOpen || !workspaceOverlayActive() || hubStatus.pairing != null || airplayPinActive || isModalOverlayActive()) return
        val idle = SystemClock.uptimeMillis() - lastInteractionMs
        mainHandler.postDelayed(autoCollapse, (HUD_AUTO_COLLAPSE_MS - idle).coerceAtLeast(MIN_COLLAPSE_CHECK_MS))
    }

    private fun maybeAutoCollapse() {
        if (!visible || isDestroyed) return
        val idle = SystemClock.uptimeMillis() - lastInteractionMs
        if (shouldAutoCollapse(
                panelOpen = panelOpen,
                streaming = workspaceOverlayActive(),
                pairingActive = hubStatus.pairing != null || airplayPinActive,
                idleMs = idle,
                modalActive = isModalOverlayActive(),
            ) &&
            licenseDialog?.isShowing != true
        ) {
            setPanelOpen(false)
        } else {
            scheduleAutoCollapse()
        }
    }

    private fun setPanelOpen(open: Boolean, fromStateMachine: Boolean = false) {
        val focusInside = panel.hasFocus()
        // Hiding a focused view clears its focus, so read it before the capsule goes away.
        val capsuleFocused = hudCapsule.hasFocus()
        panelOpen = open
        if (!fromStateMachine) {
            val effects = inputStateMachine.syncHudPanelOpen(open)
            if (effects.isNotEmpty()) applyInputEffects(effects)
        }
        updateHudToggle()
        panel.visibility = if (open) View.VISIBLE else View.GONE
        // Keep a remote or keyboard user on a control they can press to bring the panel back.
        if (!open && focusInside) hudCapsule.requestFocus()
        if (open && (capsuleFocused || !focusInside)) hideButton.requestFocus()
        if (open) noteUserActivity()
    }

    private fun updateHudToggle() {
        val streaming = streamingCount()
        hudCapsule.text = if (streaming > 0) {
            resources.getQuantityString(R.plurals.hud_capsule, streaming, streaming)
        } else {
            getString(R.string.hud_show)
        }
        hudCapsule.visibility = if (panelOpen) View.GONE else View.VISIBLE
    }

    private fun setAdvancedOpen(open: Boolean) {
        advancedOpen = open
        advancedContent.visibility = if (open) View.VISIBLE else View.GONE
        advancedButton.text = getString(if (open) R.string.advanced_hide else R.string.advanced_show)
    }

    private fun showDisplayModeHelp(error: String?) {
        displayModeHelp.text = error ?: displayModeHelpText(displayMode)
        displayModeHelp.setTextColor(if (error != null) Palette.TEXT_ERROR else Palette.TEXT_SECONDARY)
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

    private fun profileSummary(profile: BuiltInDisplayProfile): String {
        val layout = getString(
            when (profile.stereoLayout) {
                "sbs_full" -> R.string.profile_layout_sbs_full
                "sbs_half" -> R.string.profile_layout_sbs_half
                else -> R.string.profile_layout_mono
            },
        )
        return getString(R.string.profile_summary, layout, profile.panelWidth, profile.panelHeight)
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
        setProfileStatus(getString(R.string.profile_applying, profileSummary(builtIn)), isError = false, muted = true)
        renderer.useProfile(
            builtIn.json,
            builtIn.horizontalFovDeg,
            builtIn.verticalFovDeg,
        ) { ok ->
            runOnUiThread {
                if (isDestroyed || isFinishing || seq != profileRequestSeq) return@runOnUiThread
                displayModeButton.isEnabled = true
                resetProfileButton.isEnabled = true
                if (ok) {
                    displayMode = targetMode
                    displayModeButton.text = displayModeLabel(targetMode)
                    if (commitDisplayMode) {
                        hasExplicitDisplayModePref = true
                        getSharedPreferences(PREFS_NAME, MODE_PRIVATE).edit()
                            .putString(PREF_DISPLAY_MODE, targetMode.prefValue)
                            .apply()
                    }
                    externalProfileActive = false
                    externalProfileJson = null
                    stereoOverlay.stereoMode = builtIn.overlayMode
                    setProfileStatus(profileSummary(builtIn), isError = false)
                    showDisplayModeHelp(error = null)
                } else {
                    setProfileStatus(getString(R.string.profile_apply_failed), isError = true)
                    // The profile status sits in the collapsed Advanced section; say it next to the button too.
                    showDisplayModeHelp(error = getString(R.string.profile_apply_failed))
                }
            }
        }
    }

    private fun resetProfile() {
        if (!resetProfileButton.isEnabled) return
        val targetMode = if (hasExplicitDisplayModePref) {
            displayMode
        } else {
            val w = if (surfaceWidth > 0) surfaceWidth else resources.displayMetrics.widthPixels
            val h = if (surfaceHeight > 0) surfaceHeight else resources.displayMetrics.heightPixels
            BoxDisplayMode.defaultForSurface(w, h)
        }
        applyBuiltInDisplayMode(targetMode, commitDisplayMode = false)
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
            setProfileStatus(getString(R.string.profile_no_picker), isError = true)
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
                        setProfileStatus(getString(R.string.profile_too_large), isError = true)
                    } else {
                        val extFov = extractProfileFovDeg(json)
                        val onProfileResult: (Boolean) -> Unit = { ok ->
                            runOnUiThread {
                                if (!isDestroyed && !isFinishing && seq == profileRequestSeq) {
                                    externalProfileLoading = false
                                    if (ok) {
                                        externalProfileActive = true
                                        externalProfileJson = json
                                        val w = if (surfaceWidth > 0) surfaceWidth else resources.displayMetrics.widthPixels
                                        val h = if (surfaceHeight > 0) surfaceHeight else resources.displayMetrics.heightPixels
                                        stereoOverlay.stereoMode = detectOverlayStereoMode(json, w, h)
                                        setProfileStatus(getString(R.string.profile_external), isError = false)
                                    } else {
                                        setProfileStatus(getString(R.string.profile_invalid), isError = true)
                                    }
                                }
                            }
                        }
                        if (extFov != null) {
                            renderer.useProfile(json, extFov.first, extFov.second, onProfileResult)
                        } else {
                            renderer.useProfile(json, onResult = onProfileResult)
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
        licenseButton.text = getString(R.string.about_loading)
        val header = getString(R.string.about_header, appVersion())
        val readFailed = getString(R.string.about_read_failed)
        val queued = runOnDocuments {
            val loaded = try {
                header + "\n\n" +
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
                licenseButton.text = getString(R.string.about_button)
                presentLicenseDialog(loaded ?: "$header\n\n$readFailed")
            }
        }
        if (!queued) {
            licenseLoading = false
            licenseButton.isEnabled = true
            licenseButton.text = getString(R.string.about_button)
        }
    }

    @Suppress("DEPRECATION") // The flags overload needs API 33; minSdk is 28.
    private fun appVersion(): String = try {
        packageManager.getPackageInfo(packageName, 0).versionName.orEmpty()
    } catch (_: Exception) {
        ""
    }

    private fun presentLicenseDialog(body: String) {
        if (isDestroyed || isFinishing) return
        releaseTransientInputFocus()
        val notice = label(body).apply {
            setPadding(dp(18), dp(8), dp(18), dp(8))
            setTextIsSelectable(true)
        }
        licenseDialog?.dismiss()
        licenseDialog = AlertDialog.Builder(this)
            .setTitle(R.string.about_title)
            .setView(ScrollView(this).apply { addView(notice) })
            .setPositiveButton(R.string.about_close, null)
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

    private fun hubPhaseText(phase: HubPhase): Int = when (phase) {
        HubPhase.STARTING -> R.string.hub_starting
        HubPhase.RESTARTING -> R.string.hub_restarting
        HubPhase.WAITING -> R.string.hub_waiting
        HubPhase.RUNNING -> R.string.hub_running
        HubPhase.START_FAILED -> R.string.hub_start_failed
        HubPhase.STOPPED -> R.string.hub_stopped
        HubPhase.PAIRING_UNAVAILABLE -> R.string.hub_pairing_unavailable
        HubPhase.PAIRING_CLOSE_FAILED -> R.string.hub_pairing_close_failed
    }

    private fun renderStateText(state: RenderState): Int = when (state) {
        RenderState.PREVIEW -> if (renderReported) R.string.render_preview else R.string.render_preparing
        RenderState.WORKSPACE -> R.string.render_workspace
        RenderState.AUTHENTICATING -> R.string.render_authenticating
        RenderState.RELEASING_MEDIA -> R.string.render_releasing_media
        RenderState.VIDEO_UNAVAILABLE -> R.string.render_video_unavailable
        RenderState.RECEIVER_FAILED -> R.string.render_receiver_failed
        RenderState.FORWARDING_UNAVAILABLE -> R.string.render_forwarding_unavailable
        RenderState.IMU_STOPPED -> R.string.render_imu_stopped
        RenderState.INVALID_PROFILE -> R.string.render_invalid_profile
        RenderState.VULKAN_UNAVAILABLE -> R.string.render_vulkan_unavailable
        RenderState.RENDERER_STOPPED -> R.string.render_stopped
        RenderState.RECEIVER_CLOSE_FAILED -> R.string.render_receiver_close_failed
        RenderState.DETACH_FAILED -> R.string.render_detach_failed
        RenderState.RELEASE_FAILED -> R.string.render_release_failed
    }

    private fun sourceStateText(state: SourceState): Int = when (state) {
        SourceState.CONNECTING -> R.string.source_state_connecting
        SourceState.NOT_SHOWN -> R.string.source_state_not_shown
        SourceState.FOCUS -> R.string.source_state_focus
        SourceState.IN_VIEW -> R.string.source_state_in_view
        SourceState.PAUSED -> R.string.source_state_paused
        SourceState.OFFLINE -> R.string.source_state_offline
    }

    private fun sourceStateColor(state: SourceState): Int = when (state) {
        SourceState.FOCUS -> Palette.TEXT_SUCCESS
        SourceState.CONNECTING -> Palette.TEXT_WARNING
        else -> Palette.TEXT_SECONDARY
    }

    private fun sourceKindText(kind: String): Int = when (kind) {
        "desktop" -> R.string.source_kind_desktop
        "android" -> R.string.source_kind_android
        "ios" -> R.string.source_kind_ios
        "miracast" -> R.string.source_kind_miracast
        "scrcpy" -> R.string.source_kind_scrcpy
        "stream" -> R.string.source_kind_stream
        "dlna" -> R.string.source_kind_dlna
        "moonlight" -> R.string.source_kind_moonlight
        "capture" -> R.string.source_kind_capture
        "rdp" -> R.string.source_kind_rdp
        "vnc" -> R.string.source_kind_vnc
        else -> R.string.source_kind_other
    }

    private fun consentProtocolText(protocol: String): Int = when (protocol.lowercase(Locale.US)) {
        "airplay" -> R.string.consent_protocol_airplay
        "miracast" -> R.string.consent_protocol_miracast
        "dlna" -> R.string.consent_protocol_dlna
        "stream" -> R.string.consent_protocol_stream
        "scrcpy" -> R.string.consent_protocol_scrcpy
        "moonlight" -> R.string.consent_protocol_moonlight
        else -> R.string.consent_protocol_other
    }

    private fun displayModeLabel(mode: BoxDisplayMode): String = getString(
        if (mode == BoxDisplayMode.STEREO_SBS) R.string.display_mode_sbs else R.string.display_mode_mono,
    )

    private fun displayModeHelpText(mode: BoxDisplayMode): String = getString(
        if (mode == BoxDisplayMode.STEREO_SBS) R.string.display_mode_sbs_help else R.string.display_mode_mono_help,
    )

    private fun currentLayout(): Int = if (dualRow) LumeBox.DUAL_ROW else LumeBox.THEATER_ARC

    private fun handleDesktopShortcutKey(event: KeyEvent): Boolean {
        if (event.action != KeyEvent.ACTION_DOWN) return false
        val chord = event.isCtrlPressed && event.isAltPressed && event.isShiftPressed
        val firstPress = event.repeatCount == 0
        val inBoxNav = inputStateMachine.layer == BoxInputLayer.BOX_NAV && !panelOpen
        return when {
            chord && event.keyCode == KeyEvent.KEYCODE_9 -> {
                if (firstPress) performRecenter()
                true
            }
            chord && event.keyCode == KeyEvent.KEYCODE_DPAD_UP -> {
                stepWorkspaceZoom(1)
                true
            }
            chord && event.keyCode == KeyEvent.KEYCODE_DPAD_DOWN -> {
                stepWorkspaceZoom(-1)
                true
            }
            chord && event.keyCode == KeyEvent.KEYCODE_0 -> {
                if (firstPress && !isModalOverlayActive()) setPanelOpen(!panelOpen)
                true
            }
            event.keyCode == KeyEvent.KEYCODE_ZOOM_IN -> {
                stepWorkspaceZoom(1)
                true
            }
            event.keyCode == KeyEvent.KEYCODE_ZOOM_OUT -> {
                stepWorkspaceZoom(-1)
                true
            }
            inBoxNav && event.keyCode == KeyEvent.KEYCODE_SPACE -> {
                if (firstPress) performRecenter()
                true
            }
            inBoxNav && (event.keyCode == KeyEvent.KEYCODE_EQUALS || event.keyCode == KeyEvent.KEYCODE_PLUS || event.keyCode == KeyEvent.KEYCODE_NUMPAD_ADD) -> {
                stepWorkspaceZoom(1)
                true
            }
            inBoxNav && (event.keyCode == KeyEvent.KEYCODE_MINUS || event.keyCode == KeyEvent.KEYCODE_NUMPAD_SUBTRACT) -> {
                stepWorkspaceZoom(-1)
                true
            }
            else -> false
        }
    }

    private fun syncBackLongPressTimer() {
        mainHandler.removeCallbacks(backLongPressRunnable)
        val deadline = inputStateMachine.nextBackLongDeadlineMs() ?: return
        val delayMs = (deadline - SystemClock.uptimeMillis()).coerceAtLeast(0L)
        mainHandler.postDelayed(backLongPressRunnable, delayMs)
    }

    private fun releaseTransientInputFocus() {
        swallowPairingBackUp = false
        mainHandler.removeCallbacks(backLongPressRunnable)
        val effects = inputStateMachine.onFocusLost()
        if (effects.isNotEmpty()) {
            applyInputEffects(effects)
        }
    }

    private fun updateModalFocusIsolation() {
        if (!::overlayColumn.isInitialized ||
            !::hubPairingOverlay.isInitialized ||
            !::consentOverlay.isInitialized ||
            !::oskOverlay.isInitialized
        ) return
        val consentOrOskVisible = consentOverlay.visibility == View.VISIBLE || oskOverlay.visibility == View.VISIBLE
        if (::airplayPinOverlay.isInitialized) {
            syncAirPlayPinOverlay()
        }
        val pinVisible = ::airplayPinOverlay.isInitialized && airplayPinOverlay.visibility == View.VISIBLE
        val pairingVisible = hubPairingOverlay.visibility == View.VISIBLE
        val modalVisible = consentOrOskVisible || pairingVisible || pinVisible
        overlayColumn.descendantFocusability = if (modalVisible) {
            ViewGroup.FOCUS_BLOCK_DESCENDANTS
        } else {
            ViewGroup.FOCUS_AFTER_DESCENDANTS
        }
        if (modalVisible && overlayColumn.hasFocus()) {
            overlayColumn.clearFocus()
        }
        val abovePairingVisible = consentOrOskVisible || pinVisible
        hubPairingOverlay.descendantFocusability = if (abovePairingVisible) {
            ViewGroup.FOCUS_BLOCK_DESCENDANTS
        } else {
            ViewGroup.FOCUS_AFTER_DESCENDANTS
        }
        if (abovePairingVisible && hubPairingOverlay.hasFocus()) {
            hubPairingOverlay.clearFocus()
        } else if (!abovePairingVisible && pairingVisible && !hubPairingOverlay.hasFocus()) {
            hubPairingHideButton.requestFocus()
        }
    }

    private fun isTileControlAbortReason(reason: String?): Boolean {
        val text = reason?.lowercase(Locale.US) ?: return false
        return text.contains("tile_not_focused") ||
            text.contains("tile_offline") ||
            text.contains("tile_not_found")
    }

    private fun applyInputEffects(effects: List<BoxEffect>) {
        for (effect in effects) {
            when (effect) {
                is BoxEffect.ReleaseAll -> {
                    hub.sendReleaseAll(effect.tileId)
                }
                is BoxEffect.FocusSlotStep -> {
                    stepFocusedSource(effect.delta)
                }
                is BoxEffect.ZoomStep -> {
                    stepWorkspaceZoom(effect.delta)
                }
                is BoxEffect.VolumeStep -> {
                    adjustBoxVolume(effect.delta)
                }
                BoxEffect.Recenter3Dof -> {
                    performRecenter()
                }
                is BoxEffect.SetHudMenuOpen -> {
                    setPanelOpen(effect.open, fromStateMachine = true)
                }
                is BoxEffect.ForwardToTile -> {
                    hub.sendTileAction(effect.tileId, effect.action, effect.down) { ok, reason ->
                        if (!ok && isTileControlAbortReason(reason)) {
                            runOnUiThread {
                                if (visible && !isDestroyed &&
                                    inputStateMachine.layer == BoxInputLayer.TILE_CONTROL &&
                                    inputStateMachine.controlledTileId == effect.tileId
                                ) {
                                    val detach = inputStateMachine.onTileDetached(effect.tileId)
                                    syncBackLongPressTimer()
                                    if (detach.isNotEmpty()) applyInputEffects(detach)
                                }
                            }
                        }
                    }
                }
                is BoxEffect.ConsentAction -> {
                    handleConsentKeyAction(effect.action)
                }
                is BoxEffect.OskAction -> {
                    handleOskKeyAction(effect.action)
                }
                BoxEffect.CloseOnScreenKeyboard -> {
                    hideOskOverlay(returnToHud = false)
                }
                is BoxEffect.TileControlChanged -> {
                    val wasControlling = tileControlBanner.visibility == View.VISIBLE
                    if (effect.activeTileId != null) {
                        hub.focusTile(effect.activeTileId)
                    }
                    updateTileControlBanner(effect.activeTileId)
                    if (effect.activeTileId == null && wasControlling) {
                        showWorkspaceToast(getString(R.string.tile_control_exited_toast))
                    }
                    scheduleAutoCollapse()
                }
                BoxEffect.ReturnHomeWorkspace -> {
                    hideHubPairingOverlay(restoreFocus = false)
                    if (oskOverlay.visibility == View.VISIBLE) {
                        hideOskOverlay(returnToHud = false)
                    }
                    if (panelOpen) {
                        setPanelOpen(false, fromStateMachine = true)
                    }
                    reconcileFocusedSource(if (hubStatus.ready) hubStatus.sources else emptyList())
                    showWorkspaceToast(getString(R.string.home_workspace_toast))
                }
            }
        }
    }

    private fun reconcileFocusedSource(sources: List<SourceStatus>) {
        val online = sources.filter { it.online }
        val controlled = inputStateMachine.controlledTileId
        if (controlled != null && online.none { it.id == controlled }) {
            val detachEffects = inputStateMachine.onTileDetached(controlled)
            if (detachEffects.isNotEmpty()) applyInputEffects(detachEffects)
        }
        focusedSourceId = when {
            online.isEmpty() -> null
            focusedSourceId != null && online.any { it.id == focusedSourceId } -> focusedSourceId
            else -> (online.firstOrNull { it.focused } ?: online.first()).id
        }
        inputStateMachine.updateFocusedTile(focusedSourceId)
    }

    private fun stepFocusedSource(delta: Int) {
        val online = if (hubStatus.ready) hubStatus.sources.filter { it.online } else emptyList()
        if (online.isEmpty()) return
        val currentIdx = online.indexOfFirst { it.id == focusedSourceId }.let { if (it < 0) 0 else it }
        val nextIdx = Math.floorMod(currentIdx + delta, online.size)
        val chosen = online[nextIdx]
        focusedSourceId = chosen.id
        inputStateMachine.updateFocusedTile(chosen.id)
        hub.focusTile(chosen.id)
        showSources()
        val label = chosen.label.ifEmpty { getString(sourceKindText(chosen.kind)) }
        showWorkspaceToast(getString(R.string.source_focus_toast, label))
    }

    private fun adjustBoxVolume(delta: Int) {
        val direction = if (delta >= 0) AudioManager.ADJUST_RAISE else AudioManager.ADJUST_LOWER
        runCatching {
            getSystemService(AudioManager::class.java)
                ?.adjustStreamVolume(AudioManager.STREAM_MUSIC, direction, AudioManager.FLAG_SHOW_UI)
        }
        showWorkspaceToast(getString(if (delta >= 0) R.string.volume_up_toast else R.string.volume_down_toast))
    }

    private fun updateTileControlBanner(activeTileId: Int?) {
        if (activeTileId == null) {
            tileControlBanner.visibility = View.GONE
            tileControlBanner.text = ""
            return
        }
        val source = hubStatus.sources.firstOrNull { it.id == activeTileId }
        val label = source?.label?.ifEmpty { null }
            ?: source?.let { getString(sourceKindText(it.kind)) }
            ?: getString(R.string.source_kind_other)
        tileControlBanner.text = getString(R.string.tile_control_banner, label)
        tileControlBanner.visibility = View.VISIBLE
    }

    private fun toggleSlotLimit() {
        val nextLimit = if (hubStatus.slotLimit >= MAX_VIDEO_SOURCES) DEFAULT_SLOT_LIMIT else MAX_VIDEO_SOURCES
        hub.setSlotLimit(nextLimit)
        renderer.setSlotLimit(nextLimit)
        showWorkspaceToast(getString(R.string.slot_limit_toast, nextLimit))
    }

    private fun updateSlotLimitButton() {
        val expanded = hubStatus.slotLimit >= MAX_VIDEO_SOURCES
        slotLimitButton.text = getString(if (expanded) R.string.slot_limit_6 else R.string.slot_limit_3)
    }

    private fun cycleAudioRoute() {
        val nextMode = hubStatus.audioRoute.mode.next()
        if (nextMode == AudioRouteMode.LOCK) {
            val targetId = focusedSourceId ?: hubStatus.sources.firstOrNull { it.online }?.id ?: 0
            if (targetId == 0) {
                hub.setAudioRoute(AudioRouteMode.FOCUS, 0)
                showWorkspaceToast(getString(R.string.audio_route_lock_unavailable))
                return
            }
            hub.setAudioRoute(AudioRouteMode.LOCK, targetId)
            showWorkspaceToast(audioRouteLabel(AudioRouteState(AudioRouteMode.LOCK, targetId)))
        } else {
            hub.setAudioRoute(nextMode, 0)
            showWorkspaceToast(audioRouteLabel(AudioRouteState(nextMode, 0)))
        }
    }

    private fun updateAudioRouteButton() {
        audioRouteButton.text = audioRouteLabel(hubStatus.audioRoute)
    }

    private fun audioRouteLabel(route: AudioRouteState): String = when (route.mode) {
        AudioRouteMode.FOCUS -> getString(R.string.audio_route_focus)
        AudioRouteMode.MIX_ALL -> getString(R.string.audio_route_mix_all)
        AudioRouteMode.LOCK -> {
            val source = hubStatus.sources.firstOrNull { it.id == route.tileId }
            val label = source?.label?.ifEmpty { null }
                ?: source?.let { getString(sourceKindText(it.kind)) }
                ?: getString(R.string.source_kind_other)
            getString(R.string.audio_route_lock, label)
        }
    }

    private val airplayPinTicker = object : Runnable {
        override fun run() {
            if (!visible || isDestroyed || !airplayPinActive) {
                stopAirPlayPinTicker()
                return
            }
            val remainingMs = airplayPinExpiresUptimeMs - SystemClock.uptimeMillis()
            if (remainingMs <= 0L) {
                dismissAirPlayPinOverlay()
                return
            }
            updateAirPlayPinCountdownText(remainingMs)
            mainHandler.postDelayed(this, PAIRING_TICK_MS)
        }
    }

    private fun startAirPlayPinTicker() {
        if (airplayPinTickerRunning) return
        airplayPinTickerRunning = true
        mainHandler.postDelayed(airplayPinTicker, PAIRING_TICK_MS)
    }

    private fun stopAirPlayPinTicker() {
        if (!airplayPinTickerRunning) return
        airplayPinTickerRunning = false
        mainHandler.removeCallbacks(airplayPinTicker)
    }

    private fun buildAirPlayPinOverlay(): FrameLayout {
        val card = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            gravity = Gravity.CENTER_HORIZONTAL
            setPadding(dp(24), dp(20), dp(24), dp(20))
            background = roundedRect(Palette.MODAL_CARD_BG, Palette.ACCENT_BRIGHT, 2, 16)
        }
        airplayPinCard = card
        card.addView(
            TextView(this).apply {
                text = getString(R.string.consent_protocol_airplay).uppercase(Locale.US)
                textSize = 12f
                typeface = Typeface.create(Typeface.DEFAULT, Typeface.BOLD)
                setTextColor(Palette.ACCENT_BRIGHT)
                gravity = Gravity.CENTER
                setPadding(0, 0, 0, dp(4))
            },
        )
        card.addView(
            label(getString(R.string.airplay_pin_overlay_title), size = 20, bold = true).apply {
                gravity = Gravity.CENTER
            },
        )
        airplayPinCodeText = TextView(this).apply {
            textSize = 48f
            typeface = Typeface.create(Typeface.MONOSPACE, Typeface.BOLD)
            setTextColor(Palette.TEXT_PRIMARY)
            gravity = Gravity.CENTER
            setPadding(dp(16), dp(14), dp(16), dp(14))
            background = roundedRect(Palette.PANEL_SURFACE, Palette.PANEL_BORDER, 1, 12)
            fontFeatureSettings = "tnum"
        }
        card.addView(airplayPinCodeText, fullWidth(top = 10, bottom = 10))
        card.addView(
            label(getString(R.string.airplay_pin_overlay_hint), size = 14, color = Palette.TEXT_SECONDARY).apply {
                gravity = Gravity.CENTER
            },
            fullWidth(top = 2, bottom = 4),
        )
        airplayPinCountdownText = label("", size = 13, color = Palette.TEXT_WARNING).apply {
            gravity = Gravity.CENTER
            fontFeatureSettings = "tnum"
        }
        card.addView(airplayPinCountdownText, fullWidth(top = 0, bottom = 10))
        airplayPinDismissButton = button(getString(R.string.airplay_pin_overlay_hide)) {
            dismissAirPlayPinOverlay()
        }.apply {
            minHeight = dp(48)
            minimumHeight = dp(48)
        }
        card.addView(airplayPinDismissButton, fullWidth(top = 2))

        return FrameLayout(this).apply {
            setBackgroundColor(Palette.MODAL_SCRIM)
            visibility = View.GONE
            isClickable = true
            isFocusable = false
            addView(
                card,
                FrameLayout.LayoutParams(dp(440), FrameLayout.LayoutParams.WRAP_CONTENT, Gravity.CENTER).apply {
                    marginStart = dp(20)
                    marginEnd = dp(20)
                },
            )
        }
    }

    private fun updateAirPlayPinCountdownText(remainingMs: Long) {
        if (!::airplayPinCountdownText.isInitialized) return
        val remainingSec = ((remainingMs + 999L) / 1000L).coerceAtLeast(0L)
        airplayPinCountdownText.text = getString(
            R.string.airplay_pin_overlay_countdown,
            formatCountdownClock(remainingSec),
        )
    }

    private fun syncAirPlayPinOverlay() {
        if (!::airplayPinOverlay.isInitialized) return
        val pinCode = latestAirPlayStatus.pinCode?.trim()?.ifEmpty { null }
        val higherModalVisible = (::consentOverlay.isInitialized && consentOverlay.visibility == View.VISIBLE) ||
            (::oskOverlay.isInitialized && oskOverlay.visibility == View.VISIBLE)
        if (!visible || !airplayPinActive || pinCode == null || higherModalVisible) {
            if (airplayPinOverlay.visibility != View.GONE) {
                airplayPinOverlay.visibility = View.GONE
                val pairingVisible = ::hubPairingOverlay.isInitialized && hubPairingOverlay.visibility == View.VISIBLE
                if (::overlayColumn.isInitialized && !higherModalVisible && !pairingVisible) {
                    overlayColumn.descendantFocusability = ViewGroup.FOCUS_AFTER_DESCENDANTS
                }
            }
            if (!visible || !airplayPinActive || pinCode == null) {
                stopAirPlayPinTicker()
            }
            return
        }
        val remainingMs = airplayPinExpiresUptimeMs - SystemClock.uptimeMillis()
        if (remainingMs <= 0L) {
            dismissAirPlayPinOverlay()
            return
        }
        airplayPinCodeText.text = formatAirPlayPinDigits(pinCode)
        airplayPinCodeText.contentDescription = getString(
            R.string.airplay_pin_code_description,
            pinCode.toCharArray().joinToString(" "),
        )
        updateAirPlayPinCountdownText(remainingMs)
        val wasVisible = airplayPinOverlay.visibility == View.VISIBLE
        airplayPinOverlay.visibility = View.VISIBLE
        if (::overlayColumn.isInitialized) {
            overlayColumn.descendantFocusability = ViewGroup.FOCUS_BLOCK_DESCENDANTS
            if (overlayColumn.hasFocus()) overlayColumn.clearFocus()
        }
        if (!wasVisible) {
            releaseTransientInputFocus()
            airplayPinDismissButton.requestFocus()
        }
        startAirPlayPinTicker()
    }

    private fun hideAirPlayPinOverlay(clearBackLatch: Boolean = true) {
        stopAirPlayPinTicker()
        airplayPinActive = false
        activeAirPlayPinSeq = 0L
        airplayPinExpiresUptimeMs = 0L
        if (clearBackLatch) {
            dismissedAirPlayPinOnBackDown = false
        }
        if (::airplayPinOverlay.isInitialized) {
            airplayPinOverlay.visibility = View.GONE
        }
    }

    private fun dismissAirPlayPinOverlay() {
        val seq = activeAirPlayPinSeq
        hideAirPlayPinOverlay(clearBackLatch = false)
        if (latestAirPlayStatus.phase == AirPlayPhase.PIN_PROMPT) {
            latestAirPlayStatus = latestAirPlayStatus.copy(pinCode = null)
        }
        airplay.dismissPinPrompt(expectedPinSeq = seq)
        updateModalFocusIsolation()
        if (visible && !isModalOverlayActive()) {
            if (panelOpen) hideButton.requestFocus() else hudCapsule.requestFocus()
        }
    }

    private fun buildConsentOverlay(): FrameLayout {
        val card = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(dp(22), dp(18), dp(22), dp(18))
            background = roundedRect(Palette.MODAL_CARD_BG, Palette.ACCENT_BRIGHT, 2, 16)
        }
        consentCard = card
        consentProtocolBadge = TextView(this).apply {
            textSize = 12f
            typeface = Typeface.create(Typeface.DEFAULT, Typeface.BOLD)
            setTextColor(Palette.ACCENT_BRIGHT)
            setPadding(0, 0, 0, dp(4))
        }
        card.addView(consentProtocolBadge)
        card.addView(label(getString(R.string.consent_title), size = 18, bold = true))
        consentPeerText = label("", size = 15, bold = true, color = Palette.TEXT_PRIMARY)
        card.addView(consentPeerText, fullWidth(top = 4, bottom = 2))
        consentQueueText = label("", size = 13, color = Palette.TEXT_WARNING).apply {
            visibility = View.GONE
        }
        card.addView(consentQueueText)
        card.addView(label(getString(R.string.consent_hint), size = 13, color = Palette.TEXT_SECONDARY), fullWidth(top = 4, bottom = 10))

        consentAcceptButton = button(getString(R.string.consent_accept), emphasized = true) {
            submitWearerConsentDecision(ConsentDecisionAction.ALLOW)
        }.apply {
            minHeight = dp(52)
            minimumHeight = dp(52)
        }
        consentRememberButton = button(getString(R.string.consent_remember)) {
            submitWearerConsentDecision(ConsentDecisionAction.ALLOW_REMEMBER)
        }.apply {
            minHeight = dp(52)
            minimumHeight = dp(52)
        }
        consentRejectButton = button(getString(R.string.consent_reject)) {
            submitWearerConsentDecision(ConsentDecisionAction.DENY)
        }.apply {
            minHeight = dp(52)
            minimumHeight = dp(52)
        }
        val actionsRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            isBaselineAligned = false
            addView(
                consentAcceptButton,
                LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f).apply { marginEnd = dp(8) },
            )
            addView(
                consentRememberButton,
                LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f).apply { marginEnd = dp(8) },
            )
            addView(
                consentRejectButton,
                LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f),
            )
        }
        card.addView(actionsRow, fullWidth(top = 4))

        return FrameLayout(this).apply {
            setBackgroundColor(Palette.MODAL_SCRIM)
            visibility = View.GONE
            isClickable = true
            isFocusable = false
            addView(
                card,
                FrameLayout.LayoutParams(dp(500), FrameLayout.LayoutParams.WRAP_CONTENT, Gravity.CENTER).apply {
                    marginStart = dp(20)
                    marginEnd = dp(20)
                },
            )
        }
    }

    private fun handleAirPlayConsent(status: AirPlayStatus) {
        val effects = airplayConsent.onAirPlayStatus(
            status = status,
            hubReady = hubStatus.ready,
            defaultLabel = getString(R.string.source_kind_ios),
        )
        applyAirPlayConsentEffects(effects)
    }

    private fun applyAirPlayConsentEffects(effects: List<AirPlayConsentEffect>) {
        for (effect in effects) {
            when (effect) {
                is AirPlayConsentEffect.SubmitSourceRequest -> {
                    hub.submitSourceRequest(
                        reqId = effect.reqId,
                        protocol = effect.protocol,
                        peerId = effect.peerId,
                        label = effect.label,
                        authStrength = effect.authStrength,
                    ) { ok, autoAllowed ->
                        runOnUiThread {
                            if (visible && !isDestroyed) {
                                applyAirPlayConsentEffects(
                                    airplayConsent.onSourceRequestResult(effect.reqId, ok, autoAllowed),
                                )
                            }
                        }
                    }
                }
                is AirPlayConsentEffect.SendHubDecision -> {
                    hub.sendSourceDecision(
                        reqId = effect.reqId,
                        action = effect.action,
                        baseRev = effect.baseRev,
                    ) { result ->
                        runOnUiThread {
                            if (!isDestroyed) {
                                onHubConsentDecisionCompleted(effect.request, effect.action, result)
                            }
                        }
                    }
                }
                is AirPlayConsentEffect.CancelHubPending -> {
                    hub.sendSourceDecision(
                        reqId = effect.reqId,
                        action = ConsentDecisionAction.DENY,
                        baseRev = effect.baseRev,
                    )
                }
                is AirPlayConsentEffect.ApproveAirPlay -> {
                    airplay.approveCurrentClient(effect.seq, effect.epoch, effect.remember)
                }
                is AirPlayConsentEffect.RejectAirPlay -> {
                    airplay.rejectCurrentClient(effect.expectedSeq, effect.expectedEpoch)
                }
                AirPlayConsentEffect.RefreshHub -> {
                    hub.refreshNow()
                }
            }
        }
    }

    private fun submitWearerConsentDecision(action: ConsentDecisionAction) {
        val req = consentGate.activeRequest ?: return
        applyAirPlayConsentEffects(airplayConsent.onWearerDecision(req, action, hubStatus.stateRev))
    }

    private fun onHubConsentDecisionCompleted(
        submittedRequest: ConsentRequest,
        action: ConsentDecisionAction,
        result: HubDecisionResult,
    ) {
        val reqId = submittedRequest.reqId
        val effects = airplayConsent.onHubDecisionResult(reqId, action, result.ok, result.errorCode)
        applyAirPlayConsentEffects(effects)
        if (!result.ok) {
            if (result.errorCode == AirPlayHubConsentCoordinator.ERR_REQUEST_NOT_FOUND) {
                consentGate.resolveById(reqId, ConsentDecisionAction.DENY)
                syncConsentOverlay(hadPendingBefore = true)
            }
            return
        }
        val resolved = consentGate.resolveById(reqId, action)
        val req = resolved?.request ?: submittedRequest
        if (action == ConsentDecisionAction.ALLOW_REMEMBER &&
            req.authStrength == AuthStrength.CRYPTOGRAPHIC &&
            ConsentGateController.isRememberablePeerId(req.peerId)
        ) {
            val key = req.protocol.lowercase(Locale.US) to req.peerId
            if (!rememberedPeers.containsKey(key) && rememberedPeers.size >= ConsentGateController.MAX_REMEMBERED_PEERS) {
                rememberedPeers.keys.firstOrNull()?.let(rememberedPeers::remove)
            }
            rememberedPeers[key] = RememberedPeer(peerId = req.peerId, protocol = req.protocol, label = req.label)
            persistRememberedPeers()
            renderRememberedDevices()
        }
        val toastRes = when (action) {
            ConsentDecisionAction.ALLOW -> R.string.consent_allowed_toast
            ConsentDecisionAction.ALLOW_REMEMBER -> R.string.consent_remembered_toast
            ConsentDecisionAction.DENY -> R.string.consent_denied_toast
        }
        showWorkspaceToast(getString(toastRes, req.label))
        syncConsentOverlay(hadPendingBefore = true)
    }

    private fun syncConsentOverlay(hadPendingBefore: Boolean) {
        val active = consentGate.activeRequest
        if (active == null) {
            consentOverlay.visibility = View.GONE
            updateModalFocusIsolation()
            if (hadPendingBefore || inputStateMachine.layer == BoxInputLayer.CONSENT_CARD) {
                inputStateMachine.onConsentQueueDrained()
                scheduleAutoCollapse()
            }
            return
        }
        if (inputStateMachine.layer != BoxInputLayer.CONSENT_CARD) {
            val effects = inputStateMachine.onConsentRequested()
            if (effects.isNotEmpty()) applyInputEffects(effects)
        }
        renderConsentCard()
        consentOverlay.visibility = View.VISIBLE
        updateModalFocusIsolation()
        scheduleAutoCollapse()
    }

    private fun renderConsentCard() {
        val active = consentGate.activeRequest ?: return
        val protocolName = getString(consentProtocolText(active.protocol))
        consentProtocolBadge.text = protocolName
        consentPeerText.text = if (active.rememberable) {
            getString(R.string.consent_peer_line, active.label, active.peerId)
        } else {
            active.label
        }
        val extraWaiting = (consentGate.pendingCount - 1).coerceAtLeast(0)
        if (extraWaiting > 0) {
            consentQueueText.text = resources.getQuantityString(R.plurals.consent_queue_badge, extraWaiting, extraWaiting)
            consentQueueText.visibility = View.VISIBLE
        } else {
            consentQueueText.visibility = View.GONE
        }
        consentRememberButton.visibility = if (active.rememberable) View.VISIBLE else View.GONE
        val selected = consentGate.selectedAction
        consentAcceptButton.background = consentOptionBackground(
            selected = selected == ConsentDecisionAction.ALLOW,
            emphasized = true,
            danger = false,
        )
        consentRememberButton.background = consentOptionBackground(
            selected = selected == ConsentDecisionAction.ALLOW_REMEMBER,
            emphasized = false,
            danger = false,
        )
        consentRejectButton.background = consentOptionBackground(
            selected = selected == ConsentDecisionAction.DENY,
            emphasized = false,
            danger = true,
        )
    }

    private fun handleConsentKeyAction(action: BoxAction) {
        when (action) {
            BoxAction.NAV_LEFT, BoxAction.NAV_UP -> {
                consentGate.moveSelection(-1)
                renderConsentCard()
            }
            BoxAction.NAV_RIGHT, BoxAction.NAV_DOWN -> {
                consentGate.moveSelection(1)
                renderConsentCard()
            }
            BoxAction.CONFIRM -> {
                submitWearerConsentDecision(consentGate.selectedAction)
            }
            BoxAction.BACK -> {
                submitWearerConsentDecision(ConsentDecisionAction.DENY)
            }
            else -> Unit
        }
    }

    private fun persistRememberedPeers() {
        getSharedPreferences(PREFS_NAME, MODE_PRIVATE).edit()
            .putString(PREF_REMEMBERED_PEERS, encodeRememberedPeersJson(rememberedPeers.values.toList()))
            .apply()
    }

    private fun renderRememberedDevices() {
        rememberedDevicesList.removeAllViews()
        val peers = rememberedPeers.values.toList()
        if (peers.isEmpty()) {
            rememberedDevicesList.addView(label(getString(R.string.remembered_devices_empty), size = 13, color = Palette.TEXT_SECONDARY))
            return
        }
        for (peer in peers) {
            val protocolName = getString(consentProtocolText(peer.protocol))
            val row = LinearLayout(this).apply {
                orientation = LinearLayout.HORIZONTAL
                gravity = Gravity.CENTER_VERTICAL
                setPadding(0, dp(3), 0, dp(3))
            }
            row.addView(
                label(getString(R.string.remembered_device_row, peer.label, protocolName), size = 13, color = Palette.TEXT_PRIMARY).apply {
                    maxLines = 2
                    ellipsize = TextUtils.TruncateAt.END
                    setPadding(0, 0, 0, 0)
                },
                LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f).apply { marginEnd = dp(8) },
            )
            lateinit var forgetBtn: Button
            forgetBtn = button(getString(R.string.remembered_device_forget)) {
                forgetBtn.isEnabled = false
                hub.forgetRememberedPeer(peer.protocol, peer.peerId, baseRev = 0L) { ok ->
                    runOnUiThread {
                        if (isDestroyed) return@runOnUiThread
                        if (ok) {
                            val key = peer.protocol.lowercase(Locale.US) to peer.peerId
                            rememberedPeers.remove(key)
                            persistRememberedPeers()
                            if (peer.protocol.equals(AirPlayHubConsentCoordinator.AIRPLAY_PROTOCOL, ignoreCase = true) &&
                                peer.peerId.startsWith("ed25519:")
                            ) {
                                airplay.revokeTrustedClient(peer.peerId)
                            }
                            renderRememberedDevices()
                            showWorkspaceToast(getString(R.string.remembered_device_forgotten_toast, peer.label))
                        } else {
                            forgetBtn.isEnabled = true
                            hub.refreshNow()
                        }
                    }
                }
            }
            row.addView(
                forgetBtn,
                LinearLayout.LayoutParams(LinearLayout.LayoutParams.WRAP_CONTENT, LinearLayout.LayoutParams.WRAP_CONTENT),
            )
            rememberedDevicesList.addView(row, fullWidth())
        }
    }

    private fun buildOskOverlay(): FrameLayout {
        oskKeyButtons.clear()
        val card = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(dp(18), dp(14), dp(18), dp(16))
            background = roundedRect(Palette.MODAL_CARD_BG, Palette.ACCENT_BRIGHT, 2, 16)
        }
        oskCard = card
        card.addView(label(getString(R.string.osk_title_stream_url), size = 17, bold = true))
        card.addView(label(getString(R.string.osk_hint), size = 12, color = Palette.TEXT_SECONDARY))
        oskInputText = TextView(this).apply {
            textSize = 15f
            typeface = Typeface.MONOSPACE
            setTextColor(Palette.TEXT_PRIMARY)
            setPadding(dp(12), dp(10), dp(12), dp(10))
            background = roundedRect(Palette.CANVAS_BG, Palette.PANEL_BORDER, 1, 10)
            maxLines = 2
            ellipsize = TextUtils.TruncateAt.START
        }
        card.addView(oskInputText, fullWidth(top = 6, bottom = 4))
        oskErrorText = label("", size = 13, color = Palette.TEXT_ERROR).apply {
            visibility = View.GONE
        }
        card.addView(oskErrorText)

        for ((rowIdx, rowSpec) in dpadKeyboard.rows.withIndex()) {
            val rowView = LinearLayout(this).apply {
                orientation = LinearLayout.HORIZONTAL
                isBaselineAligned = false
            }
            val rowBtns = ArrayList<Button>(rowSpec.size)
            for ((colIdx, keySpec) in rowSpec.withIndex()) {
                val weight = when (keySpec.kind) {
                    DpadKeyKind.QUICK_PREFIX, DpadKeyKind.QUICK_TOKEN -> 1.25f
                    DpadKeyKind.CLEAR, DpadKeyKind.CANCEL, DpadKeyKind.CONFIRM -> 1.45f
                    else -> 1f
                }
                val keyBtn = Button(this).apply {
                    text = oskKeyLabel(keySpec)
                    textSize = if (rowIdx == 0) 12f else 13f
                    isAllCaps = false
                    isFocusable = false
                    gravity = Gravity.CENTER
                    maxLines = 1
                    minHeight = dp(42)
                    minimumHeight = dp(42)
                    minWidth = 0
                    minimumWidth = 0
                    setPadding(dp(4), dp(4), dp(4), dp(4))
                    setTextColor(Palette.TEXT_PRIMARY)
                    stateListAnimator = null
                    setOnClickListener {
                        handleOskOutcome(dpadKeyboard.activateKey(rowIdx, colIdx))
                    }
                }
                rowBtns.add(keyBtn)
                rowView.addView(
                    keyBtn,
                    LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, weight).apply {
                        if (colIdx < rowSpec.lastIndex) marginEnd = dp(4)
                    },
                )
            }
            oskKeyButtons.add(rowBtns)
            card.addView(rowView, fullWidth(top = 5))
        }

        return FrameLayout(this).apply {
            setBackgroundColor(Palette.MODAL_SCRIM)
            visibility = View.GONE
            isClickable = true
            isFocusable = false
            addView(
                card,
                FrameLayout.LayoutParams(dp(640), FrameLayout.LayoutParams.WRAP_CONTENT, Gravity.CENTER).apply {
                    marginStart = dp(16)
                    marginEnd = dp(16)
                },
            )
        }
    }

    private fun oskKeyLabel(spec: DpadKeySpec): String = when (spec.kind) {
        DpadKeyKind.CLEAR -> getString(R.string.osk_key_clear)
        DpadKeyKind.CANCEL -> getString(R.string.osk_key_cancel)
        DpadKeyKind.CONFIRM -> getString(R.string.osk_key_ok)
        else -> dpadKeyboard.displayLabel(spec)
    }

    private fun openStreamOsk(initialText: String = "") {
        dpadKeyboard.reset(initialText)
        oskErrorText.visibility = View.GONE
        val effects = inputStateMachine.openOnScreenKeyboard()
        if (effects.isNotEmpty()) applyInputEffects(effects)
        oskOverlay.visibility = View.VISIBLE
        updateModalFocusIsolation()
        renderOskOverlay()
        scheduleAutoCollapse()
    }

    private fun hideOskOverlay(returnToHud: Boolean) {
        if (oskOverlay.visibility != View.VISIBLE && inputStateMachine.layer != BoxInputLayer.ON_SCREEN_KEYBOARD) {
            return
        }
        oskOverlay.visibility = View.GONE
        oskErrorText.visibility = View.GONE
        updateModalFocusIsolation()
        inputStateMachine.closeOnScreenKeyboard(returnToHud = returnToHud)
        if (returnToHud && panelOpen) {
            openStreamOskButton.requestFocus()
        }
        scheduleAutoCollapse()
    }

    private fun renderOskOverlay() {
        val current = dpadKeyboard.text
        if (current.isEmpty()) {
            oskInputText.text = getString(R.string.osk_placeholder)
            oskInputText.setTextColor(Palette.TEXT_SECONDARY)
        } else {
            oskInputText.text = getString(R.string.osk_input_with_cursor, current)
            oskInputText.setTextColor(Palette.TEXT_PRIMARY)
        }
        for ((rowIdx, rowSpec) in dpadKeyboard.rows.withIndex()) {
            val btns = oskKeyButtons.getOrNull(rowIdx) ?: continue
            for ((colIdx, spec) in rowSpec.withIndex()) {
                val btn = btns.getOrNull(colIdx) ?: continue
                btn.text = oskKeyLabel(spec)
                val focused = rowIdx == dpadKeyboard.cursorRow && colIdx == dpadKeyboard.cursorCol
                val shiftLit = spec.kind == DpadKeyKind.SHIFT && dpadKeyboard.uppercase
                val fill = when {
                    focused -> Palette.ACCENT
                    spec.kind == DpadKeyKind.CONFIRM -> Palette.ACCENT_PRESSED
                    shiftLit -> Palette.BUTTON_PRESSED
                    else -> Palette.BUTTON_DEFAULT
                }
                val stroke = if (focused) Palette.FOCUS_RING else Palette.PANEL_BORDER
                val strokeWidth = if (focused) 2 else 1
                btn.background = roundedRect(fill, stroke, strokeWidth, 8)
            }
        }
    }

    private fun handleOskKeyAction(action: BoxAction) {
        when (action) {
            BoxAction.NAV_UP -> {
                dpadKeyboard.move(-1, 0)
                renderOskOverlay()
            }
            BoxAction.NAV_DOWN -> {
                dpadKeyboard.move(1, 0)
                renderOskOverlay()
            }
            BoxAction.NAV_LEFT -> {
                dpadKeyboard.move(0, -1)
                renderOskOverlay()
            }
            BoxAction.NAV_RIGHT -> {
                dpadKeyboard.move(0, 1)
                renderOskOverlay()
            }
            BoxAction.CONFIRM -> {
                handleOskOutcome(dpadKeyboard.pressConfirm())
            }
            BoxAction.BACK -> {
                handleOskOutcome(dpadKeyboard.pressBack())
            }
            else -> Unit
        }
    }

    private fun handleOskOutcome(outcome: DpadKeyboardOutcome) {
        when (outcome) {
            DpadKeyboardOutcome.Continue -> {
                oskErrorText.visibility = View.GONE
                renderOskOverlay()
            }
            DpadKeyboardOutcome.Cancelled -> {
                hideOskOverlay(returnToHud = true)
            }
            is DpadKeyboardOutcome.Submitted -> {
                val validUrl = validateStreamUrl(outcome.text)
                if (validUrl == null) {
                    oskErrorText.text = getString(R.string.stream_url_invalid)
                    oskErrorText.visibility = View.VISIBLE
                    renderOskOverlay()
                    return
                }
                when (val result = streamFavorites.add(validUrl)) {
                    is StreamFavoriteAddResult.Added -> {
                        persistStreamFavorites()
                        renderStreamFavorites()
                        hideOskOverlay(returnToHud = true)
                        showWorkspaceToast(getString(R.string.stream_favorite_saved_toast, result.favorite.title))
                    }
                    is StreamFavoriteAddResult.Updated -> {
                        persistStreamFavorites()
                        renderStreamFavorites()
                        hideOskOverlay(returnToHud = true)
                        showWorkspaceToast(getString(R.string.stream_favorite_saved_toast, result.favorite.title))
                    }
                    StreamFavoriteAddResult.LimitReached -> {
                        hideOskOverlay(returnToHud = true)
                        showWorkspaceToast(getString(R.string.stream_favorite_limit_toast))
                    }
                    StreamFavoriteAddResult.InvalidUrl -> {
                        oskErrorText.text = getString(R.string.stream_url_invalid)
                        oskErrorText.visibility = View.VISIBLE
                    }
                }
            }
        }
    }

    private fun persistStreamFavorites() {
        getSharedPreferences(PREFS_NAME, MODE_PRIVATE).edit()
            .putString(PREF_STREAM_FAVORITES, streamFavorites.encodeJson())
            .apply()
    }

    private fun renderStreamFavorites() {
        streamFavoritesList.removeAllViews()
        val favorites = streamFavorites.list()
        if (favorites.isEmpty()) {
            streamFavoritesList.addView(label(getString(R.string.streams_empty), size = 13, color = Palette.TEXT_SECONDARY))
            return
        }
        for (fav in favorites) {
            val row = LinearLayout(this).apply {
                orientation = LinearLayout.HORIZONTAL
                gravity = Gravity.CENTER_VERTICAL
                setPadding(0, dp(3), 0, dp(3))
            }
            val openBtn = button(fav.title) {
                // v0.6.0: the package has no stream receiver, so nothing can open this address.
                showWorkspaceToast(getString(R.string.stream_favorite_not_enabled_toast, fav.title))
            }.apply {
                contentDescription = fav.url
            }
            val deleteBtn = button(getString(R.string.stream_favorite_delete)) {
                if (streamFavorites.remove(fav.id)) {
                    persistStreamFavorites()
                    renderStreamFavorites()
                    showWorkspaceToast(getString(R.string.stream_favorite_removed_toast, fav.title))
                }
            }
            row.addView(
                openBtn,
                LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f).apply { marginEnd = dp(6) },
            )
            row.addView(
                deleteBtn,
                LinearLayout.LayoutParams(LinearLayout.LayoutParams.WRAP_CONTENT, LinearLayout.LayoutParams.WRAP_CONTENT),
            )
            streamFavoritesList.addView(row, fullWidth())
        }
    }

    private fun consentOptionBackground(selected: Boolean, emphasized: Boolean, danger: Boolean): GradientDrawable {
        val fill = when {
            selected && danger -> Palette.DANGER_SELECTED
            selected && emphasized -> Palette.ACCENT_PRESSED
            selected -> Palette.BUTTON_PRESSED
            emphasized -> Palette.ACCENT
            else -> Palette.BUTTON_DEFAULT
        }
        val stroke = if (selected) Palette.FOCUS_RING else Palette.PANEL_BORDER
        return roundedRect(fill, stroke, if (selected) 2 else 1, 10)
    }

    private fun handleCanvasTouch(view: View, event: MotionEvent): Boolean {
        val action = event.actionMasked
        if (action == MotionEvent.ACTION_DOWN) {
            if ((event.buttonState and MotionEvent.BUTTON_TERTIARY) != 0) {
                canvasTapEligible = false
                performRecenter()
                return true
            }
            canvasDownX = event.x
            canvasDownY = event.y
            canvasDownMs = event.eventTime
            canvasTapEligible = !panelOpen
            return true
        }
        if (action == MotionEvent.ACTION_MOVE && canvasTapEligible) {
            val slop = dp(24).toFloat()
            if (kotlin.math.abs(event.x - canvasDownX) > slop || kotlin.math.abs(event.y - canvasDownY) > slop) {
                canvasTapEligible = false
            }
            return true
        }
        if (action == MotionEvent.ACTION_UP) {
            val tap = canvasTapEligible && (event.eventTime - canvasDownMs) <= CANVAS_TAP_MAX_MS
            canvasTapEligible = false
            if (tap) {
                view.performClick()
                performRecenter()
            }
            return true
        }
        if (action == MotionEvent.ACTION_CANCEL) {
            canvasTapEligible = false
            return true
        }
        return false
    }

    private fun performRecenter() {
        renderer.recenter()
        showWorkspaceToast(getString(R.string.recenter_toast))
    }

    private fun stepWorkspaceZoom(direction: Int) {
        if (workspaceZoom.step(direction)) {
            applyWorkspaceZoom()
        } else {
            showWorkspaceToast(getString(R.string.canvas_zoom_toast, workspaceZoom.percent))
        }
    }

    private fun handleZoomScroll(vscroll: Float) {
        if (workspaceZoom.applyScroll(vscroll)) {
            applyWorkspaceZoom()
        }
    }

    private fun resetWorkspaceZoom() {
        if (workspaceZoom.resetToDefault()) {
            applyWorkspaceZoom()
        } else {
            showWorkspaceToast(getString(R.string.canvas_zoom_toast, workspaceZoom.percent))
        }
    }

    private fun applyWorkspaceZoom() {
        getSharedPreferences(PREFS_NAME, MODE_PRIVATE).edit()
            .putString(PREF_CANVAS_SCALE, workspaceZoom.prefValue())
            .apply()
        updateZoomControls()
        renderer.setWorkspace(currentLayout(), DEFAULT_WORKSPACE_DISTANCE_M, workspaceZoom.scale)
        showWorkspaceToast(getString(R.string.canvas_zoom_toast, workspaceZoom.percent))
    }

    private fun updateZoomControls() {
        zoomLabelButton.text = zoomLabelText()
        zoomOutButton.isEnabled = workspaceZoom.canZoomOut
        zoomInButton.isEnabled = workspaceZoom.canZoomIn
    }

    private fun zoomLabelText(): String = getString(R.string.canvas_zoom_label, workspaceZoom.percent)

    private fun showWorkspaceToast(message: String, durationMs: Long = WORKSPACE_TOAST_MS) {
        mainHandler.removeCallbacks(clearWorkspaceToastRunnable)
        workspaceToast.text = message
        workspaceToast.visibility = View.VISIBLE
        mainHandler.postDelayed(clearWorkspaceToastRunnable, durationMs)
    }

    private fun clearWorkspaceToast() {
        mainHandler.removeCallbacks(clearWorkspaceToastRunnable)
        workspaceToast.text = ""
        workspaceToast.visibility = View.GONE
    }

    private fun sectionHeader(title: String): View = LinearLayout(this).apply {
        orientation = LinearLayout.VERTICAL
        addView(
            View(this@MainActivity).apply {
                setBackgroundColor(Palette.PANEL_BORDER)
            },
            LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                dp(1),
            ).apply {
                topMargin = dp(12)
                bottomMargin = dp(10)
            },
        )
        if (title.isNotEmpty()) {
            addView(
                TextView(this@MainActivity).apply {
                    text = title
                    textSize = 14f
                    setTextColor(Palette.TEXT_PRIMARY)
                    setTypeface(typeface, Typeface.BOLD)
                    setPadding(0, 0, 0, dp(4))
                    isFocusable = false
                    isAccessibilityHeading = true
                },
            )
        }
    }

    private fun fullWidth(top: Int = 0, bottom: Int = 0) = LinearLayout.LayoutParams(
        LinearLayout.LayoutParams.MATCH_PARENT,
        LinearLayout.LayoutParams.WRAP_CONTENT,
    ).apply {
        topMargin = dp(top)
        bottomMargin = dp(bottom)
    }

    private fun button(title: String, emphasized: Boolean = false, action: () -> Unit) = Button(this).apply {
        text = title
        textSize = 14f
        isAllCaps = false
        isFocusable = true
        gravity = Gravity.CENTER
        maxLines = 3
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

    private fun switch(title: String, onChange: (Boolean) -> Unit) = Switch(this).apply {
        text = title
        textSize = 14f
        setTextColor(buttonTextColors())
        minHeight = dp(48)
        minimumHeight = dp(48)
        isFocusable = true
        background = focusRingBackground()
        setPadding(dp(8), dp(8), dp(8), dp(8))
        setOnCheckedChangeListener { _, checked -> onChange(checked) }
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
        val defaultFill = if (emphasized) Palette.ACCENT else Palette.BUTTON_DEFAULT
        val defaultBorder = if (emphasized) Palette.ACCENT else Palette.PANEL_BORDER
        val pressedFill = if (emphasized) Palette.ACCENT_PRESSED else Palette.BUTTON_PRESSED
        val focusedFill = if (emphasized) Palette.ACCENT_PRESSED else Palette.BUTTON_PRESSED

        return StateListDrawable().apply {
            addState(
                intArrayOf(-android.R.attr.state_enabled),
                roundedRect(Palette.BUTTON_DISABLED, Palette.PANEL_BORDER, 1, 10),
            )
            addState(
                intArrayOf(android.R.attr.state_focused, android.R.attr.state_pressed),
                roundedRect(pressedFill, Palette.FOCUS_RING, 2, 10),
            )
            addState(
                intArrayOf(android.R.attr.state_pressed),
                roundedRect(pressedFill, defaultBorder, 1, 10),
            )
            addState(
                intArrayOf(android.R.attr.state_focused),
                roundedRect(focusedFill, Palette.FOCUS_RING, 2, 10),
            )
            addState(
                intArrayOf(),
                roundedRect(defaultFill, defaultBorder, 1, 10),
            )
        }
    }

    /** The folded panel: a translucent pill that leaves the curved screens clear. */
    private fun capsuleBackground(): StateListDrawable = StateListDrawable().apply {
        addState(
            intArrayOf(android.R.attr.state_focused),
            roundedRect(Palette.CAPSULE_FOCUSED, Palette.FOCUS_RING, 2, 24),
        )
        addState(
            intArrayOf(android.R.attr.state_pressed),
            roundedRect(Palette.CAPSULE_FOCUSED, Palette.PANEL_BORDER, 1, 24),
        )
        addState(
            intArrayOf(),
            roundedRect(Palette.CAPSULE, Palette.PANEL_BORDER, 1, 24),
        )
    }

    private fun focusRingBackground(): StateListDrawable = StateListDrawable().apply {
        addState(
            intArrayOf(android.R.attr.state_focused),
            roundedRect(Palette.BUTTON_PRESSED, Palette.FOCUS_RING, 2, 8),
        )
        addState(
            intArrayOf(android.R.attr.state_pressed),
            roundedRect(Palette.BUTTON_DEFAULT, Palette.PANEL_BORDER, 1, 8),
        )
        addState(
            intArrayOf(),
            roundedRect(Color.TRANSPARENT, Color.TRANSPARENT, 0, 8),
        )
    }

    private fun countdownDrawable(): LayerDrawable {
        val track = roundedRect(Palette.BUTTON_DEFAULT, Color.TRANSPARENT, 0, 3)
        val fill = ClipDrawable(roundedRect(Palette.ACCENT_BRIGHT, Color.TRANSPARENT, 0, 3), Gravity.START, ClipDrawable.HORIZONTAL)
        return LayerDrawable(arrayOf(track, fill)).apply {
            setId(0, android.R.id.background)
            setId(1, android.R.id.progress)
        }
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

    /** LumeBox tokens: pure black OLED canvas, panel surface, hairline border, one blue accent. */
    private object Palette {
        val CANVAS_BG = Color.BLACK
        val PANEL_SURFACE = Color.rgb(0x14, 0x1A, 0x22)
        val PANEL_BORDER = Color.rgb(0x28, 0x33, 0x42)

        val TEXT_PRIMARY = Color.rgb(0xF2, 0xF5, 0xF9)
        val TEXT_SECONDARY = Color.rgb(0xA4, 0xB0, 0xC0)
        val TEXT_DISABLED = Color.rgb(0x6B, 0x77, 0x88)
        val TEXT_SUCCESS = Color.rgb(0x6B, 0xD2, 0x92)
        val TEXT_WARNING = Color.rgb(0xF2, 0xC1, 0x66)
        val TEXT_ERROR = Color.rgb(0xF0, 0x8A, 0x8A)

        val BUTTON_DEFAULT = Color.rgb(0x1B, 0x23, 0x2E)
        val BUTTON_PRESSED = Color.rgb(0x24, 0x2F, 0x3D)
        val BUTTON_DISABLED = Color.rgb(0x17, 0x1D, 0x26)

        val ACCENT = Color.rgb(0x1D, 0x5D, 0x9B)
        val ACCENT_PRESSED = Color.rgb(0x24, 0x6D, 0xB3)
        val ACCENT_BRIGHT = Color.rgb(0x4A, 0x8F, 0xD4)
        val FOCUS_RING = Color.rgb(0x9C, 0xCB, 0xF5)

        val CAPSULE = Color.argb(0xCC, 0x14, 0x1A, 0x22)
        val CAPSULE_FOCUSED = Color.argb(0xE6, 0x24, 0x2F, 0x3D)
        val MODAL_SCRIM = Color.argb(0xC8, 0x00, 0x00, 0x00)
        val MODAL_CARD_BG = Color.rgb(0x0E, 0x14, 0x1B)
        val DANGER_SELECTED = Color.rgb(0x7A, 0x28, 0x28)
    }

    companion object {
        private const val PICK_PROFILE = 1
        private const val PAIRING_TICK_MS = 1000L
        private const val FEEDBACK_CLEAR_MS = 4000L
        private const val WORKSPACE_TOAST_MS = 1600L
        private const val CANVAS_TAP_MAX_MS = 400L
        private const val MIN_COLLAPSE_CHECK_MS = 250L
        private const val QR_SIDE_DP = 184
        private const val MAX_QR_VERSION = 10
        private const val QR_MAX_ADDRESSES = 3
        private const val PREFS_NAME = "lumebox_prefs"
        private const val PREF_DISPLAY_MODE = "display_mode_v2"
        private const val PREF_CANVAS_SCALE = "workspace_zoom_v4"
        private const val PREF_CANVAS_SCALE_V3 = "workspace_zoom_v3"
        private const val PREF_AIRPLAY_ENABLED = "airplay_enabled"
        private const val PREF_AIRPLAY_PIN = "airplay_pin"
        private const val PREF_REMEMBERED_PEERS = "consent_remembered_peers_v1"
        private const val PREF_STREAM_FAVORITES = "stream_favorites_v1"
    }
}
