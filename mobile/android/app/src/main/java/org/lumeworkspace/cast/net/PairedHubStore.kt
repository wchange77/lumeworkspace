// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.cast.net

import org.json.JSONObject
import java.io.File
import java.io.IOException
import java.nio.charset.StandardCharsets
import java.nio.file.AtomicMoveNotSupportedException
import java.nio.file.Files
import java.nio.file.StandardCopyOption
import java.util.Arrays

/**
 * Persisted paired Hub identity stored in app-private storage.
 * Never logs sensitive key material or credentials.
 */
data class PairedHubRecord(
    val hubHost: String,
    val hubPort: Int,
    val hubPin: String,
    val deviceId: String,
    val tileId: Long,
    val label: String,
    val mediaHost: String = hubHost,
    val mediaPort: Int = hubPort,
    val mediaTransport: MediaTransportKind = MediaTransportKind.HUB_TLS,
    val pairedAtMs: Long = System.currentTimeMillis(),
) {
    val usesProtectedHubMedia: Boolean
        get() = mediaTransport.isProtectedHubTunnel

    init {
        PairingTarget.validateHost(hubHost)
        PairingTarget.validateHost(mediaHost)
        require(hubPort in 1..65535) { "Invalid hub port: $hubPort" }
        require(mediaPort in 1..65535) { "Invalid media port: $mediaPort" }
        require(PairingTarget.isValidSha256HexPin(hubPin)) { "Invalid hub pin" }
        require(PairingTarget.isValidSha256HexPin(deviceId)) { "Invalid device id" }
        require(tileId in 1L..0xFFFF_FFFFL) { "Invalid tile id: $tileId" }
        PairingTarget.validateLabel(label)
        if (!usesProtectedHubMedia) {
            require(PairingTarget.isLoopbackHost(mediaHost)) {
                "Plaintext LAU1 diagnostic override is restricted to loopback hosts; use Hub TLS on LAN"
            }
        }
    }

    override fun toString(): String =
        "PairedHubRecord(hubHost=$hubHost, hubPort=$hubPort, hubPin=${hubPin.take(12)}..., deviceId=${deviceId.take(12)}..., tileId=$tileId, mediaTransport=${mediaTransport.wireName})"
}

/**
 * Optional encryption envelope for private key storage (e.g., Android Keystore AES-GCM).
 * Defaults to raw owner-only 0600 private files when no hardware wrapper is configured.
 */
interface PrivateStorageEnvelope {
    fun seal(plaintext: ByteArray): ByteArray
    fun unseal(sealed: ByteArray): ByteArray
}

object PassthroughEnvelope : PrivateStorageEnvelope {
    override fun seal(plaintext: ByteArray): ByteArray = plaintext.copyOf()
    override fun unseal(sealed: ByteArray): ByteArray = sealed.copyOf()
}

/**
 * App-private atomic store for the local Ed25519 identity and paired Hub record.
 * Uses owner-only permissions and atomic temp-file replacement to prevent torn writes.
 */
class PairedHubStore(
    private val baseDir: File,
    private val envelope: PrivateStorageEnvelope = PassthroughEnvelope,
) {
    /**
     * Freshly generated and pre-sealed enrollment identity kept in memory until the Hub
     * confirms enrollment (HTTP 201), verifying Keystore health before spending a one-time
     * pairing code and keeping any existing paired Hub intact on failure.
     */
    class PreparedEnrollmentIdentity internal constructor(
        val identity: Ed25519Identity,
        sealedBundle: ByteArray,
    ) {
        private val sealedBundle: ByteArray = sealedBundle.copyOf()

        init {
            require(this.sealedBundle.isNotEmpty()) { "Sealed identity bundle must not be empty" }
        }

        internal fun copySealedBundle(): ByteArray = sealedBundle.copyOf()

        override fun toString(): String =
            "PreparedEnrollmentIdentity(deviceId=${identity.deviceId.take(12)}...)"
    }

    private val identityFile = File(baseDir, "identity.key")
    private val hubRecordFile = File(baseDir, "paired_hub.json")

    fun loadOrCreateIdentity(): Ed25519Identity = synchronized(storeLock) {
        ensurePrivateDir()
        if (identityFile.isFile) {
            val raw = identityFile.readBytes()
            val unsealed = envelope.unseal(raw)
            return try {
                Ed25519Identity.fromPrivateBundle(unsealed)
            } finally {
                Arrays.fill(unsealed, 0)
            }
        }
        val created = Ed25519Identity.generate()
        val bundle = created.exportPrivateBundle()
        val sealed = try {
            envelope.seal(bundle)
        } finally {
            Arrays.fill(bundle, 0)
        }
        writeAtomicPrivate(identityFile, sealed)
        return created
    }

    /**
     * Generates a fresh client identity and pre-seals it through [envelope] without modifying
     * persisted files on disk yet. Call [commitPairedEnrollment] once the Hub confirms enrollment.
     */
    fun prepareEnrollmentIdentity(): PreparedEnrollmentIdentity {
        val created = Ed25519Identity.generate()
        val bundle = created.exportPrivateBundle()
        val sealed = try {
            synchronized(storeLock) {
                envelope.seal(bundle)
            }
        } finally {
            Arrays.fill(bundle, 0)
        }
        return PreparedEnrollmentIdentity(created, sealed)
    }

    fun loadPairedHub(): PairedHubRecord? = synchronized(storeLock) {
        loadPairedHubLocked()
    }

    /**
     * Atomically loads both the paired Hub record and its matching local client identity under
     * one lock. Returns `null` when unpaired (without auto-creating an orphan `identity.key`),
     * and throws [IOException] if the paired Hub record exists without a matching identity.
     */
    fun loadPairedHubWithIdentity(): Pair<PairedHubRecord, Ed25519Identity>? = synchronized(storeLock) {
        val record = loadPairedHubLocked() ?: return@synchronized null
        if (!identityFile.isFile) {
            throw IOException("Device identity missing for paired Hub")
        }
        val raw = identityFile.readBytes()
        val unsealed = envelope.unseal(raw)
        val identity = try {
            Ed25519Identity.fromPrivateBundle(unsealed)
        } finally {
            Arrays.fill(unsealed, 0)
        }
        if (identity.deviceId != record.deviceId) {
            throw IOException("Device identity does not match paired Hub record")
        }
        record to identity
    }

    private fun loadPairedHubLocked(): PairedHubRecord? {
        if (!hubRecordFile.isFile) return null
        val text = hubRecordFile.readText(StandardCharsets.UTF_8)
        val obj = JSONObject(text)
        val version = obj.optInt("version", 0)
        if (version != STORE_VERSION && version != LEGACY_STORE_VERSION) {
            throw IOException("Unsupported paired hub store version: $version")
        }
        val hubHost = obj.getString("hub_host")
        val hubPort = obj.getInt("hub_port")
        val hubPin = PairingTarget.normalizePin(obj.getString("hub_pin"))
        val deviceId = PairingTarget.normalizePin(obj.getString("device_id"))
        val tileId = obj.getLong("tile_id")
        val label = obj.getString("label")
        val pairedAtMs = obj.optLong("paired_at_ms", 0L)

        // Legacy v1 records defaulted to plaintext media_transport="tcp" on hub_host:5004;
        // migrate them safely to the protected Hub TLS 1.3 media tunnel (zero plaintext LAN).
        if (version == LEGACY_STORE_VERSION) {
            return PairedHubRecord(
                hubHost = hubHost,
                hubPort = hubPort,
                hubPin = hubPin,
                deviceId = deviceId,
                tileId = tileId,
                label = label,
                mediaHost = hubHost,
                mediaPort = hubPort,
                mediaTransport = MediaTransportKind.HUB_TLS,
                pairedAtMs = pairedAtMs,
            )
        }

        val transport = MediaTransportKind.parse(obj.optString("media_transport", MediaTransportKind.HUB_TLS.wireName))
        val mediaHost = if (transport.isProtectedHubTunnel) hubHost else obj.optString("media_host", PairingTarget.LOOPBACK_HOST)
        val mediaPort = if (transport.isProtectedHubTunnel) hubPort else obj.getInt("media_port")
        return PairedHubRecord(
            hubHost = hubHost,
            hubPort = hubPort,
            hubPin = hubPin,
            deviceId = deviceId,
            tileId = tileId,
            label = label,
            mediaHost = mediaHost,
            mediaPort = mediaPort,
            mediaTransport = transport,
            pairedAtMs = pairedAtMs,
        )
    }

    fun savePairedHub(record: PairedHubRecord) = synchronized(storeLock) {
        ensurePrivateDir()
        writeAtomicPrivate(hubRecordFile, encodeHubRecord(record))
    }

    /**
     * Atomically commits both the newly enrolled identity and paired Hub record after Hub
     * enrollment succeeds. Stages both temp files before moving either into place, rejects
     * mismatched device IDs, and restores any prior identity if moving the Hub record fails.
     */
    fun commitPairedEnrollment(
        prepared: PreparedEnrollmentIdentity,
        record: PairedHubRecord,
    ) = synchronized(storeLock) {
        require(record.deviceId == prepared.identity.deviceId) {
            "Paired Hub record deviceId does not match prepared enrollment identity"
        }
        ensurePrivateDir()
        val sealedIdentity = prepared.copySealedBundle()
        val previousIdentity = try {
            if (identityFile.isFile) identityFile.readBytes() else null
        } catch (e: Exception) {
            Arrays.fill(sealedIdentity, 0)
            throw e
        }
        try {
            val hubBytes = encodeHubRecord(record)
            val identityTmp = stageTempFile(sealedIdentity)
            val hubTmp = try {
                stageTempFile(hubBytes)
            } catch (e: Exception) {
                runCatching { identityTmp.delete() }
                throw e
            }
            try {
                moveTempIntoPlace(identityTmp, identityFile)
            } catch (e: Exception) {
                runCatching { hubTmp.delete() }
                throw e
            }
            try {
                moveTempIntoPlace(hubTmp, hubRecordFile)
            } catch (e: Exception) {
                if (previousIdentity != null) {
                    runCatching { writeAtomicPrivate(identityFile, previousIdentity) }
                } else {
                    runCatching { identityFile.delete() }
                }
                throw e
            }
        } finally {
            Arrays.fill(sealedIdentity, 0)
            if (previousIdentity != null) {
                Arrays.fill(previousIdentity, 0)
            }
        }
    }

    private fun encodeHubRecord(record: PairedHubRecord): ByteArray {
        val obj = JSONObject().apply {
            put("version", STORE_VERSION)
            put("hub_host", record.hubHost)
            put("hub_port", record.hubPort)
            put("hub_pin", record.hubPin)
            put("device_id", record.deviceId)
            put("tile_id", record.tileId)
            put("label", record.label)
            put("media_host", record.mediaHost)
            put("media_port", record.mediaPort)
            put("media_transport", record.mediaTransport.wireName)
            put("paired_at_ms", record.pairedAtMs)
        }
        return (obj.toString(2) + "\n").toByteArray(StandardCharsets.UTF_8)
    }

    /**
     * Forgets the paired Hub and removes the local client identity key (matching iOS `unpair()`),
     * so re-pairing with the same Hub uses a fresh keypair instead of colliding with an existing
     * or revoked device ID in the Hub trust store.
     */
    fun clearPairedHub() = synchronized(storeLock) {
        if (hubRecordFile.exists()) {
            hubRecordFile.delete()
        }
        if (identityFile.exists()) {
            identityFile.delete()
        }
    }

    private fun ensurePrivateDir() {
        if (!baseDir.exists() && !baseDir.mkdirs()) {
            throw IOException("Failed to create private store directory")
        }
        restrictOwnerOnly(baseDir, isDir = true)
    }

    private fun writeAtomicPrivate(target: File, data: ByteArray) {
        val tmp = stageTempFile(data)
        moveTempIntoPlace(tmp, target)
    }

    private fun stageTempFile(data: ByteArray): File {
        val tmp = File.createTempFile(".lume-", ".tmp", baseDir)
        try {
            restrictOwnerOnly(tmp, isDir = false)
            tmp.writeBytes(data)
            restrictOwnerOnly(tmp, isDir = false)
            return tmp
        } catch (e: Exception) {
            if (tmp.exists()) {
                tmp.delete()
            }
            throw e
        }
    }

    private fun moveTempIntoPlace(tmp: File, target: File) {
        try {
            try {
                Files.move(
                    tmp.toPath(),
                    target.toPath(),
                    StandardCopyOption.REPLACE_EXISTING,
                    StandardCopyOption.ATOMIC_MOVE,
                )
            } catch (_: AtomicMoveNotSupportedException) {
                Files.move(tmp.toPath(), target.toPath(), StandardCopyOption.REPLACE_EXISTING)
            }
            restrictOwnerOnly(target, isDir = false)
        } catch (e: Exception) {
            if (tmp.exists()) {
                tmp.delete()
            }
            throw e
        }
    }

    private fun restrictOwnerOnly(file: File, isDir: Boolean) {
        file.setReadable(false, false)
        file.setWritable(false, false)
        file.setExecutable(false, false)
        file.setReadable(true, true)
        file.setWritable(true, true)
        if (isDir) {
            file.setExecutable(true, true)
        }
    }

    companion object {
        private const val LEGACY_STORE_VERSION = 1
        private const val STORE_VERSION = 2
        private val storeLock = Any()
    }
}
