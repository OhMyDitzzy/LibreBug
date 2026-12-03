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
import com.ditzzy.librebug.nativebridge.AdbRebootTarget
import com.ditzzy.librebug.nativebridge.AdbRebootDelivery
import com.ditzzy.librebug.nativebridge.AdbRebootObservation
import org.junit.Assert.*
import org.junit.Test

class UsbSessionLifecycleTest {
    private val candidate = UsbCandidate("bus/1", 1, "Target", 1, 2,
        UsbInterfaceSpec(7, 2, 0x83, 4, UsbProtocol.ADB))
    private fun lifecycle() = UsbSessionLifecycle().apply { devices(listOf(candidate)) }

    @Test fun interactiveShellMetadataAndInputEligibilityFollowOperationLifetime() {
        val lifecycle = lifecycle()
        val request = lifecycle.begin(candidate)!!
        assertTrue(lifecycle.launch(request.generation))
        lifecycle.opened(request.generation)
        lifecycle.adbHandshake(request.generation, AdbHandshakePhase.READY)
        val id = lifecycle.beginAdbOperation(request.generation, "adb shell", interactiveShell = true)!!
        assertFalse(canSendShellInput(lifecycle.state.value, id))
        lifecycle.updateAdbOperation(request.generation, id, "prompt$ ", "", true, false, 0, false,
            AdbOperationPhase.RUNNING)
        assertTrue(canSendShellInput(lifecycle.state.value, id))
        assertNull(lifecycle.beginAdbOperation(request.generation, "adb shell id"))
        lifecycle.clearAdbHistory()
        assertTrue(lifecycle.state.value.adbOperation!!.interactiveShell)
        assertTrue(canSendShellInput(lifecycle.state.value, id))
        lifecycle.cancelAdbOperation(request.generation, id)
        assertFalse(canSendShellInput(lifecycle.state.value, id))
        lifecycle.updateAdbOperation(request.generation, id, "prompt$ ", "", true, false, 0, false,
            AdbOperationPhase.CANCELLED)
        val next = lifecycle.beginAdbOperation(request.generation, "adb shell", interactiveShell = true)!!
        lifecycle.updateAdbOperation(request.generation, next, "new prompt$ ", "", true, false, 0, false,
            AdbOperationPhase.RUNNING)
        lifecycle.updateAdbOperation(request.generation, id, "stale", "", true, true, 0, false,
            AdbOperationPhase.COMPLETE)
        assertEquals("new prompt$ ", lifecycle.state.value.adbOperation!!.stdout)
        assertFalse(canSendShellInput(lifecycle.state.value, id))
        assertTrue(canSendShellInput(lifecycle.state.value, next))
        lifecycle.disconnect("detached", detached = true)
        assertFalse(canSendShellInput(lifecycle.state.value, next))
    }

    @Test fun helpVersionAndTargetRejectionsPreserveSessionAndUseBoundedLocalHistory() {
        val lifecycle = lifecycle()
        val request = lifecycle.begin(candidate)!!
        assertTrue(lifecycle.recordLocalCommand("adb help", ADB_CONSOLE_HELP))
        assertTrue(lifecycle.recordLocalCommand("adb --version", formatLibreBugVersion("1.0", 1)))
        assertEquals(request, lifecycle.permissionRequest(request.generation, candidate.deviceName))
        assertEquals(request.generation, lifecycle.currentGeneration())
        assertFalse(lifecycle.recordLocalCommand("adb -s OTHER shell id", "pretend remote success"))
        assertFalse(lifecycle.recordLocalCommand("adb unknown", "", "invalid"))
        assertTrue(lifecycle.recordLocalCommand("adb -s OTHER shell id", "", "wrong target"))
        val rejected = lifecycle.state.value.adbOperation!!
        assertTrue(rejected.isLocal)
        assertEquals(AdbOperationPhase.FAILED, rejected.phase)
        assertFalse(rejected.exitCodeKnown)
        assertEquals("wrong target", rejected.stderr)
        assertTrue(lifecycle.recordLocalCommand("adb help", "x".repeat(40000), "y".repeat(5000)))
        assertEquals(32768, lifecycle.state.value.adbOperation!!.stdout.length)
        assertEquals(4096, lifecycle.state.value.adbOperation!!.stderr.length)
        assertTrue(lifecycle.state.value.adbOperation!!.outputTruncated)
        lifecycle.launch(request.generation)
        lifecycle.opened(request.generation)
        lifecycle.adbHandshake(request.generation, AdbHandshakePhase.READY)
        val operation = lifecycle.beginAdbOperation(request.generation, "adb shell id")!!
        assertTrue(operation > rejected.operationId)
        assertFalse(lifecycle.recordLocalCommand("adb help", ADB_CONSOLE_HELP))
        lifecycle.cancelAdbOperation(request.generation, operation)
        assertFalse(lifecycle.recordLocalCommand("adb version", "version"))
    }

    @Test fun deviceListingPreservesPermissionAndAuthorizationStateWithoutAConnection() {
        val lifecycle = lifecycle()
        val initialGeneration = lifecycle.currentGeneration()
        assertFalse(lifecycle.recordLocalCommand("adb shell id", "unexpected"))
        assertTrue(lifecycle.recordLocalCommand("adb devices", "List of devices attached\n\n"))
        assertEquals(initialGeneration, lifecycle.currentGeneration())
        assertEquals(UsbPhase.IDLE, lifecycle.state.value.phase)
        assertNull(lifecycle.state.value.selected)
        val request = lifecycle.begin(candidate)!!
        assertTrue(lifecycle.recordLocalCommand("adb devices -l", "no permissions"))
        assertEquals(request, lifecycle.permissionRequest(request.generation, candidate.deviceName))
        assertEquals(UsbPhase.PERMISSION, lifecycle.state.value.phase)
        assertTrue(lifecycle.launch(request.generation))
        lifecycle.opened(request.generation)
        lifecycle.adbHandshake(request.generation, AdbHandshakePhase.AWAITING_AUTHORIZATION)
        assertTrue(lifecycle.recordLocalCommand("adb devices", "unauthorized"))
        val result = lifecycle.state.value.adbOperation!!
        assertTrue(result.isLocal)
        assertFalse(result.exitCodeKnown)
        assertFalse(result.shellV2)
        assertEquals(AdbOperationPhase.COMPLETE, result.phase)
        assertEquals(AdbHandshakePhase.AWAITING_AUTHORIZATION, lifecycle.state.value.adbHandshakePhase)
        assertEquals(request.generation, lifecycle.currentGeneration())
        assertNull(lifecycle.beginAdbOperation(request.generation, "adb shell id"))
    }

    @Test fun deviceListingCannotReplaceActiveTransfersAndKeepsSeparateHistoryIds() {
        val lifecycle = lifecycle()
        val request = lifecycle.begin(candidate)!!
        lifecycle.launch(request.generation)
        lifecycle.opened(request.generation)
        lifecycle.adbHandshake(request.generation, AdbHandshakePhase.READY)
        val transfer = lifecycle.beginAdbOperation(request.generation, "adb pull /file", AdbOperationKind.SYNC_PULL)!!
        assertFalse(lifecycle.recordLocalCommand("adb devices", "device"))
        assertEquals(transfer, lifecycle.state.value.adbOperation!!.operationId)
        lifecycle.cancelAdbOperation(request.generation, transfer)
        assertFalse(lifecycle.recordLocalCommand("adb devices", "device"))
        lifecycle.updateAdbOperation(request.generation, transfer, "", "", false, false, 0, false, AdbOperationPhase.CANCELLED)
        assertTrue(lifecycle.recordLocalCommand("adb devices", "device"))
        val local = lifecycle.state.value.adbOperation!!
        assertTrue(local.operationId > transfer)
        lifecycle.updateAdbOperation(request.generation, transfer, "stale", "", false, false, 0, false, AdbOperationPhase.COMPLETE)
        assertEquals(local, lifecycle.state.value.adbOperation)
        assertEquals(listOf(transfer, local.operationId), lifecycle.state.value.adbHistory.map { it.operationId })
        assertTrue(lifecycle.recordLocalCommand("adb devices", "", "USB enumeration failed"))
        assertEquals(AdbOperationPhase.FAILED, lifecycle.state.value.adbOperation!!.phase)
        assertEquals("USB enumeration failed", lifecycle.state.value.adbOperation!!.stderr)
        assertEquals(AdbHandshakePhase.READY, lifecycle.state.value.adbHandshakePhase)
        lifecycle.clearAdbHistory()
        assertTrue(lifecycle.state.value.adbHistory.isEmpty())
    }

    @Test fun deniedPermissionAllowsExplicitRetryAndRejectsOldCallback() {
        val lifecycle = lifecycle()
        val denied = lifecycle.begin(candidate)!!
        lifecycle.fail(denied.generation, "Denied")
        assertEquals(UsbPhase.ERROR, lifecycle.state.value.phase)
        assertTrue(lifecycle.state.value.canConnect)
        val next = lifecycle.begin(candidate)!!
        assertTrue(next.generation > denied.generation)
        assertNull(lifecycle.permissionRequest(denied.generation, candidate.deviceName))
        assertEquals(next, lifecycle.permissionRequest(next.generation, candidate.deviceName))
        assertNull(lifecycle.permissionRequest(next.generation, "bus/2"))
    }

    @Test fun detachDuringDialogInvalidatesCallbackAndAttachmentIdentity() {
        val lifecycle = lifecycle()
        val old = lifecycle.begin(candidate)!!
        lifecycle.devices(emptyList())
        assertNull(lifecycle.permissionRequest(old.generation, candidate.deviceName))
        lifecycle.disconnect("Detached")
        assertTrue(lifecycle.state.value.canConnect)
        val replacement = candidate.copy(attachment = 2)
        lifecycle.devices(listOf(replacement))
        assertNull(lifecycle.begin(candidate))
        val next = lifecycle.begin(replacement)!!
        assertNull(lifecycle.permissionRequest(old.generation, candidate.deviceName))
        assertEquals(next, lifecycle.permissionRequest(next.generation, candidate.deviceName))
    }

    @Test fun cancellingBeforeServiceCreationWaitsForServiceCleanup() {
        val lifecycle = lifecycle()
        val request = lifecycle.begin(candidate)!!
        assertTrue(lifecycle.launch(request.generation))
        lifecycle.disconnect(null)
        assertEquals(UsbPhase.CLOSING, lifecycle.state.value.phase)
        assertFalse(lifecycle.state.value.canConnect)
        assertNull(lifecycle.request(request.generation))
        assertNull(lifecycle.begin(candidate))
        lifecycle.opened(request.generation)
        assertEquals(UsbPhase.CLOSING, lifecycle.state.value.phase)
        lifecycle.serviceDestroyed(-1, "Stopped")
        assertEquals(UsbPhase.IDLE, lifecycle.state.value.phase)
        assertTrue(lifecycle.state.value.canConnect)
    }

    @Test fun openFailureBlocksRetryUntilBothOwnersFinishCleanup() {
        val lifecycle = lifecycle()
        val request = lifecycle.begin(candidate)!!
        lifecycle.launch(request.generation)
        lifecycle.fail(request.generation, "Claim failed")
        assertFalse(lifecycle.state.value.canConnect)
        lifecycle.serviceDestroyed(request.generation, "Stopped")
        assertTrue(lifecycle.state.value.canConnect)
        assertEquals("Claim failed", lifecycle.state.value.message)
    }

    @Test fun foregroundStartFailureDoesNotLeaveAnOrphanReservation() {
        val lifecycle = lifecycle()
        val request = lifecycle.begin(candidate)!!
        lifecycle.launch(request.generation)
        lifecycle.startFailed(request.generation, "Start failed")
        assertTrue(lifecycle.state.value.canConnect)
        assertEquals(UsbPhase.ERROR, lifecycle.state.value.phase)
    }

    @Test fun observedStateSurvivesActivityReplacementAndRequiresExplicitClose() {
        val lifecycle = lifecycle()
        val request = lifecycle.begin(candidate)!!
        lifecycle.launch(request.generation)
        lifecycle.opened(request.generation)
        val replacementObserver = lifecycle.state
        assertEquals(UsbPhase.CONNECTED, replacementObserver.value.phase)
        assertFalse(lifecycle.launch(request.generation))
        assertNull(lifecycle.begin(candidate))
        lifecycle.disconnect("Detached")
        lifecycle.disconnect("Detached")
        lifecycle.serviceDestroyed(request.generation, "Stopped")
        assertEquals(UsbPhase.IDLE, replacementObserver.value.phase)
    }

    @Test fun adbHandshakeStateTracksAuthorizationAndIgnoresStaleGeneration() {
        val lifecycle = lifecycle()
        val request = lifecycle.begin(candidate)!!
        lifecycle.launch(request.generation)
        lifecycle.opened(request.generation)
        lifecycle.adbHandshake(request.generation, AdbHandshakePhase.AWAITING_AUTHORIZATION)
        assertEquals(AdbHandshakePhase.AWAITING_AUTHORIZATION,
            lifecycle.state.value.adbHandshakePhase)
        lifecycle.disconnect(null)
        lifecycle.adbHandshake(request.generation, AdbHandshakePhase.READY)
        assertEquals(AdbHandshakePhase.AWAITING_AUTHORIZATION,
            lifecycle.state.value.adbHandshakePhase)
    }

    @Test fun unexpectedServiceStopIsAnErrorAndNeverReconnectsAutomatically() {
        val lifecycle = lifecycle()
        val request = lifecycle.begin(candidate)!!
        lifecycle.launch(request.generation)
        lifecycle.opened(request.generation)
        lifecycle.serviceDestroyed(request.generation, "Stopped")
        assertEquals(UsbPhase.ERROR, lifecycle.state.value.phase)
        assertTrue(lifecycle.state.value.canConnect)
        assertNull(lifecycle.request(request.generation))
    }
    @Test fun shellRequiresAuthenticationAndRejectsConcurrentOrStaleOperations() {
        val lifecycle = lifecycle()
        val request = lifecycle.begin(candidate)!!
        lifecycle.launch(request.generation)
        lifecycle.opened(request.generation)
        assertNull(lifecycle.beginAdbOperation(request.generation, "adb shell id"))
        lifecycle.adbHandshake(request.generation, AdbHandshakePhase.READY)
        val first = lifecycle.beginAdbOperation(request.generation, "adb shell id")!!
        assertNull(lifecycle.beginAdbOperation(request.generation, "adb shell id"))
        lifecycle.cancelAdbOperation(request.generation, first)
        lifecycle.updateAdbOperation(request.generation, first, "out", "err", true, false, 0,
            false, AdbOperationPhase.RUNNING)
        assertEquals(AdbOperationPhase.CANCELLING, lifecycle.state.value.adbOperation!!.phase)
        lifecycle.updateAdbOperation(request.generation, first, "out", "err", true, false, 0,
            false, AdbOperationPhase.CANCELLED)
        lifecycle.updateAdbOperation(request.generation, first, "stale", "", true, false, 0,
            false, AdbOperationPhase.RUNNING)
        assertEquals(AdbOperationPhase.CANCELLED, lifecycle.state.value.adbOperation!!.phase)
        val second = lifecycle.beginAdbOperation(request.generation, "adb shell id")!!
        assertTrue(second > first)
        lifecycle.updateAdbOperation(request.generation, first, "stale", "", true, true, 0,
            false, AdbOperationPhase.COMPLETE)
        assertEquals(second, lifecycle.state.value.adbOperation!!.operationId)
        lifecycle.disconnect("Detached")
        lifecycle.updateAdbOperation(request.generation, second, "stale", "", true, true, 0,
            false, AdbOperationPhase.COMPLETE)
        assertEquals(AdbOperationPhase.CANCELLED, lifecycle.state.value.adbOperation!!.phase)
    }

    @Test fun completedShellOutputSurvivesDisconnectAndObserverReplacement() {
        val lifecycle = lifecycle()
        val request = lifecycle.begin(candidate)!!
        lifecycle.launch(request.generation)
        lifecycle.opened(request.generation)
        lifecycle.adbHandshake(request.generation, AdbHandshakePhase.READY)
        val operation = lifecycle.beginAdbOperation(request.generation, "adb shell id")!!
        lifecycle.updateAdbOperation(request.generation, operation, "output", "", false, false, 0,
            false, AdbOperationPhase.COMPLETE, "Exit code unknown")
        val replacementObserver = lifecycle.state
        lifecycle.disconnect(null)
        assertEquals("output", replacementObserver.value.adbOperation!!.stdout)
        assertEquals(AdbOperationPhase.COMPLETE, replacementObserver.value.adbOperation!!.phase)
    }

    @Test fun consoleParserOnlyAcceptsExplicitBoundedShellCommands() {
        assertEquals("", parseAdbShellInput("adb shell"))
        assertEquals("id", parseAdbShellInput("adb shell id"))
        assertEquals("echo hi | cat", parseAdbShellInput("adb shell echo hi | cat"))
        assertNull(parseAdbShellInput("adb push file"))
        assertNull(parseAdbShellInput("fastboot flash boot image"))
        assertNull(parseAdbShellInput("id"))
        assertNull(parseAdbShellInput("adb shell "))
        assertNull(parseAdbShellInput("adb shell id\nreboot"))
        assertNull(parseAdbShellInput("adb shell id\u0000"))
        assertNull(parseAdbShellInput("adb shell " + "é".repeat(2042)))
        assertNull(parseAdbShellInput("adb shell " + "x".repeat(4083)))
        assertEquals(4082, parseAdbShellInput("adb shell " + "x".repeat(4082))!!.length)
    }

    @Test fun rebootParserAllowsOnlyThreeExplicitTargets() {
        assertEquals(AdbRebootTarget.NORMAL, (parseAdbConsoleInput("adb reboot") as AdbConsoleCommand.Reboot).target)
        assertEquals(AdbRebootTarget.BOOTLOADER,
            (parseAdbConsoleInput("adb reboot bootloader") as AdbConsoleCommand.Reboot).target)
        assertEquals(AdbRebootTarget.RECOVERY,
            (parseAdbConsoleInput("adb reboot recovery") as AdbConsoleCommand.Reboot).target)
        for (input in listOf("adb reboot fastboot", "adb reboot normal", "adb reboot recovery extra",
                "adb reboot; id", "adb reboot\n", "adb reboot\u0000", "adb reboot ", "reboot")) {
            assertNull(input, parseAdbConsoleInput(input))
        }
        assertEquals("reboot", (parseAdbConsoleInput("adb shell reboot") as AdbConsoleCommand.Shell).command)
    }

    @Test fun rebootDetachKeepsEvidenceAndWaitsForNativeCleanup() {
        for (delivery in AdbRebootDelivery.values()) {
            val lifecycle = lifecycle()
            val request = lifecycle.begin(candidate)!!
            assertTrue(lifecycle.launch(request.generation))
            lifecycle.opened(request.generation)
            lifecycle.adbHandshake(request.generation, AdbHandshakePhase.READY)
            val operation = lifecycle.beginAdbOperation(request.generation, "adb reboot", AdbOperationKind.REBOOT)!!
            assertNull(lifecycle.beginAdbOperation(request.generation, "adb shell id"))
            lifecycle.updateAdbOperation(request.generation, operation, "", "", false, false, 0, false,
                AdbOperationPhase.RUNNING, rebootDelivery = delivery)
            lifecycle.disconnect("Target mode unverified", detached = true)
            assertEquals(UsbPhase.CLOSING, lifecycle.state.value.phase)
            assertEquals(AdbOperationPhase.CANCELLING, lifecycle.state.value.adbOperation!!.phase)
            assertFalse(lifecycle.state.value.canConnect)
            lifecycle.serviceDestroyed(request.generation, "closed")
            val result = lifecycle.state.value.adbOperation!!
            assertEquals(if (delivery == AdbRebootDelivery.SERVICE_ACCEPTED) AdbOperationPhase.COMPLETE
                else AdbOperationPhase.FAILED, result.phase)
            assertEquals(delivery, result.rebootDelivery)
            assertFalse(result.exitCodeKnown)
            assertEquals(UsbPhase.IDLE, lifecycle.state.value.phase)
            // Neither an old callback nor a new attachment proves the boot mode.
            lifecycle.updateAdbOperation(request.generation, operation, "stale", "", true, true, 0, false,
                AdbOperationPhase.COMPLETE)
            assertEquals(result, lifecycle.state.value.adbOperation)
            lifecycle.devices(listOf(candidate.copy(attachment = 2)))
            assertEquals(result, lifecycle.state.value.adbOperation)
        }
    }

    @Test fun rebootCancelAndUnexpectedDisconnectPreserveUncertainty() {
        for ((diagnostics, failed) in listOf("" to false, "reboot failed" to false, "" to true)) {
            val lifecycle = lifecycle()
            val request = lifecycle.begin(candidate)!!
            lifecycle.launch(request.generation)
            lifecycle.opened(request.generation)
            lifecycle.adbHandshake(request.generation, AdbHandshakePhase.READY)
            val operation = lifecycle.beginAdbOperation(request.generation, "adb reboot recovery", AdbOperationKind.REBOOT)!!
            lifecycle.cancelAdbOperation(request.generation, operation)
            lifecycle.updateAdbOperation(request.generation, operation, diagnostics, "", false, false, 0, false,
                AdbOperationPhase.RUNNING, rebootDelivery = AdbRebootDelivery.SERVICE_ACCEPTED,
                rebootFailureObserved = failed)
            assertEquals(AdbOperationPhase.CANCELLING, lifecycle.state.value.adbOperation!!.phase)
            lifecycle.disconnect("Stopped locally; target state unverified", detached = diagnostics.isNotEmpty() || failed)
            lifecycle.serviceDestroyed(request.generation, "closed")
            assertEquals(AdbOperationPhase.FAILED, lifecycle.state.value.adbOperation!!.phase)
            assertEquals(AdbRebootObservation.NONE, lifecycle.state.value.adbOperation!!.rebootObservation)
            assertEquals(AdbRebootDelivery.SERVICE_ACCEPTED, lifecycle.state.value.adbOperation!!.rebootDelivery)
        }
    }

    @Test fun rebootEvidenceCannotRegressOrEnterAnotherOperation() {
        val lifecycle = lifecycle()
        val request = lifecycle.begin(candidate)!!
        lifecycle.launch(request.generation)
        lifecycle.opened(request.generation)
        lifecycle.adbHandshake(request.generation, AdbHandshakePhase.READY)
        val first = lifecycle.beginAdbOperation(request.generation, "adb reboot", AdbOperationKind.REBOOT)!!
        lifecycle.updateAdbOperation(request.generation, first, "", "", false, false, 0, false,
            AdbOperationPhase.RUNNING, rebootDelivery = AdbRebootDelivery.SERVICE_ACCEPTED)
        lifecycle.updateAdbOperation(request.generation, first, "", "", false, false, 0, false,
            AdbOperationPhase.RUNNING, rebootDelivery = AdbRebootDelivery.SENT)
        assertEquals(AdbRebootDelivery.SERVICE_ACCEPTED, lifecycle.state.value.adbOperation!!.rebootDelivery)
        lifecycle.updateAdbOperation(request.generation, first, "", "", false, false, 0, false,
            AdbOperationPhase.COMPLETE, rebootObservation = AdbRebootObservation.PEER_CLOSED)
        val second = lifecycle.beginAdbOperation(request.generation, "adb shell id")!!
        lifecycle.updateAdbOperation(request.generation, first, "stale", "", false, false, 0, false,
            AdbOperationPhase.COMPLETE, rebootDelivery = AdbRebootDelivery.SERVICE_ACCEPTED)
        assertEquals(second, lifecycle.state.value.adbOperation!!.operationId)
        assertEquals(AdbOperationKind.SHELL, lifecycle.state.value.adbOperation!!.kind)
        assertEquals(AdbRebootDelivery.NOT_STARTED, lifecycle.state.value.adbOperation!!.rebootDelivery)
    }

    @Test fun syncPathsUseUtf8BoundsAndRejectMalformedInput() {
        for (path in listOf("/sdcard/x", "/sdcard/a b", "/sdcard/日本語", "/sdcard/\uD83D\uDE00"))
            assertTrue(validAdbTransferPath(path))
        assertTrue(validAdbTransferPath("a".repeat(1018)))
        for (path in listOf("", " ", "x,y", "x\n", "x\u0000", "x\u007f", "\uD800", "a".repeat(1019), "日".repeat(340)))
            assertFalse(validAdbTransferPath(path))
    }

    @Test fun syncProgressRemainsActiveAtTotalAndIgnoresStaleOperations() {
        val lifecycle = lifecycle()
        val request = lifecycle.begin(candidate)!!
        lifecycle.launch(request.generation)
        lifecycle.opened(request.generation)
        lifecycle.adbHandshake(request.generation, AdbHandshakePhase.READY)
        val first = lifecycle.beginAdbOperation(request.generation, "adb push /sdcard/x", AdbOperationKind.SYNC_PUSH)!!
        lifecycle.updateAdbOperation(request.generation, first, "", "", false, false, 0, false,
            AdbOperationPhase.RUNNING, transferBytes = 5_368_709_133, transferLength = 5_368_709_133,
            transferLengthKnown = true, transferStage = "push")
        assertEquals(AdbOperationPhase.RUNNING, lifecycle.state.value.adbOperation!!.phase)
        assertEquals(5_368_709_133L, lifecycle.state.value.adbOperation!!.transferBytes)
        assertNull(lifecycle.beginAdbOperation(request.generation, "adb shell id"))
        lifecycle.updateAdbOperation(request.generation, first, "", "denied", false, false, 0, false,
            AdbOperationPhase.FAILED)
        val second = lifecycle.beginAdbOperation(request.generation, "adb pull /sdcard/x", AdbOperationKind.SYNC_PULL)!!
        lifecycle.updateAdbOperation(request.generation, first, "", "", false, false, 0, false,
            AdbOperationPhase.COMPLETE, transferBytes = 7)
        assertEquals(second, lifecycle.state.value.adbOperation!!.operationId)
        assertEquals(0L, lifecycle.state.value.adbOperation!!.transferBytes)
        lifecycle.disconnect("detached", detached = true)
        lifecycle.updateAdbOperation(request.generation, second, "", "", false, false, 0, false,
            AdbOperationPhase.COMPLETE)
        assertEquals(AdbOperationPhase.CANCELLED, lifecycle.state.value.adbOperation!!.phase)
    }

    @Test fun consoleHistoryReplacesProgressInPlaceAndKeepsTerminalEvidence() {
        val lifecycle = lifecycle()
        val request = lifecycle.begin(candidate)!!
        lifecycle.launch(request.generation)
        lifecycle.opened(request.generation)
        lifecycle.adbHandshake(request.generation, AdbHandshakePhase.READY)
        val id = lifecycle.beginAdbOperation(request.generation, "adb push @file /x", AdbOperationKind.SYNC_PUSH,
            "test.zip", "/x")!!
        for (bytes in listOf(0L, 30L, 100L)) lifecycle.updateAdbOperation(request.generation, id, "", "", false, false, 0,
            false, AdbOperationPhase.RUNNING, transferBytes = bytes, transferLength = 100, transferLengthKnown = true)
        assertEquals(1, lifecycle.state.value.adbHistory.size)
        assertEquals(AdbOperationPhase.RUNNING, lifecycle.state.value.adbHistory.single().phase)
        assertEquals("test.zip", lifecycle.state.value.adbHistory.single().transferName)
        lifecycle.clearAdbHistory()
        assertEquals(id, lifecycle.state.value.adbHistory.single().operationId)
        lifecycle.updateAdbOperation(request.generation, id, "", "provider failed", false, false, 0,
            false, AdbOperationPhase.FAILED, transferBytes = 100)
        lifecycle.updateAdbOperation(request.generation, id, "", "", false, false, 0, false, AdbOperationPhase.COMPLETE)
        assertEquals(AdbOperationPhase.FAILED, lifecycle.state.value.adbHistory.single().phase)
        val second = lifecycle.beginAdbOperation(request.generation, "adb shell id")!!
        assertEquals(listOf(id, second), lifecycle.state.value.adbHistory.map { it.operationId })
        lifecycle.disconnect("detached", detached = true)
        assertEquals(AdbOperationPhase.CANCELLED, lifecycle.state.value.adbHistory.last().phase)
        lifecycle.serviceDestroyed(request.generation, "stopped")
        val reconnect = lifecycle.begin(candidate)!!
        assertEquals(2, lifecycle.state.value.adbHistory.size)
        assertTrue(reconnect.generation > request.generation)
        lifecycle.clearAdbHistory()
        assertTrue(lifecycle.state.value.adbHistory.isEmpty())
    }

    @Test fun consoleHistoryEvictsOldOutputWithinBothBudgets() {
        val lifecycle = lifecycle()
        val request = lifecycle.begin(candidate)!!
        lifecycle.launch(request.generation)
        lifecycle.opened(request.generation)
        lifecycle.adbHandshake(request.generation, AdbHandshakePhase.READY)
        repeat(20) {
            val id = lifecycle.beginAdbOperation(request.generation, "adb shell id")!!
            lifecycle.updateAdbOperation(request.generation, id, "ok", "", false, false, 0, false, AdbOperationPhase.COMPLETE)
        }
        assertEquals(16, lifecycle.state.value.adbHistory.size)
        repeat(4) {
            val id = lifecycle.beginAdbOperation(request.generation, "adb shell id")!!
            lifecycle.updateAdbOperation(request.generation, id, "x".repeat(65536), "y".repeat(65536),
                false, false, 0, false, AdbOperationPhase.COMPLETE)
        }
        val history = lifecycle.state.value.adbHistory
        assertEquals(2, history.size)
        assertEquals(262144, history.sumOf { it.stdout.length + it.stderr.length })
        assertEquals(lifecycle.state.value.adbOperation!!.operationId, history.last().operationId)
    }

}
