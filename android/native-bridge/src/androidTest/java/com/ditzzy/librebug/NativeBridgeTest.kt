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

package com.ditzzy.librebug.nativebridge

import android.os.ParcelFileDescriptor
import android.system.Os
import android.system.OsConstants
import org.junit.Assert.assertTrue
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Test
import java.util.Arrays

class NativeBridgeTest {
    @Test
    fun loadsPackagedLibraryAndInitializesWithoutUsbPermission() {
        repeat(100) { NativeBridge.checkRuntime() }
        assertEquals("1.0.30", NativeBridge.usbVersion())
    }

    @Test
    fun rejectsInvalidSessionsAndKeepsBorrowedDescriptorsOpen() {
        assertEquals(-2L, NativeBridge.openSession(-1, 7, 2, 0x83, 4, 1, 1))
        assertEquals(-5, NativeBridge.closeSession(Long.MAX_VALUE, 1))
        val pipe = ParcelFileDescriptor.createPipe()
        try {
            repeat(100) {
                assertTrue(NativeBridge.openSession(pipe[0].fd, 7, 2, 0x83, 4, 1, 1) < 0)
                assertTrue(Os.fcntlInt(pipe[0].fileDescriptor, OsConstants.F_GETFD, 0) >= 0)
            }
        } finally {
            pipe.forEach { it.close() }
        }
    }

    @Test
    fun generatesPkcs8IdentityAndRejectsStaleHandshakeGeneration() {
        val identity = NativeBridge.generateAdbIdentityPkcs8()
        try {
            assertFalse(identity.isEmpty())
            assertEquals(-5, NativeBridge.startAdbHandshake(Long.MAX_VALUE, 1, identity))
            assertEquals("failure_details=unavailable",
                NativeBridge.adbHandshakeFailureDetails(Long.MAX_VALUE, 1))
        } finally {
            Arrays.fill(identity, 0)
        }
    }
    @Test fun rejectsStaleShellSessionsAndDecodesBoundedFailureStatus() {
        assertEquals(-5, NativeBridge.startAdbShell(Long.MAX_VALUE, 1, "id".toByteArray()))
        assertEquals(-5, NativeBridge.startAdbShell(Long.MAX_VALUE, 1, byteArrayOf()))
        assertEquals(-5, NativeBridge.cancelAdbOperation(Long.MAX_VALUE, 1))
        val snapshot = NativeUsbSession.adbOperationSnapshot(Long.MAX_VALUE, 1)
        assertEquals(NativeUsbSession.OPERATION_FAILED, snapshot.status)
        assertFalse(snapshot.exitCodeKnown)
        assertTrue(snapshot.stdout.isEmpty())
        assertTrue(snapshot.stderr.isEmpty())
    }

    @Test fun fastbootGetvarValidatesBoundsAndRejectsStaleSessions() {
        assertEquals(-2, NativeBridge.startFastbootGetvar(Long.MAX_VALUE, 1, byteArrayOf()))
        assertEquals(-2, NativeBridge.startFastbootGetvar(Long.MAX_VALUE, 1, ByteArray(58)))
        assertEquals(-5, NativeBridge.startFastbootGetvar(Long.MAX_VALUE, 1, "product".toByteArray()))
    }

    @Test fun fastbootRebootRejectsUnknownTargetsAndStaleSessions() {
        assertEquals(-2, NativeBridge.startFastbootReboot(Long.MAX_VALUE, 1, -1))
        assertEquals(-2, NativeBridge.startFastbootReboot(Long.MAX_VALUE, 1, FastbootRebootTarget.values().size))
        for (target in FastbootRebootTarget.values()) {
            assertEquals(-5, NativeUsbSession.startFastbootReboot(Long.MAX_VALUE, 1, target))
        }
    }

    @Test fun fastbootDownloadValidatesFileDescriptorAndRejectsStaleSessions() {
        assertEquals(-2, NativeBridge.startFastbootDownload(Long.MAX_VALUE, 1, -1))
        val pipe = ParcelFileDescriptor.createPipe()
        try {
            assertEquals(-5, NativeBridge.startFastbootDownload(Long.MAX_VALUE, 1, pipe[0].fd))
        } finally {
            pipe.forEach { it.close() }
        }
    }

    @Test fun fastbootFlashValidatesPartitionAndSlotAndPreservesBorrowedDescriptor() {
        assertEquals(-2, NativeBridge.startFastbootFlash(Long.MAX_VALUE, 1, -1, "boot",
            FastbootSlotPolicy.CURRENT.ordinal))
        assertEquals(-2, NativeBridge.startFastbootFlash(Long.MAX_VALUE, 1, 0, "bad/partition",
            FastbootSlotPolicy.CURRENT.ordinal))
        assertEquals(-2, NativeBridge.startFastbootFlash(Long.MAX_VALUE, 1, 0, "boot",
            FastbootSlotPolicy.values().size))
        val pipe = ParcelFileDescriptor.createPipe()
        try {
            val borrowed = pipe[0].fd
            assertEquals(-5, NativeBridge.startFastbootFlash(Long.MAX_VALUE, 1, borrowed, "boot",
                FastbootSlotPolicy.CURRENT.ordinal))
            assertTrue(Os.fcntlInt(pipe[0].fileDescriptor, OsConstants.F_GETFD, 0) >= 0)
            assertEquals(-5, NativeBridge.confirmFastbootFlash(Long.MAX_VALUE, 1, true))
        } finally { pipe.forEach { it.close() } }
    }

    @Test fun fastbootEraseValidatesInputsBeforeLookingUpTheSession() {
        for (partition in listOf("", "bad/partition", "boot;reboot", "x".repeat(58))) {
            assertEquals(-2, NativeBridge.startFastbootErase(Long.MAX_VALUE, 1, partition,
                FastbootSlotPolicy.CURRENT.ordinal))
        }
        for (policy in listOf(-1, FastbootSlotPolicy.values().size)) {
            assertEquals(-2, NativeBridge.startFastbootErase(Long.MAX_VALUE, 1, "userdata", policy))
        }
        assertEquals(-5, NativeUsbSession.startFastbootErase(Long.MAX_VALUE, 1, "userdata", FastbootSlotPolicy.CURRENT))
        assertEquals(-5, NativeUsbSession.startFastbootErase(Long.MAX_VALUE, 1, "boot", FastbootSlotPolicy.ALL,
            FastbootTimeouts(flashSeconds = 1800, totalSeconds = 14400)))
    }

    @Test fun fastbootTimeoutValidationRunsAtTheJniBoundary() {
        val pipe = ParcelFileDescriptor.createPipe()
        try {
            for (invalid in listOf(
                FastbootTimeouts(dataSeconds = 0),
                FastbootTimeouts(dataSeconds = -1),
                FastbootTimeouts(dataSeconds = 3601),
                FastbootTimeouts(flashSeconds = 7201, totalSeconds = 14400),
                FastbootTimeouts(totalSeconds = 86401),
                FastbootTimeouts(flashSeconds = 1800, totalSeconds = 900),
            )) {
                assertFalse(invalid.isValid())
                assertEquals(-2, NativeBridge.startFastbootDownload(Long.MAX_VALUE, 1, pipe[0].fd, invalid))
                assertEquals(-2, NativeBridge.startFastbootErase(Long.MAX_VALUE, 1, "userdata",
                    FastbootSlotPolicy.CURRENT.ordinal, invalid))
                assertEquals(-2, NativeBridge.startFastbootFlash(Long.MAX_VALUE, 1, pipe[0].fd, "boot",
                    FastbootSlotPolicy.CURRENT.ordinal, invalid))
            }
            val custom = FastbootTimeouts(300, 1800, 14400)
            assertEquals(-5, NativeBridge.startFastbootDownload(Long.MAX_VALUE, 1, pipe[0].fd, custom))
            assertEquals(-5, NativeBridge.startFastbootFlash(Long.MAX_VALUE, 1, pipe[0].fd, "boot",
                FastbootSlotPolicy.CURRENT.ordinal, custom))
            assertTrue(Os.fcntlInt(pipe[0].fileDescriptor, OsConstants.F_GETFD, 0) >= 0)
        } finally { pipe.forEach { it.close() } }
    }

    @Test fun shellInputAndResizeValidateBoundsAndRejectStaleSessions() {
        assertEquals(-2, NativeBridge.writeAdbShellInput(Long.MAX_VALUE, 1, byteArrayOf()))
        assertEquals(-2, NativeBridge.writeAdbShellInput(Long.MAX_VALUE, 1, ByteArray(4097)))
        assertEquals(-5, NativeBridge.writeAdbShellInput(Long.MAX_VALUE, 1, byteArrayOf(3)))
        assertEquals(-5, NativeBridge.writeAdbShellInput(Long.MAX_VALUE, 1, byteArrayOf(4)))
        assertEquals(-5, NativeBridge.resizeAdbShell(Long.MAX_VALUE, 1, 24, 80))
        assertEquals(-2, NativeBridge.resizeAdbShell(Long.MAX_VALUE, 1, 0, 80))
        assertEquals(-2, NativeBridge.resizeAdbShell(Long.MAX_VALUE, 1, 24, 513))
    }

    @Test fun rejectsInvalidRebootTargetsAndStaleSessions() {
        assertEquals(-2, NativeBridge.startAdbReboot(Long.MAX_VALUE, 1, -1))
        assertEquals(-2, NativeBridge.startAdbReboot(Long.MAX_VALUE, 1, 3))
        for (target in AdbRebootTarget.values()) {
            assertEquals(-5, NativeUsbSession.startAdbReboot(Long.MAX_VALUE, 1, target))
        }
        val snapshot = NativeUsbSession.adbOperationSnapshot(Long.MAX_VALUE, 1)
        assertEquals(AdbRebootDelivery.NOT_STARTED, snapshot.rebootDelivery)
        assertEquals(AdbRebootObservation.NONE, snapshot.rebootObservation)
    }

    @Test fun rejectsInvalidSyncArgumentsAndPreservesBorrowedFdOnStaleSession() {
        val pipe = ParcelFileDescriptor.createPipe()
        try {
            val fd = pipe[0].fd
            assertEquals(-2, NativeBridge.startAdbSync(Long.MAX_VALUE, 1, 0, fd, "/sdcard/x"))
            assertEquals(-2, NativeBridge.startAdbSync(Long.MAX_VALUE, 1, 2, -1, "/sdcard/x"))
            assertEquals(-2, NativeBridge.startAdbSync(Long.MAX_VALUE, 1, 2, fd, "\uD800"))
            assertEquals(-2, NativeBridge.startAdbSync(Long.MAX_VALUE, 1, 2, fd, "x".repeat(1019)))
            for (kind in listOf(2, 3)) {
                assertEquals(-5, NativeBridge.startAdbSync(Long.MAX_VALUE, 1, kind, fd, "/sdcard/x"))
                ParcelFileDescriptor.dup(pipe[0].fileDescriptor).close()
            }
            val snapshot = NativeUsbSession.adbOperationSnapshot(Long.MAX_VALUE, 1)
            assertEquals(0L, snapshot.transferBytes)
            assertEquals(0L, snapshot.transferLength)
            assertFalse(snapshot.transferLengthKnown)
        } finally { pipe.forEach { it.close() } }
    }

}
