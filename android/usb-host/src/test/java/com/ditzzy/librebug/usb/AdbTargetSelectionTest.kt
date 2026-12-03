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

import org.junit.Assert.*
import org.junit.Test

class AdbTargetSelectionTest {
    private val selected = UsbCandidate("/usb/1", 1, "Target", 1, 2,
        UsbInterfaceSpec(1, 0, 0x81, 2, UsbProtocol.ADB))
    private val other = selected.copy(deviceName = "/usb/2")
    private val ready = UsbUiState(devices = listOf(selected, other), selected = selected,
        phase = UsbPhase.CONNECTED, adbHandshakePhase = AdbHandshakePhase.READY)
    private val access = mapOf(selected.deviceName to AdbUsbAccess(true, "SERIAL123"),
        other.deviceName to AdbUsbAccess(true, "OTHER"))

    @Test fun defaultUsesOnlyTheExplicitReadySelectionEvenWithMultipleDevices() {
        assertNull(resolveAdbTargetError(ready, emptyMap(), null))
        assertNull(resolveAdbTargetError(ready, access, "SERIAL123"))
        for (state in listOf(UsbUiState(), ready.copy(selected = null), ready.copy(devices = listOf(other)),
                ready.copy(selected = selected.copy(attachment = 2)),
                ready.copy(selected = selected.copy(spec = selected.spec.copy(protocol = UsbProtocol.FASTBOOT))))) {
            assertEquals(AdbTargetError.NOT_READY, resolveAdbTargetError(state, access, null))
            assertEquals(AdbTargetError.NOT_READY, resolveAdbTargetError(state, access, "SERIAL123"))
        }
        for (phase in UsbPhase.entries.filter { it != UsbPhase.CONNECTED }) {
            assertEquals(AdbTargetError.NOT_READY, resolveAdbTargetError(ready.copy(phase = phase), access, "SERIAL123"))
        }
        for (phase in AdbHandshakePhase.entries.filter { it != AdbHandshakePhase.READY }) {
            assertEquals(AdbTargetError.NOT_READY,
                resolveAdbTargetError(ready.copy(adbHandshakePhase = phase), access, "SERIAL123"))
        }
    }

    @Test fun exactSerialNeverSwitchesToAnotherTargetOrFallsBackWhenMissing() {
        assertEquals(AdbTargetError.DIFFERENT_TARGET, resolveAdbTargetError(ready, access, "OTHER"))
        assertEquals(AdbTargetError.NOT_FOUND, resolveAdbTargetError(ready, access, "MISSING"))
        assertEquals(AdbTargetError.NOT_FOUND, resolveAdbTargetError(ready, access, "serial123"))
        assertEquals(AdbTargetError.NOT_FOUND, resolveAdbTargetError(ready, access, "usb:/usb/1"))
        assertEquals(AdbTargetError.SERIAL_UNAVAILABLE, resolveAdbTargetError(ready, emptyMap(), "SERIAL123"))
        for (usb in listOf(AdbUsbAccess(false, "SERIAL123"), AdbUsbAccess(true), AdbUsbAccess(true, ""),
                AdbUsbAccess(true, "SERIAL123\n"), AdbUsbAccess(true, "x".repeat(161)), AdbUsbAccess(true, "a b"))) {
            assertEquals(AdbTargetError.SERIAL_UNAVAILABLE,
                resolveAdbTargetError(ready, access + (selected.deviceName to usb), "SERIAL123"))
        }
        assertEquals(AdbTargetError.SERIAL_UNAVAILABLE, resolveAdbTargetError(ready,
            access + (selected.deviceName to AdbUsbAccess(true, "a b")), "a_b"))
        assertNull(resolveAdbTargetError(ready, emptyMap(), null))
    }

    @Test fun duplicateSerialsAreAmbiguousButMultipleInterfacesOnOneAttachmentAreNot() {
        val duplicateAccess = access + (other.deviceName to AdbUsbAccess(true, "SERIAL123"))
        assertEquals(AdbTargetError.AMBIGUOUS, resolveAdbTargetError(ready, duplicateAccess, "SERIAL123"))
        val alternate = selected.copy(spec = selected.spec.copy(number = 3, alternate = 1))
        assertNull(resolveAdbTargetError(ready.copy(devices = listOf(selected, alternate)), access, "SERIAL123"))
        val fastboot = other.copy(spec = other.spec.copy(protocol = UsbProtocol.FASTBOOT))
        assertNull(resolveAdbTargetError(ready.copy(devices = listOf(selected, fastboot)), duplicateAccess, "SERIAL123"))
    }

    @Test fun deviceListShowsOnlyVerbatimSelectableSerials() {
        for (serial in listOf("SERIAL123", "ABC-123_4.5", "0123456789abcdef")) {
            assertTrue(validAdbSerial(serial))
            assertTrue(formatAdbDevices(ready, access + (selected.deviceName to AdbUsbAccess(true, serial)), false)
                .contains("$serial\tdevice\n"))
        }
        for (serial in listOf("a b", "a_b\n", "x".repeat(161), "usb:/usb/1", "-flag")) {
            assertFalse(validAdbSerial(serial))
            val output = formatAdbDevices(ready, access + (selected.deviceName to AdbUsbAccess(true, serial)), false)
            assertTrue(output.contains("usb:/usb/1\tdevice\n"))
            assertFalse(output.contains("a_b\t"))
        }
    }
}
