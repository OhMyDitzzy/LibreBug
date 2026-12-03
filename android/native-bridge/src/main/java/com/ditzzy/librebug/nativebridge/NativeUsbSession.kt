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

import java.nio.ByteBuffer
import java.nio.ByteOrder

enum class AdbRebootTarget(val code: Int) { NORMAL(0), BOOTLOADER(1), RECOVERY(2) }
enum class AdbOperationKind { SHELL, REBOOT }
enum class AdbRebootDelivery { NOT_STARTED, MAY_HAVE_BEEN_SENT, SENT, SERVICE_ACCEPTED }
enum class AdbRebootObservation { NONE, PEER_CLOSED, EXPECTED_DISCONNECT }

data class NativeAdbOperationSnapshot(
    val status: Int,
    val error: Int,
    val channelError: Int,
    val streamError: Int,
    val decoderError: Int,
    val shellV2: Boolean,
    val exitCodeKnown: Boolean,
    val exitCode: Int,
    val outputTruncated: Boolean,
    val stdout: ByteArray,
    val stderr: ByteArray,
    val kind: AdbOperationKind,
    val rebootTarget: AdbRebootTarget,
    val rebootDelivery: AdbRebootDelivery,
    val rebootObservation: AdbRebootObservation,
)

object NativeUsbSession {
    const val OPERATION_IDLE = 0
    const val OPERATION_RUNNING = 1
    const val OPERATION_COMPLETE = 2
    const val OPERATION_FAILED = 3
    const val OPERATION_CANCELLED = 4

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

    fun startAdbShell(id: Long, generation: Long, command: String): Int =
        NativeBridge.startAdbShell(id, generation, command.toByteArray(Charsets.UTF_8))

    fun startAdbReboot(id: Long, generation: Long, target: AdbRebootTarget): Int =
        NativeBridge.startAdbReboot(id, generation, target.code)

    fun cancelAdbOperation(id: Long, generation: Long): Int =
        NativeBridge.cancelAdbOperation(id, generation)

    fun adbOperationSnapshot(id: Long, generation: Long): NativeAdbOperationSnapshot {
        val encoded = NativeBridge.adbOperationSnapshot(id, generation)
        require(encoded.size >= OPERATION_SNAPSHOT_HEADER_SIZE)
        val buffer = ByteBuffer.wrap(encoded).order(ByteOrder.LITTLE_ENDIAN)
        val status = buffer.int
        val error = buffer.int
        val channelError = buffer.int
        val streamError = buffer.int
        val decoderError = buffer.int
        val shellV2 = buffer.int != 0
        val exitCodeKnown = buffer.int != 0
        val exitCode = buffer.int
        val outputTruncated = buffer.int != 0
        val stdoutLength = buffer.int
        val stderrLength = buffer.int
        val kind = AdbOperationKind.values()[buffer.int]
        val rebootTarget = AdbRebootTarget.values()[buffer.int]
        val delivery = AdbRebootDelivery.values()[buffer.int]
        val observation = AdbRebootObservation.values()[buffer.int]
        require(stdoutLength in 0..65536 && stderrLength in 0..65536 &&
            status in OPERATION_IDLE..OPERATION_CANCELLED)
        require(stdoutLength >= 0 && stderrLength >= 0 &&
            stdoutLength.toLong() + stderrLength == buffer.remaining().toLong())
        val stdout = ByteArray(stdoutLength)
        val stderr = ByteArray(stderrLength)
        buffer.get(stdout)
        buffer.get(stderr)
        return NativeAdbOperationSnapshot(status, error, channelError, streamError, decoderError,
            shellV2, exitCodeKnown, exitCode, outputTruncated, stdout, stderr, kind, rebootTarget, delivery, observation)
    }

    private const val OPERATION_SNAPSHOT_HEADER_SIZE = 60
}
