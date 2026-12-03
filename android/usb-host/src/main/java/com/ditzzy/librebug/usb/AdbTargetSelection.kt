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

internal enum class AdbTargetError { NOT_READY, SERIAL_UNAVAILABLE, NOT_FOUND, DIFFERENT_TARGET, AMBIGUOUS }

// Selectors must be usable verbatim in the listing; never match a sanitized or truncated alias.
internal fun validAdbSerial(serial: String): Boolean =
    serial.length in 1..160 && !serial.startsWith('-') && !serial.startsWith("usb:") &&
        serial.all { it.isLetterOrDigit() || it in "._-:/" }

internal fun AdbUsbAccess.selectableSerial(): String? = serial?.takeIf { permitted && validAdbSerial(it) }

internal fun resolveAdbTargetError(state: UsbUiState, access: Map<String, AdbUsbAccess>, serial: String?): AdbTargetError? {
    return resolveUsbTargetError(state, access, serial, UsbProtocol.ADB)
}

internal fun resolveUsbTargetError(state: UsbUiState, access: Map<String, AdbUsbAccess>, serial: String?,
                                   protocol: UsbProtocol): AdbTargetError? {
    val selected = state.selected
    if (state.phase != UsbPhase.CONNECTED ||
        (protocol == UsbProtocol.ADB && state.adbHandshakePhase != AdbHandshakePhase.READY) ||
        selected == null || selected.spec.protocol != protocol || selected !in state.devices) return AdbTargetError.NOT_READY
    // The Devices dialog explicitly selects the session, even when more USB devices are attached.
    if (serial == null) return null
    val matches = state.devices.filter { it.spec.protocol == protocol &&
        access[it.deviceName]?.selectableSerial() == serial }.distinctBy { it.deviceName to it.attachment }
    if (matches.size > 1) return AdbTargetError.AMBIGUOUS
    if (matches.isEmpty()) return if (access[selected.deviceName]?.selectableSerial() == null)
        AdbTargetError.SERIAL_UNAVAILABLE else AdbTargetError.NOT_FOUND
    if (matches.single().deviceName != selected.deviceName || matches.single().attachment != selected.attachment)
        return AdbTargetError.DIFFERENT_TARGET
    return null
}
