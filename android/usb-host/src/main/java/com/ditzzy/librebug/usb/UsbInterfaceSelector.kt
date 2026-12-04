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

enum class UsbProtocol(val code: Int, val label: String) {
    ADB(1, "ADB"), FASTBOOT(3, "Fastboot")
}

internal data class EndpointDescriptor(val address: Int, val type: Int, val packetSize: Int)
internal data class InterfaceDescriptor(
    val number: Int, val alternate: Int, val deviceClass: Int, val subclass: Int,
    val protocol: Int, val endpoints: List<EndpointDescriptor>,
)
data class UsbInterfaceSpec(
    val number: Int, val alternate: Int, val input: Int, val output: Int, val protocol: UsbProtocol,
)

internal object UsbInterfaceSelector {
    fun select(descriptor: InterfaceDescriptor): UsbInterfaceSpec? {
        if (descriptor.deviceClass != 0xff || descriptor.subclass != 0x42 ||
            descriptor.number !in 0..255 || descriptor.alternate !in 0..255) return null
        val protocol = UsbProtocol.entries.singleOrNull { it.code == descriptor.protocol } ?: return null
        val bulk = descriptor.endpoints.filter { it.type == 2 }
        if (bulk.size != 2 || bulk.any { it.packetSize <= 0 }) return null
        val input = bulk.singleOrNull { it.address in 0x81..0x8f } ?: return null
        val output = bulk.singleOrNull { it.address in 1..15 } ?: return null
        return UsbInterfaceSpec(descriptor.number, descriptor.alternate, input.address, output.address, protocol)
    }
}

data class UsbCandidate(
    val deviceName: String, val attachment: Long, val label: String,
    val vendorId: Int, val productId: Int, val spec: UsbInterfaceSpec,
) {
    val key: String get() = "$deviceName:$attachment:${spec.number}:${spec.alternate}:${spec.protocol.code}:${spec.input}:${spec.output}"
}

enum class UsbPhase { IDLE, PERMISSION, OPENING, CONNECTED, CLOSING, ERROR }
enum class AdbHandshakePhase { NOT_STARTED, HANDSHAKING, AWAITING_AUTHORIZATION, READY, FAILED, CANCELLED }
enum class AdbOperationPhase { RUNNING, CANCELLING, COMPLETE, FAILED, CANCELLED }
data class AdbConsoleOperation(
    val operationId: Long,
    val input: String,
    val phase: AdbOperationPhase,
    val stdout: String = "",
    val stderr: String = "",
    val shellV2: Boolean = false,
    val exitCodeKnown: Boolean = false,
    val exitCode: Int = 0,
    val outputTruncated: Boolean = false,
    val message: String? = null,
    val kind: AdbOperationKind = AdbOperationKind.SHELL,
    val rebootDelivery: AdbRebootDelivery = AdbRebootDelivery.NOT_STARTED,
    val rebootObservation: AdbRebootObservation = AdbRebootObservation.NONE,
    val fastbootRebootTarget: FastbootRebootTarget? = null,
    val fastbootCommandDelivery: FastbootCommandDelivery = FastbootCommandDelivery.NOT_STARTED,
    val fastbootFlashAwaitingConfirmation: Boolean = false,
    val rebootFailureObserved: Boolean = false,
    val transferBytes: Long = 0,
    val transferLength: Long = 0,
    val transferLengthKnown: Boolean = false,
    val transferStage: String? = null,
    val transferName: String? = null,
    val remotePath: String? = null,
    val isLocal: Boolean = false,
    val interactiveShell: Boolean = false,
)
data class UsbUiState(
    val devices: List<UsbCandidate> = emptyList(),
    val selected: UsbCandidate? = null,
    val phase: UsbPhase = UsbPhase.IDLE,
    val message: String? = null,
    val hostSupported: Boolean = true,
    val serviceActive: Boolean = false,
    val adbHandshakePhase: AdbHandshakePhase = AdbHandshakePhase.NOT_STARTED,
    val adbOperation: AdbConsoleOperation? = null,
    val adbHistory: List<AdbConsoleOperation> = emptyList(),
) {
    val busy: Boolean get() = phase !in listOf(UsbPhase.IDLE, UsbPhase.ERROR)
    val canConnect: Boolean get() = !busy && !serviceActive
}
