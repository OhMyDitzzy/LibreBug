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

internal object NativeBridge {
    init {
        System.loadLibrary("librebug")
    }

    fun checkRuntime() {
        val status = nativeCheckRuntime()
        check(status == 0) { "Native USB runtime initialization failed (libusb status $status)" }
    }

    fun usbVersion(): String = nativeUsbVersion()

    fun openSession(fd: Int, number: Int, alternate: Int, input: Int, output: Int,
                    protocol: Int, generation: Long): Long =
        nativeOpenSession(fd, number, alternate, input, output, protocol, generation)

    fun closeSession(id: Long, generation: Long): Int = nativeCloseSession(id, generation)

    fun generateAdbIdentityPkcs8(): ByteArray =
        checkNotNull(nativeGenerateAdbIdentity()) { "Could not create the ADB host identity" }

    fun startAdbHandshake(id: Long, generation: Long, pkcs8: ByteArray): Int =
        nativeStartAdbHandshake(id, generation, pkcs8)

    fun cancelAdbHandshake(id: Long, generation: Long): Int =
        nativeCancelAdbHandshake(id, generation)

    fun adbHandshakeStatus(id: Long, generation: Long): Int =
        nativeAdbHandshakeStatus(id, generation)

    fun adbHandshakeFailureDetails(id: Long, generation: Long): String =
        nativeAdbHandshakeFailureDetails(id, generation)

    fun startAdbShell(id: Long, generation: Long, command: ByteArray): Int =
        nativeStartAdbShell(id, generation, command)

    fun writeAdbShellInput(id: Long, generation: Long, data: ByteArray): Int =
        nativeWriteAdbShellInput(id, generation, data)

    fun resizeAdbShell(id: Long, generation: Long, rows: Int, columns: Int): Int =
        nativeResizeAdbShell(id, generation, rows, columns)

    fun startAdbReboot(id: Long, generation: Long, target: Int): Int =
        nativeStartAdbReboot(id, generation, target)

    fun startAdbSync(id: Long, generation: Long, kind: Int, fd: Int, remotePath: String): Int =
        nativeStartAdbSync(id, generation, kind, fd, remotePath)

    fun startFastbootGetvar(id: Long, generation: Long, variable: ByteArray): Int =
        nativeStartFastbootGetvar(id, generation, variable)

    fun startFastbootReboot(id: Long, generation: Long, target: Int): Int =
        nativeStartFastbootReboot(id, generation, target)

    fun startFastbootDownload(id: Long, generation: Long, fd: Int, timeouts: FastbootTimeouts = FastbootTimeouts()): Int =
        nativeStartFastbootDownload(id, generation, fd, timeouts.dataSeconds, timeouts.flashSeconds, timeouts.totalSeconds)

    fun startFastbootFlash(id: Long, generation: Long, fd: Int, partition: String, slotPolicy: Int,
                           timeouts: FastbootTimeouts = FastbootTimeouts()): Int =
        nativeStartFastbootFlash(id, generation, fd, partition, slotPolicy,
            timeouts.dataSeconds, timeouts.flashSeconds, timeouts.totalSeconds)

    fun startFastbootErase(id: Long, generation: Long, partition: String, slotPolicy: Int,
                           timeouts: FastbootTimeouts = FastbootTimeouts()): Int =
        nativeStartFastbootErase(id, generation, partition, slotPolicy,
            timeouts.dataSeconds, timeouts.flashSeconds, timeouts.totalSeconds)

    fun confirmFastbootFlash(id: Long, generation: Long, approve: Boolean): Int =
        nativeConfirmFastbootFlash(id, generation, approve)

    fun cancelAdbOperation(id: Long, generation: Long): Int =
        nativeCancelAdbOperation(id, generation)

    fun adbOperationSnapshot(id: Long, generation: Long): ByteArray =
        checkNotNull(nativeAdbOperationSnapshot(id, generation)) { "Could not read ADB operation status" }

    private external fun nativeOpenSession(fd: Int, number: Int, alternate: Int, input: Int,
                                          output: Int, protocol: Int, generation: Long): Long
    private external fun nativeCloseSession(id: Long, generation: Long): Int
    private external fun nativeGenerateAdbIdentity(): ByteArray?
    private external fun nativeStartAdbHandshake(id: Long, generation: Long, pkcs8: ByteArray): Int
    private external fun nativeCancelAdbHandshake(id: Long, generation: Long): Int
    private external fun nativeAdbHandshakeStatus(id: Long, generation: Long): Int
    private external fun nativeAdbHandshakeFailureDetails(id: Long, generation: Long): String
    private external fun nativeStartAdbShell(id: Long, generation: Long, command: ByteArray): Int
    private external fun nativeWriteAdbShellInput(id: Long, generation: Long, data: ByteArray): Int
    private external fun nativeResizeAdbShell(id: Long, generation: Long, rows: Int, columns: Int): Int
    private external fun nativeStartAdbReboot(id: Long, generation: Long, target: Int): Int
    private external fun nativeStartAdbSync(id: Long, generation: Long, kind: Int, fd: Int, remotePath: String): Int
    private external fun nativeStartFastbootGetvar(id: Long, generation: Long, variable: ByteArray): Int
    private external fun nativeStartFastbootReboot(id: Long, generation: Long, target: Int): Int
    private external fun nativeStartFastbootDownload(id: Long, generation: Long, fd: Int,
                                                    dataSeconds: Int, flashSeconds: Int, totalSeconds: Int): Int
    private external fun nativeStartFastbootFlash(id: Long, generation: Long, fd: Int, partition: String, slotPolicy: Int,
                                                 dataSeconds: Int, flashSeconds: Int, totalSeconds: Int): Int
    private external fun nativeStartFastbootErase(id: Long, generation: Long, partition: String, slotPolicy: Int,
                                                dataSeconds: Int, flashSeconds: Int, totalSeconds: Int): Int
    private external fun nativeConfirmFastbootFlash(id: Long, generation: Long, approve: Boolean): Int
    private external fun nativeCancelAdbOperation(id: Long, generation: Long): Int
    private external fun nativeAdbOperationSnapshot(id: Long, generation: Long): ByteArray?
    private external fun nativeCheckRuntime(): Int
    private external fun nativeUsbVersion(): String
}
