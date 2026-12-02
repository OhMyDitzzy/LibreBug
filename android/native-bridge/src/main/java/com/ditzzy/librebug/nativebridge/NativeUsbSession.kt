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

package com.ditzzy.librebug.nativebridge

object NativeUsbSession {
    fun openSession(fd: Int, number: Int, alternate: Int, input: Int, output: Int,
                    protocol: Int, generation: Long): Long =
        NativeBridge.openSession(fd, number, alternate, input, output, protocol, generation)

    fun closeSession(id: Long, generation: Long): Int = NativeBridge.closeSession(id, generation)

    fun generateAdbIdentityPkcs8(): ByteArray = NativeBridge.generateAdbIdentityPkcs8()

    fun startAdbHandshake(id: Long, generation: Long, pkcs8: ByteArray): Int =
        NativeBridge.startAdbHandshake(id, generation, pkcs8)

    fun cancelAdbHandshake(id: Long, generation: Long): Int =
        NativeBridge.cancelAdbHandshake(id, generation)

    fun adbHandshakeStatus(id: Long, generation: Long): Int =
        NativeBridge.adbHandshakeStatus(id, generation)

    fun adbHandshakeFailureDetails(id: Long, generation: Long): String =
        NativeBridge.adbHandshakeFailureDetails(id, generation)
}
