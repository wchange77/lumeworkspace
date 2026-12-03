// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.cast

import android.Manifest
import android.app.Activity
import android.content.Context
import android.content.Intent
import android.content.pm.PackageManager
import android.graphics.Color
import android.graphics.Typeface
import android.media.projection.MediaProjectionConfig
import android.media.projection.MediaProjectionManager
import android.os.Build
import android.os.Bundle
import android.provider.Settings
import android.text.Editable
import android.text.InputType
import android.text.TextWatcher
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
 * Minimal zero-dependency Android UI for LumeCast:
 * - Zero-trust pairing via Hub `lume://pair?...` multi-address URI or manual 6-digit code + host/port + Ed25519 pin.
 * - Opt-in Accessibility touch injection toggle (falls back cleanly to view-only when disabled).
 * - Hardware MediaProjection + MediaCodec H.264 (or opt-in H.265) screen casting.
 */
class MainActivity : Activity() {

    private val ioExecutor = Executors.newSingleThreadExecutor()
    private lateinit var store: PairedHubStore

    private var parsedUriTarget: PairingTarget? = null
    private var populatingFromUri = false

    private lateinit var deviceIdView: TextView
    private lateinit var pairedStatusView: TextView
    private lateinit var accessibilityStatusView: TextView
    private lateinit var castStatusView: TextView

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
        store = PairedHubStore(File(filesDir, "lume_cast"), AndroidKeyStoreEnvelope())
        buildUi()
        handleIncomingIntent(intent)
        refreshLocalIdentityAndState()
        ScreenCastService.setStatusListener { status ->
            runOnUiThread { renderCastStatus(status) }
        }
        requestNotificationsPermissionIfNeeded()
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
        ScreenCastService.setStatusListener(null)
        ioExecutor.shutdownNow()
        super.onDestroy()
    }

    @Deprecated("Uses standard Activity.onActivityResult to avoid AndroidX dependency bloat")
    override fun onActivityResult(requestCode: Int, resultCode: Int, data: Intent?) {
        super.onActivityResult(requestCode, resultCode, data)
        if (requestCode == REQ_MEDIA_PROJECTION) {
            if (resultCode == RESULT_OK && data != null) {
                val codec = if (hevcCheckbox.isChecked) VideoCodec.H265 else VideoCodec.H264
                val serviceIntent = Intent(this, ScreenCastService::class.java).apply {
                    action = ScreenCastService.ACTION_START
                    putExtra(ScreenCastService.EXTRA_RESULT_CODE, resultCode)
                    putExtra(ScreenCastService.EXTRA_RESULT_DATA, data)
                    putExtra(ScreenCastService.EXTRA_CODEC, codec.name)
                }
                startForegroundService(serviceIntent)
            } else {
                castStatusView.text = "Cast status: MediaProjection permission denied"
            }
        }
    }

    private fun buildUi() {
        val root = ScrollView(this).apply {
            setBackgroundColor(Color.parseColor("#111418"))
            isFillViewport = true
        }
        val pad = dp(18)
        val container = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(pad, pad, pad, pad)
        }
        // Handle Android 15 (targetSdk 35) forced edge-to-edge insets cleanly (status bar, cutout, nav bar, IME).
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

        container.addView(sectionTitle("LumeCast Android"))
        deviceIdView = infoLabel("Device identity: initializing...")
        pairedStatusView = infoLabel("Hub pairing: unpaired").apply {
            accessibilityLiveRegion = View.ACCESSIBILITY_LIVE_REGION_POLITE
        }
        accessibilityStatusView = infoLabel("Input control: checking...")
        castStatusView = infoLabel("Cast status: Idle")
        container.addView(deviceIdView)
        container.addView(pairedStatusView)
        container.addView(accessibilityStatusView)
        container.addView(castStatusView)

        val uriTextType = InputType.TYPE_CLASS_TEXT or
            InputType.TYPE_TEXT_VARIATION_URI or
            InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS
        val rawTextType = InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS

        container.addView(sectionTitle("1. Zero-Trust Pairing (TLS 1.3 + Ed25519 Pin)"))
        uriInput = styledInput("lume://pair?addr=...&code=...&pin=...", uriTextType, EditorInfo.IME_ACTION_DONE)
        container.addView(uriInput)
        container.addView(
            actionButton("Parse lume://pair URI") {
                applyPairingUri(uriInput.text.toString())
            },
        )

        hostInput = styledInput("Hub host / IP", uriTextType, EditorInfo.IME_ACTION_NEXT)
        portInput = styledInput("Hub TLS port (e.g. 8443)", InputType.TYPE_CLASS_NUMBER, EditorInfo.IME_ACTION_NEXT).apply {
            setText("8443")
        }
        pinInput = styledInput("Pinned Hub Ed25519 SHA-256 fingerprint (64 hex)", rawTextType, EditorInfo.IME_ACTION_NEXT)
        codeInput = styledInput("6-digit one-time pairing code", InputType.TYPE_CLASS_NUMBER, EditorInfo.IME_ACTION_NEXT)
        labelInput = styledInput("Device label", InputType.TYPE_CLASS_TEXT, EditorInfo.IME_ACTION_NEXT).apply {
            setText(Build.MODEL ?: PairingTarget.DEFAULT_LABEL)
        }
        tileIdInput = styledInput("Tile ID (nonzero, default 1)", InputType.TYPE_CLASS_NUMBER, EditorInfo.IME_ACTION_NEXT).apply {
            setText(PairingTarget.DEFAULT_TILE_ID.toString())
        }
        mediaPortInput = styledInput(
            "Optional: ADB loopback LAU1 port (blank = Hub TLS)",
            InputType.TYPE_CLASS_NUMBER,
            EditorInfo.IME_ACTION_DONE,
        )
        udpCheckbox = CheckBox(this).apply {
            text = "Diagnostic UDP loopback (only with port above)"
            setTextColor(Color.parseColor("#DCE3EC"))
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
        hevcCheckbox = CheckBox(this).apply {
            text = "Enable H.265 (HEVC) hardware encoder (default: H.264)"
            setTextColor(Color.parseColor("#DCE3EC"))
            minHeight = dp(48)
        }

        // Editing manual endpoint/pin/code fields switches out of multi-address URI mode cleanly.
        val clearParsedUriWatcher = object : TextWatcher {
            override fun beforeTextChanged(s: CharSequence?, start: Int, count: Int, after: Int) = Unit
            override fun onTextChanged(s: CharSequence?, start: Int, before: Int, count: Int) = Unit
            override fun afterTextChanged(s: Editable?) {
                if (!populatingFromUri) {
                    parsedUriTarget = null
                }
            }
        }
        hostInput.addTextChangedListener(clearParsedUriWatcher)
        portInput.addTextChangedListener(clearParsedUriWatcher)
        pinInput.addTextChangedListener(clearParsedUriWatcher)
        codeInput.addTextChangedListener(clearParsedUriWatcher)

        container.addView(hostInput)
        container.addView(portInput)
        container.addView(pinInput)
        container.addView(codeInput)
        container.addView(labelInput)
        container.addView(tileIdInput)
        container.addView(mediaPortInput)
        container.addView(udpCheckbox)
        container.addView(hevcCheckbox)

        pairButton = actionButton("Pair with Hub (TLS 1.3 mTLS)") { startPairing() }
        forgetButton = actionButton("Forget Paired Hub") { forgetPairedHub() }
        container.addView(pairButton)
        container.addView(forgetButton)

        container.addView(sectionTitle("2. Opt-in Touch & System Action Control"))
        container.addView(
            actionButton("Open Accessibility Settings (Optional)") {
                startActivity(Intent(Settings.ACTION_ACCESSIBILITY_SETTINGS))
            },
        )

        container.addView(sectionTitle("3. Hardware Screen Cast"))
        startCastButton = actionButton("Start Screen Cast") { requestScreenCapture() }
        stopCastButton = actionButton("Stop Screen Cast") { stopScreenCapture() }
        container.addView(startCastButton)
        container.addView(stopCastButton)

        root.addView(
            container,
            ViewGroup.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
            ),
        )
        setContentView(root)
    }

    private fun handleIncomingIntent(intent: Intent) {
        val data = intent.dataString ?: return
        if (data.startsWith("lume://pair", ignoreCase = true)) {
            uriInput.setText(data)
            applyPairingUri(data)
        }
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
            val count = target.addresses.size
            val suffix = if (count > 1) " (+${count - 1} fallback)" else ""
            pairedStatusView.text =
                "Parsed lume://pair ($count addr: ${target.host}:${target.port}$suffix · pin ${target.hubPin.take(12)}...)"
        } catch (e: Exception) {
            parsedUriTarget = null
            pairedStatusView.text = "Invalid pairing URI: ${e.message ?: "rejected"}"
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
                rawUri.isNotEmpty() && hostInput.text.isNullOrBlank() -> PairingTarget.parseUri(
                    rawUri = rawUri,
                    label = label,
                    tileId = tileId,
                    mediaPort = mediaPort,
                    mediaTransport = mediaTransport,
                )
                else -> PairingTarget.fromManual(
                    host = hostInput.text.toString(),
                    port = portInput.text.toString().trim().toIntOrNull()
                        ?: throw IllegalArgumentException("Invalid Hub port"),
                    hubPin = pinInput.text.toString(),
                    code = codeInput.text.toString(),
                    label = label,
                    tileId = tileId,
                    mediaPort = mediaPort,
                    mediaTransport = mediaTransport,
                )
            }
        } catch (e: Exception) {
            pairedStatusView.text = "Validation error: ${e.message ?: "invalid input"}"
            return
        }

        pairButton.isEnabled = false
        pairedStatusView.text = "Pairing over TLS 1.3 mTLS (${target.addresses.size} candidate address(es))..."
        ioExecutor.execute {
            try {
                val identity = store.loadOrCreateIdentity()
                val record = PairingClient().enroll(target, identity)
                store.savePairedHub(record)
                runOnUiThread {
                    parsedUriTarget = null
                    codeInput.setText("") // Wipe one-time code from UI immediately after enrollment.
                    uriInput.setText("")
                    pairButton.isEnabled = true
                    renderPairedHub(record)
                }
            } catch (e: Exception) {
                runOnUiThread {
                    pairButton.isEnabled = true
                    pairedStatusView.text = "Pairing failed: ${e.message ?: e.javaClass.simpleName}"
                }
            }
        }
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
                pairedStatusView.text = "Hub pairing: unpaired"
                startCastButton.isEnabled = false
            }
        }
    }

    private fun requestScreenCapture() {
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
                "Device ID: ${id.deviceId.take(16)}... (JNI loaded: ${MobileTouchBridge.isNativeLoaded()})"
            } catch (e: Exception) {
                "Ed25519 unavailable: ${e.message ?: "requires Android 13+ JCA Ed25519"}"
            }
            val paired = runCatching { store.loadPairedHub() }.getOrNull()
            runOnUiThread {
                deviceIdView.text = idText
                if (paired != null) {
                    renderPairedHub(paired)
                } else {
                    pairedStatusView.text = "Hub pairing: unpaired"
                    startCastButton.isEnabled = false
                }
                refreshAccessibilityState()
            }
        }
    }

    private fun renderPairedHub(record: PairedHubRecord) {
        val mediaSummary = if (record.usesProtectedHubMedia) {
            "Hub TLS media"
        } else {
            "diag ${record.mediaTransport.wireName} ${record.mediaHost}:${record.mediaPort}"
        }
        pairedStatusView.text =
            "Paired Hub: ${record.hubHost}:${record.hubPort} · $mediaSummary · pin ${record.hubPin.take(12)}... · tile #${record.tileId}"
        startCastButton.isEnabled = true
    }

    private fun refreshAccessibilityState(status: CastRuntimeStatus = ScreenCastService.currentStatus()) {
        accessibilityStatusView.text = when {
            !LumeAccessibilityService.isEnabled() ->
                "Input control: View-only fallback (AccessibilityService disabled)"
            status.active && status.touchPolicy == TouchInputPolicy.VIEW_ONLY_PARTIAL_CAPTURE ->
                "Input control: View-only (single-app/partial capture)"
            status.active && status.touchPolicy == TouchInputPolicy.VIEW_ONLY_CONTENT_HIDDEN ->
                "Input control: View-only (captured app hidden)"
            else ->
                "Input control: Touch & system actions ENABLED (AccessibilityService)"
        }
    }

    private fun renderCastStatus(status: CastRuntimeStatus) {
        val geom = if (status.width > 0 && status.height > 0) {
            " · ${status.width}x${status.height}@${status.rotationDegrees}deg"
        } else {
            ""
        }
        val inputTag = if (status.active && !status.touchPolicy.allowsTouchInjection) {
            " · View-only"
        } else {
            ""
        }
        castStatusView.text =
            "Cast: ${status.statusText}$geom$inputTag · ${status.codec.displayName} · AUs=${status.ausSent} IDR=${status.idrCount}"
        stopCastButton.isEnabled = status.active
        refreshAccessibilityState(status)
    }

    private fun requestNotificationsPermissionIfNeeded() {
        if (checkSelfPermission(Manifest.permission.POST_NOTIFICATIONS) != PackageManager.PERMISSION_GRANTED) {
            requestPermissions(arrayOf(Manifest.permission.POST_NOTIFICATIONS), REQ_NOTIFICATIONS)
        }
    }

    private fun sectionTitle(text: String): TextView = TextView(this).apply {
        this.text = text
        setTextColor(Color.parseColor("#8AB4F8"))
        textSize = 15f
        typeface = Typeface.DEFAULT_BOLD
        isAccessibilityHeading = true
        setPadding(0, dp(14), 0, dp(6))
    }

    private fun infoLabel(text: String): TextView = TextView(this).apply {
        this.text = text
        setTextColor(Color.parseColor("#E6EDF3"))
        textSize = 13f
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
        setHintTextColor(Color.parseColor("#8B949E"))
        setTextColor(Color.parseColor("#F0F6FC"))
        setBackgroundColor(Color.parseColor("#1D232B"))
        val p = dp(10)
        setPadding(p, p, p, p)
        layoutParams = LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT,
            ViewGroup.LayoutParams.WRAP_CONTENT,
        ).apply {
            topMargin = dp(6)
        }
    }

    private fun actionButton(label: String, onClick: () -> Unit): Button = Button(this).apply {
        text = label
        setOnClickListener { onClick() }
        layoutParams = LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT,
            ViewGroup.LayoutParams.WRAP_CONTENT,
        ).apply {
            topMargin = dp(8)
        }
    }

    private fun dp(value: Int): Int = (value * resources.displayMetrics.density).toInt()

    companion object {
        private const val REQ_MEDIA_PROJECTION = 1001
        private const val REQ_NOTIFICATIONS = 1002
    }
}
