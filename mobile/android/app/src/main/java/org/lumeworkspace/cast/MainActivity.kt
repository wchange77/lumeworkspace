// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.cast

import android.Manifest
import android.app.Activity
import android.app.AlertDialog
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
import android.text.InputType
import android.text.TextWatcher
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
import org.lumeworkspace.cast.capture.CastRuntimeStatus
import org.lumeworkspace.cast.capture.ScreenCastService
import org.lumeworkspace.cast.capture.TouchInputPolicy
import org.lumeworkspace.cast.capture.VideoCodec
import org.lumeworkspace.cast.input.LumeAccessibilityService
import org.lumeworkspace.cast.net.AndroidKeyStoreEnvelope
import org.lumeworkspace.cast.net.MediaTransportKind
import org.lumeworkspace.cast.net.PairedHubRecord
import org.lumeworkspace.cast.net.PairedHubStore
import org.lumeworkspace.cast.net.PairingClient
import org.lumeworkspace.cast.net.PairingTarget
import java.io.File
import java.util.concurrent.Executors

/**
 * Native zero-dependency Android UI for LumeCast:
 * - Task-first progressive disclosure: returning paired users land directly on Screen Cast and
 *   Touch Control; unpaired users paste a `lume://pair` URI with manual/diagnostic fields tucked
 *   under an expandable section.
 * - Zero-trust TLS 1.3 + Ed25519 pinned pairing, opt-in Accessibility touch injection, and
 *   hardware MediaProjection + MediaCodec H.264/H.265 streaming.
 */
class MainActivity : Activity() {

    private val ioExecutor = Executors.newSingleThreadExecutor()
    private lateinit var store: PairedHubStore

    private var parsedUriTarget: PairingTarget? = null
    private var populatingFromUri = false
    private var manualEdited = false
    private var isPaired = false
    private var pairingExpanded = false
    private var advancedExpanded = false
    private var castPermissionError: String? = null
    private var activeDialog: AlertDialog? = null

    private lateinit var deviceIdView: TextView
    private lateinit var pairedStatusView: TextView
    private lateinit var pairingFeedbackView: TextView
    private lateinit var accessibilityStatusView: TextView
    private lateinit var castStatusView: TextView

    private lateinit var castSection: LinearLayout
    private lateinit var pairingFormContainer: LinearLayout
    private lateinit var advancedContainer: LinearLayout
    private lateinit var togglePairingButton: Button
    private lateinit var toggleAdvancedButton: Button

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

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        if (savedInstanceState != null) {
            pairingExpanded = savedInstanceState.getBoolean(STATE_PAIRING_EXPANDED, false)
            advancedExpanded = savedInstanceState.getBoolean(STATE_ADVANCED_EXPANDED, false)
        }
        store = PairedHubStore(File(filesDir, "lume_cast"), AndroidKeyStoreEnvelope())
        buildUi()
        handleIncomingIntent(intent)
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

    override fun onNewIntent(intent: Intent?) {
        super.onNewIntent(intent)
        if (intent != null) {
            handleIncomingIntent(intent)
        }
    }

    override fun onResume() {
        super.onResume()
        refreshAccessibilityState()
        renderCastStatus(ScreenCastService.currentStatus())
    }

    override fun onDestroy() {
        activeDialog?.dismiss()
        activeDialog = null
        ScreenCastService.setStatusListener(null)
        ioExecutor.shutdownNow()
        super.onDestroy()
    }

    @Deprecated("Uses standard Activity.onActivityResult to avoid AndroidX dependency bloat")
    override fun onActivityResult(requestCode: Int, resultCode: Int, data: Intent?) {
        super.onActivityResult(requestCode, resultCode, data)
        if (requestCode == REQ_MEDIA_PROJECTION) {
            if (resultCode == RESULT_OK && data != null) {
                castPermissionError = null
                val codec = if (hevcCheckbox.isChecked) VideoCodec.H265 else VideoCodec.H264
                val serviceIntent = Intent(this, ScreenCastService::class.java).apply {
                    action = ScreenCastService.ACTION_START
                    putExtra(ScreenCastService.EXTRA_RESULT_CODE, resultCode)
                    putExtra(ScreenCastService.EXTRA_RESULT_DATA, data)
                    putExtra(ScreenCastService.EXTRA_CODEC, codec.name)
                }
                startForegroundService(serviceIntent)
            } else {
                castPermissionError = "Screen capture permission was not granted."
                setCastFeedback(castPermissionError!!, isError = true)
            }
        }
    }

    private fun buildUi() {
        val root = ScrollView(this).apply {
            setBackgroundColor(Palette.CANVAS_BG)
            isFillViewport = true
        }
        val pad = dp(18)
        val container = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(pad, pad, pad, pad)
        }
        // Handle Android 15 (targetSdk 35) edge-to-edge insets cleanly (status bar, cutout, nav bar, IME).
        root.setOnApplyWindowInsetsListener { _, insets ->
            val bars = insets.getInsets(
                WindowInsets.Type.systemBars() or
                    WindowInsets.Type.displayCutout() or
                    WindowInsets.Type.ime(),
            )
            container.setPadding(
                pad + bars.left,
                pad + bars.top,
                pad + bars.right,
                pad + bars.bottom,
            )
            insets
        }

        container.addView(
            TextView(this).apply {
                text = "LumeCast"
                textSize = 24f
                typeface = Typeface.DEFAULT_BOLD
                setTextColor(Palette.TEXT_PRIMARY)
                isAccessibilityHeading = true
            },
        )
        container.addView(
            TextView(this).apply {
                text = "Screen casting and optional touch control for LumeWorkspace"
                textSize = 13f
                setTextColor(Palette.TEXT_SECONDARY)
                setPadding(0, dp(2), 0, dp(14))
            },
        )

        // Single clean status surface (no nested cards).
        val statusSurface = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(dp(14), dp(12), dp(14), dp(12))
            background = roundedRect(Palette.SURFACE, Palette.SURFACE_BORDER, 1, 14)
        }
        pairedStatusView = infoLabel("Hub: Not paired").apply {
            accessibilityLiveRegion = View.ACCESSIBILITY_LIVE_REGION_POLITE
        }
        castStatusView = infoLabel("Cast: Idle").apply {
            fontFeatureSettings = "tnum"
        }
        accessibilityStatusView = infoLabel("Touch control: Checking...")
        deviceIdView = infoLabel("Device ID: Initializing...", color = Palette.TEXT_SECONDARY, sizeSp = 12f).apply {
            fontFeatureSettings = "tnum"
        }
        statusSurface.addView(pairedStatusView)
        statusSurface.addView(castStatusView)
        statusSurface.addView(accessibilityStatusView)
        statusSurface.addView(deviceIdView)
        container.addView(statusSurface)

        // Section 1: Screen Cast & Touch Control (shown directly at top when paired or active).
        castSection = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            visibility = View.GONE
        }
        castSection.addView(sectionHeader("Screen Cast"))
        startCastButton = actionButton("Start Screen Cast", style = ButtonStyle.PRIMARY) { requestScreenCapture() }.apply {
            isEnabled = false
        }
        stopCastButton = actionButton("Stop Screen Cast", style = ButtonStyle.SECONDARY) { stopScreenCapture() }.apply {
            isEnabled = false
        }
        castSection.addView(buttonPair(startCastButton, stopCastButton))
        hevcCheckbox = CheckBox(this).apply {
            text = "Prefer H.265 (HEVC) hardware encoder (default: H.264)"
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
        castSection.addView(
            actionButton("Open Accessibility Settings", style = ButtonStyle.SECONDARY) {
                startActivity(Intent(Settings.ACTION_ACCESSIBILITY_SETTINGS))
            },
        )
        castSection.addView(
            infoLabel(
                "Touch control is optional. Leave Accessibility off for view-only casting, or enable LumeCast Accessibility for remote touch without root.",
                color = Palette.TEXT_SECONDARY,
                sizeSp = 12f,
            ).apply {
                setPadding(0, dp(6), 0, 0)
            },
        )
        container.addView(castSection)

        // Section 2: Hub Pairing (front-and-center when unpaired; collapsible when already paired).
        container.addView(sectionHeader("Hub Pairing"))
        togglePairingButton = actionButton("Pair Another Hub", style = ButtonStyle.SECONDARY) {
            pairingExpanded = !pairingExpanded
            if (!pairingExpanded) {
                clearPairingFeedback()
            }
            syncSectionVisibility()
        }.apply {
            visibility = View.GONE
        }
        container.addView(togglePairingButton)

        pairingFormContainer = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
        }

        val uriTextType = InputType.TYPE_CLASS_TEXT or
            InputType.TYPE_TEXT_VARIATION_URI or
            InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS
        val rawTextType = InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS

        uriInput = styledInput("Paste lume://pair?addr=...&code=...&pin=...", uriTextType, EditorInfo.IME_ACTION_DONE)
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
        pairingFormContainer.addView(uriInput)

        val pasteButton = actionButton("Paste Pairing Link", style = ButtonStyle.SECONDARY) {
            pastePairingUriFromClipboard()
        }
        pairButton = actionButton("Pair with Hub", style = ButtonStyle.PRIMARY) { startPairing() }
        pairingFormContainer.addView(buttonPair(pasteButton, pairButton))

        pairingFeedbackView = infoLabel("", color = Palette.TEXT_SECONDARY, sizeSp = 13f).apply {
            accessibilityLiveRegion = View.ACCESSIBILITY_LIVE_REGION_POLITE
            visibility = View.GONE
            setPadding(0, dp(8), 0, dp(2))
        }
        pairingFormContainer.addView(pairingFeedbackView)

        toggleAdvancedButton = actionButton("Manual Entry & Advanced Options", style = ButtonStyle.SECONDARY) {
            advancedExpanded = !advancedExpanded
            syncSectionVisibility()
        }
        pairingFormContainer.addView(toggleAdvancedButton)

        advancedContainer = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            visibility = View.GONE
        }

        hostInput = styledInput("Hub host / IP", uriTextType, EditorInfo.IME_ACTION_NEXT)
        portInput = styledInput("Hub TLS port (e.g. 8443)", InputType.TYPE_CLASS_NUMBER, EditorInfo.IME_ACTION_NEXT).apply {
            setText("8443")
        }
        pinInput = styledInput("Hub Ed25519 SHA-256 fingerprint (64 hex)", rawTextType, EditorInfo.IME_ACTION_NEXT)
        codeInput = styledInput("6-digit one-time pairing code", InputType.TYPE_CLASS_NUMBER, EditorInfo.IME_ACTION_NEXT)
        labelInput = styledInput("Device label", InputType.TYPE_CLASS_TEXT, EditorInfo.IME_ACTION_NEXT).apply {
            setText(Build.MODEL ?: PairingTarget.DEFAULT_LABEL)
        }
        tileIdInput = styledInput("Tile ID (nonzero, default 1)", InputType.TYPE_CLASS_NUMBER, EditorInfo.IME_ACTION_NEXT).apply {
            setText(PairingTarget.DEFAULT_TILE_ID.toString())
        }
        mediaPortInput = styledInput(
            "Diagnostic only: ADB loopback LAU1 port (blank = Hub TLS)",
            InputType.TYPE_CLASS_NUMBER,
            EditorInfo.IME_ACTION_DONE,
        )
        udpCheckbox = CheckBox(this).apply {
            text = "Diagnostic UDP loopback (requires port above)"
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

        advancedContainer.addView(hostInput)
        advancedContainer.addView(portInput)
        advancedContainer.addView(pinInput)
        advancedContainer.addView(codeInput)
        advancedContainer.addView(labelInput)
        advancedContainer.addView(tileIdInput)
        advancedContainer.addView(mediaPortInput)
        advancedContainer.addView(udpCheckbox)
        pairingFormContainer.addView(advancedContainer)
        container.addView(pairingFormContainer)

        forgetButton = actionButton("Forget Paired Hub", style = ButtonStyle.DANGER) {
            confirmForgetPairedHub()
        }.apply {
            visibility = View.GONE
        }
        container.addView(forgetButton)

        // Section 3: About & License
        container.addView(sectionHeader("About"))
        container.addView(
            actionButton("About and GPL-3.0 License", style = ButtonStyle.SECONDARY) {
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

    private fun syncSectionVisibility() {
        val castVisible = isPaired || ScreenCastService.currentStatus().active
        castSection.visibility = if (castVisible) View.VISIBLE else View.GONE
        val showForm = !isPaired || pairingExpanded
        pairingFormContainer.visibility = if (showForm) View.VISIBLE else View.GONE
        togglePairingButton.visibility = if (isPaired) View.VISIBLE else View.GONE
        togglePairingButton.text = if (pairingExpanded) "Hide Pairing Form" else "Pair Another Hub"
        forgetButton.visibility = if (isPaired) View.VISIBLE else View.GONE
        advancedContainer.visibility = if (advancedExpanded) View.VISIBLE else View.GONE
        toggleAdvancedButton.text = if (advancedExpanded) "Hide Manual & Advanced Options" else "Manual Entry & Advanced Options"
    }

    private fun handleIncomingIntent(intent: Intent) {
        val data = intent.dataString ?: return
        if (data.startsWith("lume://pair", ignoreCase = true)) {
            pairingExpanded = true
            setUriFieldProgrammatically(data)
            applyPairingUri(data)
            syncSectionVisibility()
        }
    }

    private fun pastePairingUriFromClipboard() {
        val pasted = runCatching {
            val clipboard = getSystemService(ClipboardManager::class.java)
            clipboard?.primaryClip?.takeIf { it.itemCount > 0 }
                ?.getItemAt(0)?.coerceToText(this)?.toString()?.trim().orEmpty()
        }.getOrDefault("")
        if (pasted.isEmpty()) {
            setPairingFeedback("Clipboard is empty. Copy a lume://pair link from your Hub first.", isError = true)
            return
        }
        setUriFieldProgrammatically(pasted)
        applyPairingUri(pasted)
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
            uriInput.setText("")
            hostInput.setText("")
            portInput.setText("8443")
            pinInput.setText("")
            codeInput.setText("")
        } finally {
            populatingFromUri = false
        }
        parsedUriTarget = null
        manualEdited = false
    }

    private fun applyPairingUri(raw: String) {
        try {
            val mediaPort = currentMediaPort()
            val target = PairingTarget.parseUri(
                rawUri = raw.trim(),
                label = currentLabel(),
                tileId = currentTileId(),
                mediaPort = mediaPort,
                mediaTransport = currentMediaTransport(mediaPort),
            )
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
            val count = target.addresses.size
            val suffix = if (count > 1) " (+${count - 1} fallback)" else ""
            setPairingFeedback(
                "Ready to pair: ${target.host}:${target.port}$suffix · pin ${target.hubPin.take(12)}...",
                isError = false,
                isSuccess = true,
            )
        } catch (e: Exception) {
            parsedUriTarget = null
            setPairingFeedback("Invalid pairing link: ${e.message ?: "check format"}", isError = true)
        }
    }

    private fun startPairing() {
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
                        ?: throw IllegalArgumentException("Enter a valid Hub port"),
                    hubPin = pinInput.text.toString(),
                    code = codeInput.text.toString(),
                    label = label,
                    tileId = tileId,
                    mediaPort = mediaPort,
                    mediaTransport = mediaTransport,
                )
            }
        } catch (e: Exception) {
            setPairingFeedback("Check pairing details: ${e.message ?: "invalid input"}", isError = true)
            return
        }

        pairButton.isEnabled = false
        pairButton.text = "Pairing..."
        setPairingFeedback("Pairing over TLS 1.3 (${target.addresses.size} address(es))...", isError = false)
        ioExecutor.execute {
            try {
                val identity = store.loadOrCreateIdentity()
                val record = PairingClient().enroll(target, identity)
                store.savePairedHub(record)
                runOnUiThread {
                    if (isDestroyed || isFinishing) return@runOnUiThread
                    // Wipe one-time pairing code and stale endpoint inputs immediately after enrollment.
                    resetPairingFields()
                    clearPairingFeedback()
                    pairButton.isEnabled = true
                    pairButton.text = "Pair with Hub"
                    pairingExpanded = false
                    renderPairedHub(record)
                }
            } catch (e: Exception) {
                runOnUiThread {
                    if (isDestroyed || isFinishing) return@runOnUiThread
                    pairButton.isEnabled = true
                    pairButton.text = "Pair with Hub"
                    setPairingFeedback("Pairing failed: ${e.message ?: e.javaClass.simpleName}", isError = true)
                }
            }
        }
    }

    private fun confirmForgetPairedHub() {
        if (isDestroyed || isFinishing) return
        val dialog = AlertDialog.Builder(this)
            .setTitle("Forget Paired Hub?")
            .setMessage("This stops any active cast and removes the saved Hub pin from this phone.")
            .setPositiveButton("Forget Hub") { _, _ -> forgetPairedHub() }
            .setNegativeButton("Cancel", null)
            .create()
        presentDialog(dialog)
    }

    private fun showAboutDialog() {
        if (isDestroyed || isFinishing) return
        val versionName = runCatching {
            packageManager.getPackageInfo(packageName, PackageManager.PackageInfoFlags.of(0)).versionName
        }.getOrNull().orEmpty().ifBlank { "dev" }
        val dialog = AlertDialog.Builder(this)
            .setTitle("About LumeCast")
            .setMessage(
                "LumeCast Android $versionName\n" +
                    "License: GPL-3.0-only\n\n" +
                    "Open-source screen casting and opt-in Accessibility touch control companion for LumeWorkspace.\n\n" +
                    "All pairing and video transport over LAN use TLS 1.3 with pinned Ed25519 Hub identity.",
            )
            .setPositiveButton("Close", null)
            .create()
        presentDialog(dialog)
    }

    private fun presentDialog(dialog: AlertDialog) {
        activeDialog?.dismiss()
        dialog.setOnDismissListener {
            if (activeDialog === dialog) {
                activeDialog = null
            }
        }
        activeDialog = dialog
        dialog.show()
    }

    private fun currentLabel(): String =
        labelInput.text.toString().trim().ifEmpty { Build.MODEL ?: PairingTarget.DEFAULT_LABEL }

    private fun currentTileId(): Long {
        val raw = tileIdInput.text.toString().trim()
        if (raw.isEmpty()) return PairingTarget.DEFAULT_TILE_ID
        return raw.toLongOrNull() ?: throw IllegalArgumentException("Invalid Tile ID")
    }

    private fun currentMediaPort(): Int? {
        val raw = mediaPortInput.text.toString().trim()
        if (raw.isEmpty()) return null
        val port = raw.toIntOrNull() ?: throw IllegalArgumentException("Invalid diagnostic LAU1 port")
        if (port !in 1..65535) throw IllegalArgumentException("Diagnostic LAU1 port must be 1..65535")
        return port
    }

    private fun currentMediaTransport(mediaPort: Int?): MediaTransportKind = when {
        mediaPort == null -> MediaTransportKind.HUB_TLS
        udpCheckbox.isChecked -> MediaTransportKind.UDP
        else -> MediaTransportKind.TCP
    }

    private fun forgetPairedHub() {
        stopScreenCapture()
        ioExecutor.execute {
            store.clearPairedHub()
            runOnUiThread {
                if (isDestroyed || isFinishing) return@runOnUiThread
                isPaired = false
                pairingExpanded = true
                castPermissionError = null
                startCastButton.isEnabled = false
                resetPairingFields()
                clearPairingFeedback()
                setPairedStatus("Hub: Not paired", isPairedState = false)
                syncSectionVisibility()
            }
        }
    }

    private fun requestScreenCapture() {
        castPermissionError = null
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

    private fun refreshLocalIdentityAndState() {
        ioExecutor.execute {
            val idText = try {
                val id = store.loadOrCreateIdentity()
                "Device ID: ${id.deviceId.take(16)}... · JNI ${if (MobileTouchBridge.isNativeLoaded()) "ready" else "fallback"}"
            } catch (e: Exception) {
                "Ed25519 unavailable: ${e.message ?: "requires Android 13+"}"
            }
            val paired = runCatching { store.loadPairedHub() }.getOrNull()
            runOnUiThread {
                if (isDestroyed || isFinishing) return@runOnUiThread
                deviceIdView.text = idText
                if (paired != null) {
                    renderPairedHub(paired)
                } else {
                    isPaired = false
                    startCastButton.isEnabled = false
                    setPairedStatus("Hub: Not paired", isPairedState = false)
                    syncSectionVisibility()
                }
                refreshAccessibilityState()
            }
        }
    }

    private fun renderPairedHub(record: PairedHubRecord) {
        isPaired = true
        val mediaSummary = if (record.usesProtectedHubMedia) {
            "Hub TLS"
        } else {
            "diag ${record.mediaTransport.wireName} ${record.mediaHost}:${record.mediaPort}"
        }
        setPairedStatus(
            "Paired: ${record.hubHost}:${record.hubPort} · $mediaSummary · pin ${record.hubPin.take(12)}... · tile #${record.tileId}",
            isPairedState = true,
        )
        startCastButton.isEnabled = true
        syncSectionVisibility()
    }

    private fun setPairedStatus(message: String, isPairedState: Boolean) {
        pairedStatusView.text = message
        pairedStatusView.setTextColor(if (isPairedState) Palette.TEXT_SUCCESS else Palette.TEXT_PRIMARY)
    }

    private fun setPairingFeedback(message: String, isError: Boolean, isSuccess: Boolean = false) {
        pairingFeedbackView.text = message
        pairingFeedbackView.setTextColor(
            when {
                isError -> Palette.TEXT_ERROR
                isSuccess -> Palette.TEXT_SUCCESS
                else -> Palette.TEXT_SECONDARY
            },
        )
        pairingFeedbackView.visibility = View.VISIBLE
    }

    private fun clearPairingFeedback() {
        pairingFeedbackView.text = ""
        pairingFeedbackView.visibility = View.GONE
    }

    private fun setCastFeedback(message: String, isError: Boolean) {
        castStatusView.text = message
        castStatusView.setTextColor(if (isError) Palette.TEXT_ERROR else Palette.TEXT_PRIMARY)
    }

    private fun refreshAccessibilityState(status: CastRuntimeStatus = ScreenCastService.currentStatus()) {
        val (message, color) = when {
            !LumeAccessibilityService.isEnabled() ->
                "Touch control: View-only (Accessibility off)" to Palette.TEXT_SECONDARY
            status.active && status.touchPolicy == TouchInputPolicy.VIEW_ONLY_PARTIAL_CAPTURE ->
                "Touch control: View-only (single-app capture)" to Palette.TEXT_WARNING
            status.active && status.touchPolicy == TouchInputPolicy.VIEW_ONLY_CONTENT_HIDDEN ->
                "Touch control: View-only (captured app hidden)" to Palette.TEXT_WARNING
            else ->
                "Touch control: Enabled (Accessibility active)" to Palette.TEXT_SUCCESS
        }
        accessibilityStatusView.text = message
        accessibilityStatusView.setTextColor(color)
    }

    private fun renderCastStatus(status: CastRuntimeStatus) {
        if (status.active) {
            castPermissionError = null
        }
        val pendingPermissionError = castPermissionError
        if (!status.active && pendingPermissionError != null) {
            setCastFeedback(pendingPermissionError, isError = true)
            stopCastButton.isEnabled = false
            refreshAccessibilityState(status)
            syncSectionVisibility()
            return
        }
        val geom = if (status.width > 0 && status.height > 0) {
            " · ${status.width}×${status.height} (${status.rotationDegrees}°)"
        } else {
            ""
        }
        val inputTag = if (status.active && !status.touchPolicy.allowsTouchInjection) {
            " · View-only"
        } else {
            ""
        }
        val summary = if (status.active || status.ausSent > 0) {
            "Cast: ${status.statusText}$geom$inputTag · ${status.codec.displayName} · ${status.ausSent} frames (${status.idrCount} IDR)"
        } else {
            "Cast: ${status.statusText}"
        }
        val isError = status.statusText.contains("error", ignoreCase = true) ||
            status.statusText.contains("failed", ignoreCase = true) ||
            status.statusText.contains("denied", ignoreCase = true)
        setCastFeedback(summary, isError = isError)
        stopCastButton.isEnabled = status.active
        refreshAccessibilityState(status)
        syncSectionVisibility()
    }

    private fun requestNotificationsPermissionIfNeeded() {
        if (checkSelfPermission(Manifest.permission.POST_NOTIFICATIONS) != PackageManager.PERMISSION_GRANTED) {
            requestPermissions(arrayOf(Manifest.permission.POST_NOTIFICATIONS), REQ_NOTIFICATIONS)
        }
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
        private const val REQ_MEDIA_PROJECTION = 1001
        private const val REQ_NOTIFICATIONS = 1002
        private const val STATE_PAIRING_EXPANDED = "pairing_expanded"
        private const val STATE_ADVANCED_EXPANDED = "advanced_expanded"
    }
}
