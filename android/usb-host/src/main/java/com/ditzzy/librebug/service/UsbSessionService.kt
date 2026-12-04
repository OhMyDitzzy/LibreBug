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

package com.ditzzy.librebug.service

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.Intent
import android.content.pm.ServiceInfo
import android.hardware.usb.UsbDeviceConnection
import android.hardware.usb.UsbManager
import android.os.Build
import android.os.Handler
import android.os.IBinder
import com.ditzzy.librebug.nativebridge.AdbOperationKind
import com.ditzzy.librebug.nativebridge.FastbootRebootTarget
import android.net.Uri
import android.os.CancellationSignal
import android.os.ParcelFileDescriptor
import android.os.Looper
import android.util.Log
import androidx.core.app.NotificationCompat
import com.ditzzy.librebug.nativebridge.NativeAdbOperationSnapshot
import com.ditzzy.librebug.nativebridge.NativeUsbSession
import com.ditzzy.librebug.usb.AdbHandshakePhase
import com.ditzzy.librebug.usb.AdbIdentityStore
import com.ditzzy.librebug.usb.AdbOperationPhase
import com.ditzzy.librebug.usb.AdbConsoleCommand
import com.ditzzy.librebug.usb.validAdbTransferPath
import com.ditzzy.librebug.usb.parseAdbConsoleInput
import com.ditzzy.librebug.usb.ConsoleInput
import com.ditzzy.librebug.usb.parseConsoleInput
import com.ditzzy.librebug.usb.consoleDisplayName
import com.ditzzy.librebug.usb.UsbHostController
import com.ditzzy.librebug.usb.UsbOpenRequest
import com.ditzzy.librebug.usb.UsbProtocol
import com.ditzzy.librebug.usbhost.R
import java.util.Arrays
import java.util.concurrent.Executors

class UsbSessionService : Service() {
    private val worker = Executors.newSingleThreadExecutor()
    private val main = Handler(Looper.getMainLooper())
    private lateinit var controller: UsbHostController
    @Volatile private var lease: Lease? = null
    @Volatile private var destroyed = false
    @Volatile private var closing = false
    @Volatile private var openingToken = -1L
    @Volatile private var cancelledOperationId = 0L
    private var activeOperationId = 0L
    @Volatile private var nativeStartedOperationId = 0L
    private val operationStartLock = Any()
    private val operationUpdateLock = Any()
    private var operationUpdatePosted = false
    private var pendingOperationUpdate: (() -> Unit)? = null
    private var pollingLease: Lease? = null
    private var lastHandshakeNotification = Int.MIN_VALUE
    @Volatile private var providerOpenCancellation: CancellationSignal? = null
    @Volatile private var finalizedTransferSnapshot: Pair<Long, NativeAdbOperationSnapshot>? = null
    private var transferProviderLease: ParcelFileDescriptor? = null

    private val handshakePoll = object : Runnable {
        override fun run() {
            val current = pollingLease ?: return
            if (destroyed || closing || lease !== current || !controller.isCurrent(current.generation)) return
            when (NativeUsbSession.adbHandshakeStatus(current.id, current.generation)) {
                HANDSHAKE_RUNNING -> {
                    controller.adbHandshake(current.generation, AdbHandshakePhase.HANDSHAKING)
                    notifyHandshake(HANDSHAKE_RUNNING, getString(R.string.usb_adb_handshaking))
                    main.postDelayed(this, HANDSHAKE_POLL_INTERVAL_MS)
                }
                HANDSHAKE_AWAITING_AUTHORIZATION -> {
                    controller.adbHandshake(current.generation, AdbHandshakePhase.AWAITING_AUTHORIZATION)
                    notifyHandshake(HANDSHAKE_AWAITING_AUTHORIZATION,
                        getString(R.string.usb_adb_waiting_authorization))
                    main.postDelayed(this, HANDSHAKE_POLL_INTERVAL_MS)
                }
                HANDSHAKE_READY -> {
                    controller.adbHandshake(current.generation, AdbHandshakePhase.READY)
                    notifyHandshake(HANDSHAKE_READY, getString(R.string.usb_adb_ready))
                    main.postDelayed(this, HANDSHAKE_POLL_INTERVAL_MS)
                }
                HANDSHAKE_CANCELLED -> {
                    controller.adbHandshake(current.generation, AdbHandshakePhase.CANCELLED)
                    pollingLease = null
                }
                else -> {
                    controller.adbHandshake(current.generation, AdbHandshakePhase.FAILED)
                    val details = NativeUsbSession.adbHandshakeFailureDetails(current.id, current.generation)
                    Log.e(TAG, "ADB connection failed generation=${current.generation} details=$details")
                    notifyHandshake(HANDSHAKE_FAILED, getString(R.string.usb_adb_handshake_failed))
                    pollingLease = null
                }
            }
        }
    }

    private class Lease(val connection: UsbDeviceConnection, val id: Long, val generation: Long) {
        fun close() {
            try { NativeUsbSession.cancelAdbHandshake(id, generation) }
            finally {
                try { NativeUsbSession.closeSession(id, generation) }
                finally { connection.close() }
            }
        }
    }

    override fun onCreate() {
        super.onCreate()
        controller = UsbHostController.get(this)
        controller.serviceCreated(::closeConnection, ::writeShellInput, ::resizeShell) {
            synchronized(operationStartLock) {
                lease?.takeIf { nativeStartedOperationId == activeOperationId && activeOperationId > 0 }?.let {
                    val snapshot = NativeUsbSession.adbOperationSnapshot(it.id, it.generation)
                    activeOperationId to if (snapshot.kind in listOf(AdbOperationKind.SYNC_PUSH,
                        AdbOperationKind.SYNC_PULL, AdbOperationKind.FASTBOOT_DOWNLOAD,
                        AdbOperationKind.FASTBOOT_FLASH)) {
                        finalizedTransferSnapshot?.takeIf { result -> result.first == activeOperationId }?.second
                            ?: snapshot.copy(status = NativeUsbSession.OPERATION_RUNNING)
                    } else snapshot
                }
            }
        }
        if (Build.VERSION.SDK_INT >= 26) getSystemService(NotificationManager::class.java).createNotificationChannel(
            NotificationChannel(CHANNEL, getString(R.string.usb_notification_channel), NotificationManager.IMPORTANCE_LOW))
    }

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        val token = intent?.getLongExtra(EXTRA_GENERATION, -1) ?: -1
        if (intent != null) {
            when (intent.action) {
                ACTION_RUN_ADB_OPERATION -> {
                    startOperation(intent, token)
                    return START_NOT_STICKY
                }
                ACTION_CANCEL_ADB_OPERATION -> {
                    cancelOperation(intent, token)
                    return START_NOT_STICKY
                }
                ACTION_CONFIRM_FASTBOOT_FLASH -> {
                    confirmFastbootFlash(intent, token)
                    return START_NOT_STICKY
                }
            }
        }
        if (token > 0 && token == openingToken && !closing) return START_NOT_STICKY
        val request = controller.request(token)
        if (request == null || closing) {
            stopSelfResult(startId)
            return START_NOT_STICKY
        }
        openingToken = token
        try {
            val manager = getSystemService(UsbManager::class.java)
            val device = manager.deviceList[request.candidate.deviceName]
            check(device != null && manager.hasPermission(device)) { getString(R.string.usb_permission_failed) }
            val notification = notification(getString(R.string.usb_opening))
            if (Build.VERSION.SDK_INT >= 29) {
                startForeground(NOTIFICATION, notification, ServiceInfo.FOREGROUND_SERVICE_TYPE_CONNECTED_DEVICE)
            } else startForeground(NOTIFICATION, notification)
        } catch (_: RuntimeException) {
            controller.fail(token, getString(R.string.usb_service_failed))
            stopSelfResult(startId)
            return START_NOT_STICKY
        }
        worker.execute { openConnection(request) }
        return START_NOT_STICKY
    }

    private fun startOperation(intent: Intent, token: Long) {
        val operationId = intent.getLongExtra(EXTRA_OPERATION_ID, -1)
        val input = intent.getStringExtra(EXTRA_COMMAND_INPUT)
        val uriText = intent.getStringExtra(EXTRA_TRANSFER_URI)
        val command = if (uriText != null) {
            val uri = runCatching { Uri.parse(uriText) }.getOrNull()
            val path = intent.getStringExtra(EXTRA_REMOTE_PATH)
            val kind = AdbOperationKind.values().getOrNull(intent.getIntExtra(EXTRA_TRANSFER_KIND, -1))
            when {
                uri?.scheme != "content" -> null
                kind == AdbOperationKind.FASTBOOT_DOWNLOAD && path == null -> {
                    val request = input?.let(::parseConsoleInput) as? ConsoleInput.FastbootDownload
                    val name = intent.getStringExtra(EXTRA_TRANSFER_NAME)
                    if (request != null && name != null && name.isNotBlank() && name.length <= 256)
                        AdbConsoleCommand.FastbootDownload(uri, consoleDisplayName(name), request.timeouts) else null
                }
                kind == AdbOperationKind.FASTBOOT_FLASH && path == null -> {
                    val request = input?.let(::parseConsoleInput) as? ConsoleInput.FastbootFlash
                    val name = intent.getStringExtra(EXTRA_TRANSFER_NAME)
                    if (request != null && name != null && name.isNotBlank() && name.length <= 256)
                        AdbConsoleCommand.FastbootFlash(uri, consoleDisplayName(name), request.partition,
                            request.slotPolicy, request.timeouts) else null
                }
                path != null && validAdbTransferPath(path) &&
                    kind in listOf(AdbOperationKind.SYNC_PUSH, AdbOperationKind.SYNC_PULL) ->
                    AdbConsoleCommand.Transfer(kind!!, uri, path)
                else -> null
            }
        } else when (val parsed = input?.let(::parseConsoleInput)) {
            is ConsoleInput.Execute -> parseAdbConsoleInput(parsed.input)
            is ConsoleInput.FastbootGetvar -> AdbConsoleCommand.FastbootGetvar(parsed.variable)
            is ConsoleInput.FastbootErase -> AdbConsoleCommand.FastbootErase(parsed.partition,
                parsed.slotPolicy, parsed.timeouts)
            is ConsoleInput.FastbootReboot -> when (parsed.target) {
                null -> AdbConsoleCommand.FastbootReboot(FastbootRebootTarget.SYSTEM)
                "bootloader" -> AdbConsoleCommand.FastbootReboot(FastbootRebootTarget.BOOTLOADER)
                "fastboot" -> AdbConsoleCommand.FastbootReboot(FastbootRebootTarget.FASTBOOTD)
                else -> null
            }
            else -> null
        }
        val current = lease
        if (destroyed || operationId <= 0 || command == null || token != openingToken || closing ||
            current == null || current.generation != token || !controller.isCurrent(token) ||
            (if (command is AdbConsoleCommand.FastbootGetvar || command is AdbConsoleCommand.FastbootReboot ||
                command is AdbConsoleCommand.FastbootDownload || command is AdbConsoleCommand.FastbootFlash ||
                command is AdbConsoleCommand.FastbootErase)
                controller.state.value.selected?.spec?.protocol != UsbProtocol.FASTBOOT
             else controller.state.value.selected?.spec?.protocol != UsbProtocol.ADB ||
                controller.state.value.adbHandshakePhase != AdbHandshakePhase.READY)) {
            if (operationId > 0) {
                controller.adbOperationFailed(token, operationId, getString(if (command is AdbConsoleCommand.FastbootGetvar ||
                    command is AdbConsoleCommand.FastbootReboot || command is AdbConsoleCommand.FastbootDownload ||
                    command is AdbConsoleCommand.FastbootFlash || command is AdbConsoleCommand.FastbootErase) R.string.usb_fastboot_not_ready
                    else R.string.usb_adb_shell_not_ready))
            }
            return
        }
        val operation = controller.state.value.adbOperation
        if (operation?.operationId != operationId || operation.kind != command.kind ||
            operation.input != intent.getStringExtra(EXTRA_COMMAND_INPUT) || activeOperationId == operationId) return
        cancelledOperationId = if (controller.state.value.adbOperation?.phase ==
            AdbOperationPhase.CANCELLING) operationId else 0L
        activeOperationId = operationId
        worker.execute { runOperation(current, operationId, command) }
    }

    private fun cancelOperation(intent: Intent, token: Long) {
        val operationId = intent.getLongExtra(EXTRA_OPERATION_ID, -1)
        val current = lease ?: return
        if (operationId <= 0 || operationId != activeOperationId || current.generation != token ||
            !controller.isCurrent(token)) return
        synchronized(operationStartLock) {
            cancelledOperationId = operationId
            providerOpenCancellation?.cancel()
            if (nativeStartedOperationId == operationId) {
                try { NativeUsbSession.cancelAdbOperation(current.id, current.generation) }
                catch (error: RuntimeException) { Log.w(TAG, "Could not request operation cancellation", error) }
                catch (_: LinkageError) { }
            }
        }
    }

    private fun confirmFastbootFlash(intent: Intent, token: Long) {
        val operationId = intent.getLongExtra(EXTRA_OPERATION_ID, -1)
        val current = lease ?: return
        val operation = controller.state.value.adbOperation
        if (operationId <= 0 || operationId != activeOperationId || current.generation != token ||
            !controller.isCurrent(token) || operation?.operationId != operationId ||
            operation.kind !in listOf(AdbOperationKind.FASTBOOT_FLASH, AdbOperationKind.FASTBOOT_ERASE) || !operation.fastbootFlashAwaitingConfirmation ||
            nativeStartedOperationId != operationId) return
        try {
            val result = NativeUsbSession.confirmFastbootFlash(current.id, current.generation,
                intent.getBooleanExtra(EXTRA_FLASH_APPROVE, false))
            if (result != 0) Log.w(TAG, "Fastboot partition confirmation was rejected code=$result")
        } catch (error: RuntimeException) {
            Log.e(TAG, "Could not submit Fastboot partition confirmation", error)
        } catch (_: LinkageError) { }
    }

    private fun shellLease(token: Long, operationId: Long): Lease? {
        val current = lease ?: return null
        val operation = controller.state.value.adbOperation ?: return null
        return current.takeIf {
            !destroyed && !closing && token == current.generation && controller.isCurrent(token) &&
                activeOperationId == operationId && nativeStartedOperationId == operationId &&
                cancelledOperationId != operationId && operation.operationId == operationId &&
                operation.interactiveShell && operation.kind == AdbOperationKind.SHELL &&
                operation.phase == AdbOperationPhase.RUNNING
        }
    }

    private fun writeShellInput(token: Long, operationId: Long, data: ByteArray): Boolean =
        synchronized(operationStartLock) {
            val current = shellLease(token, operationId) ?: return@synchronized false
            try { NativeUsbSession.writeAdbShellInput(current.id, token, data) == 0 }
            catch (_: RuntimeException) { false }
            catch (_: LinkageError) { false }
        }

    private fun resizeShell(token: Long, operationId: Long, rows: Int, columns: Int): Boolean =
        synchronized(operationStartLock) {
            val current = shellLease(token, operationId) ?: return@synchronized false
            try { NativeUsbSession.resizeAdbShell(current.id, token, rows, columns) == 0 }
            catch (_: RuntimeException) { false }
            catch (_: LinkageError) { false }
        }

    private fun runOperation(current: Lease, operationId: Long, command: AdbConsoleCommand) {
        if (destroyed || closing || !controller.isCurrent(current.generation)) return
        var prepared: ParcelFileDescriptor? = null
        val start = try {
        if (command is AdbConsoleCommand.Transfer || command is AdbConsoleCommand.FastbootDownload ||
            command is AdbConsoleCommand.FastbootFlash) {
                val signal = CancellationSignal()
                providerOpenCancellation = signal
                try {
                    if (cancelledOperationId == operationId || destroyed || closing ||
                        !controller.isCurrent(current.generation)) signal.cancel()
                    val uri = when (command) {
                        is AdbConsoleCommand.Transfer -> command.uri
                        is AdbConsoleCommand.FastbootDownload -> command.uri
                        else -> (command as AdbConsoleCommand.FastbootFlash).uri
                    }
                    val mode = if (command !is AdbConsoleCommand.Transfer || command.transferKind == AdbOperationKind.SYNC_PUSH) "r" else "wt"
                    prepared = contentResolver.openFileDescriptor(uri, mode, signal)
                    checkNotNull(prepared) { "Provider did not open the document" }
                } finally {
                    providerOpenCancellation = null
                }
            }
            synchronized(operationStartLock) {
                if (cancelledOperationId == operationId || destroyed || closing ||
                    !controller.isCurrent(current.generation)) {
                    postOperationUpdate { controller.adbOperationCancelledBeforeStart(current.generation, operationId) }
                    return
                }
                val result = when (command) {
                    is AdbConsoleCommand.FastbootGetvar -> NativeUsbSession.startFastbootGetvar(
                        current.id, current.generation, command.variable)
                    is AdbConsoleCommand.FastbootReboot -> NativeUsbSession.startFastbootReboot(
                        current.id, current.generation, command.target)
                    is AdbConsoleCommand.FastbootDownload -> NativeUsbSession.startFastbootDownload(
                        current.id, current.generation, checkNotNull(prepared).fd, command.timeouts)
                    is AdbConsoleCommand.FastbootErase -> NativeUsbSession.startFastbootErase(
                        current.id, current.generation, command.partition, command.slotPolicy, command.timeouts)
                    is AdbConsoleCommand.FastbootFlash -> NativeUsbSession.startFastbootFlash(
                        current.id, current.generation, checkNotNull(prepared).fd, command.partition,
                        command.slotPolicy, command.timeouts)
                    is AdbConsoleCommand.Shell -> NativeUsbSession.startAdbShell(current.id, current.generation, command.command)
                    is AdbConsoleCommand.Reboot -> NativeUsbSession.startAdbReboot(current.id, current.generation, command.target)
                    is AdbConsoleCommand.Transfer -> NativeUsbSession.startAdbSync(current.id, current.generation,
                        command.transferKind, checkNotNull(prepared).fd, command.remotePath)
                }
                if (result == 0) {
                    nativeStartedOperationId = operationId
                    // Native duplicates this borrowed FD synchronously. Keep the provider's
                    // error channel until native has closed its copy and reached terminal status.
                    finalizedTransferSnapshot = null
                    transferProviderLease = prepared
                    prepared = null
                }
                result
            }
        } catch (error: Exception) {
            Log.e(TAG, "Could not start ADB operation generation=${current.generation}", error)
            if (cancelledOperationId == operationId) {
                postOperationUpdate { controller.adbOperationCancelledBeforeStart(current.generation, operationId) }
            } else postOperationFailure(current.generation, operationId,
                    getString(if (command is AdbConsoleCommand.FastbootDownload) R.string.usb_fastboot_download_start_failed
                        else if (command is AdbConsoleCommand.FastbootFlash) R.string.usb_fastboot_flash_start_failed
                        else if (command is AdbConsoleCommand.FastbootErase) R.string.usb_fastboot_erase_start_failed
                        else if (command is AdbConsoleCommand.FastbootGetvar || command is AdbConsoleCommand.FastbootReboot) R.string.usb_fastboot_start_failed
                    else R.string.usb_adb_shell_start_failed, -1))
            return
        } catch (_: LinkageError) {
            postOperationFailure(current.generation, operationId,
                    getString(if (command is AdbConsoleCommand.FastbootDownload) R.string.usb_fastboot_download_start_failed
                        else if (command is AdbConsoleCommand.FastbootFlash) R.string.usb_fastboot_flash_start_failed
                        else if (command is AdbConsoleCommand.FastbootErase) R.string.usb_fastboot_erase_start_failed
                        else if (command is AdbConsoleCommand.FastbootGetvar || command is AdbConsoleCommand.FastbootReboot) R.string.usb_fastboot_start_failed
                    else R.string.usb_adb_shell_start_failed, -1))
            return
        } finally {
            try { prepared?.close() } catch (_: Exception) { }
        }
        if (start != 0) {
            postOperationFailure(current.generation, operationId,
                if (start == -12 && command is AdbConsoleCommand.Shell && command.command.isEmpty())
                    getString(R.string.usb_adb_interactive_unsupported)
                else getString(if (command is AdbConsoleCommand.FastbootDownload) R.string.usb_fastboot_download_start_failed
                    else if (command is AdbConsoleCommand.FastbootFlash) R.string.usb_fastboot_flash_start_failed
                    else if (command is AdbConsoleCommand.FastbootErase) R.string.usb_fastboot_erase_start_failed
                    else if (command is AdbConsoleCommand.FastbootGetvar || command is AdbConsoleCommand.FastbootReboot) R.string.usb_fastboot_start_failed
                    else R.string.usb_adb_shell_start_failed, start))
            return
        }

        if (cancelledOperationId == operationId) {
            try { NativeUsbSession.cancelAdbOperation(current.id, current.generation) }
            catch (_: RuntimeException) { }
            catch (_: LinkageError) { }
        }
        var lastStatus = -1
        var lastStdoutSize = -1
        var lastStderrSize = -1
        var lastTruncated = false
        var lastDelivery = -1
        var lastObservation = -1
        var lastFastbootDelivery = -1
        var lastFastbootFlashConfirmation = false
        var lastFastbootFlashCommitReady = false
        var lastFastbootFlashCommitSequence = 0
        var lastPublishedFastbootFlashCommitSequence = 0
        var providerFailedBeforeFlash = false
        var lastTransferBytes = -1L
        val interactive = command is AdbConsoleCommand.Shell && command.command.isEmpty()
        var lastStdout = byteArrayOf()
        var lastStderr = byteArrayOf()
        var lastExitKnown = false
        while (!destroyed && !closing && controller.isCurrent(current.generation)) {
            val snapshot = try {
                NativeUsbSession.adbOperationSnapshot(current.id, current.generation)
            } catch (error: RuntimeException) {
                Log.e(TAG, "Could not read ADB operation status generation=${current.generation}", error)
                postOperationFailure(current.generation, operationId,
                    operationStatusFailure(command))
                main.post { closeConnection() }
                return
            } catch (_: LinkageError) {
                postOperationFailure(current.generation, operationId,
                    operationStatusFailure(command))
                main.post { closeConnection() }
                return
            }

            var publishedSnapshot = snapshot
            if (snapshot.kind == AdbOperationKind.FASTBOOT_FLASH && snapshot.fastbootFlashCommitReady &&
                snapshot.fastbootFlashCommitSequence != lastFastbootFlashCommitSequence) {
                lastFastbootFlashCommitSequence = snapshot.fastbootFlashCommitSequence
                val providerOkay = try {
                    checkNotNull(transferProviderLease).checkError()
                    true
                } catch (_: Exception) {
                    providerFailedBeforeFlash = true
                    false
                }
                try {
                    val result = NativeUsbSession.confirmFastbootFlash(current.id, current.generation, providerOkay)
                    if (result != 0) Log.w(TAG, "Fastboot flash provider gate was rejected code=$result")
                } catch (error: RuntimeException) {
                    Log.e(TAG, "Could not submit Fastboot flash provider result", error)
                    providerFailedBeforeFlash = true
                } catch (_: LinkageError) {
                    providerFailedBeforeFlash = true
                }
            }
            if (snapshot.status in listOf(NativeUsbSession.OPERATION_COMPLETE,
                    NativeUsbSession.OPERATION_FAILED, NativeUsbSession.OPERATION_CANCELLED)) {
                val provider = transferProviderLease
                transferProviderLease = null
                if (provider != null) {
                    if (snapshot.kind != AdbOperationKind.FASTBOOT_FLASH) {
                        try { provider.checkError() }
                        catch (_: Exception) {
                            publishedSnapshot = snapshot.copy(status = NativeUsbSession.OPERATION_FAILED, error = PROVIDER_ERROR)
                        }
                    }
                    // Flash checks the provider at each commit gate before writing a partition.
                    try { provider.close() }
                    catch (_: Exception) {
                        if (snapshot.kind != AdbOperationKind.FASTBOOT_FLASH) {
                            publishedSnapshot = publishedSnapshot.copy(status = NativeUsbSession.OPERATION_FAILED,
                                error = PROVIDER_ERROR)
                        }
                    }
                }
                if (providerFailedBeforeFlash) {
                    publishedSnapshot = publishedSnapshot.copy(status = NativeUsbSession.OPERATION_FAILED,
                        error = PROVIDER_ERROR)
                }
            }
            if (snapshot.kind in listOf(AdbOperationKind.SYNC_PUSH, AdbOperationKind.SYNC_PULL,
                    AdbOperationKind.FASTBOOT_DOWNLOAD, AdbOperationKind.FASTBOOT_FLASH) &&
                publishedSnapshot.status in listOf(NativeUsbSession.OPERATION_COMPLETE,
                    NativeUsbSession.OPERATION_FAILED, NativeUsbSession.OPERATION_CANCELLED)) {
                finalizedTransferSnapshot = operationId to publishedSnapshot
            }
            if (publishedSnapshot.status != lastStatus || publishedSnapshot.stdout.size != lastStdoutSize ||
                publishedSnapshot.stderr.size != lastStderrSize || publishedSnapshot.outputTruncated != lastTruncated ||
                publishedSnapshot.rebootDelivery.ordinal != lastDelivery || publishedSnapshot.rebootObservation.ordinal != lastObservation ||
                publishedSnapshot.fastbootCommandDelivery?.ordinal != lastFastbootDelivery ||
                publishedSnapshot.fastbootFlashAwaitingConfirmation != lastFastbootFlashConfirmation ||
                publishedSnapshot.fastbootFlashCommitReady != lastFastbootFlashCommitReady ||
                publishedSnapshot.fastbootFlashCommitSequence != lastPublishedFastbootFlashCommitSequence ||
                publishedSnapshot.transferBytes != lastTransferBytes || interactive &&
                    (!publishedSnapshot.stdout.contentEquals(lastStdout) || !publishedSnapshot.stderr.contentEquals(lastStderr) ||
                        publishedSnapshot.exitCodeKnown != lastExitKnown)) {
                postOperationSnapshot(current.generation, operationId, publishedSnapshot)
                lastStatus = publishedSnapshot.status
                lastStdoutSize = publishedSnapshot.stdout.size
                lastStderrSize = publishedSnapshot.stderr.size
                lastTruncated = publishedSnapshot.outputTruncated
                lastDelivery = publishedSnapshot.rebootDelivery.ordinal
                lastObservation = publishedSnapshot.rebootObservation.ordinal
                lastFastbootDelivery = publishedSnapshot.fastbootCommandDelivery?.ordinal ?: -1
                lastFastbootFlashConfirmation = publishedSnapshot.fastbootFlashAwaitingConfirmation
                lastFastbootFlashCommitReady = publishedSnapshot.fastbootFlashCommitReady
                lastPublishedFastbootFlashCommitSequence = publishedSnapshot.fastbootFlashCommitSequence
                lastTransferBytes = publishedSnapshot.transferBytes
                if (interactive) {
                    lastStdout = publishedSnapshot.stdout
                    lastStderr = publishedSnapshot.stderr
                    lastExitKnown = publishedSnapshot.exitCodeKnown
                }
            }
            if (publishedSnapshot.status in listOf(NativeUsbSession.OPERATION_COMPLETE,
                    NativeUsbSession.OPERATION_FAILED, NativeUsbSession.OPERATION_CANCELLED)) {
                val fastbootRebootTerminal = publishedSnapshot.kind == AdbOperationKind.FASTBOOT_REBOOT &&
                    (publishedSnapshot.status == NativeUsbSession.OPERATION_COMPLETE ||
                     publishedSnapshot.status == NativeUsbSession.OPERATION_CANCELLED ||
                     publishedSnapshot.status == NativeUsbSession.OPERATION_FAILED &&
                        publishedSnapshot.error != NativeUsbSession.OPERATION_REMOTE_FAILURE)
                val fastbootGetvarTerminal = publishedSnapshot.kind == AdbOperationKind.FASTBOOT_GETVAR &&
                    (publishedSnapshot.status == NativeUsbSession.OPERATION_CANCELLED ||
                     publishedSnapshot.status == NativeUsbSession.OPERATION_FAILED &&
                        publishedSnapshot.error != NativeUsbSession.OPERATION_REMOTE_FAILURE)
                val fastbootDownloadTerminal = publishedSnapshot.kind == AdbOperationKind.FASTBOOT_DOWNLOAD &&
                    (publishedSnapshot.status == NativeUsbSession.OPERATION_CANCELLED ||
                     publishedSnapshot.status == NativeUsbSession.OPERATION_FAILED &&
                        publishedSnapshot.error != NativeUsbSession.OPERATION_REMOTE_FAILURE &&
                        publishedSnapshot.error != NativeUsbSession.OPERATION_INVALID_ARGUMENT)
                val fastbootFlashTerminal = publishedSnapshot.kind in
                    listOf(AdbOperationKind.FASTBOOT_FLASH, AdbOperationKind.FASTBOOT_ERASE) &&
                    (publishedSnapshot.status == NativeUsbSession.OPERATION_CANCELLED &&
                        publishedSnapshot.error != NativeUsbSession.OPERATION_INVALID_ARGUMENT ||
                     publishedSnapshot.status == NativeUsbSession.OPERATION_FAILED &&
                        publishedSnapshot.error != NativeUsbSession.OPERATION_REMOTE_FAILURE &&
                        publishedSnapshot.error != NativeUsbSession.OPERATION_INVALID_ARGUMENT &&
                        publishedSnapshot.error != NativeUsbSession.OPERATION_PROVIDER_IO)
                if (fastbootRebootTerminal || fastbootGetvarTerminal || fastbootDownloadTerminal || fastbootFlashTerminal) {
                    // The Fastboot command ended or lost certainty; require a fresh session before continuing.
                    postOperationUpdate {
                        if (!destroyed && lease === current && controller.isCurrent(current.generation)) {
                            controller.adbOperationSnapshot(current.generation, operationId, publishedSnapshot)
                            controller.disconnect(if (fastbootDownloadTerminal || fastbootFlashTerminal)
                                getString(R.string.usb_fastboot_transfer_session_closed) else null)
                        }
                    }
                }
                return
            }
            try { Thread.sleep(OPERATION_POLL_INTERVAL_MS) }
            catch (_: InterruptedException) {
                Thread.currentThread().interrupt()
                try { NativeUsbSession.cancelAdbOperation(current.id, current.generation) } catch (_: RuntimeException) {}
                return
            }
        }
    }

    private fun postOperationSnapshot(generation: Long, operationId: Long,
                                  snapshot: NativeAdbOperationSnapshot) {
        postOperationUpdate {
            if (!destroyed && controller.isCurrent(generation)) {
                controller.adbOperationSnapshot(generation, operationId, snapshot)
            }
        }
    }

    private fun postOperationFailure(generation: Long, operationId: Long, message: String) {
        postOperationUpdate {
            if (!destroyed && controller.isCurrent(generation)) {
                controller.adbOperationFailed(generation, operationId, message)
            }
        }
    }

    private fun operationStatusFailure(command: AdbConsoleCommand): String = when (command) {
        is AdbConsoleCommand.FastbootReboot -> getString(R.string.usb_fastboot_reboot_failed,
            getString(R.string.usb_fastboot_reboot_uncertain), -1, -1)
        is AdbConsoleCommand.FastbootDownload -> getString(R.string.usb_fastboot_download_failed, -1, -1, 0)
        is AdbConsoleCommand.FastbootFlash -> getString(R.string.usb_fastboot_flash_failed, -1, -1, 0)
        is AdbConsoleCommand.FastbootErase -> getString(R.string.usb_fastboot_erase_uncertain)
        is AdbConsoleCommand.FastbootGetvar -> getString(R.string.usb_fastboot_status_failed)
        else -> getString(R.string.usb_adb_shell_status_failed)
    }

    private fun postOperationUpdate(update: () -> Unit) {
        synchronized(operationUpdateLock) {
            pendingOperationUpdate = update
            if (operationUpdatePosted) return
            operationUpdatePosted = true
        }
        main.post {
            val latest = synchronized(operationUpdateLock) {
                operationUpdatePosted = false
                pendingOperationUpdate.also { pendingOperationUpdate = null }
            }
            latest?.invoke()
        }
    }

    private fun openConnection(request: UsbOpenRequest) {
        if (destroyed || !controller.isCurrent(request.generation)) return
        var connection: UsbDeviceConnection? = null
        var nativeId = 0L
        var stage = "device lookup"
        try {
            val manager = getSystemService(UsbManager::class.java)
            val device = manager.deviceList[request.candidate.deviceName] ?: error(getString(R.string.usb_detached))
            check(manager.hasPermission(device)) { getString(R.string.usb_permission_denied) }
            stage = "UsbManager.openDevice"
            Log.i(TAG, "Opening device=${request.candidate.deviceName} protocol=${request.candidate.spec.protocol.label} interface=${request.candidate.spec.number} alternate=${request.candidate.spec.alternate} generation=${request.generation}")
            connection = manager.openDevice(device) ?: error(getString(R.string.usb_open_failed))
            val fd = connection.fileDescriptor
            check(fd >= 0) { getString(R.string.usb_open_failed) }
            val spec = request.candidate.spec
            stage = "NativeBridge.openSession"
            Log.i(TAG, "UsbManager opened device=${request.candidate.deviceName} fdValid=${fd >= 0}; opening native interface")
            nativeId = NativeUsbSession.openSession(fd, spec.number, spec.alternate,
                spec.input, spec.output, spec.protocol.code, request.generation)
            Log.i(TAG, "Native interface open returned id=$nativeId generation=${request.generation}")
            check(nativeId > 0) { nativeError(nativeId) }
            if (spec.protocol == UsbProtocol.ADB) {
                stage = "ADB host identity"
                val identity = AdbIdentityStore(this).loadOrCreatePkcs8()
                try {
                    stage = "ADB handshake"
                    val result = NativeUsbSession.startAdbHandshake(nativeId, request.generation, identity)
                    check(result == 0) { nativeError(result.toLong()) }
                } finally {
                    Arrays.fill(identity, 0)
                }
            }
            val opened = Lease(connection, nativeId, request.generation)
            connection = null
            nativeId = 0
            if (destroyed || !controller.isCurrent(request.generation)) {
                opened.close()
                return
            }
            lease = opened
            Log.i(TAG, "USB interface open device=${request.candidate.deviceName} generation=${request.generation}")
            main.post {
                if (!destroyed && controller.isCurrent(request.generation)) {
                    controller.opened(request.generation)
                    getSystemService(NotificationManager::class.java).notify(NOTIFICATION,
                        notification(getString(R.string.usb_connection_open)))
                    if (request.candidate.spec.protocol == UsbProtocol.ADB) {
                        pollingLease = opened
                        lastHandshakeNotification = Int.MIN_VALUE
                        controller.adbHandshake(request.generation, AdbHandshakePhase.HANDSHAKING)
                        main.removeCallbacks(handshakePoll)
                        main.post(handshakePoll)
                    }
                }
            }
        } catch (error: Exception) {
            Log.e(TAG, "USB open failed at stage=$stage device=${request.candidate.deviceName} generation=${request.generation}", error)
            failed(request.generation, error.message ?: getString(R.string.usb_open_failed))
        } catch (_: LinkageError) {
            Log.e(TAG, "USB native bridge unavailable device=${request.candidate.deviceName} generation=${request.generation}")
            failed(request.generation, getString(R.string.usb_native_unavailable))
        } finally {
            try { if (nativeId > 0) NativeUsbSession.closeSession(nativeId, request.generation) }
            finally { connection?.close() }
        }
    }

    private fun failed(token: Long, message: String) {
        main.post {
            if (!destroyed && controller.isCurrent(token)) {
                controller.fail(token, message)
                closeConnection()
            }
        }
    }

    private fun closeConnection() {
        if (closing || destroyed) return
        main.removeCallbacks(handshakePoll)
        pollingLease = null
        lastHandshakeNotification = Int.MIN_VALUE
        Log.i(TAG, "Closing USB session generation=$openingToken")
        closing = true
        providerOpenCancellation?.cancel()
        lease?.let { current ->
            try { NativeUsbSession.cancelAdbOperation(current.id, current.generation) }
            catch (_: RuntimeException) { }
        }
        worker.execute {
            try { lease?.close() }
            finally {
                releaseTransferProvider()
                lease = null
                main.post {
                    if (!destroyed) {
                        stopForeground(STOP_FOREGROUND_REMOVE)
                        stopSelf()
                    }
                }
            }
        }
    }

    override fun onDestroy() {
        main.removeCallbacks(handshakePoll)
        pollingLease = null
        lastHandshakeNotification = Int.MIN_VALUE
        Log.w(TAG, "USB session service destroyed generation=$openingToken")
        destroyed = true
        providerOpenCancellation?.cancel()
        lease?.let { current ->
            try { NativeUsbSession.cancelAdbOperation(current.id, current.generation) }
            catch (_: RuntimeException) { }
            catch (_: LinkageError) { }
        }
        // Cleanup follows any queued open; the UI stays busy until both descriptors are closed.
        worker.execute {
            try { lease?.close() }
            finally {
                releaseTransferProvider()
                lease = null
                main.post { controller.serviceDestroyed(openingToken) }
            }
        }
        worker.shutdown()
        super.onDestroy()
    }

    private fun nativeError(code: Long): String = when (code.toInt()) {
        -3 -> getString(R.string.usb_native_access)
        -4 -> getString(R.string.usb_detached)
        -5, -2 -> getString(R.string.usb_interface_changed)
        -6 -> getString(R.string.usb_busy)
        else -> getString(R.string.usb_native_failed, code)
    }

    private fun releaseTransferProvider() {
        val provider = transferProviderLease ?: return
        transferProviderLease = null
        try { provider.checkError() } catch (_: Exception) { }
        try { provider.close() } catch (_: Exception) { }
    }

    private fun notifyHandshake(status: Int, message: String) {
        if (lastHandshakeNotification == status) return
        lastHandshakeNotification = status
        getSystemService(NotificationManager::class.java).notify(NOTIFICATION, notification(message))
    }

    private fun notification(message: String): Notification {
        val open = packageManager.getLaunchIntentForPackage(packageName)?.let {
            PendingIntent.getActivity(this, 0, it,
                PendingIntent.FLAG_UPDATE_CURRENT or PendingIntent.FLAG_IMMUTABLE)
        }
        val builder = NotificationCompat.Builder(this, CHANNEL)
            .setSmallIcon(R.drawable.ic_usb)
            .setContentTitle(getString(R.string.usb_notification_title))
            .setContentText(message).setOngoing(true)
            .setPriority(NotificationCompat.PRIORITY_LOW)
        if (open != null) builder.setContentIntent(open)
        return builder.build()
    }

    override fun onBind(intent: Intent?): IBinder? = null
    companion object {
        const val EXTRA_GENERATION = "com.ditzzy.librebug.GENERATION"
        const val EXTRA_OPERATION_ID = "com.ditzzy.librebug.OPERATION_ID"
        const val EXTRA_COMMAND_INPUT = "com.ditzzy.librebug.COMMAND_INPUT"
        const val EXTRA_TRANSFER_URI = "com.ditzzy.librebug.TRANSFER_URI"
        const val EXTRA_TRANSFER_KIND = "com.ditzzy.librebug.TRANSFER_KIND"
        const val EXTRA_TRANSFER_NAME = "com.ditzzy.librebug.TRANSFER_NAME"
        const val EXTRA_REMOTE_PATH = "com.ditzzy.librebug.REMOTE_PATH"
        const val EXTRA_FLASH_APPROVE = "com.ditzzy.librebug.FLASH_APPROVE"
        const val ACTION_RUN_ADB_OPERATION = "com.ditzzy.librebug.action.RUN_ADB_OPERATION"
        const val ACTION_CANCEL_ADB_OPERATION = "com.ditzzy.librebug.action.CANCEL_ADB_OPERATION"
        const val ACTION_CONFIRM_FASTBOOT_FLASH = "com.ditzzy.librebug.action.CONFIRM_FASTBOOT_FLASH"
        private const val PROVIDER_ERROR = 12
        private const val TAG = "LibreBugUsb"
        private const val CHANNEL = "usb_connection"
        private const val NOTIFICATION = 1
        private const val HANDSHAKE_POLL_INTERVAL_MS = 250L
        private const val HANDSHAKE_RUNNING = 1
        private const val HANDSHAKE_AWAITING_AUTHORIZATION = 2
        private const val HANDSHAKE_READY = 3
        private const val HANDSHAKE_FAILED = 4
        private const val HANDSHAKE_CANCELLED = 5
        private const val OPERATION_POLL_INTERVAL_MS = 100L
    }
}
