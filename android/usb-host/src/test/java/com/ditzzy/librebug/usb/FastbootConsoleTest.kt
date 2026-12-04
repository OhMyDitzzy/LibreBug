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

import com.ditzzy.librebug.nativebridge.AdbOperationKind
import com.ditzzy.librebug.nativebridge.FastbootCommandDelivery
import com.ditzzy.librebug.nativebridge.FastbootRebootTarget
import com.ditzzy.librebug.nativebridge.FastbootSlotPolicy
import com.ditzzy.librebug.nativebridge.FastbootTimeouts
import org.junit.Assert.*
import org.junit.Test

class FastbootConsoleTest {
    private val selected = UsbCandidate("/usb/1", 1, "Bootloader", 1, 2,
        UsbInterfaceSpec(1, 0, 0x81, 2, UsbProtocol.FASTBOOT))
    private val other = selected.copy(deviceName = "/usb/2")
    private val adb = selected.copy(deviceName = "/adb", spec = selected.spec.copy(protocol = UsbProtocol.ADB))
    private val ready = UsbUiState(devices = listOf(selected, other, adb), selected = selected,
        phase = UsbPhase.CONNECTED)
    private val access = mapOf(selected.deviceName to AdbUsbAccess(true, "SERIAL"),
        other.deviceName to AdbUsbAccess(true, "OTHER"), adb.deviceName to AdbUsbAccess(true, "SERIAL"))
    private fun target(state: UsbUiState = ready, serial: String? = null,
                       permissions: Map<String, AdbUsbAccess> = access) =
        resolveUsbTargetError(state, permissions, serial, UsbProtocol.FASTBOOT)

    @Test fun localCommandsAndGetvarSelectorsParseWithoutAnAdbFallback() {
        assertEquals(ConsoleInput.FastbootDevices(), parseConsoleInput("fastboot devices"))
        assertEquals(ConsoleInput.FastbootDevices(true), parseConsoleInput("  fastboot\tdevices -l  "))
        assertEquals(ConsoleInput.FastbootHelp, parseConsoleInput("fastboot --help"))
        assertEquals(ConsoleInput.FastbootHelp, parseConsoleInput("fastboot help"))
        assertEquals(ConsoleInput.Version, parseConsoleInput("fastboot --version"))
        assertEquals(ConsoleInput.Version, parseConsoleInput("fastboot version"))
        for (input in listOf("fastboot devices", "fastboot help", "fastboot version")) {
            assertTrue(parseConsoleInput(input)!!.isLocal)
        }
        assertEquals(ConsoleInput.FastbootGetvar("all"), parseConsoleInput("fastboot getvar all"))
        assertEquals(ConsoleInput.FastbootGetvar("partition-size:boot_a", "SERIAL"),
            parseConsoleInput(" fastboot -s 'SERIAL' getvar partition-size:boot_a "))
        assertFalse(parseConsoleInput("fastboot getvar product")!!.isLocal)
        assertEquals(ConsoleInput.FastbootReboot(null), parseConsoleInput("fastboot reboot"))
        assertEquals(ConsoleInput.FastbootReboot("bootloader", "SERIAL"),
            parseConsoleInput("fastboot -s SERIAL reboot bootloader"))
        assertEquals(ConsoleInput.FastbootReboot("fastboot"), parseConsoleInput("fastboot reboot fastboot"))
        assertEquals(ConsoleInput.FastbootReboot("bootloader"), parseConsoleInput("fastboot reboot-bootloader"))
        assertEquals(ConsoleInput.FastbootReboot("bootloader", "SERIAL"),
            parseConsoleInput("fastboot -s SERIAL reboot-bootloader"))
        assertEquals(ConsoleInput.FastbootDownload(), parseConsoleInput("fastboot download @file"))
        assertEquals(ConsoleInput.FastbootDownload("SERIAL"), parseConsoleInput("fastboot -s SERIAL download @file"))
        assertEquals(ConsoleInput.FastbootFlash("boot", FastbootSlotPolicy.CURRENT),
            parseConsoleInput("fastboot flash boot @file"))
        assertEquals(ConsoleInput.FastbootFlash("system", FastbootSlotPolicy.ALL, "SERIAL"),
            parseConsoleInput("fastboot --slot all -s SERIAL flash system @file"))
        assertNull(parseConsoleInput("fastboot --slot all flash boot_a @file"))
        assertEquals(ConsoleInput.FastbootFlash("boot_a", FastbootSlotPolicy.CURRENT),
            parseConsoleInput("fastboot --slot current flash boot_a @file"))
    }

    @Test fun transferTimeoutsRemainBoundToTheParsedCommand() {
        assertEquals(ConsoleInput.FastbootFlash("vendor_boot", FastbootSlotPolicy.ALL, "SERIAL",
            FastbootTimeouts(300, 1800, 14400)), parseConsoleInput(
            "fastboot --data-timeout 300 -s SERIAL --flash-timeout 1800 --slot all --total-timeout 14400 flash vendor_boot @file"))
        assertEquals(ConsoleInput.FastbootDownload("SERIAL", FastbootTimeouts(dataSeconds = 300)),
            parseConsoleInput("fastboot --data-timeout 300 -s SERIAL download @file"))
        assertEquals(ConsoleInput.FastbootFlash("boot", FastbootSlotPolicy.CURRENT),
            parseConsoleInput("fastboot flash boot @file"))
        assertEquals(ConsoleInput.FastbootFlash("boot", FastbootSlotPolicy.CURRENT, timeouts = FastbootTimeouts(3600, 7200, 86400)),
            parseConsoleInput("fastboot --data-timeout 3600 --flash-timeout 7200 --total-timeout 86400 flash boot @file"))
        for (input in listOf(
            "fastboot --data-timeout 0 flash boot @file",
            "fastboot --data-timeout -1 flash boot @file",
            "fastboot --data-timeout 1.5 flash boot @file",
            "fastboot --data-timeout +300 flash boot @file",
            "fastboot --data-timeout 3601 flash boot @file",
            "fastboot --flash-timeout 7201 flash boot @file",
            "fastboot --total-timeout 86401 flash boot @file",
            "fastboot --data-timeout 2147483648 flash boot @file",
            "fastboot --flash-timeout 1000 --total-timeout 999 flash boot @file",
            "fastboot --data-timeout 1000 --total-timeout 999 flash boot @file",
            "fastboot --data-timeout 120 --data-timeout 300 flash boot @file",
            "fastboot --data-timeout flash boot @file",
            "fastboot --data-timeout 300",
            "fastboot --data-timeout 300 getvar product",
            "fastboot --flash-timeout 900 download @file",
            "fastboot --total-timeout 7200 reboot",
            "fastboot --data-timeout 300 help",
            "adb --data-timeout 300 shell id",
        )) assertNull(input, parseConsoleInput(input))
    }

    @Test fun eraseUsesTheSelectedTargetAndPartitionPlanWithoutAnAttachment() {
        assertEquals(ConsoleInput.FastbootErase("userdata", FastbootSlotPolicy.CURRENT),
            parseConsoleInput("fastboot erase userdata"))
        assertEquals(ConsoleInput.FastbootErase("boot_a", FastbootSlotPolicy.CURRENT, "SERIAL"),
            parseConsoleInput("fastboot -s SERIAL --slot current erase boot_a"))
        assertEquals(ConsoleInput.FastbootErase("boot", FastbootSlotPolicy.ALL, "SERIAL",
            FastbootTimeouts(flashSeconds = 1800, totalSeconds = 14400)),
            parseConsoleInput("fastboot --flash-timeout 1800 --slot all -s SERIAL --total-timeout 14400 erase boot"))
        for (input in listOf("fastboot erase", "fastboot erase userdata @file", "fastboot -w",
            "fastboot --slot all erase boot_a", "fastboot --slot all erase boot_b",
            "fastboot --slot a erase boot", "fastboot erase ../userdata", "fastboot erase -a",
            "fastboot erase 'user data'", "fastboot erase userdata;reboot", "fastboot erase userdata\n",
            "fastboot erase userdata --slot all", "fastboot --data-timeout 300 erase userdata",
            "fastboot --flash-timeout 0 erase userdata", "fastboot --flash-timeout 7201 erase userdata",
            "fastboot --flash-timeout 1800 --total-timeout 1799 erase userdata",
            "fastboot --total-timeout 86401 erase userdata", "fastboot --flash-timeout 900 --flash-timeout 900 erase userdata",
            "adb erase userdata", "adb --slot all erase boot")) assertNull(input, parseConsoleInput(input))
        assertNotNull(parseConsoleInput("fastboot erase " + "x".repeat(57)))
        assertNull(parseConsoleInput("fastboot erase " + "x".repeat(58)))
    }

    @Test fun eraseLifecycleKeepsSlotDeliveryAndRejectsStaleUpdates() {
        val adbLifecycle = UsbSessionLifecycle().apply { devices(listOf(adb)) }
        val adbRequest = adbLifecycle.begin(adb)!!
        adbLifecycle.launch(adbRequest.generation)
        adbLifecycle.opened(adbRequest.generation)
        assertNull(adbLifecycle.beginAdbOperation(adbRequest.generation, "fastboot erase userdata",
            AdbOperationKind.FASTBOOT_ERASE))

        val lifecycle = UsbSessionLifecycle().apply { devices(listOf(selected)) }
        val request = lifecycle.begin(selected)!!
        lifecycle.launch(request.generation)
        lifecycle.opened(request.generation)
        val id = lifecycle.beginAdbOperation(request.generation, "fastboot --slot all erase boot",
            AdbOperationKind.FASTBOOT_ERASE, remotePath = "boot")!!
        lifecycle.updateAdbOperation(request.generation, id, "plan", "", false, false, 0, false,
            AdbOperationPhase.RUNNING, fastbootFlashAwaitingConfirmation = true)
        assertTrue(lifecycle.state.value.adbOperation!!.fastbootFlashAwaitingConfirmation)
        assertNull(lifecycle.state.value.adbOperation!!.transferName)
        for (delivery in listOf(FastbootCommandDelivery.OKAY_RECEIVED, FastbootCommandDelivery.NOT_STARTED,
            FastbootCommandDelivery.SENT)) {
            lifecycle.updateAdbOperation(request.generation, id, "results", "", false, false, 0, false,
                AdbOperationPhase.RUNNING, fastbootCommandDelivery = delivery)
            assertEquals(delivery, lifecycle.state.value.adbOperation!!.fastbootCommandDelivery)
        }
        assertFalse(lifecycle.state.value.adbOperation!!.fastbootFlashAwaitingConfirmation)
        assertNull(lifecycle.beginAdbOperation(request.generation, "fastboot erase cache", AdbOperationKind.FASTBOOT_ERASE))
        lifecycle.disconnect("detached", detached = true)
        val detached = lifecycle.state.value
        lifecycle.updateAdbOperation(request.generation, id, "OKAY stale", "", false, false, 0, false,
            AdbOperationPhase.COMPLETE, fastbootCommandDelivery = FastbootCommandDelivery.OKAY_RECEIVED)
        assertEquals(detached, lifecycle.state.value)
    }

    @Test fun unsupportedOrMalformedCommandsCannotSendArbitraryFastbootWrites() {
        for (input in listOf("fastboot", "fastboot getvar", "fastboot getvar product extra", "fastboot getvar 'a b'",
                "fastboot getvar product;reboot", "fastboot getvar product | cat", "fastboot getvar x\n",
                "fastboot -s SERIAL devices", "fastboot -s SERIAL help", "fastboot -s SERIAL version",
                "fastboot -s SERIAL -s OTHER getvar product", "fastboot -sSERIAL getvar product",
                "fastboot -s 'usb:/usb/1' getvar product", "fastboot -d getvar product", "fastboot devices --long",
                "fastboot getvar -a", "fastboot getvar é", "fastboot getvar x\u0000", "fastboot getvar 'bad\u001b'",
                "fastboot flash boot @file extra", "fastboot --slot all getvar current-slot",
                "fastboot --slot all --slot current flash boot @file", "fastboot --slot slot-c flash boot @file",
                "fastboot flash boot image.img", "fastboot erase userdata extra",
                "fastboot reboot recovery", "fastboot reboot bootloader extra", "fastboot reboot-fastboot",
                "fastboot download", "fastboot download image.img", "fastboot download @file extra",
                "fastboot oem unlock", "fastboot shell id")) {
            assertNull(input, parseConsoleInput(input))
        }
        assertNotNull(parseConsoleInput("fastboot getvar " + "x".repeat(57)))
        assertNull(parseConsoleInput("fastboot getvar " + "x".repeat(58)))
        assertNull(parseConsoleInput("fastboot -s '${"x".repeat(161)}' getvar product"))
    }

    @Test fun targetRequiresAnExplicitConnectedFastbootSession() {
        assertNull(target())
        assertNull(target(serial = "SERIAL"))
        assertNull(target(permissions = emptyMap()))
        for (state in listOf(ready.copy(selected = null), ready.copy(selected = adb),
                ready.copy(selected = selected.copy(attachment = 2)), ready.copy(devices = listOf(other)))) {
            assertEquals(AdbTargetError.NOT_READY, target(state))
        }
        for (phase in UsbPhase.entries.filter { it != UsbPhase.CONNECTED }) {
            assertEquals(AdbTargetError.NOT_READY, target(ready.copy(phase = phase)))
        }
        for (phase in AdbHandshakePhase.entries) {
            assertNull(target(ready.copy(adbHandshakePhase = phase)))
        }
        assertEquals(AdbTargetError.NOT_READY, resolveAdbTargetError(ready, access, "SERIAL"))
    }

    @Test fun serialIsExactUniqueAndCannotSwitchToAnotherDevice() {
        assertEquals(AdbTargetError.DIFFERENT_TARGET, target(serial = "OTHER"))
        assertEquals(AdbTargetError.NOT_FOUND, target(serial = "serial"))
        assertEquals(AdbTargetError.NOT_FOUND, target(serial = "MISSING"))
        assertEquals(AdbTargetError.SERIAL_UNAVAILABLE, target(serial = "SERIAL", permissions = emptyMap()))
        for (value in listOf(AdbUsbAccess(false, "SERIAL"), AdbUsbAccess(true, "a b"), AdbUsbAccess(true))) {
            assertEquals(AdbTargetError.SERIAL_UNAVAILABLE, target(serial = "SERIAL",
                permissions = access + (selected.deviceName to value)))
        }
        assertEquals(AdbTargetError.AMBIGUOUS, target(serial = "SERIAL",
            permissions = access + (other.deviceName to AdbUsbAccess(true, "SERIAL"))))
        val alternate = selected.copy(spec = selected.spec.copy(number = 3, alternate = 1))
        assertNull(target(ready.copy(devices = listOf(selected, alternate, adb)), "SERIAL"))
    }

    @Test fun listingFiltersAdbDeduplicatesAttachmentsAndNeverClaimsTheyAreConnected() {
        val alternate = selected.copy(spec = selected.spec.copy(alternate = 1))
        val output = formatAdbDevices(ready.copy(devices = listOf(adb, alternate, selected, other)), access, false, UsbProtocol.FASTBOOT)
        assertTrue(output.startsWith("List of Fastboot devices attached\n"))
        assertTrue(output.contains("SERIAL\tfastboot\n"))
        assertTrue(output.contains("OTHER\tdetected\n"))
        assertEquals(1, output.lines().count { it.startsWith("SERIAL\t") })
        assertFalse(output.contains("/adb"))
        assertTrue(formatAdbDevices(ready, emptyMap(), true, UsbProtocol.FASTBOOT)
            .contains("usb:/usb/1\tno permissions usb:/usb/1"))
        val empty = formatAdbDevices(ready.copy(devices = listOf(adb)), access, false, UsbProtocol.FASTBOOT)
        assertEquals("List of Fastboot devices attached\n\n", empty)
    }

    @Test fun lifecycleSerializesQueriesAndRejectsStaleSnapshotsAfterDetach() {
        val lifecycle = UsbSessionLifecycle().apply { devices(listOf(selected)) }
        assertNull(lifecycle.beginAdbOperation(1, "fastboot getvar product", AdbOperationKind.FASTBOOT_GETVAR))
        val request = lifecycle.begin(selected)!!
        lifecycle.launch(request.generation)
        lifecycle.opened(request.generation)
        assertNull(lifecycle.beginAdbOperation(request.generation, "adb shell id"))
        val id = lifecycle.beginAdbOperation(request.generation, "fastboot getvar product", AdbOperationKind.FASTBOOT_GETVAR)!!
        assertNull(lifecycle.beginAdbOperation(request.generation, "fastboot getvar all", AdbOperationKind.FASTBOOT_GETVAR))
        assertFalse(lifecycle.recordLocalCommand("fastboot devices", "local"))
        assertFalse(canSendShellInput(lifecycle.state.value, id))
        lifecycle.updateAdbOperation(request.generation, id, "OKAY product\n", "", false, false, 0, false,
            AdbOperationPhase.COMPLETE)
        assertTrue(lifecycle.recordLocalCommand("fastboot help", FASTBOOT_CONSOLE_HELP))
        val next = lifecycle.beginAdbOperation(request.generation, "fastboot getvar all", AdbOperationKind.FASTBOOT_GETVAR)!!
        lifecycle.updateAdbOperation(request.generation, id, "stale", "", false, false, 0, false,
            AdbOperationPhase.COMPLETE)
        assertEquals(next, lifecycle.state.value.adbOperation!!.operationId)
        lifecycle.disconnect("detached", detached = true)
        val detached = lifecycle.state.value
        lifecycle.updateAdbOperation(request.generation, next, "OKAY stale", "", false, false, 0, false,
            AdbOperationPhase.COMPLETE)
        assertEquals(detached, lifecycle.state.value)
        assertNull(lifecycle.beginAdbOperation(request.generation, "fastboot getvar all", AdbOperationKind.FASTBOOT_GETVAR))
    }

    @Test fun fastbootRebootDisconnectIsCompleteOnlyAfterOkay() {
        for ((delivery, expected) in listOf(
            FastbootCommandDelivery.MAY_HAVE_BEEN_SENT to AdbOperationPhase.FAILED,
            FastbootCommandDelivery.SENT to AdbOperationPhase.FAILED,
            FastbootCommandDelivery.OKAY_RECEIVED to AdbOperationPhase.COMPLETE,
        )) {
            val lifecycle = UsbSessionLifecycle().apply { devices(listOf(selected)) }
            val request = lifecycle.begin(selected)!!
            lifecycle.launch(request.generation)
            lifecycle.opened(request.generation)
            val id = lifecycle.beginAdbOperation(request.generation, "fastboot reboot bootloader",
                AdbOperationKind.FASTBOOT_REBOOT)!!
            assertNull(lifecycle.beginAdbOperation(request.generation, "fastboot getvar product",
                AdbOperationKind.FASTBOOT_GETVAR))
            lifecycle.updateAdbOperation(request.generation, id, "[*] Sending reboot-bootloader...", "",
                false, false, 0, false, AdbOperationPhase.RUNNING,
                fastbootRebootTarget = FastbootRebootTarget.BOOTLOADER,
                fastbootCommandDelivery = delivery)
            lifecycle.disconnect("reboot result", detached = true)
            assertEquals(AdbOperationPhase.CANCELLING, lifecycle.state.value.adbOperation!!.phase)
            lifecycle.serviceDestroyed(request.generation, "closed")
            val result = lifecycle.state.value.adbOperation!!
            assertEquals(expected, result.phase)
            assertEquals(delivery, result.fastbootCommandDelivery)
            assertEquals(FastbootRebootTarget.BOOTLOADER, result.fastbootRebootTarget)
            lifecycle.updateAdbOperation(request.generation, id, "stale", "", false, false, 0, false,
                AdbOperationPhase.COMPLETE, fastbootCommandDelivery = FastbootCommandDelivery.OKAY_RECEIVED)
            assertEquals(result, lifecycle.state.value.adbOperation)
        }
    }

    @Test fun fastbootDownloadTracksFileAndKeepsSnapshotsBoundToItsOperation() {
        val lifecycle = UsbSessionLifecycle().apply { devices(listOf(selected)) }
        val request = lifecycle.begin(selected)!!
        lifecycle.launch(request.generation)
        lifecycle.opened(request.generation)
        val id = lifecycle.beginAdbOperation(request.generation, "fastboot download @file",
            AdbOperationKind.FASTBOOT_DOWNLOAD, transferName = "boot.img", remotePath = "bootloader RAM")!!
        assertNull(lifecycle.beginAdbOperation(request.generation, "fastboot getvar product",
            AdbOperationKind.FASTBOOT_GETVAR))
        lifecycle.updateAdbOperation(request.generation, id, "", "", false, false, 0, false,
            AdbOperationPhase.RUNNING, transferBytes = 4096, transferLength = 8192,
            transferLengthKnown = true, transferStage = "download")
        val running = lifecycle.state.value.adbOperation!!
        assertEquals("boot.img", running.transferName)
        assertEquals("bootloader RAM", running.remotePath)
        assertEquals(4096L, running.transferBytes)
        assertEquals(8192L, running.transferLength)
        assertEquals("download", running.transferStage)
        lifecycle.updateAdbOperation(request.generation, id, "", "", false, false, 0, false,
            AdbOperationPhase.COMPLETE, transferBytes = 8192, transferLength = 8192,
            transferLengthKnown = true, transferStage = "download")
        assertEquals(AdbOperationPhase.COMPLETE, lifecycle.state.value.adbOperation!!.phase)
    }

    @Test fun fastbootFlashWaitsForResolvedPlanConfirmationAndTracksWriteDelivery() {
        val adbLifecycle = UsbSessionLifecycle().apply { devices(listOf(adb)) }
        val adbRequest = adbLifecycle.begin(adb)!!
        adbLifecycle.launch(adbRequest.generation)
        adbLifecycle.opened(adbRequest.generation)
        assertNull(adbLifecycle.beginAdbOperation(adbRequest.generation, "fastboot flash boot @file",
            AdbOperationKind.FASTBOOT_FLASH))

        val lifecycle = UsbSessionLifecycle().apply { devices(listOf(selected)) }
        val request = lifecycle.begin(selected)!!
        lifecycle.launch(request.generation)
        lifecycle.opened(request.generation)
        val id = lifecycle.beginAdbOperation(request.generation, "fastboot --slot all flash boot @file",
            AdbOperationKind.FASTBOOT_FLASH, transferName = "boot.img", remotePath = "boot")!!
        lifecycle.updateAdbOperation(request.generation, id, "[i] boot_a\n[i] boot_b\n", "", false,
            false, 0, false, AdbOperationPhase.RUNNING, transferLength = 8192,
            transferLengthKnown = true, fastbootFlashAwaitingConfirmation = true)
        val planned = lifecycle.state.value.adbOperation!!
        assertTrue(planned.fastbootFlashAwaitingConfirmation)
        assertEquals("boot.img", planned.transferName)
        assertEquals("boot", planned.remotePath)
        lifecycle.updateAdbOperation(request.generation, id, planned.stdout, "", false, false, 0,
            false, AdbOperationPhase.RUNNING, fastbootCommandDelivery = FastbootCommandDelivery.MAY_HAVE_BEEN_SENT)
        assertFalse(lifecycle.state.value.adbOperation!!.fastbootFlashAwaitingConfirmation)
        assertEquals(FastbootCommandDelivery.MAY_HAVE_BEEN_SENT,
            lifecycle.state.value.adbOperation!!.fastbootCommandDelivery)
    }
}
