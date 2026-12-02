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

class UsbSessionLifecycleTest {
    private val candidate = UsbCandidate("bus/1", 1, "Target", 1, 2,
        UsbInterfaceSpec(7, 2, 0x83, 4, UsbProtocol.ADB))
    private fun lifecycle() = UsbSessionLifecycle().apply { devices(listOf(candidate)) }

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
}
