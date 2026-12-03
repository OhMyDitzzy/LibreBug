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

class AdbDeviceListTest {
    private val candidate = UsbCandidate("/dev/bus/usb/001/002", 1, "Test Phone", 0x18d1, 0x4ee7,
        UsbInterfaceSpec(1, 0, 0x81, 2, UsbProtocol.ADB))
    private val allowed = mapOf(candidate.deviceName to AdbUsbAccess(true, "SERIAL123"))

    @Test fun listingDoesNotInventAuthenticationForDetectedDevicesOrFastboot() {
        val fastboot = candidate.copy(deviceName = "/fastboot", spec = candidate.spec.copy(protocol = UsbProtocol.FASTBOOT))
        assertEquals("List of devices attached\n\n", formatAdbDevices(UsbUiState(), emptyMap(), false))
        assertEquals("List of devices attached\n\n", formatAdbDevices(UsbUiState(devices = listOf(fastboot)), emptyMap(), true))
        val state = UsbUiState(devices = listOf(candidate))
        val denied = formatAdbDevices(state, mapOf(candidate.deviceName to AdbUsbAccess(false, "PRIVATE")), false)
        assertTrue(denied.contains("usb:${candidate.deviceName}\tno permissions\n"))
        assertFalse(denied.contains("PRIVATE"))
        val detected = formatAdbDevices(state, allowed, false)
        assertTrue(detected.contains("SERIAL123\tdetected\n"))
        assertTrue(detected.contains("Devices > Connect"))
        assertFalse(detected.contains("\tdevice\n"))
    }

    @Test fun deviceStatusRequiresASelectedConnectedAuthenticatedInterface() {
        val state = UsbUiState(devices = listOf(candidate), selected = candidate, phase = UsbPhase.CONNECTED)
        for ((handshake, status) in listOf(
                AdbHandshakePhase.NOT_STARTED to "connecting", AdbHandshakePhase.HANDSHAKING to "connecting",
                AdbHandshakePhase.AWAITING_AUTHORIZATION to "unauthorized", AdbHandshakePhase.READY to "device",
                AdbHandshakePhase.FAILED to "offline", AdbHandshakePhase.CANCELLED to "offline")) {
            assertTrue(formatAdbDevices(state.copy(adbHandshakePhase = handshake), allowed, false)
                .contains("SERIAL123\t$status\n"))
        }
        for ((phase, status) in listOf(UsbPhase.IDLE to "detected", UsbPhase.PERMISSION to "permission pending",
                UsbPhase.OPENING to "connecting", UsbPhase.CLOSING to "closing", UsbPhase.ERROR to "offline")) {
            assertTrue(formatAdbDevices(state.copy(phase = phase, adbHandshakePhase = AdbHandshakePhase.READY), allowed, false)
                .contains("SERIAL123\t$status\n"))
        }
        val other = candidate.copy(deviceName = "/other")
        val output = formatAdbDevices(state.copy(devices = listOf(candidate, other), adbHandshakePhase = AdbHandshakePhase.READY),
            allowed + (other.deviceName to AdbUsbAccess(true)), false)
        assertTrue(output.contains("SERIAL123\tdevice\n"))
        assertTrue(output.contains("usb:/other\tdetected\n"))
    }

    @Test fun longListingDeduplicatesInterfacesAndKeepsUsbMetadataDistinctFromAdbProperties() {
        val otherInterface = candidate.copy(spec = candidate.spec.copy(number = 9, alternate = 1))
        val state = UsbUiState(devices = listOf(candidate, otherInterface), selected = otherInterface,
            phase = UsbPhase.CONNECTED, adbHandshakePhase = AdbHandshakePhase.READY)
        val output = formatAdbDevices(state, allowed, true)
        assertEquals(1, output.lineSequence().count { it.startsWith("SERIAL123\t") })
        assertTrue(output.contains("usb:${candidate.deviceName} vid:18d1 pid:4ee7 interface:9 alt:1 usb_product:Test_Phone"))
        assertFalse(output.contains(" model:"))
        assertFalse(output.contains(" transport_id:"))
        val short = formatAdbDevices(state, allowed, false)
        assertFalse(short.contains("interface:"))
        val replaced = state.copy(selected = otherInterface.copy(attachment = 2))
        assertTrue(formatAdbDevices(replaced, allowed, false).contains("SERIAL123\tdetected\n"))
    }

    @Test fun untrustedUsbStringsCannotInjectRowsAndOutputIsBounded() {
        val hostile = candidate.copy(label = "Fake\nSERIAL\tdevice\u001b[31m" + "x".repeat(300))
        val state = UsbUiState(devices = listOf(hostile))
        val output = formatAdbDevices(state, mapOf(hostile.deviceName to AdbUsbAccess(true, "a\nb\tc\u001b")), true)
        assertTrue(output.contains("usb:${candidate.deviceName}\tdetected"))
        assertFalse(output.contains("a_b_c_"))
        assertFalse(output.contains('\u001b'))
        assertFalse(output.contains("\nSERIAL\tdevice"))
        assertFalse(output.contains("x".repeat(161)))
        val many = (1..100).map { candidate.copy(deviceName = "/usb/$it") }
        val full = formatAdbDevices(UsbUiState(devices = many), emptyMap(), true)
        assertEquals(64, full.lineSequence().count { it.startsWith("usb:/usb/") })
        assertTrue(full.contains("limited to 64"))
        assertTrue(full.length < 32768)
    }
}
