/*
 * Copyright (C) 2026 OhMyDitzzy & LibreBug contributors.
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of LibreBug.
 *
 * LibreBug is free software: you can redistribute it and/or modify it
 * under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * LibreBug is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with LibreBug. If not, see <https://www.gnu.org/licenses/>.
 */

package com.ditzzy.librebug.usb

import android.content.Context
import android.security.keystore.KeyGenParameterSpec
import android.security.keystore.KeyProperties
import com.ditzzy.librebug.nativebridge.NativeUsbSession
import java.io.File
import java.io.FileOutputStream
import java.nio.ByteBuffer
import java.security.GeneralSecurityException
import java.security.KeyStore
import java.util.Arrays
import javax.crypto.Cipher
import javax.crypto.KeyGenerator
import javax.crypto.SecretKey
import javax.crypto.spec.GCMParameterSpec

internal class AdbIdentityStore(
    context: Context,
    fileName: String = FILE_NAME,
    private val alias: String = KEY_ALIAS,
) {
    private val file = File(context.noBackupFilesDir, fileName)
    private val temporaryFile = File(context.noBackupFilesDir, "$fileName.tmp")

    @Throws(AdbIdentityStoreException::class)
    fun loadOrCreatePkcs8(): ByteArray = synchronized(STORE_LOCK) {
        try {
            val keyStore = KeyStore.getInstance(ANDROID_KEY_STORE).apply { load(null) }
            val hasKey = keyStore.containsAlias(alias)
            if (file.exists()) {
                if (!hasKey) throw AdbIdentityStoreException("The saved ADB identity key is unavailable")
                if (temporaryFile.exists() && !temporaryFile.delete()) {
                    throw AdbIdentityStoreException("Could not clear an incomplete identity write")
                }
                return@synchronized decrypt(file.readBounded(), keyStore)
            }
            if (hasKey || temporaryFile.exists()) {
                throw AdbIdentityStoreException("The saved ADB identity is incomplete")
            }

            val plaintext = try {
                NativeUsbSession.generateAdbIdentityPkcs8()
            } catch (error: Exception) {
                throw AdbIdentityStoreException("Could not create the ADB identity", error)
            }
            try {
                val encrypted = encrypt(plaintext, keyStore)
                try { writeNewFile(encrypted) }
                finally { wipe(encrypted) }
                plaintext
            } catch (error: Exception) {
                wipe(plaintext)
                if (error is AdbIdentityStoreException) throw error
                throw AdbIdentityStoreException("Could not save the ADB identity", error)
            }
        } catch (error: AdbIdentityStoreException) {
            throw error
        } catch (error: Exception) {
            throw AdbIdentityStoreException("Could not load the ADB identity", error)
        }
    }

    private fun decrypt(encoded: ByteArray, keyStore: KeyStore): ByteArray {
        try {
            if (encoded.size < HEADER_SIZE + GCM_TAG_SIZE || encoded.size > MAX_FILE_SIZE) {
                throw AdbIdentityStoreException("The saved ADB identity has an invalid size")
            }
            val buffer = ByteBuffer.wrap(encoded)
            val magic = ByteArray(MAGIC.size)
            buffer.get(magic)
            val version = buffer.get()
            if (!magic.contentEquals(MAGIC) || version != FORMAT_VERSION) {
                throw AdbIdentityStoreException("The saved ADB identity has an unsupported format")
            }
            val iv = ByteArray(IV_SIZE)
            buffer.get(iv)
            val ciphertext = ByteArray(buffer.remaining())
            buffer.get(ciphertext)
            try {
                val cipher = Cipher.getInstance(CIPHER)
                cipher.init(Cipher.DECRYPT_MODE, loadKey(keyStore), GCMParameterSpec(GCM_TAG_SIZE * 8, iv))
                cipher.updateAAD(aad())
                val plaintext = cipher.doFinal(ciphertext)
                if (plaintext.isEmpty() || plaintext.size > MAX_PKCS8_SIZE) {
                    wipe(plaintext)
                    throw AdbIdentityStoreException("The saved ADB identity has an invalid length")
                }
                return plaintext
            } finally {
                wipe(ciphertext)
                wipe(iv)
                wipe(magic)
            }
        } catch (error: AdbIdentityStoreException) {
            throw error
        } catch (error: GeneralSecurityException) {
            throw AdbIdentityStoreException("The saved ADB identity could not be decrypted", error)
        } finally {
            wipe(encoded)
        }
    }

    private fun encrypt(plaintext: ByteArray, keyStore: KeyStore): ByteArray {
        if (plaintext.isEmpty() || plaintext.size > MAX_PKCS8_SIZE) {
            throw AdbIdentityStoreException("Generated ADB identity has an invalid length")
        }
        try {
            val cipher = Cipher.getInstance(CIPHER)
            cipher.init(Cipher.ENCRYPT_MODE, loadOrCreateKey(keyStore))
            cipher.updateAAD(aad())
            val ciphertext = cipher.doFinal(plaintext)
            val iv = cipher.iv
            if (iv.size != IV_SIZE) {
                wipe(ciphertext)
                wipe(iv)
                throw AdbIdentityStoreException("Android Keystore returned an invalid IV")
            }
            return ByteBuffer.allocate(HEADER_SIZE + ciphertext.size)
                .put(MAGIC).put(FORMAT_VERSION).put(iv).put(ciphertext).array().also {
                    wipe(ciphertext)
                    wipe(iv)
                }
        } catch (error: AdbIdentityStoreException) {
            throw error
        } catch (error: GeneralSecurityException) {
            throw AdbIdentityStoreException("Could not encrypt the ADB identity", error)
        }
    }

    private fun loadOrCreateKey(keyStore: KeyStore): SecretKey {
        if (keyStore.containsAlias(alias)) return loadKey(keyStore)
        val generator = KeyGenerator.getInstance(KeyProperties.KEY_ALGORITHM_AES, ANDROID_KEY_STORE)
        generator.init(KeyGenParameterSpec.Builder(alias,
            KeyProperties.PURPOSE_ENCRYPT or KeyProperties.PURPOSE_DECRYPT)
            .setBlockModes(KeyProperties.BLOCK_MODE_GCM)
            .setEncryptionPaddings(KeyProperties.ENCRYPTION_PADDING_NONE)
            .setKeySize(256)
            .setRandomizedEncryptionRequired(true)
            .build())
        return generator.generateKey()
    }

    private fun loadKey(keyStore: KeyStore): SecretKey =
        keyStore.getKey(alias, null) as? SecretKey
            ?: throw AdbIdentityStoreException("The saved ADB identity key is unavailable")

    private fun writeNewFile(encoded: ByteArray) {
        file.parentFile?.let { if (!it.exists() && !it.mkdirs()) error("Cannot create identity directory") }
        if (file.exists() || temporaryFile.exists()) error("Identity file already exists")
        FileOutputStream(temporaryFile).use { stream ->
            stream.write(encoded)
            stream.fd.sync()
        }
        if (!temporaryFile.renameTo(file)) {
            temporaryFile.delete()
            error("Could not install identity file")
        }
    }

    private fun File.readBounded(): ByteArray {
        val size = length()
        if (!isFile || size < HEADER_SIZE + GCM_TAG_SIZE || size > MAX_FILE_SIZE) {
            throw AdbIdentityStoreException("The saved ADB identity has an invalid size")
        }
        return inputStream().use { stream ->
            val bytes = ByteArray(size.toInt())
            var offset = 0
            while (offset < bytes.size) {
                val count = stream.read(bytes, offset, bytes.size - offset)
                if (count < 0) break
                offset += count
            }
            if (offset != bytes.size || stream.read() != -1) {
                wipe(bytes)
                throw AdbIdentityStoreException("The saved ADB identity changed while being read")
            }
            bytes
        }
    }

    private fun aad(): ByteArray = ByteBuffer.allocate(MAGIC.size + 1).put(MAGIC).put(FORMAT_VERSION).array()

    private fun wipe(bytes: ByteArray) { Arrays.fill(bytes, 0) }

    companion object {
        private const val ANDROID_KEY_STORE = "AndroidKeyStore"
        private const val CIPHER = "AES/GCM/NoPadding"
        private const val FILE_NAME = "adb-host-identity.bin"
        private const val KEY_ALIAS = "com.ditzzy.librebug.adb.identity.wrap.v1"
        private const val FORMAT_VERSION: Byte = 1
        private const val IV_SIZE = 12
        private const val GCM_TAG_SIZE = 16
        private const val MAX_PKCS8_SIZE = 16 * 1024
        private const val HEADER_SIZE = 8 + 1 + IV_SIZE
        private const val MAX_FILE_SIZE = HEADER_SIZE + MAX_PKCS8_SIZE + GCM_TAG_SIZE
        private val MAGIC = byteArrayOf('L'.code.toByte(), 'B'.code.toByte(), 'A'.code.toByte(),
            'D'.code.toByte(), 'B'.code.toByte(), 'K'.code.toByte(), 'E'.code.toByte(), 'Y'.code.toByte())
        private val STORE_LOCK = Any()
    }
}

internal class AdbIdentityStoreException(message: String, cause: Throwable? = null) : Exception(message, cause)
