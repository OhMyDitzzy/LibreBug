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
import com.ditzzy.librebug.nativebridge.AdbRebootDelivery
import com.ditzzy.librebug.nativebridge.AdbRebootObservation
import com.ditzzy.librebug.nativebridge.FastbootRebootTarget
import com.ditzzy.librebug.nativebridge.FastbootCommandDelivery
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.asStateFlow

internal data class UsbOpenRequest(val generation: Long, val candidate: UsbCandidate)

// Mutations run on the main thread; the service worker only reads the generation.
internal class UsbSessionLifecycle(hostSupported: Boolean = true) {
    private val mutableState = MutableStateFlow(UsbUiState(hostSupported = hostSupported))
    val state = mutableState.asStateFlow()
    @Volatile private var generation = 0L
    private var pending: UsbOpenRequest? = null
    private var nextOperationId = 1L

    private var uiState: UsbUiState
        get() = state.value
        set(next) {
            val operation = next.adbOperation
            var history = next.adbHistory
            if (operation != null) history = history.filterNot { it.operationId == operation.operationId } + operation
            history = history.takeLast(16)
            var textBudget = history.sumOf { it.stdout.length + it.stderr.length }
            while (history.size > 1 && textBudget > 262144) {
                textBudget -= history.first().stdout.length + history.first().stderr.length
                history = history.drop(1)
            }
            mutableState.value = next.copy(adbHistory = history)
        }

    fun clearAdbHistory() {
        val current = state.value.adbOperation
        val active = current?.takeIf { it.phase in listOf(AdbOperationPhase.RUNNING, AdbOperationPhase.CANCELLING) }
        uiState = state.value.copy(adbHistory = emptyList(), adbOperation = active)
    }

    fun recordLocalCommand(input: String, stdout: String, error: String? = null): Boolean {
        val request = parseConsoleInput(input) ?: return false
        if ((!request.isLocal && error == null) || nextOperationId == Long.MAX_VALUE ||
            state.value.adbOperation?.phase in listOf(AdbOperationPhase.RUNNING, AdbOperationPhase.CANCELLING)) return false
        // Host output and rejected target commands do not advance the session generation.
        uiState = state.value.copy(adbOperation = AdbConsoleOperation(
            operationId = nextOperationId++, input = input, isLocal = true,
            phase = if (error == null) AdbOperationPhase.COMPLETE else AdbOperationPhase.FAILED,
            stdout = stdout.take(32768), stderr = error.orEmpty().take(4096),
            outputTruncated = stdout.length > 32768 || error.orEmpty().length > 4096))
        return true
    }

    fun devices(candidates: List<UsbCandidate>) {
        uiState = state.value.copy(devices = candidates)
    }

    fun begin(candidate: UsbCandidate): UsbOpenRequest? {
        if (!state.value.canConnect || candidate !in state.value.devices) return null
        val request = UsbOpenRequest(++generation, candidate)
        pending = request
        uiState = state.value.copy(selected = candidate, phase = UsbPhase.PERMISSION,
            message = null, adbHandshakePhase = AdbHandshakePhase.NOT_STARTED, adbOperation = null)
        return request
    }

    fun permissionRequest(token: Long, deviceName: String): UsbOpenRequest? = pending?.takeIf {
        isCurrent(token) && it.generation == token && it.candidate.deviceName == deviceName &&
            state.value.phase == UsbPhase.PERMISSION && it.candidate in state.value.devices
    }

    fun launch(token: Long): Boolean {
        if (!isCurrent(token) || state.value.phase != UsbPhase.PERMISSION) return false
        // Reserve ownership before Android creates the service, including a cancelled start.
        uiState = state.value.copy(phase = UsbPhase.OPENING, serviceActive = true)
        return true
    }

    fun startFailed(token: Long, message: String) {
        if (!isCurrent(token)) return
        uiState = state.value.copy(serviceActive = false)
        fail(token, message)
    }

    fun request(token: Long): UsbOpenRequest? = pending?.takeIf {
        it.generation == token && isCurrent(token) && state.value.phase == UsbPhase.OPENING
    }

    fun isCurrent(token: Long): Boolean = generation == token
    fun currentGeneration(): Long = generation

    fun opened(token: Long) {
        if (isCurrent(token) && state.value.phase == UsbPhase.OPENING) {
            uiState = state.value.copy(phase = UsbPhase.CONNECTED)
        }
    }

    fun adbHandshake(token: Long, phase: AdbHandshakePhase) {
        if (isCurrent(token) && state.value.phase == UsbPhase.CONNECTED &&
            state.value.selected?.spec?.protocol == UsbProtocol.ADB) {
            uiState = state.value.copy(adbHandshakePhase = phase)
        }
    }

    fun beginAdbOperation(token: Long, input: String, kind: AdbOperationKind = AdbOperationKind.SHELL,
                          transferName: String? = null, remotePath: String? = null,
                          interactiveShell: Boolean = false): Long? {
        val fastboot = kind in listOf(AdbOperationKind.FASTBOOT_GETVAR, AdbOperationKind.FASTBOOT_REBOOT,
            AdbOperationKind.FASTBOOT_DOWNLOAD, AdbOperationKind.FASTBOOT_FLASH, AdbOperationKind.FASTBOOT_ERASE)
        val protocol = if (fastboot) UsbProtocol.FASTBOOT else UsbProtocol.ADB
        val activeOperation = state.value.adbOperation?.phase
        if (!isCurrent(token) || state.value.phase != UsbPhase.CONNECTED ||
            state.value.selected?.spec?.protocol != protocol ||
            (!fastboot && state.value.adbHandshakePhase != AdbHandshakePhase.READY) ||
            activeOperation == AdbOperationPhase.RUNNING || activeOperation == AdbOperationPhase.CANCELLING ||
            nextOperationId == Long.MAX_VALUE) { return null }
        val operationId = nextOperationId++
        uiState = state.value.copy(adbOperation = AdbConsoleOperation(
            operationId = operationId, input = input, phase = AdbOperationPhase.RUNNING, kind = kind,
            transferName = transferName, remotePath = remotePath, interactiveShell = interactiveShell))
        return operationId
    }

    fun cancelAdbOperation(token: Long, operationId: Long) {
        val operation = state.value.adbOperation ?: return
        if (isCurrent(token) && operation.operationId == operationId &&
            operation.phase == AdbOperationPhase.RUNNING) {
            uiState = state.value.copy(adbOperation = operation.copy(phase = AdbOperationPhase.CANCELLING))
        }
    }

    fun adbOperationCancelFailed(token: Long, operationId: Long, message: String) {
        val operation = state.value.adbOperation ?: return
        if (isCurrent(token) && operation.operationId == operationId &&
            operation.phase == AdbOperationPhase.CANCELLING) {
            uiState = state.value.copy(adbOperation = operation.copy(
                phase = AdbOperationPhase.RUNNING, message = message))
        }
    }

    fun updateAdbOperation(token: Long, operationId: Long, stdout: String, stderr: String,
                       shellV2: Boolean, exitCodeKnown: Boolean, exitCode: Int,
                       outputTruncated: Boolean, phase: AdbOperationPhase, message: String? = null,
                       rebootDelivery: AdbRebootDelivery = AdbRebootDelivery.NOT_STARTED,
                       rebootObservation: AdbRebootObservation = AdbRebootObservation.NONE,
                       rebootFailureObserved: Boolean = false,
                       transferBytes: Long = 0,
                       transferLength: Long = 0,
                       transferLengthKnown: Boolean = false,
                       transferStage: String? = null,
                       fastbootRebootTarget: FastbootRebootTarget? = null,
                       fastbootCommandDelivery: FastbootCommandDelivery = FastbootCommandDelivery.NOT_STARTED,
                       fastbootFlashAwaitingConfirmation: Boolean = false) {
        val operation = state.value.adbOperation ?: return
        if (!isCurrent(token) || operation.operationId != operationId) return
        if (operation.phase !in listOf(AdbOperationPhase.RUNNING, AdbOperationPhase.CANCELLING)) return
        val nextPhase = if (phase == AdbOperationPhase.RUNNING &&
            operation.phase == AdbOperationPhase.CANCELLING) AdbOperationPhase.CANCELLING else phase
        uiState = state.value.copy(adbOperation = operation.copy(
            phase = nextPhase, stdout = stdout, stderr = stderr, shellV2 = shellV2,
            exitCodeKnown = exitCodeKnown, exitCode = exitCode,
            outputTruncated = outputTruncated, message = message,
            rebootDelivery = if (rebootDelivery.ordinal > operation.rebootDelivery.ordinal)
                rebootDelivery else operation.rebootDelivery,
            rebootObservation = if (rebootObservation != AdbRebootObservation.NONE)
                rebootObservation else operation.rebootObservation,
            rebootFailureObserved = operation.rebootFailureObserved || rebootFailureObserved,
            fastbootRebootTarget = fastbootRebootTarget ?: operation.fastbootRebootTarget,
            fastbootCommandDelivery = if (operation.kind in listOf(AdbOperationKind.FASTBOOT_FLASH, AdbOperationKind.FASTBOOT_ERASE))
                fastbootCommandDelivery else if (fastbootCommandDelivery.ordinal > operation.fastbootCommandDelivery.ordinal)
                    fastbootCommandDelivery else operation.fastbootCommandDelivery,
            fastbootFlashAwaitingConfirmation = fastbootFlashAwaitingConfirmation,
            transferBytes = transferBytes,
            transferLength = transferLength,
            transferLengthKnown = transferLengthKnown,
            transferStage = transferStage))
    }

    fun failCurrent(message: String) = fail(generation, message)

    fun fail(token: Long, message: String) {
        if (!isCurrent(token)) return
        ++generation
        pending = null
        val operation = state.value.adbOperation?.let {
            if (it.phase in listOf(AdbOperationPhase.RUNNING, AdbOperationPhase.CANCELLING))
                it.copy(phase = AdbOperationPhase.FAILED, message = message) else it
        }
        uiState = state.value.copy(phase = UsbPhase.ERROR, message = message, adbOperation = operation)
    }

    fun disconnect(message: String?, detached: Boolean = false) {
        ++generation
        pending = null
        val operation = state.value.adbOperation?.let {
            if (it.phase in listOf(AdbOperationPhase.RUNNING, AdbOperationPhase.CANCELLING))
                it.copy(phase = when {
                    it.kind !in listOf(AdbOperationKind.REBOOT, AdbOperationKind.FASTBOOT_REBOOT) -> AdbOperationPhase.CANCELLED
                    else -> AdbOperationPhase.CANCELLING
                }, rebootObservation = if (it.kind == AdbOperationKind.REBOOT && detached &&
                    it.rebootDelivery == AdbRebootDelivery.SERVICE_ACCEPTED && it.stdout.isEmpty() && !it.rebootFailureObserved)
                    AdbRebootObservation.EXPECTED_DISCONNECT else it.rebootObservation,
                    message = message) else it
        }
        uiState = state.value.copy(phase = UsbPhase.CLOSING, message = message, adbOperation = operation)
        closed()
    }

    private fun closed() {
        if (!state.value.serviceActive && state.value.phase == UsbPhase.CLOSING) {
            val operation = state.value.adbOperation?.let {
                if (it.kind == AdbOperationKind.REBOOT && it.phase == AdbOperationPhase.CANCELLING)
                    it.copy(phase = if (it.rebootObservation == AdbRebootObservation.EXPECTED_DISCONNECT)
                        AdbOperationPhase.COMPLETE else AdbOperationPhase.FAILED)
                else if (it.kind == AdbOperationKind.FASTBOOT_REBOOT && it.phase == AdbOperationPhase.CANCELLING)
                    it.copy(phase = if (it.fastbootCommandDelivery == FastbootCommandDelivery.OKAY_RECEIVED)
                        AdbOperationPhase.COMPLETE else AdbOperationPhase.FAILED)
                else it
            }
            uiState = state.value.copy(phase = UsbPhase.IDLE, selected = null, adbOperation = operation)
        }
    }

    fun serviceDestroyed(token: Long, message: String) {
        if (isCurrent(token) && state.value.phase in listOf(UsbPhase.CONNECTED, UsbPhase.OPENING)) {
            fail(token, message)
        }
        uiState = state.value.copy(serviceActive = false)
        closed()
    }
}
