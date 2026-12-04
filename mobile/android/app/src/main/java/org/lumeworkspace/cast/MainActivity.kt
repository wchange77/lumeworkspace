// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.cast

import android.Manifest
import android.app.Activity
import android.app.AlertDialog
import android.content.ActivityNotFoundException
import android.content.ClipboardManager
import android.content.Context
import android.content.Intent
import android.content.pm.PackageManager
import android.content.res.ColorStateList
import android.graphics.Typeface
import android.graphics.drawable.GradientDrawable
import android.graphics.drawable.StateListDrawable
import android.media.projection.MediaProjectionConfig
import android.media.projection.MediaProjectionManager
import android.os.Build
import android.os.Bundle
import android.provider.Settings
import android.text.Editable
import android.text.InputFilter
import android.text.InputType
import android.text.TextWatcher
import android.util.Log
import android.view.Gravity
import android.view.View
import android.view.ViewGroup
import android.view.WindowInsets
import android.view.inputmethod.EditorInfo
import android.widget.Button
import android.widget.CheckBox
import android.widget.EditText
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.TextView
import android.widget.Toast
import org.lumeworkspace.cast.capture.CastPhase
import org.lumeworkspace.cast.capture.CastRuntimeStatus
import org.lumeworkspace.cast.capture.ScreenCastService
import org.lumeworkspace.cast.capture.TouchInputPolicy
import org.lumeworkspace.cast.capture.VideoCodec
import org.lumeworkspace.cast.input.LumeAccessibilityService
import org.lumeworkspace.cast.net.AndroidKeyStoreEnvelope
import org.lumeworkspace.cast.net.DiscoveredHub
import org.lumeworkspace.cast.net.LanHubDiscovery
import org.lumeworkspace.cast.net.MediaTransportKind
import org.lumeworkspace.cast.net.PairedHubRecord
import org.lumeworkspace.cast.net.PairedHubStore
import org.lumeworkspace.cast.net.PairingClient
import org.lumeworkspace.cast.net.PairingTarget
import java.io.File
import java.util.concurrent.Executors
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger

/**
 * Native zero-dependency Android UI for LumeCast:
 * - Task-first: paired users land on Cast and Touch control; new users discover nearby pairing
 *   LumeBox hubs automatically on LAN and connect with only the 6-digit SPAKE2-P256 code.
 *   System-camera QR `lume://pair` links, clipboard paste, and manual/diagnostic fields stay
 *   available under the secondary collapsible section.
 * - Zero-trust TLS 1.3 + Ed25519 pinned pairing, opt-in Accessibility touch injection, and
 *   hardware MediaProjection + MediaCodec H.264/H.265 streaming.
 */
class MainActivity : Activity() {

    private val ioExecutor = Executors.newSingleThreadExecutor()
    private val scanExecutor = Executors.newSingleThreadExecutor()
    private lateinit var store: PairedHubStore

    private var parsedUriTarget: PairingTarget? = null
    private var populatingFromUri = false
    private var manualEdited = false
    private var isPaired = false
    private var pairingExpanded = false
    private var advancedExpanded = false
    private var castPermissionDenied = false
    private var activeDialog: AlertDialog? = null
    private var pendingConfirmLink: String? = null
    private var pairingInFlight = false
    private var deviceLine: String = ""

    private var discoveredHubs: List<DiscoveredHub> = emptyList()
    private var selectedHub: DiscoveredHub? = null
    private var scanInFlight = false
    private val scanGeneration = AtomicInteger(0)
    private var activeScanCancel: AtomicBoolean? = null

    private lateinit var root: ScrollView
    private lateinit var hubStatusView: TextView
    private lateinit var pairedDetailsView: TextView
    private lateinit var identityErrorView: TextView
    private lateinit var pairingFeedbackView: TextView
    private lateinit var castStatusView: TextView
    private lateinit var castDetailView: TextView
    private lateinit var touchStateView: TextView
    private lateinit var touchExplainView: TextView
    private lateinit var touchSettingsButton: Button

    private lateinit var castSection: LinearLayout
    private lateinit var pairingFormContainer: LinearLayout
    private lateinit var advancedContainer: LinearLayout
    private lateinit var togglePairingButton: Button
    private lateinit var toggleAdvancedButton: Button

    private lateinit var lanStatusView: TextView
    private lateinit var discoveredHubListContainer: LinearLayout
    private lateinit var rescanButton: Button
    private lateinit var quickCodeInput: EditText
    private lateinit var quickConnectButton: Button

    private lateinit var uriInput: EditText
    private lateinit var hostInput: EditText
    private lateinit var portInput: EditText
    private lateinit var pinInput: EditText
    private lateinit var codeInput: EditText
    private lateinit var labelInput: EditText
    private lateinit var tileIdInput: EditText
    private lateinit var mediaPortInput: EditText
    private lateinit var hevcCheckbox: CheckBox
    private lateinit var udpCheckbox: CheckBox

    private lateinit var pairButton: Button
    private lateinit var forgetButton: Button
    private lateinit var startCastButton: Button
    private lateinit var stopCastButton: Button

    // The Accessibility service connects a moment after the user returns from Settings.
    // shortcut: one delayed re-check; switch to a service-connected callback if it proves flaky.
    private val accessibilityRecheck = Runnable { refreshAccessibilityState() }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        if (savedInstanceState != null) {
            pairingExpanded = savedInstanceState.getBoolean(STATE_PAIRING_EXPANDED, false)
            advancedExpanded = savedInstanceState.getBoolean(STATE_ADVANCED_EXPANDED, false)
        }
        store = PairedHubStore(File(filesDir, "lume_cast"), AndroidKeyStoreEnvelope())
        buildUi()
        if (savedInstanceState == null) {
            handleIncomingIntent(intent)
        } else {
            // Kept in memory across a rotation only: the link carries the one-time code.
            (lastNonConfigurationInstance as? String)?.let { link ->
                setUriFieldProgrammatically(link)
                applyPairingUri(link, confirm = true)
            }
        }
        refreshLocalIdentityAndState()
        ScreenCastService.setStatusListener { status ->
            runOnUiThread {
                if (!isDestroyed && !isFinishing) {
                    renderCastStatus(status)
                }
            }
        }
        requestNotificationsPermissionIfNeeded()
    }

    override fun onSaveInstanceState(outState: Bundle) {
        super.onSaveInstanceState(outState)
        outState.putBoolean(STATE_PAIRING_EXPANDED, pairingExpanded)
        outState.putBoolean(STATE_ADVANCED_EXPANDED, advancedExpanded)
    }

    override fun onRetainNonConfigurationInstance(): Any? = pendingConfirmLink

    override fun onNewIntent(intent: Intent?) {
        super.onNewIntent(intent)
        if (intent != null) {
            handleIncomingIntent(intent)
        }
    }

    override fun onResume() {
        super.onResume()
        renderCastStatus(ScreenCastService.currentStatus())
        if ((!isPaired || pairingExpanded) && !scanInFlight && !pairingInFlight && discoveredHubs.isEmpty()) {
            startLanScan()
        }
        root.removeCallbacks(accessibilityRecheck)
        root.postDelayed(accessibilityRecheck, ACCESSIBILITY_RECHECK_MS)
    }

    override fun onPause() {
        cancelActiveLanScan()
        root.removeCallbacks(accessibilityRecheck)
        super.onPause()
    }

    override fun onDestroy() {
        cancelActiveLanScan()
        activeDialog?.dismiss()
        activeDialog = null
        ScreenCastService.setStatusListener(null)
        scanExecutor.shutdownNow()
        ioExecutor.shutdownNow()
        super.onDestroy()
    }

    @Deprecated("Uses standard Activity.onActivityResult to avoid AndroidX dependency bloat")
    override fun onActivityResult(requestCode: Int, resultCode: Int, data: Intent?) {
        super.onActivityResult(requestCode, resultCode, data)
        if (requestCode == REQ_MEDIA_PROJECTION) {
            if (resultCode == RESULT_OK && data != null) {
                castPermissionDenied = false
                val codec = if (hevcCheckbox.isChecked) VideoCodec.H265 else VideoCodec.H264
                val serviceIntent = Intent(this, ScreenCastService::class.java).apply {
                    action = ScreenCastService.ACTION_START
                    putExtra(ScreenCastService.EXTRA_RESULT_CODE, resultCode)
                    putExtra(ScreenCastService.EXTRA_RESULT_DATA, data)
                    putExtra(ScreenCastService.EXTRA_CODEC, codec.name)
                }
                startForegroundService(serviceIntent)
            } else {
                castPermissionDenied = true
                renderCastStatus(ScreenCastService.currentStatus())
            }
        }
    }

    private fun buildUi() {
        root = ScrollView(this).apply {
            setBackgroundColor(Palette.CANVAS_BG)
            isFillViewport = true
        }
        val pad = dp(18)
        val container = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(pad, pad, pad, pad)
        }
        // Android 15 (targetSdk 35) is edge-to-edge: pad the scroll view itself (status bar, cutout,
        // nav bar, IME) so scrolled content is clipped below the status bar instead of under it.
        root.setOnApplyWindowInsetsListener { view, insets ->
            val bars = insets.getInsets(
                WindowInsets.Type.systemBars() or
                    WindowInsets.Type.displayCutout() or
                    WindowInsets.Type.ime(),
            )
            view.setPadding(bars.left, bars.top, bars.right, bars.bottom)
            insets
        }

        container.addView(
            TextView(this).apply {
                text = getString(R.string.app_name)
                textSize = 24f
                typeface = Typeface.DEFAULT_BOLD
                setTextColor(Palette.TEXT_PRIMARY)
                isAccessibilityHeading = true
            },
        )
        container.addView(
            TextView(this).apply {
                text = getString(R.string.tagline)
                textSize = 14f
                setTextColor(Palette.TEXT_SECONDARY)
                setPadding(0, dp(2), 0, dp(14))
            },
        )

        // Persistent state: is this phone paired, and with what.
        val statusSurface = surface()
        hubStatusView = infoLabel(getString(R.string.hub_not_paired), sizeSp = 16f).apply {
            typeface = Typeface.DEFAULT_BOLD
            accessibilityLiveRegion = View.ACCESSIBILITY_LIVE_REGION_POLITE
        }
        pairedDetailsView = infoLabel("", color = Palette.TEXT_SECONDARY, sizeSp = 12f).apply {
            fontFeatureSettings = "tnum"
            visibility = View.GONE
        }
        // Without an identity the phone can neither pair nor cast: say so where the user looks first.
        identityErrorView = infoLabel("", color = Palette.TEXT_ERROR, sizeSp = 13f).apply {
            visibility = View.GONE
        }
        statusSurface.addView(hubStatusView)
        statusSurface.addView(pairedDetailsView)
        statusSurface.addView(identityErrorView)
        container.addView(statusSurface)

        // Section 1: cast and touch control (shown first once paired or while casting).
        castSection = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            visibility = View.GONE
        }
        castSection.addView(sectionHeader(getString(R.string.section_cast)))
        castStatusView = infoLabel(getString(R.string.cast_phase_idle), sizeSp = 15f).apply {
            accessibilityLiveRegion = View.ACCESSIBILITY_LIVE_REGION_POLITE
        }
        castDetailView = infoLabel("", color = Palette.TEXT_SECONDARY, sizeSp = 12f).apply {
            fontFeatureSettings = "tnum"
            visibility = View.GONE
        }
        castSection.addView(castStatusView)
        castSection.addView(castDetailView)
        startCastButton = actionButton(getString(R.string.cast_start), style = ButtonStyle.PRIMARY) {
            requestScreenCapture()
        }.apply {
            isEnabled = false
        }
        stopCastButton = actionButton(getString(R.string.cast_stop), style = ButtonStyle.SECONDARY) {
            stopScreenCapture()
        }.apply {
            isEnabled = false
        }
        castSection.addView(buttonPair(startCastButton, stopCastButton))
        hevcCheckbox = CheckBox(this).apply {
            text = getString(R.string.cast_hevc)
            setTextColor(Palette.TEXT_PRIMARY)
            minHeight = dp(48)
            layoutParams = LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
            ).apply {
                topMargin = dp(4)
            }
        }
        castSection.addView(hevcCheckbox)
        castSection.addView(buildTouchCard())
        container.addView(castSection)

        // Section 2: pairing (front and center when unpaired; collapsible once paired).
        container.addView(sectionHeader(getString(R.string.section_pair)))
        togglePairingButton = actionButton(getString(R.string.pair_another), style = ButtonStyle.SECONDARY) {
            pairingExpanded = !pairingExpanded
            if (!pairingExpanded) {
                clearPairingFeedback()
            } else if (!scanInFlight && discoveredHubs.isEmpty()) {
                startLanScan()
            }
            syncSectionVisibility()
        }.apply {
            visibility = View.GONE
        }
        container.addView(togglePairingButton)

        pairingFormContainer = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
        }
        pairingFormContainer.addView(infoLabel(getString(R.string.pair_steps), sizeSp = 15f))

        // Primary Zero-QR card: LAN auto-discovery + 6-digit code.
        val lanCard = surface().apply {
            layoutParams = LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
            ).apply {
                topMargin = dp(8)
            }
        }
        val lanHeaderRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
        }
        lanHeaderRow.addView(
            TextView(this).apply {
                text = getString(R.string.lan_discovery_title)
                textSize = 15f
                typeface = Typeface.DEFAULT_BOLD
                setTextColor(Palette.TEXT_PRIMARY)
            },
            LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f),
        )
        rescanButton = actionButton(getString(R.string.lan_rescan), style = ButtonStyle.SECONDARY) {
            startLanScan()
        }.apply {
            layoutParams = LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
            )
        }
        lanHeaderRow.addView(rescanButton)
        lanCard.addView(lanHeaderRow)

        lanStatusView = infoLabel(getString(R.string.lan_none_found), color = Palette.TEXT_SECONDARY, sizeSp = 13.5f).apply {
            accessibilityLiveRegion = View.ACCESSIBILITY_LIVE_REGION_POLITE
            setPadding(0, dp(6), 0, dp(4))
        }
        lanCard.addView(lanStatusView)

        discoveredHubListContainer = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
        }
        lanCard.addView(discoveredHubListContainer)
        pairingFormContainer.addView(lanCard)

        quickCodeInput = styledInput(
            getString(R.string.quick_code_label),
            InputType.TYPE_CLASS_NUMBER,
            EditorInfo.IME_ACTION_DONE,
        ).apply {
            filters = arrayOf(InputFilter.LengthFilter(16))
            textSize = 22f
            typeface = Typeface.create(Typeface.MONOSPACE, Typeface.BOLD)
            fontFeatureSettings = "tnum"
            letterSpacing = 0.14f
            gravity = Gravity.CENTER_HORIZONTAL
            setOnEditorActionListener { _, actionId, _ ->
                if (actionId == EditorInfo.IME_ACTION_DONE) {
                    startQuickCodePairing()
                    true
                } else {
                    false
                }
            }
        }
        addLabeledField(pairingFormContainer, quickCodeInput)
        quickCodeInput.hint = getString(R.string.quick_code_hint)

        quickConnectButton = actionButton(getString(R.string.quick_connect), style = ButtonStyle.PRIMARY) {
            startQuickCodePairing()
        }
        pairingFormContainer.addView(quickConnectButton)

        pairingFeedbackView = infoLabel("", color = Palette.TEXT_SECONDARY, sizeSp = 14f).apply {
            accessibilityLiveRegion = View.ACCESSIBILITY_LIVE_REGION_POLITE
            visibility = View.GONE
            setPadding(0, dp(8), 0, dp(2))
        }
        pairingFormContainer.addView(pairingFeedbackView)

        toggleAdvancedButton = actionButton(getString(R.string.advanced_show), style = ButtonStyle.SECONDARY) {
            advancedExpanded = !advancedExpanded
            syncSectionVisibility()
        }
        pairingFormContainer.addView(toggleAdvancedButton)

        advancedContainer = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            visibility = View.GONE
        }
        advancedContainer.addView(
            infoLabel(getString(R.string.advanced_qr_hint), color = Palette.TEXT_SECONDARY, sizeSp = 13.5f).apply {
                setPadding(0, dp(8), 0, dp(2))
            },
        )
        advancedContainer.addView(
            actionButton(getString(R.string.pair_paste), style = ButtonStyle.SECONDARY) {
                pastePairingUriFromClipboard()
            },
        )

        val uriTextType = InputType.TYPE_CLASS_TEXT or
            InputType.TYPE_TEXT_VARIATION_URI or
            InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS
        val rawTextType = InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS

        uriInput = styledInput(getString(R.string.hint_uri), uriTextType, EditorInfo.IME_ACTION_NEXT)
        uriInput.addTextChangedListener(object : TextWatcher {
            override fun beforeTextChanged(s: CharSequence?, start: Int, count: Int, after: Int) = Unit
            override fun onTextChanged(s: CharSequence?, start: Int, before: Int, count: Int) = Unit
            override fun afterTextChanged(s: Editable?) {
                if (!populatingFromUri) {
                    parsedUriTarget = null
                    manualEdited = false
                }
            }
        })
        hostInput = styledInput(getString(R.string.hint_host), uriTextType, EditorInfo.IME_ACTION_NEXT)
        portInput = styledInput(getString(R.string.hint_port), InputType.TYPE_CLASS_NUMBER, EditorInfo.IME_ACTION_NEXT).apply {
            setText(DEFAULT_HUB_PORT)
        }
        pinInput = styledInput(getString(R.string.hint_pin), rawTextType, EditorInfo.IME_ACTION_NEXT)
        codeInput = styledInput(getString(R.string.hint_code), InputType.TYPE_CLASS_NUMBER, EditorInfo.IME_ACTION_NEXT)
        labelInput = styledInput(getString(R.string.hint_label), InputType.TYPE_CLASS_TEXT, EditorInfo.IME_ACTION_NEXT).apply {
            setText(Build.MODEL ?: PairingTarget.DEFAULT_LABEL)
        }
        tileIdInput = styledInput(getString(R.string.hint_tile), InputType.TYPE_CLASS_NUMBER, EditorInfo.IME_ACTION_NEXT).apply {
            setText(PairingTarget.DEFAULT_TILE_ID.toString())
        }
        mediaPortInput = styledInput(
            getString(R.string.hint_media_port),
            InputType.TYPE_CLASS_NUMBER,
            EditorInfo.IME_ACTION_DONE,
        )
        udpCheckbox = CheckBox(this).apply {
            text = getString(R.string.udp_diagnostic)
            setTextColor(buttonTextColors())
            minHeight = dp(48)
            isEnabled = false
        }
        mediaPortInput.addTextChangedListener(object : TextWatcher {
            override fun beforeTextChanged(s: CharSequence?, start: Int, count: Int, after: Int) = Unit
            override fun onTextChanged(s: CharSequence?, start: Int, before: Int, count: Int) = Unit
            override fun afterTextChanged(s: Editable?) {
                val hasOverride = !s.isNullOrBlank()
                udpCheckbox.isEnabled = hasOverride
                if (!hasOverride) {
                    udpCheckbox.isChecked = false
                }
            }
        })

        // Editing manual endpoint/pin/code fields switches out of multi-address URI mode cleanly.
        val clearParsedUriWatcher = object : TextWatcher {
            override fun beforeTextChanged(s: CharSequence?, start: Int, count: Int, after: Int) = Unit
            override fun onTextChanged(s: CharSequence?, start: Int, before: Int, count: Int) = Unit
            override fun afterTextChanged(s: Editable?) {
                if (!populatingFromUri) {
                    parsedUriTarget = null
                    manualEdited = true
                }
            }
        }
        hostInput.addTextChangedListener(clearParsedUriWatcher)
        portInput.addTextChangedListener(clearParsedUriWatcher)
        pinInput.addTextChangedListener(clearParsedUriWatcher)
        codeInput.addTextChangedListener(clearParsedUriWatcher)

        pairButton = actionButton(getString(R.string.pair_button), style = ButtonStyle.PRIMARY) { startPairing() }

        for (input in listOf(uriInput, hostInput, portInput, pinInput, codeInput, labelInput, tileIdInput, mediaPortInput)) {
            addLabeledField(advancedContainer, input)
        }
        advancedContainer.addView(udpCheckbox)
        advancedContainer.addView(pairButton)
        pairingFormContainer.addView(advancedContainer)
        container.addView(pairingFormContainer)

        forgetButton = actionButton(getString(R.string.forget), style = ButtonStyle.DANGER) {
            confirmForgetPairedHub()
        }.apply {
            visibility = View.GONE
        }
        container.addView(forgetButton)

        // Section 3: About & License
        container.addView(sectionHeader(getString(R.string.section_about)))
        container.addView(
            actionButton(getString(R.string.about_button), style = ButtonStyle.SECONDARY) {
                showAboutDialog()
            },
        )

        root.addView(
            container,
            ViewGroup.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
            ),
        )
        setContentView(root)
        syncSectionVisibility()
    }

    /** Touch control status: one line of state, two plain sentences, one way to change it. */
    private fun buildTouchCard(): View {
        val card = surface().apply {
            layoutParams = LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
            ).apply {
                topMargin = dp(12)
            }
        }
        val headerRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            isScreenReaderFocusable = true
        }
        headerRow.addView(
            TextView(this).apply {
                text = getString(R.string.section_touch)
                textSize = 15f
                typeface = Typeface.DEFAULT_BOLD
                setTextColor(Palette.TEXT_PRIMARY)
                setPadding(0, 0, dp(12), 0)
            },
            LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT),
        )
        touchStateView = TextView(this).apply {
            textSize = 15f
            gravity = Gravity.END
            accessibilityLiveRegion = View.ACCESSIBILITY_LIVE_REGION_POLITE
        }
        headerRow.addView(touchStateView, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
        card.addView(headerRow)
        touchExplainView = infoLabel(getString(R.string.touch_explain), color = Palette.TEXT_SECONDARY, sizeSp = 14f).apply {
            setPadding(0, dp(6), 0, 0)
        }
        card.addView(touchExplainView)
        touchSettingsButton = actionButton(getString(R.string.touch_open_settings), style = ButtonStyle.SECONDARY) {
            openAccessibilitySettings()
        }
        card.addView(touchSettingsButton)
        return card
    }

    private fun syncSectionVisibility() {
        val castVisible = isPaired || ScreenCastService.currentStatus().active
        castSection.visibility = if (castVisible) View.VISIBLE else View.GONE
        val showForm = !isPaired || pairingExpanded
        pairingFormContainer.visibility = if (showForm) View.VISIBLE else View.GONE
        togglePairingButton.visibility = if (isPaired) View.VISIBLE else View.GONE
        togglePairingButton.text = getString(if (pairingExpanded) R.string.pair_hide else R.string.pair_another)
        forgetButton.visibility = if (isPaired) View.VISIBLE else View.GONE
        advancedContainer.visibility = if (advancedExpanded) View.VISIBLE else View.GONE
        toggleAdvancedButton.text = getString(if (advancedExpanded) R.string.advanced_hide else R.string.advanced_show)
    }

    private fun handleIncomingIntent(intent: Intent) {
        if (pairingInFlight) return
        val data = intent.dataString ?: return
        if (data.startsWith("lume://pair", ignoreCase = true)) {
            pairingExpanded = true
            setUriFieldProgrammatically(data)
            applyPairingUri(data, confirm = true)
            syncSectionVisibility()
        }
    }

    private fun pastePairingUriFromClipboard() {
        if (pairingInFlight) return
        val pasted = runCatching {
            val clipboard = getSystemService(ClipboardManager::class.java)
            clipboard?.primaryClip?.takeIf { it.itemCount > 0 }
                ?.getItemAt(0)?.coerceToText(this)?.toString()?.trim().orEmpty()
        }.getOrDefault("")
        if (pasted.isEmpty()) {
            setPairingFeedback(getString(R.string.clipboard_empty), isError = true)
            return
        }
        setUriFieldProgrammatically(pasted)
        applyPairingUri(pasted, confirm = true)
    }

    private fun setUriFieldProgrammatically(value: String) {
        populatingFromUri = true
        try {
            uriInput.setText(value)
        } finally {
            populatingFromUri = false
        }
    }

    private fun resetPairingFields() {
        populatingFromUri = true
        try {
            quickCodeInput.setText("")
            uriInput.setText("")
            hostInput.setText("")
            portInput.setText(DEFAULT_HUB_PORT)
            pinInput.setText("")
            codeInput.setText("")
        } finally {
            populatingFromUri = false
        }
        parsedUriTarget = null
        manualEdited = false
    }

    private fun cancelActiveLanScan() {
        scanGeneration.incrementAndGet()
        activeScanCancel?.set(true)
        activeScanCancel = null
        scanInFlight = false
        if (!isDestroyed && !isFinishing && ::rescanButton.isInitialized) {
            renderDiscoveredHubs()
        }
    }

    private fun startLanScan() {
        if (isDestroyed || isFinishing) return
        cancelActiveLanScan()
        val generation = scanGeneration.incrementAndGet()
        val cancelFlag = AtomicBoolean(false)
        activeScanCancel = cancelFlag
        scanInFlight = true
        renderDiscoveredHubs()

        val appContext = applicationContext
        scanExecutor.execute {
            val found = try {
                LanHubDiscovery.discoverOnAndroid(
                    context = appContext,
                    timeoutMs = LanHubDiscovery.DEFAULT_SCAN_TIMEOUT_MS,
                    cancelFlag = cancelFlag,
                )
            } catch (e: Exception) {
                Log.e(TAG, "LAN scan failed: ${e.javaClass.simpleName}")
                emptyList()
            }
            runOnUiThread {
                if (isDestroyed || isFinishing || scanGeneration.get() != generation) return@runOnUiThread
                scanInFlight = false
                if (activeScanCancel === cancelFlag) {
                    activeScanCancel = null
                }
                discoveredHubs = found
                selectedHub = resolveAutoSelectedHub(found, selectedHub)
                renderDiscoveredHubs()
            }
        }
    }

    private fun renderDiscoveredHubs() {
        rescanButton.isEnabled = !scanInFlight && !pairingInFlight
        rescanButton.text = getString(if (scanInFlight) R.string.lan_scanning_button else R.string.lan_rescan)
        discoveredHubListContainer.removeAllViews()

        when {
            scanInFlight && discoveredHubs.isEmpty() -> {
                lanStatusView.text = getString(R.string.lan_scanning)
                lanStatusView.setTextColor(Palette.TEXT_SECONDARY)
            }
            discoveredHubs.isEmpty() -> {
                lanStatusView.text = getString(R.string.lan_none_found)
                lanStatusView.setTextColor(Palette.TEXT_SECONDARY)
            }
            discoveredHubs.size == 1 -> {
                lanStatusView.text = getString(R.string.lan_one_found)
                lanStatusView.setTextColor(Palette.TEXT_SUCCESS)
            }
            else -> {
                lanStatusView.text = getString(R.string.lan_multi_found, discoveredHubs.size)
                lanStatusView.setTextColor(Palette.TEXT_PRIMARY)
            }
        }

        for (hub in discoveredHubs) {
            val isSelected = selectedHub?.let {
                it.endpointKey == hub.endpointKey && it.pinPrefix == hub.pinPrefix
            } == true
            val labelText = formatDiscoveredHubLabel(hub)
            val button = actionButton(
                label = if (isSelected) "✓ $labelText" else labelText,
                style = if (isSelected) ButtonStyle.PRIMARY else ButtonStyle.SECONDARY,
            ) {
                selectedHub = hub
                renderDiscoveredHubs()
            }.apply {
                this.isSelected = isSelected
                this.isEnabled = !pairingInFlight
                fontFeatureSettings = "tnum"
                contentDescription = if (isSelected) {
                    getString(R.string.lan_selected_a11y, labelText)
                } else {
                    labelText
                }
            }
            discoveredHubListContainer.addView(button)
        }
    }

    private fun startQuickCodePairing() {
        if (pairingInFlight) return
        val hub = selectedHub
        if (hub == null) {
            setPairingFeedback(getString(R.string.quick_select_box_first), isError = true)
            return
        }
        val code = normalizeQuickPairingCode(quickCodeInput.text.toString())
        if (code == null) {
            setPairingFeedback(getString(R.string.quick_code_invalid), isError = true)
            return
        }
        val label = currentLabel()
        val tileId = try {
            currentTileId()
        } catch (e: Exception) {
            setPairingFeedback(withDetail(getString(R.string.details_invalid), e), isError = true)
            return
        }

        setPairingButtonsInFlight(inFlight = true, quickFlow = true)
        setPairingFeedback(getString(R.string.quick_connecting), isError = false)
        ioExecutor.execute {
            var failureMessage = R.string.identity_unavailable
            try {
                val prepared = store.prepareEnrollmentIdentity()
                failureMessage = R.string.pair_failed
                val record = PairingClient().enrollWithCode(
                    host = hub.host,
                    port = hub.port,
                    code = code,
                    label = label,
                    identity = prepared.identity,
                    tileId = tileId,
                )
                failureMessage = R.string.pair_save_failed
                store.commitPairedEnrollment(prepared, record)
                val updatedDeviceLine = formatDeviceLine(prepared.identity.deviceId)
                runOnUiThread {
                    if (isDestroyed || isFinishing) return@runOnUiThread
                    deviceLine = updatedDeviceLine
                    identityErrorView.text = ""
                    identityErrorView.visibility = View.GONE
                    setPairingButtonsInFlight(inFlight = false, quickFlow = true)
                    resetPairingFields()
                    clearPairingFeedback()
                    pairingExpanded = false
                    renderPairedHub(record)
                }
            } catch (e: Exception) {
                Log.e(TAG, "Code pairing failed: ${e.javaClass.simpleName}")
                runOnUiThread {
                    if (isDestroyed || isFinishing) return@runOnUiThread
                    setPairingButtonsInFlight(inFlight = false, quickFlow = true)
                    setPairingFeedback(
                        getString(failureMessage) + "\n" + getString(R.string.technical_detail, e.javaClass.simpleName),
                        isError = true,
                    )
                }
            }
        }
    }

    private fun setPairingButtonsInFlight(inFlight: Boolean, quickFlow: Boolean) {
        pairingInFlight = inFlight
        quickConnectButton.isEnabled = !inFlight
        quickConnectButton.text = getString(
            if (inFlight && quickFlow) R.string.quick_connecting else R.string.quick_connect,
        )
        pairButton.isEnabled = !inFlight
        pairButton.text = getString(
            if (inFlight && !quickFlow) R.string.pair_in_progress else R.string.pair_button,
        )
        forgetButton.isEnabled = !inFlight
        renderDiscoveredHubs()
    }

    /**
     * Fills the form from a `lume://pair` link. With [confirm], asks the user to check the code
     * against the box before pairing: a link can come from any app or web page, so the code
     * shown on the box is what proves this is the right box.
     */
    private fun applyPairingUri(raw: String, confirm: Boolean) {
        if (pairingInFlight) return
        val target = try {
            val mediaPort = currentMediaPort()
            PairingTarget.parseUri(
                rawUri = raw.trim(),
                label = currentLabel(),
                tileId = currentTileId(),
                mediaPort = mediaPort,
                mediaTransport = currentMediaTransport(mediaPort),
            )
        } catch (e: Exception) {
            parsedUriTarget = null
            setPairingFeedback(withDetail(getString(R.string.link_invalid), e), isError = true)
            return
        }
        populatingFromUri = true
        try {
            hostInput.setText(target.host)
            portInput.setText(target.port.toString())
            pinInput.setText(target.hubPin)
            codeInput.setText(target.code)
        } finally {
            populatingFromUri = false
        }
        parsedUriTarget = target
        manualEdited = false
        val address = "${target.host}:${target.port}"
        setPairingFeedback(getString(R.string.link_ready, address), isError = false)
        if (confirm) {
            confirmPairing(raw, target.code, address)
        }
    }

    private fun confirmPairing(link: String, code: String, address: String) {
        if (isDestroyed || isFinishing || pairingInFlight) return
        pendingConfirmLink = link
        var confirmed = false
        val body = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(dp(24), dp(8), dp(24), 0)
            addView(infoLabel(getString(R.string.confirm_message), sizeSp = 16f))
            addView(
                TextView(this@MainActivity).apply {
                    text = groupPairingCode(code)
                    contentDescription = code.toCharArray().joinToString(" ")
                    textSize = 36f
                    typeface = Typeface.create(Typeface.MONOSPACE, Typeface.BOLD)
                    fontFeatureSettings = "tnum"
                    setTextColor(Palette.TEXT_PRIMARY)
                    setPadding(0, dp(8), 0, dp(8))
                },
            )
            addView(
                infoLabel(getString(R.string.confirm_address, address), color = Palette.TEXT_SECONDARY, sizeSp = 14f).apply {
                    fontFeatureSettings = "tnum"
                },
            )
        }
        val dialog = AlertDialog.Builder(this)
            .setTitle(R.string.confirm_title)
            .setView(body)
            .setPositiveButton(R.string.confirm_pair) { _, _ ->
                confirmed = true
                startPairing()
            }
            .setNegativeButton(R.string.cancel, null)
            .create()
        presentDialog(dialog) {
            // A newer confirm dialog that replaced this one owns the pending link now.
            if (activeDialog != null) return@presentDialog
            pendingConfirmLink = null
            if (!confirmed) {
                // Cancelled: keep nothing from a link the user did not accept.
                resetPairingFields()
                clearPairingFeedback()
            }
        }
    }

    private fun startPairing() {
        if (pairingInFlight) return
        val target = try {
            val label = currentLabel()
            val tileId = currentTileId()
            val mediaPort = currentMediaPort()
            val mediaTransport = currentMediaTransport(mediaPort)
            val activeUriTarget = parsedUriTarget
            val rawUri = uriInput.text.toString().trim()
            when {
                activeUriTarget != null -> activeUriTarget.copy(
                    label = label,
                    tileId = tileId,
                    mediaPort = mediaPort,
                    mediaTransport = mediaTransport,
                )
                rawUri.isNotEmpty() && !manualEdited -> PairingTarget.parseUri(
                    rawUri = rawUri,
                    label = label,
                    tileId = tileId,
                    mediaPort = mediaPort,
                    mediaTransport = mediaTransport,
                )
                else -> PairingTarget.fromManual(
                    host = hostInput.text.toString(),
                    port = portInput.text.toString().trim().toIntOrNull()
                        ?: throw IllegalArgumentException(getString(R.string.invalid_port)),
                    hubPin = pinInput.text.toString(),
                    code = codeInput.text.toString(),
                    label = label,
                    tileId = tileId,
                    mediaPort = mediaPort,
                    mediaTransport = mediaTransport,
                )
            }
        } catch (e: Exception) {
            setPairingFeedback(withDetail(getString(R.string.details_invalid), e), isError = true)
            return
        }

        setPairingButtonsInFlight(inFlight = true, quickFlow = false)
        setPairingFeedback(getString(R.string.pair_in_progress), isError = false)
        ioExecutor.execute {
            // Name the right cause: a missing identity is not a network or code problem.
            var failureMessage = R.string.identity_unavailable
            try {
                val prepared = store.prepareEnrollmentIdentity()
                failureMessage = R.string.pair_failed
                val record = PairingClient().enroll(target, prepared.identity)
                // The code is spent now; a failure from here on is this phone's storage.
                failureMessage = R.string.pair_save_failed
                store.commitPairedEnrollment(prepared, record)
                val updatedDeviceLine = formatDeviceLine(prepared.identity.deviceId)
                runOnUiThread {
                    if (isDestroyed || isFinishing) return@runOnUiThread
                    deviceLine = updatedDeviceLine
                    identityErrorView.text = ""
                    identityErrorView.visibility = View.GONE
                    setPairingButtonsInFlight(inFlight = false, quickFlow = false)
                    // Wipe one-time pairing code and stale endpoint inputs immediately after enrollment.
                    resetPairingFields()
                    clearPairingFeedback()
                    pairingExpanded = false
                    renderPairedHub(record)
                }
            } catch (e: Exception) {
                Log.e(TAG, "Pairing failed: ${e.javaClass.simpleName}")
                runOnUiThread {
                    if (isDestroyed || isFinishing) return@runOnUiThread
                    setPairingButtonsInFlight(inFlight = false, quickFlow = false)
                    setPairingFeedback(
                        getString(failureMessage) + "\n" + getString(R.string.technical_detail, e.javaClass.simpleName),
                        isError = true,
                    )
                }
            }
        }
    }

    private fun confirmForgetPairedHub() {
        if (isDestroyed || isFinishing || pairingInFlight) return
        val dialog = AlertDialog.Builder(this)
            .setTitle(R.string.forget_title)
            .setMessage(R.string.forget_message)
            .setPositiveButton(R.string.forget_confirm) { _, _ -> forgetPairedHub() }
            .setNegativeButton(R.string.cancel, null)
            .create()
        presentDialog(dialog)
    }

    private fun showAboutDialog() {
        if (isDestroyed || isFinishing) return
        val versionName = runCatching {
            packageManager.getPackageInfo(packageName, PackageManager.PackageInfoFlags.of(0)).versionName
        }.getOrNull().orEmpty().ifBlank { "dev" }
        val dialog = AlertDialog.Builder(this)
            .setTitle(R.string.about_title)
            .setMessage(getString(R.string.about_message, versionName, deviceLine).trimEnd())
            .setPositiveButton(R.string.close, null)
            .create()
        presentDialog(dialog)
    }

    private fun presentDialog(dialog: AlertDialog, onDismiss: () -> Unit = {}) {
        activeDialog?.dismiss()
        dialog.setOnDismissListener {
            if (activeDialog === dialog) {
                activeDialog = null
            }
            onDismiss()
        }
        activeDialog = dialog
        dialog.show()
    }

    private fun openAccessibilitySettings() {
        try {
            startActivity(Intent(Settings.ACTION_ACCESSIBILITY_SETTINGS))
        } catch (_: ActivityNotFoundException) {
            // The touch state line is rewritten on every cast status update, so use a toast.
            Toast.makeText(this, R.string.touch_settings_unavailable, Toast.LENGTH_LONG).show()
        }
    }

    private fun withDetail(message: String, e: Exception): String {
        val detail = e.message?.takeIf { it.isNotBlank() } ?: e.javaClass.simpleName
        return message + "\n" + getString(R.string.technical_detail, detail)
    }

    private fun currentLabel(): String =
        labelInput.text.toString().trim().ifEmpty { Build.MODEL ?: PairingTarget.DEFAULT_LABEL }

    private fun currentTileId(): Long {
        val raw = tileIdInput.text.toString().trim()
        if (raw.isEmpty()) return PairingTarget.DEFAULT_TILE_ID
        return raw.toLongOrNull() ?: throw IllegalArgumentException(getString(R.string.invalid_tile))
    }

    private fun currentMediaPort(): Int? {
        val raw = mediaPortInput.text.toString().trim()
        if (raw.isEmpty()) return null
        val port = raw.toIntOrNull()
        if (port == null || port !in 1..65535) throw IllegalArgumentException(getString(R.string.invalid_media_port))
        return port
    }

    private fun currentMediaTransport(mediaPort: Int?): MediaTransportKind = when {
        mediaPort == null -> MediaTransportKind.HUB_TLS
        udpCheckbox.isChecked -> MediaTransportKind.UDP
        else -> MediaTransportKind.TCP
    }

    private fun forgetPairedHub() {
        if (pairingInFlight) return
        stopScreenCapture()
        ioExecutor.execute {
            store.clearPairedHub()
            runOnUiThread {
                if (isDestroyed || isFinishing) return@runOnUiThread
                isPaired = false
                deviceLine = ""
                identityErrorView.text = ""
                identityErrorView.visibility = View.GONE
                pairingExpanded = true
                castPermissionDenied = false
                startCastButton.isEnabled = false
                resetPairingFields()
                clearPairingFeedback()
                renderUnpaired()
            }
        }
    }

    private fun requestScreenCapture() {
        castPermissionDenied = false
        val mpm = getSystemService(Context.MEDIA_PROJECTION_SERVICE) as MediaProjectionManager
        val captureIntent = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.UPSIDE_DOWN_CAKE) {
            mpm.createScreenCaptureIntent(MediaProjectionConfig.createConfigForUserChoice())
        } else {
            mpm.createScreenCaptureIntent()
        }
        @Suppress("DEPRECATION")
        startActivityForResult(captureIntent, REQ_MEDIA_PROJECTION)
    }

    private fun stopScreenCapture() {
        val stopIntent = Intent(this, ScreenCastService::class.java).apply {
            action = ScreenCastService.ACTION_STOP
        }
        startService(stopIntent)
    }

    private fun formatDeviceLine(deviceId: String): String {
        val bridge = getString(if (MobileTouchBridge.isNativeLoaded()) R.string.bridge_ready else R.string.bridge_fallback)
        return getString(R.string.device_id, deviceId.take(16), bridge)
    }

    private fun refreshLocalIdentityAndState() {
        ioExecutor.execute {
            var failure: String? = null
            val idText = try {
                val id = store.loadOrCreateIdentity()
                formatDeviceLine(id.deviceId)
            } catch (e: Exception) {
                Log.e(TAG, "Failed to load or create device identity: ${e.javaClass.simpleName}")
                failure = withDetail(getString(R.string.identity_unavailable), e)
                failure
            }
            val paired = runCatching { store.loadPairedHub() }.getOrNull()
            runOnUiThread {
                if (isDestroyed || isFinishing) return@runOnUiThread
                deviceLine = idText
                identityErrorView.text = failure.orEmpty()
                identityErrorView.visibility = if (failure == null) View.GONE else View.VISIBLE
                if (paired != null) {
                    renderPairedHub(paired)
                } else {
                    isPaired = false
                    startCastButton.isEnabled = false
                    renderUnpaired()
                }
                refreshAccessibilityState()
            }
        }
    }

    private fun renderUnpaired() {
        hubStatusView.text = getString(R.string.hub_not_paired)
        hubStatusView.setTextColor(Palette.TEXT_PRIMARY)
        pairedDetailsView.visibility = View.GONE
        syncSectionVisibility()
        if (!scanInFlight) {
            startLanScan()
        }
    }

    private fun renderPairedHub(record: PairedHubRecord) {
        isPaired = true
        hubStatusView.text = getString(R.string.hub_paired)
        hubStatusView.setTextColor(Palette.TEXT_SUCCESS)
        val details = getString(
            R.string.paired_details,
            "${record.hubHost}:${record.hubPort}",
            record.hubPin.take(12),
            record.tileId,
        )
        // Video over the box's TLS is the norm; only a diagnostic override is worth a mention.
        pairedDetailsView.text = if (record.usesProtectedHubMedia) {
            details
        } else {
            details + " · " + getString(R.string.media_diagnostic, record.mediaTransport.wireName, record.mediaHost, record.mediaPort)
        }
        pairedDetailsView.visibility = View.VISIBLE
        startCastButton.isEnabled = true
        syncSectionVisibility()
    }

    private fun setPairingFeedback(message: String, isError: Boolean) {
        pairingFeedbackView.text = message
        pairingFeedbackView.setTextColor(if (isError) Palette.TEXT_ERROR else Palette.TEXT_PRIMARY)
        pairingFeedbackView.visibility = View.VISIBLE
    }

    private fun clearPairingFeedback() {
        pairingFeedbackView.text = ""
        pairingFeedbackView.visibility = View.GONE
    }

    private fun refreshAccessibilityState(status: CastRuntimeStatus = ScreenCastService.currentStatus()) {
        val enabled = LumeAccessibilityService.isEnabled()
        val (message, color) = when {
            !enabled -> getString(R.string.touch_off) to Palette.TEXT_SECONDARY
            status.active && status.touchPolicy == TouchInputPolicy.VIEW_ONLY_PARTIAL_CAPTURE ->
                getString(R.string.touch_view_only_partial) to Palette.TEXT_WARNING
            status.active && status.touchPolicy == TouchInputPolicy.VIEW_ONLY_CONTENT_HIDDEN ->
                getString(R.string.touch_view_only_hidden) to Palette.TEXT_WARNING
            else -> getString(R.string.touch_on) to Palette.TEXT_SUCCESS
        }
        touchStateView.text = message
        touchStateView.setTextColor(color)
        touchExplainView.visibility = if (enabled) View.GONE else View.VISIBLE
        touchSettingsButton.text = getString(if (enabled) R.string.touch_manage else R.string.touch_open_settings)
    }

    private fun renderCastStatus(status: CastRuntimeStatus) {
        if (status.active) {
            castPermissionDenied = false
        }
        val phase = if (!status.active && castPermissionDenied) CastPhase.PERMISSION_DENIED else status.phase
        castStatusView.text = getString(castPhaseMessage(phase))
        castStatusView.setTextColor(toneColor(castPhaseTone(phase)))
        val detail = when {
            status.active -> {
                val geometry = if (status.width > 0 && status.height > 0) {
                    "${status.width}×${status.height} (${status.rotationDegrees}°)"
                } else {
                    null
                }
                listOfNotNull(
                    status.codec.displayName,
                    geometry,
                    getString(R.string.cast_frames, status.ausSent, status.idrCount),
                ).joinToString(" · ")
            }
            phase == CastPhase.FAILED || phase == CastPhase.HUB_REJECTED ->
                getString(R.string.technical_detail, status.statusText)
            else -> null
        }
        castDetailView.text = detail.orEmpty()
        castDetailView.visibility = if (detail == null) View.GONE else View.VISIBLE
        stopCastButton.isEnabled = status.active
        refreshAccessibilityState(status)
        syncSectionVisibility()
    }

    private fun castPhaseMessage(phase: CastPhase): Int = when (phase) {
        CastPhase.IDLE -> R.string.cast_phase_idle
        CastPhase.CONNECTING -> R.string.cast_phase_connecting
        CastPhase.OPENING_MEDIA -> R.string.cast_phase_opening_media
        CastPhase.STREAMING -> R.string.cast_phase_streaming
        CastPhase.OUT_OF_VIEW -> R.string.cast_phase_out_of_view
        CastPhase.SCREEN_LOCKED -> R.string.cast_phase_screen_locked
        CastPhase.APP_HIDDEN -> R.string.cast_phase_app_hidden
        CastPhase.WAITING_FOR_BOX -> R.string.cast_phase_waiting_for_box
        CastPhase.RECONNECTING -> R.string.cast_phase_reconnecting
        CastPhase.STOPPED -> R.string.cast_phase_stopped
        CastPhase.PERMISSION_DENIED -> R.string.cast_phase_permission_denied
        CastPhase.NOT_PAIRED -> R.string.cast_phase_not_paired
        CastPhase.HUB_REJECTED -> R.string.cast_phase_hub_rejected
        CastPhase.FAILED -> R.string.cast_phase_failed
    }

    private fun toneColor(tone: Tone): Int = when (tone) {
        Tone.NEUTRAL -> Palette.TEXT_PRIMARY
        Tone.SUCCESS -> Palette.TEXT_SUCCESS
        Tone.WARNING -> Palette.TEXT_WARNING
        Tone.ERROR -> Palette.TEXT_ERROR
    }

    private fun requestNotificationsPermissionIfNeeded() {
        if (checkSelfPermission(Manifest.permission.POST_NOTIFICATIONS) != PackageManager.PERMISSION_GRANTED) {
            requestPermissions(arrayOf(Manifest.permission.POST_NOTIFICATIONS), REQ_NOTIFICATIONS)
        }
    }

    /** Prefilled fields hide their hint, so each field keeps a visible label above it. */
    private fun addLabeledField(parent: LinearLayout, input: EditText) {
        input.id = View.generateViewId()
        // Pairing fields hold the one-time code; keep them out of the saved-state Bundle.
        input.isSaveEnabled = false
        val label = infoLabel(input.hint?.toString().orEmpty(), color = Palette.TEXT_SECONDARY, sizeSp = 13f).apply {
            labelFor = input.id
            setPadding(0, dp(10), 0, 0)
        }
        input.hint = null
        (input.layoutParams as? LinearLayout.LayoutParams)?.topMargin = dp(4)
        parent.addView(label)
        parent.addView(input)
    }

    private fun surface(): LinearLayout = LinearLayout(this).apply {
        orientation = LinearLayout.VERTICAL
        setPadding(dp(14), dp(12), dp(14), dp(12))
        background = roundedRect(Palette.SURFACE, Palette.SURFACE_BORDER, 1, 14)
    }

    private fun sectionHeader(title: String): View = LinearLayout(this).apply {
        orientation = LinearLayout.VERTICAL
        addView(
            View(this@MainActivity).apply {
                setBackgroundColor(Palette.SECTION_DIVIDER)
            },
            LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, dp(1)).apply {
                topMargin = dp(16)
                bottomMargin = dp(10)
            },
        )
        addView(
            TextView(this@MainActivity).apply {
                text = title
                textSize = 14f
                typeface = Typeface.DEFAULT_BOLD
                setTextColor(Palette.TEXT_SECONDARY)
                isAccessibilityHeading = true
                setPadding(0, 0, 0, dp(6))
            },
        )
    }

    private fun infoLabel(
        text: String,
        color: Int = Palette.TEXT_PRIMARY,
        sizeSp: Float = 13.5f,
    ): TextView = TextView(this).apply {
        this.text = text
        setTextColor(color)
        textSize = sizeSp
        setPadding(0, dp(3), 0, dp(3))
    }

    private fun styledInput(
        hintText: String,
        type: Int,
        imeAction: Int = EditorInfo.IME_ACTION_NEXT,
    ): EditText = EditText(this).apply {
        hint = hintText
        inputType = type
        isSingleLine = true
        imeOptions = imeAction
        minHeight = dp(48)
        setHintTextColor(Palette.TEXT_SECONDARY)
        setTextColor(Palette.TEXT_PRIMARY)
        background = inputBackground()
        setPadding(dp(12), dp(10), dp(12), dp(10))
        layoutParams = LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT,
            ViewGroup.LayoutParams.WRAP_CONTENT,
        ).apply {
            topMargin = dp(8)
        }
    }

    private fun inputBackground(): StateListDrawable = StateListDrawable().apply {
        addState(
            intArrayOf(android.R.attr.state_focused),
            roundedRect(Palette.INPUT_BG, Palette.FOCUS_RING, 2, 10),
        )
        addState(
            intArrayOf(),
            roundedRect(Palette.INPUT_BG, Palette.INPUT_BORDER, 1, 10),
        )
    }

    private enum class ButtonStyle { PRIMARY, SECONDARY, DANGER }

    private fun actionButton(
        label: String,
        style: ButtonStyle = ButtonStyle.SECONDARY,
        onClick: () -> Unit,
    ): Button = Button(this).apply {
        text = label
        textSize = 14f
        isAllCaps = false
        isFocusable = true
        gravity = Gravity.CENTER
        minHeight = dp(48)
        minimumHeight = dp(48)
        setPadding(dp(14), dp(10), dp(14), dp(10))
        setTextColor(buttonTextColors())
        background = buttonBackground(style)
        stateListAnimator = null
        setOnClickListener { onClick() }
        layoutParams = LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT,
            ViewGroup.LayoutParams.WRAP_CONTENT,
        ).apply {
            topMargin = dp(8)
        }
    }

    private fun buttonPair(first: View, second: View): LinearLayout = LinearLayout(this).apply {
        val stacked = resources.configuration.fontScale >= 1.3f
        orientation = if (stacked) LinearLayout.VERTICAL else LinearLayout.HORIZONTAL
        isBaselineAligned = false
        layoutParams = LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT,
            ViewGroup.LayoutParams.WRAP_CONTENT,
        ).apply {
            topMargin = dp(8)
        }
        if (stacked) {
            first.layoutParams = LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
            ).apply { bottomMargin = dp(8) }
            second.layoutParams = LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
            )
        } else {
            first.layoutParams = LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.MATCH_PARENT, 1f).apply {
                marginEnd = dp(8)
            }
            second.layoutParams = LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.MATCH_PARENT, 1f)
        }
        addView(first)
        addView(second)
    }

    private fun buttonTextColors(): ColorStateList = ColorStateList(
        arrayOf(intArrayOf(-android.R.attr.state_enabled), intArrayOf()),
        intArrayOf(Palette.TEXT_DISABLED, Palette.TEXT_PRIMARY),
    )

    private fun buttonBackground(style: ButtonStyle): StateListDrawable {
        val colors = when (style) {
            ButtonStyle.PRIMARY -> ButtonColors(
                defaultFill = Palette.ACCENT_DEFAULT,
                defaultBorder = Palette.ACCENT_BORDER,
                pressedFill = Palette.ACCENT_PRESSED,
                focusedFill = Palette.ACCENT_FOCUSED,
            )
            ButtonStyle.DANGER -> ButtonColors(
                defaultFill = Palette.DANGER_DEFAULT,
                defaultBorder = Palette.DANGER_BORDER,
                pressedFill = Palette.DANGER_PRESSED,
                focusedFill = Palette.DANGER_FOCUSED,
            )
            ButtonStyle.SECONDARY -> ButtonColors(
                defaultFill = Palette.BUTTON_DEFAULT,
                defaultBorder = Palette.BUTTON_BORDER,
                pressedFill = Palette.BUTTON_PRESSED,
                focusedFill = Palette.BUTTON_FOCUSED,
            )
        }
        return StateListDrawable().apply {
            addState(
                intArrayOf(-android.R.attr.state_enabled),
                roundedRect(Palette.BUTTON_DISABLED, Palette.BUTTON_DISABLED_BORDER, 1, 10),
            )
            addState(
                intArrayOf(android.R.attr.state_focused, android.R.attr.state_pressed),
                roundedRect(colors.pressedFill, Palette.FOCUS_RING, 2, 10),
            )
            addState(
                intArrayOf(android.R.attr.state_pressed),
                roundedRect(colors.pressedFill, Palette.FOCUS_RING, 2, 10),
            )
            addState(
                intArrayOf(android.R.attr.state_focused),
                roundedRect(colors.focusedFill, Palette.FOCUS_RING, 2, 10),
            )
            addState(intArrayOf(), roundedRect(colors.defaultFill, colors.defaultBorder, 1, 10))
        }
    }

    private fun roundedRect(fill: Int, stroke: Int, strokeDp: Int, radiusDp: Int): GradientDrawable =
        GradientDrawable().apply {
            shape = GradientDrawable.RECTANGLE
            setColor(fill)
            setStroke(dp(strokeDp), stroke)
            cornerRadius = dp(radiusDp).toFloat()
        }

    private fun dp(value: Int): Int = (value * resources.displayMetrics.density).toInt()

    private data class ButtonColors(
        val defaultFill: Int,
        val defaultBorder: Int,
        val pressedFill: Int,
        val focusedFill: Int,
    )

    private object Palette {
        const val CANVAS_BG = 0xFF0B0F14.toInt()
        const val SURFACE = 0xFF141A22.toInt()
        const val SURFACE_BORDER = 0xFF283342.toInt()
        const val INPUT_BG = 0xFF1A222D.toInt()
        const val INPUT_BORDER = 0xFF334154.toInt()
        const val SECTION_DIVIDER = 0xFF222C3A.toInt()

        const val BUTTON_DEFAULT = 0xFF1D2633.toInt()
        const val BUTTON_PRESSED = 0xFF273447.toInt()
        const val BUTTON_FOCUSED = 0xFF243142.toInt()
        const val BUTTON_BORDER = 0xFF39485E.toInt()
        const val BUTTON_DISABLED = 0xFF131921.toInt()
        const val BUTTON_DISABLED_BORDER = 0xFF232C38.toInt()

        const val ACCENT_DEFAULT = 0xFF1D5D9B.toInt()
        const val ACCENT_PRESSED = 0xFF164A7C.toInt()
        const val ACCENT_FOCUSED = 0xFF256CB1.toInt()
        const val ACCENT_BORDER = 0xFF4F93D6.toInt()

        const val DANGER_DEFAULT = 0xFF5A2126.toInt()
        const val DANGER_PRESSED = 0xFF722A30.toInt()
        const val DANGER_FOCUSED = 0xFF6B282E.toInt()
        const val DANGER_BORDER = 0xFFB8545C.toInt()

        const val FOCUS_RING = 0xFF78B7F5.toInt()

        const val TEXT_PRIMARY = 0xFFF2F5F9.toInt()
        const val TEXT_SECONDARY = 0xFFA4B0C0.toInt()
        const val TEXT_DISABLED = 0xFF667385.toInt()
        const val TEXT_SUCCESS = 0xFF6BD292.toInt()
        const val TEXT_WARNING = 0xFFF2C166.toInt()
        const val TEXT_ERROR = 0xFFF08A8A.toInt()
    }

    companion object {
        private const val TAG = "LumeCastMain"
        private const val REQ_MEDIA_PROJECTION = 1001
        private const val REQ_NOTIFICATIONS = 1002
        private const val STATE_PAIRING_EXPANDED = "pairing_expanded"
        private const val STATE_ADVANCED_EXPANDED = "advanced_expanded"
        private const val ACCESSIBILITY_RECHECK_MS = 800L
        private const val DEFAULT_HUB_PORT = "8443"
    }
}
