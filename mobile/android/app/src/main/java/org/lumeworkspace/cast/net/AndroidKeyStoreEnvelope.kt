// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.cast.net

import android.security.keystore.KeyGenParameterSpec
import android.security.keystore.KeyProperties
import java.io.IOException
import java.security.KeyStore
import javax.crypto.Cipher
import javax.crypto.KeyGenerator
import javax.crypto.SecretKey
import javax.crypto.spec.GCMParameterSpec

/**
 * Encrypts the persisted Ed25519 private bundle at rest using an app-private AES-256-GCM
 * key stored in AndroidKeyStore (hardware-backed when available).
 * Wire layout: [1-byte version=1][12-byte GCM IV][ciphertext + 16-byte auth tag].
 */
class AndroidKeyStoreEnvelope(
    private val keyAlias: String = DEFAULT_KEY_ALIAS,
) : PrivateStorageEnvelope {

    override fun seal(plaintext: ByteArray): ByteArray {
        val cipher = Cipher.getInstance(TRANSFORMATION)
        cipher.init(Cipher.ENCRYPT_MODE, getOrCreateSecretKey())
        val iv = cipher.iv
        require(iv.size == IV_BYTES) { "Unexpected GCM IV size: ${iv.size}" }
        val ciphertext = cipher.doFinal(plaintext)
        val out = ByteArray(1 + IV_BYTES + ciphertext.size)
        out[0] = FORMAT_VERSION
        System.arraycopy(iv, 0, out, 1, IV_BYTES)
        System.arraycopy(ciphertext, 0, out, 1 + IV_BYTES, ciphertext.size)
        return out
    }

    override fun unseal(sealed: ByteArray): ByteArray {
        if (sealed.size <= 1 + IV_BYTES + TAG_BYTES || sealed[0] != FORMAT_VERSION) {
            throw IOException("Corrupt or unsupported sealed identity format")
        }
        val iv = sealed.copyOfRange(1, 1 + IV_BYTES)
        val ciphertext = sealed.copyOfRange(1 + IV_BYTES, sealed.size)
        val cipher = Cipher.getInstance(TRANSFORMATION)
        cipher.init(Cipher.DECRYPT_MODE, getOrCreateSecretKey(), GCMParameterSpec(TAG_BITS, iv))
        return cipher.doFinal(ciphertext)
    }

    private fun getOrCreateSecretKey(): SecretKey = synchronized(keystoreLock) {
        val ks = KeyStore.getInstance(KEYSTORE_PROVIDER).apply { load(null) }
        val existing = ks.getKey(keyAlias, null) as? SecretKey
        if (existing != null) return@synchronized existing

        val generator = KeyGenerator.getInstance(KeyProperties.KEY_ALGORITHM_AES, KEYSTORE_PROVIDER)
        val spec = KeyGenParameterSpec.Builder(
            keyAlias,
            KeyProperties.PURPOSE_ENCRYPT or KeyProperties.PURPOSE_DECRYPT,
        )
            .setBlockModes(KeyProperties.BLOCK_MODE_GCM)
            .setEncryptionPaddings(KeyProperties.ENCRYPTION_PADDING_NONE)
            .setKeySize(256)
            .setRandomizedEncryptionRequired(true)
            .build()
        generator.init(spec)
        return@synchronized generator.generateKey()
    }

    companion object {
        private val keystoreLock = Any()
        private const val KEYSTORE_PROVIDER = "AndroidKeyStore"
        private const val DEFAULT_KEY_ALIAS = "org.lumeworkspace.cast.identity.aes256"
        private const val TRANSFORMATION = "AES/GCM/NoPadding"
        private const val FORMAT_VERSION: Byte = 1
        private const val IV_BYTES = 12
        private const val TAG_BITS = 128
        private const val TAG_BYTES = 16
    }
}
