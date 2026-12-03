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

internal data class AdbUsbAccess(val permitted: Boolean, val serial: String? = null)

internal fun formatAdbDevices(state: UsbUiState, access: Map<String, AdbUsbAccess>, longFormat: Boolean,
                              protocol: UsbProtocol = UsbProtocol.ADB): String {
    val candidates = state.devices.filter { it.spec.protocol == protocol }
        .groupBy { it.deviceName to it.attachment }.values.map { interfaces ->
            interfaces.firstOrNull { it.key == state.selected?.key } ?: interfaces.minBy { it.key }
        }.sortedBy { it.key }
    var needsConnection = false
    return buildString {
        append(if (protocol == UsbProtocol.FASTBOOT) "List of Fastboot devices attached\n" else "List of devices attached\n")
        for (candidate in candidates.take(64)) {
            val permission = access[candidate.deviceName] ?: AdbUsbAccess(false)
            val serial = permission.selectableSerial()
            val status = when {
                !permission.permitted -> "no permissions"
                candidate.key != state.selected?.key -> "detected"
                else -> when (state.phase) {
                    UsbPhase.PERMISSION -> "permission pending"
                    UsbPhase.OPENING -> "connecting"
                    UsbPhase.CLOSING -> "closing"
                    UsbPhase.ERROR -> "offline"
                    UsbPhase.IDLE -> "detected"
                    UsbPhase.CONNECTED -> if (protocol == UsbProtocol.FASTBOOT) "fastboot" else when (state.adbHandshakePhase) {
                        AdbHandshakePhase.READY -> "device"
                        AdbHandshakePhase.AWAITING_AUTHORIZATION -> "unauthorized"
                        AdbHandshakePhase.FAILED, AdbHandshakePhase.CANCELLED -> "offline"
                        else -> "connecting"
                    }
                }
            }
            needsConnection = needsConnection || status == "detected" || status == "no permissions"
            // A USB address is an explicit fallback, never an invented ADB serial number.
            append(serial ?: "usb:${deviceListToken(candidate.deviceName)}")
            append('\t').append(status)
            if (longFormat) {
                append(" usb:").append(deviceListToken(candidate.deviceName))
                append(" vid:").append(candidate.vendorId.toString(16).padStart(4, '0'))
                append(" pid:").append(candidate.productId.toString(16).padStart(4, '0'))
                append(" interface:").append(candidate.spec.number).append(" alt:").append(candidate.spec.alternate)
                append(" usb_product:").append(deviceListToken(candidate.label))
            }
            append('\n')
        }
        append('\n')
        if (needsConnection) append("[i] Use Devices > Connect to open a detected device and request USB access.\n")
        if (candidates.size > 64) append("[i] Device list limited to 64 USB devices.\n")
    }
}

private fun deviceListToken(value: String): String = value.take(160).map {
    if (it.isLetterOrDigit() || it in "._-:/") it else '_'
}.joinToString("")
