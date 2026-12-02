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

import androidx.test.platform.app.InstrumentationRegistry
import java.io.File
import java.security.KeyStore
import java.util.Arrays
import java.util.UUID
import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertThrows
import org.junit.Assert.assertTrue
import org.junit.Test

class AdbIdentityStoreTest {
    @Test
    fun savesEncryptedIdentityAndReusesItAcrossStoreInstances() {
        val context = InstrumentationRegistry.getInstrumentation().targetContext
        val fileName = "identity-test-${UUID.randomUUID()}.bin"
        val alias = "com.ditzzy.librebug.test.${UUID.randomUUID()}"
        val file = File(context.noBackupFilesDir, fileName)
        val temporary = File(context.noBackupFilesDir, "$fileName.tmp")
        try {
            val first = AdbIdentityStore(context, fileName, alias).loadOrCreatePkcs8()
            try {
                assertTrue(first.isNotEmpty())
                assertTrue(file.isFile)
                val encrypted = file.readBytes()
                assertFalse(first.contentEquals(encrypted))
                val second = AdbIdentityStore(context, fileName, alias).loadOrCreatePkcs8()
                try { assertArrayEquals(first, second) }
                finally { Arrays.fill(second, 0) }
            } finally {
                Arrays.fill(first, 0)
            }
        } finally {
            file.delete()
            temporary.delete()
            KeyStore.getInstance("AndroidKeyStore").apply { load(null); deleteEntry(alias) }
        }
    }

    @Test
    fun corruptedIdentityFailsWithoutReplacingIt() {
        val context = InstrumentationRegistry.getInstrumentation().targetContext
        val fileName = "identity-test-${UUID.randomUUID()}.bin"
        val alias = "com.ditzzy.librebug.test.${UUID.randomUUID()}"
        val file = File(context.noBackupFilesDir, fileName)
        val temporary = File(context.noBackupFilesDir, "$fileName.tmp")
        try {
            val original = AdbIdentityStore(context, fileName, alias).loadOrCreatePkcs8()
            Arrays.fill(original, 0)
            val bytes = file.readBytes()
            bytes[bytes.lastIndex] = (bytes.last().toInt() xor 1).toByte()
            file.writeBytes(bytes)
            assertThrows(AdbIdentityStoreException::class.java) {
                AdbIdentityStore(context, fileName, alias).loadOrCreatePkcs8()
            }
            assertTrue(file.isFile)
            assertFalse(file.readBytes().isEmpty())
        } finally {
            file.delete()
            temporary.delete()
            KeyStore.getInstance("AndroidKeyStore").apply { load(null); deleteEntry(alias) }
        }
    }
}
