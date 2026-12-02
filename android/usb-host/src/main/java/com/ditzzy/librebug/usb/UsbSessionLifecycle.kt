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

import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.asStateFlow

internal data class UsbOpenRequest(val generation: Long, val candidate: UsbCandidate)

// Mutations run on the main thread; the service worker only reads the generation.
internal class UsbSessionLifecycle(hostSupported: Boolean = true) {
    private val mutableState = MutableStateFlow(UsbUiState(hostSupported = hostSupported))
    val state = mutableState.asStateFlow()
    @Volatile private var generation = 0L
    private var pending: UsbOpenRequest? = null

    fun devices(candidates: List<UsbCandidate>) {
        mutableState.value = state.value.copy(devices = candidates)
    }

    fun begin(candidate: UsbCandidate): UsbOpenRequest? {
        if (!state.value.canConnect || candidate !in state.value.devices) return null
        val request = UsbOpenRequest(++generation, candidate)
        pending = request
        mutableState.value = state.value.copy(selected = candidate, phase = UsbPhase.PERMISSION,
            message = null, adbHandshakePhase = AdbHandshakePhase.NOT_STARTED)
        return request
    }

    fun permissionRequest(token: Long, deviceName: String): UsbOpenRequest? = pending?.takeIf {
        isCurrent(token) && it.generation == token && it.candidate.deviceName == deviceName &&
            state.value.phase == UsbPhase.PERMISSION && it.candidate in state.value.devices
    }

    fun launch(token: Long): Boolean {
        if (!isCurrent(token) || state.value.phase != UsbPhase.PERMISSION) return false
        // Reserve ownership before Android creates the service, including a cancelled start.
        mutableState.value = state.value.copy(phase = UsbPhase.OPENING, serviceActive = true)
        return true
    }

    fun startFailed(token: Long, message: String) {
        if (!isCurrent(token)) return
        mutableState.value = state.value.copy(serviceActive = false)
        fail(token, message)
    }

    fun request(token: Long): UsbOpenRequest? = pending?.takeIf {
        it.generation == token && isCurrent(token) && state.value.phase == UsbPhase.OPENING
    }

    fun isCurrent(token: Long): Boolean = generation == token

    fun opened(token: Long) {
        if (isCurrent(token) && state.value.phase == UsbPhase.OPENING) {
            mutableState.value = state.value.copy(phase = UsbPhase.CONNECTED)
        }
    }

    fun adbHandshake(token: Long, phase: AdbHandshakePhase) {
        if (isCurrent(token) && state.value.phase == UsbPhase.CONNECTED &&
            state.value.selected?.spec?.protocol == UsbProtocol.ADB) {
            mutableState.value = state.value.copy(adbHandshakePhase = phase)
        }
    }

    fun failCurrent(message: String) = fail(generation, message)

    fun fail(token: Long, message: String) {
        if (!isCurrent(token)) return
        ++generation
        pending = null
        mutableState.value = state.value.copy(phase = UsbPhase.ERROR, message = message)
    }

    fun disconnect(message: String?) {
        ++generation
        pending = null
        mutableState.value = state.value.copy(phase = UsbPhase.CLOSING, message = message)
        closed()
    }

    private fun closed() {
        if (!state.value.serviceActive && state.value.phase == UsbPhase.CLOSING) {
            mutableState.value = state.value.copy(phase = UsbPhase.IDLE, selected = null)
        }
    }

    fun serviceDestroyed(token: Long, message: String) {
        if (isCurrent(token) && state.value.phase in listOf(UsbPhase.CONNECTED, UsbPhase.OPENING)) {
            fail(token, message)
        }
        mutableState.value = state.value.copy(serviceActive = false)
        closed()
    }
}
