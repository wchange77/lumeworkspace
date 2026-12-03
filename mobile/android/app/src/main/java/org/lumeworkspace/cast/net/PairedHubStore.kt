// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.cast.net

import org.json.JSONObject
import java.io.File
import java.io.IOException
import java.nio.charset.StandardCharsets
import java.nio.file.Files
import java.nio.file.StandardCopyOption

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
    private val identityFile = File(baseDir, "identity.key")
    private val hubRecordFile = File(baseDir, "paired_hub.json")

    fun loadOrCreateIdentity(): Ed25519Identity = synchronized(storeLock) {
        ensurePrivateDir()
        if (identityFile.isFile) {
            val raw = identityFile.readBytes()
            val unsealed = envelope.unseal(raw)
            return Ed25519Identity.fromPrivateBundle(unsealed)
        }
        val created = Ed25519Identity.generate()
        val sealed = envelope.seal(created.exportPrivateBundle())
        writeAtomicPrivate(identityFile, sealed)
        return created
    }

    fun loadPairedHub(): PairedHubRecord? = synchronized(storeLock) {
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
        writeAtomicPrivate(hubRecordFile, (obj.toString(2) + "\n").toByteArray(StandardCharsets.UTF_8))
    }

    fun clearPairedHub() = synchronized(storeLock) {
        if (hubRecordFile.exists()) {
            hubRecordFile.delete()
        }
    }

    private fun ensurePrivateDir() {
        if (!baseDir.exists() && !baseDir.mkdirs()) {
            throw IOException("Failed to create private store directory")
        }
        restrictOwnerOnly(baseDir, isDir = true)
    }

    private fun writeAtomicPrivate(target: File, data: ByteArray) {
        val tmp = File.createTempFile(".lume-", ".tmp", baseDir)
        try {
            restrictOwnerOnly(tmp, isDir = false)
            tmp.writeBytes(data)
            restrictOwnerOnly(tmp, isDir = false)
            Files.move(
                tmp.toPath(),
                target.toPath(),
                StandardCopyOption.REPLACE_EXISTING,
                StandardCopyOption.ATOMIC_MOVE,
            )
            restrictOwnerOnly(target, isDir = false)
        } catch (e: IOException) {
            // Fallback for filesystems that disallow ATOMIC_MOVE across mounts.
            if (tmp.exists()) {
                try {
                    Files.move(tmp.toPath(), target.toPath(), StandardCopyOption.REPLACE_EXISTING)
                    restrictOwnerOnly(target, isDir = false)
                    return
                } catch (_: IOException) {
                    tmp.delete()
                }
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
