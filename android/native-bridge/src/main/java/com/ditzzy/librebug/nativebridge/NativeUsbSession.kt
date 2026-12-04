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
// Append-only console operation codes shared with native snapshots.
enum class AdbOperationKind { SHELL, REBOOT, SYNC_PUSH, SYNC_PULL, FASTBOOT_GETVAR, FASTBOOT_REBOOT, FASTBOOT_DOWNLOAD, FASTBOOT_FLASH, FASTBOOT_ERASE }
enum class FastbootRebootTarget { SYSTEM, BOOTLOADER, FASTBOOTD }
enum class FastbootSlotPolicy { CURRENT, ALL }
enum class FastbootCommandDelivery { NOT_STARTED, MAY_HAVE_BEEN_SENT, SENT, OKAY_RECEIVED }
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
    val transferBytes: Long,
    val transferLength: Long,
    val transferLengthKnown: Boolean,
    val fastbootRebootTarget: FastbootRebootTarget? = null,
    val fastbootCommandDelivery: FastbootCommandDelivery? = null,
    // Flash and erase share the confirmation field in the native snapshot.
    val fastbootFlashAwaitingConfirmation: Boolean = false,
    val fastbootFlashCommitReady: Boolean = false,
    val fastbootFlashCommitSequence: Int = 0,
)

object NativeUsbSession {
    const val OPERATION_PROTOCOL_FAILURE = 11
    const val STREAM_DETACHED = 6
    const val STREAM_TIMEOUT = 7
    const val OPERATION_REMOTE_FAILURE = 10
    const val OPERATION_INVALID_ARGUMENT = 1
    const val OPERATION_PROVIDER_IO = 12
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

    fun writeAdbShellInput(id: Long, generation: Long, data: ByteArray): Int =
        NativeBridge.writeAdbShellInput(id, generation, data)

    fun resizeAdbShell(id: Long, generation: Long, rows: Int, columns: Int): Int =
        NativeBridge.resizeAdbShell(id, generation, rows, columns)

    fun startAdbReboot(id: Long, generation: Long, target: AdbRebootTarget): Int =
        NativeBridge.startAdbReboot(id, generation, target.code)

    fun startAdbSync(id: Long, generation: Long, kind: AdbOperationKind,
                     fd: Int, remotePath: String): Int =
        NativeBridge.startAdbSync(id, generation, kind.ordinal, fd, remotePath)

    fun startFastbootGetvar(id: Long, generation: Long, variable: String): Int =
        NativeBridge.startFastbootGetvar(id, generation, variable.toByteArray(Charsets.US_ASCII))

    fun startFastbootReboot(id: Long, generation: Long, target: FastbootRebootTarget): Int =
        NativeBridge.startFastbootReboot(id, generation, target.ordinal)

    fun startFastbootDownload(id: Long, generation: Long, fd: Int, timeouts: FastbootTimeouts = FastbootTimeouts()): Int {
        require(timeouts.isValid())
        return NativeBridge.startFastbootDownload(id, generation, fd, timeouts)
    }

    fun startFastbootFlash(id: Long, generation: Long, fd: Int, partition: String,
                           slotPolicy: FastbootSlotPolicy, timeouts: FastbootTimeouts = FastbootTimeouts()): Int {
        require(timeouts.isValid())
        return NativeBridge.startFastbootFlash(id, generation, fd, partition, slotPolicy.ordinal, timeouts)
    }

    fun startFastbootErase(id: Long, generation: Long, partition: String, slotPolicy: FastbootSlotPolicy,
                           timeouts: FastbootTimeouts = FastbootTimeouts()): Int {
        require(timeouts.isValid())
        return NativeBridge.startFastbootErase(id, generation, partition, slotPolicy.ordinal, timeouts)
    }

    fun confirmFastbootFlash(id: Long, generation: Long, approve: Boolean): Int =
        NativeBridge.confirmFastbootFlash(id, generation, approve)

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
        val encodedExitCodeKnown = buffer.int
        val exitCodeKnown = encodedExitCodeKnown != 0
        val exitCode = buffer.int
        val outputTruncated = buffer.int != 0
        val stdoutLength = buffer.int
        val stderrLength = buffer.int
        val kindIndex = buffer.int
        require(kindIndex in AdbOperationKind.values().indices)
        val kind = AdbOperationKind.values()[kindIndex]
        val partitionWrite = kind in listOf(AdbOperationKind.FASTBOOT_FLASH, AdbOperationKind.FASTBOOT_ERASE)
        val rebootTargetIndex = buffer.int
        val deliveryIndex = buffer.int
        val observationIndex = buffer.int
        val fastbootRebootTarget: FastbootRebootTarget?
        val fastbootCommandDelivery: FastbootCommandDelivery?
        val rebootTarget: AdbRebootTarget
        val delivery: AdbRebootDelivery
        val observation: AdbRebootObservation
        val fastbootFlashAwaitingConfirmation: Boolean
        val fastbootFlashCommitReady: Boolean
        val fastbootFlashCommitSequence: Int
        if (kind == AdbOperationKind.FASTBOOT_REBOOT) {
            require(rebootTargetIndex in FastbootRebootTarget.values().indices &&
                deliveryIndex in FastbootCommandDelivery.values().indices && observationIndex == 0)
            fastbootRebootTarget = FastbootRebootTarget.values()[rebootTargetIndex]
            fastbootCommandDelivery = FastbootCommandDelivery.values()[deliveryIndex]
            fastbootFlashAwaitingConfirmation = false
            fastbootFlashCommitReady = false
            fastbootFlashCommitSequence = 0
            rebootTarget = AdbRebootTarget.NORMAL
            delivery = AdbRebootDelivery.NOT_STARTED
            observation = AdbRebootObservation.NONE
        } else if (partitionWrite) {
            require(rebootTargetIndex in FastbootRebootTarget.values().indices &&
                deliveryIndex in FastbootCommandDelivery.values().indices && observationIndex in 0..2)
            fastbootRebootTarget = null
            fastbootCommandDelivery = FastbootCommandDelivery.values()[deliveryIndex]
            fastbootFlashAwaitingConfirmation = observationIndex == 1
            fastbootFlashCommitReady = observationIndex == 2
            fastbootFlashCommitSequence = encodedExitCodeKnown
            rebootTarget = AdbRebootTarget.NORMAL
            delivery = AdbRebootDelivery.NOT_STARTED
            observation = AdbRebootObservation.NONE
        } else {
            require(rebootTargetIndex in AdbRebootTarget.values().indices &&
                deliveryIndex in AdbRebootDelivery.values().indices &&
                observationIndex in AdbRebootObservation.values().indices)
            fastbootRebootTarget = null
            fastbootCommandDelivery = null
            fastbootFlashAwaitingConfirmation = false
            fastbootFlashCommitReady = false
            fastbootFlashCommitSequence = 0
            rebootTarget = AdbRebootTarget.values()[rebootTargetIndex]
            delivery = AdbRebootDelivery.values()[deliveryIndex]
            observation = AdbRebootObservation.values()[observationIndex]
        }
        val transferBytes = buffer.long
        val transferLength = buffer.long
        val transferLengthKnown = buffer.int != 0
        require(stdoutLength in 0..65536 && stderrLength in 0..65536 &&
            status in OPERATION_IDLE..OPERATION_CANCELLED)
        require(stdoutLength >= 0 && stderrLength >= 0 &&
            stdoutLength.toLong() + stderrLength == buffer.remaining().toLong())
        require(transferBytes >= 0 && transferLength >= 0)
        val stdout = ByteArray(stdoutLength)
        val stderr = ByteArray(stderrLength)
        buffer.get(stdout)
        buffer.get(stderr)
        return NativeAdbOperationSnapshot(status, error, channelError, streamError, decoderError,
            shellV2, if (partitionWrite) false else exitCodeKnown,
            if (partitionWrite) 0 else exitCode, outputTruncated, stdout, stderr, kind, rebootTarget,
            delivery, observation, transferBytes, transferLength, transferLengthKnown,
            fastbootRebootTarget, fastbootCommandDelivery, fastbootFlashAwaitingConfirmation,
            fastbootFlashCommitReady, fastbootFlashCommitSequence)
    }

    private const val OPERATION_SNAPSHOT_HEADER_SIZE = 80
}
