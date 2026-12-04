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

import android.app.PendingIntent
import android.content.BroadcastReceiver
import android.content.ClipData
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.content.pm.PackageManager
import android.hardware.usb.UsbDevice
import android.hardware.usb.UsbManager
import android.net.Uri
import android.os.Build
import android.util.Log
import androidx.core.content.ContextCompat
import com.ditzzy.librebug.service.UsbSessionService
import com.ditzzy.librebug.nativebridge.AdbOperationKind
import com.ditzzy.librebug.nativebridge.AdbRebootTarget
import com.ditzzy.librebug.nativebridge.AdbRebootDelivery
import com.ditzzy.librebug.nativebridge.AdbRebootObservation
import com.ditzzy.librebug.nativebridge.NativeAdbOperationSnapshot
import com.ditzzy.librebug.nativebridge.NativeUsbSession
import com.ditzzy.librebug.nativebridge.FastbootRebootTarget
import com.ditzzy.librebug.nativebridge.FastbootCommandDelivery
import com.ditzzy.librebug.nativebridge.FastbootSlotPolicy
import com.ditzzy.librebug.nativebridge.FastbootTimeouts
import com.ditzzy.librebug.usbhost.R

class UsbHostController private constructor(private val context: Context) {
    private val manager = context.getSystemService(UsbManager::class.java)
    private val lifecycle = UsbSessionLifecycle(
        context.packageManager.hasSystemFeature(PackageManager.FEATURE_USB_HOST))
    val state = lifecycle.state
    val runtimeId: String = java.util.UUID.randomUUID().toString()
    fun clearAdbHistory() = lifecycle.clearAdbHistory()
    private val attachments = UsbAttachmentRegistry()
    private var permissionIntent: PendingIntent? = null
    private var closeSession: (() -> Unit)? = null
    private var operationSnapshot: (() -> Pair<Long, NativeAdbOperationSnapshot>?)? = null
    private var shellInput: ((Long, Long, ByteArray) -> Boolean)? = null
    private var shellResize: ((Long, Long, Int, Int) -> Boolean)? = null

    private val usbEvents = object : BroadcastReceiver() {
        override fun onReceive(context: Context, intent: Intent) {
            val device = deviceExtra(intent) ?: return
            if (intent.action == UsbManager.ACTION_USB_DEVICE_DETACHED) {
                Log.w(TAG, "USB detached device=${device.deviceName} vid=${device.vendorId} pid=${device.productId} selected=${state.value.selected?.deviceName}")
                attachments.detached(device.deviceName)
                if (state.value.selected?.deviceName == device.deviceName) {
                    disconnect(context.getString(R.string.usb_detached_broadcast), detached = true)
                }
            } else if (intent.action == UsbManager.ACTION_USB_DEVICE_ATTACHED) {
                // A repeated attach notification must not close the live session.
                val attachment = attachments.attached(device.deviceName)
                Log.i(TAG, "USB attached device=${device.deviceName} vid=${device.vendorId} pid=${device.productId} new=${attachment.isNew}")
                if (attachment.isNew && state.value.selected?.let {
                        it.deviceName == device.deviceName && it.attachment != attachment.epoch
                    } == true) {
                    disconnect(context.getString(R.string.usb_attachment_replaced))
                }
            }
            refresh()
        }
    }

    init {
        ContextCompat.registerReceiver(context, usbEvents, IntentFilter().apply {
            addAction(UsbManager.ACTION_USB_DEVICE_ATTACHED)
            addAction(UsbManager.ACTION_USB_DEVICE_DETACHED)
        }, ContextCompat.RECEIVER_NOT_EXPORTED)
        refresh()
    }

    fun refresh() {
        refreshDevices()
    }

    private fun refreshDevices(): List<UsbDevice>? {
        try {
            val devices = manager.deviceList.values.toList()
            attachments.retainPresent(devices.map { it.deviceName }.toSet())
            val candidates = devices.flatMap { device ->
                val attachment = attachments.observe(device.deviceName)
                (0 until device.interfaceCount).mapNotNull { index ->
                    val face = device.getInterface(index)
                    val spec = UsbInterfaceSelector.select(InterfaceDescriptor(
                        face.id, face.alternateSetting, face.interfaceClass, face.interfaceSubclass,
                        face.interfaceProtocol, (0 until face.endpointCount).map { e ->
                            face.getEndpoint(e).let { EndpointDescriptor(it.address, it.type, it.maxPacketSize) }
                        })) ?: return@mapNotNull null
                    val label = (device.productName ?: context.getString(R.string.usb_device))
                        .filterNot { it.isISOControl() }.take(80)
                    UsbCandidate(device.deviceName, attachment, label, device.vendorId, device.productId, spec)
                }
            }.distinctBy { it.key }.sortedBy { it.key }
            lifecycle.devices(candidates)
            val selected = state.value.selected
            if (selected != null && state.value.busy && state.value.phase != UsbPhase.CLOSING &&
                candidates.none { it == selected }) {
                Log.w(TAG, "Selected interface disappeared device=${selected.deviceName} interface=${selected.spec.number} protocol=${selected.spec.protocol.label}")
                disconnect(context.getString(R.string.usb_interface_disappeared), detached = true)
            }
            return devices
        } catch (error: RuntimeException) {
            Log.e(TAG, "USB enumeration failed", error)
            if (state.value.canConnect) lifecycle.failCurrent(context.getString(R.string.usb_enumeration_failed))
            return null
        }
    }

    @Suppress("DEPRECATION")
    fun runLocalAdbCommand(input: String): Boolean {
        val request = parseConsoleInput(input)?.takeIf { it.isLocal } ?: return false
        if (state.value.adbOperation?.phase in listOf(AdbOperationPhase.RUNNING, AdbOperationPhase.CANCELLING)) return false
        if (request == ConsoleInput.Help) return lifecycle.recordLocalCommand(input, ADB_CONSOLE_HELP)
        if (request == ConsoleInput.FastbootHelp) return lifecycle.recordLocalCommand(input, FASTBOOT_CONSOLE_HELP)
        if (request == ConsoleInput.Version) {
            return try {
                val info = context.packageManager.getPackageInfo(context.packageName, 0)
                val code = if (Build.VERSION.SDK_INT >= 28) info.longVersionCode else info.versionCode.toLong()
                lifecycle.recordLocalCommand(input, formatLibreBugVersion(info.versionName, code))
            } catch (_: PackageManager.NameNotFoundException) {
                lifecycle.recordLocalCommand(input, "", context.getString(R.string.usb_adb_version_unavailable))
            }
        }
        if (request !is ConsoleInput.Devices && request !is ConsoleInput.FastbootDevices) return false
        if (!state.value.hostSupported) return lifecycle.recordLocalCommand(input, "", context.getString(R.string.usb_host_unavailable))
        val devices = refreshDevices() ?: return lifecycle.recordLocalCommand(input, "",
            context.getString(R.string.usb_enumeration_failed))
        val snapshot = state.value
        return lifecycle.recordLocalCommand(input, formatAdbDevices(snapshot, usbAccess(devices),
            if (request is ConsoleInput.Devices) request.longFormat else (request as ConsoleInput.FastbootDevices).longFormat,
            if (request is ConsoleInput.FastbootDevices) UsbProtocol.FASTBOOT else UsbProtocol.ADB))
    }

    private fun usbAccess(devices: List<UsbDevice>): Map<String, AdbUsbAccess> {
        val names = state.value.devices.map { it.deviceName }.toSet()
        return devices.filter { it.deviceName in names }.associate { device ->
            val permitted = try { manager.hasPermission(device) } catch (_: RuntimeException) { false }
            val serial = if (permitted) try { device.serialNumber } catch (_: RuntimeException) { null } else null
            device.deviceName to AdbUsbAccess(permitted, serial)
        }
    }

    fun checkAdbTarget(input: String): Boolean {
        val request = parseConsoleInput(input)?.takeUnless { it.isLocal } ?: return false
        if (state.value.adbOperation?.phase in listOf(AdbOperationPhase.RUNNING, AdbOperationPhase.CANCELLING)) return false
        val devices = refreshDevices()
        val error = if (devices == null) context.getString(R.string.usb_enumeration_failed) else {
            // Serial access never requests permission. A selector cannot silently pick another session.
            val access = if (request.targetSerial != null) usbAccess(devices) else emptyMap()
            val protocol = if (request is ConsoleInput.FastbootGetvar || request is ConsoleInput.FastbootReboot ||
                request is ConsoleInput.FastbootDownload || request is ConsoleInput.FastbootFlash ||
                request is ConsoleInput.FastbootErase)
                UsbProtocol.FASTBOOT else UsbProtocol.ADB
            when (resolveUsbTargetError(state.value, access, request.targetSerial, protocol)) {
                null -> null
                AdbTargetError.NOT_READY -> context.getString(if (protocol == UsbProtocol.FASTBOOT)
                    R.string.usb_fastboot_not_ready else R.string.usb_adb_shell_not_ready)
                AdbTargetError.SERIAL_UNAVAILABLE -> context.getString(R.string.usb_adb_serial_unavailable)
                AdbTargetError.NOT_FOUND -> context.getString(if (protocol == UsbProtocol.FASTBOOT)
                    R.string.usb_fastboot_serial_not_found else R.string.usb_adb_serial_not_found)
                AdbTargetError.DIFFERENT_TARGET -> context.getString(if (protocol == UsbProtocol.FASTBOOT)
                    R.string.usb_fastboot_different_target else R.string.usb_adb_different_target)
                AdbTargetError.AMBIGUOUS -> context.getString(R.string.usb_adb_serial_ambiguous)
            }
        }
        if (error == null) return true
        lifecycle.recordLocalCommand(input, "", error)
        return false
    }

    fun connect(candidate: UsbCandidate) {
        if (!state.value.canConnect) return
        refresh()
        if (candidate !in state.value.devices) return
        val request = lifecycle.begin(candidate) ?: return
        try {
            val device = manager.deviceList[candidate.deviceName] ?: error("Device detached")
            if (manager.hasPermission(device)) launch(request)
            else {
                val intent = Intent(context, UsbPermissionReceiver::class.java).apply {
                    action = permissionAction
                    putExtra(UsbManager.EXTRA_DEVICE, device)
                    data = Uri.parse("librebug://usb-permission/${request.generation}")
                }
                permissionIntent = PendingIntent.getBroadcast(context, request.generation.toInt(), intent,
                    PendingIntent.FLAG_CANCEL_CURRENT or PendingIntent.FLAG_IMMUTABLE)
                manager.requestPermission(device, permissionIntent)
            }
        } catch (_: RuntimeException) {
            fail(request.generation, context.getString(R.string.usb_permission_failed))
        }
    }

    fun permissionResult(intent: Intent) {
        if (intent.action != permissionAction) return
        val token = intent.data?.lastPathSegment?.toLongOrNull() ?: return
        val device = deviceExtra(intent) ?: return
        val request = lifecycle.permissionRequest(token, device.deviceName) ?: return
        if (device.vendorId != request.candidate.vendorId || device.productId != request.candidate.productId) return
        permissionIntent?.cancel()
        permissionIntent = null
        refresh()
        if (!isCurrent(request.generation)) return
        try {
            val current = manager.deviceList[device.deviceName]
            val allowed = current != null && manager.hasPermission(current)
            // An immutable PendingIntent drops Android's fill-in extras; recheck the live grant.
            val granted = intent.getBooleanExtra(UsbManager.EXTRA_PERMISSION_GRANTED, allowed)
            if (!granted || !allowed) {
                fail(request.generation, context.getString(R.string.usb_permission_denied))
            } else launch(request)
        } catch (_: RuntimeException) {
            fail(request.generation, context.getString(R.string.usb_permission_failed))
        }
    }

    private fun launch(request: UsbOpenRequest) {
        if (!lifecycle.launch(request.generation)) return
        val intent = Intent(context, UsbSessionService::class.java)
            .putExtra(UsbSessionService.EXTRA_GENERATION, request.generation)
        try { ContextCompat.startForegroundService(context, intent) }
        catch (_: RuntimeException) { lifecycle.startFailed(request.generation, context.getString(R.string.usb_service_failed)) }
    }

    internal fun request(token: Long): UsbOpenRequest? = lifecycle.request(token)
    internal fun isCurrent(token: Long): Boolean = lifecycle.isCurrent(token)
    internal fun opened(token: Long) = lifecycle.opened(token)
    internal fun adbHandshake(token: Long, phase: AdbHandshakePhase) = lifecycle.adbHandshake(token, phase)
    internal fun fail(token: Long, message: String) {
        if (!isCurrent(token)) return
        cancelPermission()
        lifecycle.fail(token, message)
    }
    fun disconnect(message: String? = null, detached: Boolean = false) {
        cancelPermission()
        var snapshotUnavailable = false
        try { operationSnapshot?.invoke()?.let { (id, snapshot) ->
            adbOperationSnapshot(lifecycle.currentGeneration(), id, snapshot)
        } } catch (_: RuntimeException) { snapshotUnavailable = true }
        catch (_: LinkageError) { snapshotUnavailable = true }
        if (snapshotUnavailable) {
            state.value.adbOperation?.takeIf { it.kind == AdbOperationKind.REBOOT }?.let {
                lifecycle.updateAdbOperation(lifecycle.currentGeneration(), it.operationId, it.stdout, it.stderr,
                    false, false, 0, it.outputTruncated, it.phase,
                    rebootDelivery = AdbRebootDelivery.MAY_HAVE_BEEN_SENT, rebootFailureObserved = true)
            }
            state.value.adbOperation?.takeIf { it.kind in listOf(AdbOperationKind.FASTBOOT_REBOOT, AdbOperationKind.FASTBOOT_ERASE) }?.let {
                lifecycle.updateAdbOperation(lifecycle.currentGeneration(), it.operationId, it.stdout, it.stderr,
                    it.shellV2, it.exitCodeKnown, it.exitCode, it.outputTruncated, it.phase,
                    fastbootRebootTarget = it.fastbootRebootTarget,
                    fastbootCommandDelivery = if (it.fastbootCommandDelivery == FastbootCommandDelivery.NOT_STARTED)
                        FastbootCommandDelivery.MAY_HAVE_BEEN_SENT else it.fastbootCommandDelivery)
            }
        }
        val operation = state.value.adbOperation
        val rebootMessage = if (operation?.kind == AdbOperationKind.REBOOT &&
            operation.phase in listOf(AdbOperationPhase.RUNNING, AdbOperationPhase.CANCELLING)) {
            getRebootMessage(operation.rebootDelivery, if (detached &&
                operation.rebootDelivery == AdbRebootDelivery.SERVICE_ACCEPTED && operation.stdout.isEmpty() &&
                !operation.rebootFailureObserved)
                AdbRebootObservation.EXPECTED_DISCONNECT else AdbRebootObservation.NONE)
        } else message
        val fastbootMessage = if (operation?.kind == AdbOperationKind.FASTBOOT_REBOOT &&
            operation.phase in listOf(AdbOperationPhase.RUNNING, AdbOperationPhase.CANCELLING)) {
            getFastbootRebootMessage(operation.fastbootCommandDelivery)
        } else rebootMessage
        val eraseMessage = if (operation?.kind == AdbOperationKind.FASTBOOT_ERASE &&
            operation.phase in listOf(AdbOperationPhase.RUNNING, AdbOperationPhase.CANCELLING)) {
            context.getString(when (operation.fastbootCommandDelivery) {
                FastbootCommandDelivery.NOT_STARTED -> R.string.usb_fastboot_erase_before_command
                FastbootCommandDelivery.OKAY_RECEIVED -> R.string.usb_fastboot_erase_acknowledged
                else -> R.string.usb_fastboot_erase_uncertain
            })
        } else fastbootMessage
        lifecycle.disconnect(eraseMessage, detached)
        closeSession?.invoke()
    }

    fun runAdbCommand(input: String): Boolean {
        val request = parseConsoleInput(input) as? ConsoleInput.Execute ?: return false
        val command = parseAdbConsoleInput(request.input) ?: return false
        return startAdbRequest(command, input)
    }

    fun runFastbootCommand(input: String): Boolean {
        return when (val request = parseConsoleInput(input)) {
            is ConsoleInput.FastbootGetvar -> startAdbRequest(AdbConsoleCommand.FastbootGetvar(request.variable), input)
            is ConsoleInput.FastbootReboot -> {
                val target = when (request.target) {
                    null -> FastbootRebootTarget.SYSTEM
                    "bootloader" -> FastbootRebootTarget.BOOTLOADER
                    "fastboot" -> FastbootRebootTarget.FASTBOOTD
                    else -> return false
                }
                startAdbRequest(AdbConsoleCommand.FastbootReboot(target), input)
            }
            is ConsoleInput.FastbootErase -> startAdbRequest(AdbConsoleCommand.FastbootErase(
                request.partition, request.slotPolicy, request.timeouts), input)
            is ConsoleInput.FastbootFlash -> false
            else -> false
        }
    }

    fun runFastbootDownload(input: String, uri: Uri, generation: Long, displayName: String): Boolean {
        val request = parseConsoleInput(input) as? ConsoleInput.FastbootDownload ?: return false
        if (!lifecycle.isCurrent(generation) || uri.scheme != "content" ||
            displayName.isBlank() || displayName.length > 256) return false
        return startAdbRequest(AdbConsoleCommand.FastbootDownload(uri, consoleDisplayName(displayName), request.timeouts), input)
    }

    fun runFastbootFlash(input: String, uri: Uri, generation: Long, displayName: String): Boolean {
        val request = parseConsoleInput(input) as? ConsoleInput.FastbootFlash ?: return false
        if (!lifecycle.isCurrent(generation) || uri.scheme != "content" ||
            displayName.isBlank() || displayName.length > 256) return false
        return startAdbRequest(AdbConsoleCommand.FastbootFlash(uri, consoleDisplayName(displayName),
            request.partition, request.slotPolicy, request.timeouts), input)
    }

    fun transferGeneration(): Long = lifecycle.currentGeneration()

    fun isValidTransferPath(path: String): Boolean = validAdbTransferPath(path)

    fun runAdbTransfer(kind: AdbOperationKind, uri: Uri, remotePath: String, generation: Long,
                       displayName: String = "file", localPath: String? = null, targetSerial: String? = null): Boolean {
        if (!lifecycle.isCurrent(generation) || !validAdbTransferPath(remotePath) || uri.scheme != "content") return false
        if (kind != AdbOperationKind.SYNC_PUSH && kind != AdbOperationKind.SYNC_PULL) return false
        if (localPath != null && (kind != AdbOperationKind.SYNC_PUSH || !validManualSourcePath(localPath))) return false
        if (targetSerial != null && !validAdbSerial(targetSerial)) return false
        val host = "adb" + (targetSerial?.let { " -s ${quoteConsoleArgument(it)}" } ?: "")
        val command = if (kind == AdbOperationKind.SYNC_PUSH)
            "$host push ${localPath?.let(::quoteConsoleArgument) ?: "@file"}" else "$host pull"
        return startAdbRequest(AdbConsoleCommand.Transfer(kind, uri, remotePath, consoleDisplayName(displayName)),
            "$command ${quoteConsoleArgument(remotePath)}")
    }

    private fun startAdbRequest(command: AdbConsoleCommand, input: String): Boolean {
        if (!checkAdbTarget(input)) return false
        val token = lifecycle.currentGeneration()
        val fileTransfer = command as? AdbConsoleCommand.Transfer
        val fastbootDownload = command as? AdbConsoleCommand.FastbootDownload
        val fastbootFlash = command as? AdbConsoleCommand.FastbootFlash
        val fastbootErase = command as? AdbConsoleCommand.FastbootErase
        val operationId = lifecycle.beginAdbOperation(token, input, command.kind,
            fileTransfer?.displayName ?: fastbootDownload?.displayName ?: fastbootFlash?.displayName,
            fileTransfer?.remotePath ?: fastbootDownload?.destination ?: fastbootFlash?.partition ?: fastbootErase?.partition,
            interactiveShell = command is AdbConsoleCommand.Shell && command.command.isEmpty()) ?: return false
        val intent = Intent(context, UsbSessionService::class.java)
            .setAction(UsbSessionService.ACTION_RUN_ADB_OPERATION)
            .putExtra(UsbSessionService.EXTRA_GENERATION, token)
            .putExtra(UsbSessionService.EXTRA_OPERATION_ID, operationId)
            .putExtra(UsbSessionService.EXTRA_COMMAND_INPUT, input)
        if (command is AdbConsoleCommand.Transfer || command is AdbConsoleCommand.FastbootDownload ||
            command is AdbConsoleCommand.FastbootFlash) {
            val uri = when (command) {
                is AdbConsoleCommand.Transfer -> command.uri
                is AdbConsoleCommand.FastbootDownload -> command.uri
                else -> (command as AdbConsoleCommand.FastbootFlash).uri
            }
            intent.clipData = ClipData.newRawUri("transfer", uri)
            intent.addFlags(if (command !is AdbConsoleCommand.Transfer || command.transferKind == AdbOperationKind.SYNC_PUSH)
                Intent.FLAG_GRANT_READ_URI_PERMISSION else Intent.FLAG_GRANT_WRITE_URI_PERMISSION)
            intent.putExtra(UsbSessionService.EXTRA_TRANSFER_URI, uri.toString())
                .putExtra(UsbSessionService.EXTRA_TRANSFER_KIND, command.kind.ordinal)
            if (command is AdbConsoleCommand.Transfer) intent.putExtra(UsbSessionService.EXTRA_REMOTE_PATH, command.remotePath)
            if (command is AdbConsoleCommand.FastbootDownload || command is AdbConsoleCommand.FastbootFlash)
                intent.putExtra(UsbSessionService.EXTRA_TRANSFER_NAME,
                    if (command is AdbConsoleCommand.FastbootDownload) command.displayName else (command as AdbConsoleCommand.FastbootFlash).displayName)
        }
        return try {
            checkNotNull(context.startService(intent))
            true
        } catch (_: RuntimeException) {
            val operation = state.value.adbOperation
            if (operation?.operationId == operationId) {
                lifecycle.updateAdbOperation(token, operationId, operation.stdout, operation.stderr,
                    operation.shellV2, operation.exitCodeKnown, operation.exitCode,
                    operation.outputTruncated, AdbOperationPhase.FAILED,
                    context.getString(if (command is AdbConsoleCommand.FastbootGetvar || command is AdbConsoleCommand.FastbootReboot ||
                        command is AdbConsoleCommand.FastbootDownload || command is AdbConsoleCommand.FastbootFlash ||
                        command is AdbConsoleCommand.FastbootErase)
                        R.string.usb_fastboot_service_failed else R.string.usb_adb_shell_service_failed))
            }
            false
        }
    }

    fun sendShellLine(operationId: Long, line: String): Boolean =
        encodeShellLine(line)?.let { sendShellBytes(operationId, it) } ?: false

    fun sendShellControl(operationId: Long, control: Int): Boolean =
        control in listOf(3, 4) && sendShellBytes(operationId, byteArrayOf(control.toByte()))

    private fun sendShellBytes(operationId: Long, bytes: ByteArray): Boolean {
        if (!canSendShellInput(state.value, operationId)) return false
        return shellInput?.invoke(lifecycle.currentGeneration(), operationId, bytes) == true
    }

    fun resizeShell(operationId: Long, rows: Int, columns: Int): Boolean {
        if (!canSendShellInput(state.value, operationId) || rows !in 1..512 || columns !in 1..512) return false
        return shellResize?.invoke(lifecycle.currentGeneration(), operationId, rows, columns) == true
    }

    fun cancelAdbOperation(): Boolean {
        val operation = state.value.adbOperation ?: return false
        if (operation.phase != AdbOperationPhase.RUNNING) return false
        if (operation.kind in listOf(AdbOperationKind.FASTBOOT_FLASH, AdbOperationKind.FASTBOOT_ERASE) && operation.fastbootCommandDelivery in
            listOf(FastbootCommandDelivery.MAY_HAVE_BEEN_SENT, FastbootCommandDelivery.SENT)) return false
        val token = lifecycle.currentGeneration()
        lifecycle.cancelAdbOperation(token, operation.operationId)
        return try {
            checkNotNull(context.startService(Intent(context, UsbSessionService::class.java)
                .setAction(UsbSessionService.ACTION_CANCEL_ADB_OPERATION)
                .putExtra(UsbSessionService.EXTRA_GENERATION, token)
                .putExtra(UsbSessionService.EXTRA_OPERATION_ID, operation.operationId)))
            true
        } catch (_: RuntimeException) {
            lifecycle.adbOperationCancelFailed(token, operation.operationId,
                context.getString(R.string.usb_adb_shell_cancel_failed))
            false
        }
    }

    fun confirmFastbootFlash(operationId: Long, approve: Boolean): Boolean {
        val operation = state.value.adbOperation ?: return false
        if (operation.operationId != operationId || operation.kind !in listOf(AdbOperationKind.FASTBOOT_FLASH, AdbOperationKind.FASTBOOT_ERASE) ||
            operation.phase != AdbOperationPhase.RUNNING || !operation.fastbootFlashAwaitingConfirmation) return false
        val token = lifecycle.currentGeneration()
        return try {
            checkNotNull(context.startService(Intent(context, UsbSessionService::class.java)
                .setAction(UsbSessionService.ACTION_CONFIRM_FASTBOOT_FLASH)
                .putExtra(UsbSessionService.EXTRA_GENERATION, token)
                .putExtra(UsbSessionService.EXTRA_OPERATION_ID, operationId)
                .putExtra(UsbSessionService.EXTRA_FLASH_APPROVE, approve)))
            true
        } catch (_: RuntimeException) { false }
    }

    internal fun adbOperationSnapshot(token: Long, operationId: Long, snapshot: NativeAdbOperationSnapshot) {
        val current = state.value.adbOperation ?: return
        if (current.operationId != operationId || !isCurrent(token)) return
        val phase: AdbOperationPhase
        val message: String?
        if (current.kind != snapshot.kind) return
        when (snapshot.status) {
            NativeUsbSession.OPERATION_RUNNING, NativeUsbSession.OPERATION_IDLE -> {
                phase = if (current.phase == AdbOperationPhase.CANCELLING) AdbOperationPhase.CANCELLING
                    else AdbOperationPhase.RUNNING
                message = null
            }
            NativeUsbSession.OPERATION_COMPLETE -> {
                phase = if (snapshot.exitCodeKnown && snapshot.exitCode != 0)
                    AdbOperationPhase.FAILED else AdbOperationPhase.COMPLETE
                message = when (snapshot.kind) {
                    AdbOperationKind.SYNC_PUSH, AdbOperationKind.SYNC_PULL ->
                        context.getString(R.string.usb_adb_sync_complete, snapshot.transferBytes)
                    AdbOperationKind.REBOOT, AdbOperationKind.FASTBOOT_GETVAR, AdbOperationKind.FASTBOOT_REBOOT,
                    AdbOperationKind.FASTBOOT_DOWNLOAD, AdbOperationKind.FASTBOOT_FLASH, AdbOperationKind.FASTBOOT_ERASE -> null
                    else -> if (!snapshot.shellV2) context.getString(R.string.usb_adb_shell_legacy_exit_unknown)
                        else context.getString(R.string.usb_adb_shell_exit_code, snapshot.exitCode)
                }
            }
            NativeUsbSession.OPERATION_CANCELLED -> {
                phase = if (snapshot.kind == AdbOperationKind.FASTBOOT_REBOOT) when (snapshot.fastbootCommandDelivery) {
                    FastbootCommandDelivery.OKAY_RECEIVED -> AdbOperationPhase.COMPLETE
                    FastbootCommandDelivery.MAY_HAVE_BEEN_SENT, FastbootCommandDelivery.SENT -> AdbOperationPhase.FAILED
                    else -> AdbOperationPhase.CANCELLED
                } else AdbOperationPhase.CANCELLED
                message = when (snapshot.kind) {
                    AdbOperationKind.SYNC_PUSH, AdbOperationKind.SYNC_PULL ->
                        context.getString(R.string.usb_adb_sync_cancelled, snapshot.transferBytes)
                    AdbOperationKind.FASTBOOT_REBOOT -> getFastbootRebootMessage(
                        snapshot.fastbootCommandDelivery ?: FastbootCommandDelivery.NOT_STARTED)
                    AdbOperationKind.FASTBOOT_DOWNLOAD -> context.getString(R.string.usb_fastboot_download_cancelled,
                        snapshot.transferBytes)
                    AdbOperationKind.FASTBOOT_FLASH, AdbOperationKind.FASTBOOT_ERASE -> null
                    else -> context.getString(R.string.usb_adb_shell_cancelled)
                }
            }
            else -> {
                phase = AdbOperationPhase.FAILED
                message = when (snapshot.kind) {
                    AdbOperationKind.SYNC_PUSH, AdbOperationKind.SYNC_PULL ->
                        context.getString(R.string.usb_adb_sync_failed, snapshot.error, snapshot.transferBytes)
                    AdbOperationKind.FASTBOOT_REBOOT -> context.getString(R.string.usb_fastboot_reboot_failed,
                        getFastbootRebootMessage(snapshot.fastbootCommandDelivery ?: FastbootCommandDelivery.NOT_STARTED),
                        snapshot.error, snapshot.streamError)
                    AdbOperationKind.FASTBOOT_DOWNLOAD -> context.getString(R.string.usb_fastboot_download_failed,
                        snapshot.error, snapshot.streamError, snapshot.transferBytes)
                    AdbOperationKind.FASTBOOT_ERASE -> context.getString(R.string.usb_fastboot_erase_failed,
                        snapshot.error, snapshot.streamError)
                    AdbOperationKind.FASTBOOT_FLASH -> context.getString(R.string.usb_fastboot_flash_failed,
                        snapshot.error, snapshot.streamError, snapshot.transferBytes)
                    else -> context.getString(R.string.usb_adb_shell_failed,
                        snapshot.error, snapshot.channelError, snapshot.streamError, snapshot.decoderError)
                }
            }
        }
        val operationMessage = if (snapshot.kind == AdbOperationKind.REBOOT) {
            val detail = getRebootMessage(snapshot.rebootDelivery, snapshot.rebootObservation)
            when (phase) {
                AdbOperationPhase.FAILED -> context.getString(R.string.usb_adb_reboot_failed, detail,
                    snapshot.error, snapshot.channelError, snapshot.streamError)
                AdbOperationPhase.CANCELLED -> context.getString(R.string.usb_adb_reboot_cancelled, detail)
                else -> detail
            }
        } else if (snapshot.kind == AdbOperationKind.FASTBOOT_REBOOT) {
            when (phase) {
                AdbOperationPhase.CANCELLED -> getFastbootRebootMessage(
                    snapshot.fastbootCommandDelivery ?: FastbootCommandDelivery.NOT_STARTED)
                AdbOperationPhase.FAILED -> when {
                    snapshot.error == NativeUsbSession.OPERATION_REMOTE_FAILURE -> null
                    snapshot.streamError == NativeUsbSession.STREAM_TIMEOUT -> context.getString(R.string.usb_fastboot_reboot_timeout,
                        getFastbootRebootMessage(snapshot.fastbootCommandDelivery ?: FastbootCommandDelivery.NOT_STARTED))
                    snapshot.streamError == NativeUsbSession.STREAM_DETACHED -> context.getString(R.string.usb_fastboot_reboot_detached,
                        getFastbootRebootMessage(snapshot.fastbootCommandDelivery ?: FastbootCommandDelivery.NOT_STARTED))
                    else -> context.getString(R.string.usb_fastboot_reboot_failed,
                        getFastbootRebootMessage(snapshot.fastbootCommandDelivery ?: FastbootCommandDelivery.NOT_STARTED), snapshot.error, snapshot.streamError)
                }
                else -> null
            }
        } else if (snapshot.kind == AdbOperationKind.FASTBOOT_GETVAR) {
            when (phase) {
                AdbOperationPhase.CANCELLED -> context.getString(R.string.usb_fastboot_cancelled)
                AdbOperationPhase.FAILED -> when {
                    snapshot.error == NativeUsbSession.OPERATION_REMOTE_FAILURE -> null
                    snapshot.streamError == NativeUsbSession.STREAM_TIMEOUT -> context.getString(R.string.usb_fastboot_timeout)
                    snapshot.streamError == NativeUsbSession.STREAM_DETACHED -> context.getString(R.string.usb_fastboot_detached)
                    snapshot.error == NativeUsbSession.OPERATION_PROTOCOL_FAILURE -> context.getString(R.string.usb_fastboot_protocol_failed)
                    else -> context.getString(R.string.usb_fastboot_failed, snapshot.error, snapshot.streamError)
                }
                else -> null
            }
        } else if (snapshot.kind == AdbOperationKind.FASTBOOT_DOWNLOAD) {
            when (phase) {
                AdbOperationPhase.CANCELLED -> context.getString(R.string.usb_fastboot_download_cancelled,
                    snapshot.transferBytes)
                AdbOperationPhase.FAILED -> when {
                    snapshot.error == NativeUsbSession.OPERATION_REMOTE_FAILURE -> null
                    snapshot.error == NativeUsbSession.OPERATION_INVALID_ARGUMENT -> context.getString(R.string.usb_fastboot_download_too_large,
                        snapshot.transferLength)
                    else -> context.getString(R.string.usb_fastboot_download_failed,
                        snapshot.error, snapshot.streamError, snapshot.transferBytes)
                }
                else -> null
            }
        } else if (snapshot.kind == AdbOperationKind.FASTBOOT_ERASE) {
            when (phase) {
                AdbOperationPhase.CANCELLED -> context.getString(
                    if (snapshot.fastbootCommandDelivery in listOf(FastbootCommandDelivery.MAY_HAVE_BEEN_SENT,
                        FastbootCommandDelivery.SENT)) R.string.usb_fastboot_erase_uncertain
                    else if (snapshot.fastbootCommandDelivery == FastbootCommandDelivery.OKAY_RECEIVED)
                        R.string.usb_fastboot_erase_acknowledged else R.string.usb_fastboot_erase_before_command)
                AdbOperationPhase.FAILED -> when {
                    snapshot.error in listOf(NativeUsbSession.OPERATION_REMOTE_FAILURE,
                        NativeUsbSession.OPERATION_INVALID_ARGUMENT) -> null
                    snapshot.fastbootCommandDelivery in listOf(FastbootCommandDelivery.MAY_HAVE_BEEN_SENT,
                        FastbootCommandDelivery.SENT) -> context.getString(R.string.usb_fastboot_erase_uncertain)
                    else -> context.getString(R.string.usb_fastboot_erase_failed, snapshot.error, snapshot.streamError)
                }
                else -> null
            }
        } else if (snapshot.kind == AdbOperationKind.FASTBOOT_FLASH) {
            when (phase) {
                AdbOperationPhase.CANCELLED -> when (
                    snapshot.fastbootCommandDelivery ?: FastbootCommandDelivery.NOT_STARTED) {
                    FastbootCommandDelivery.MAY_HAVE_BEEN_SENT, FastbootCommandDelivery.SENT ->
                        context.getString(R.string.usb_fastboot_flash_cancelled_uncertain, snapshot.transferBytes)
                    FastbootCommandDelivery.OKAY_RECEIVED ->
                        context.getString(R.string.usb_fastboot_flash_cancelled_acknowledged)
                    FastbootCommandDelivery.NOT_STARTED ->
                        context.getString(R.string.usb_fastboot_flash_cancelled_before_write, snapshot.transferBytes)
                }
                AdbOperationPhase.FAILED -> when {
                    snapshot.error == NativeUsbSession.OPERATION_REMOTE_FAILURE -> null
                    snapshot.error == NativeUsbSession.OPERATION_INVALID_ARGUMENT -> null
                    snapshot.error == NativeUsbSession.OPERATION_PROVIDER_IO ->
                        context.getString(R.string.usb_fastboot_flash_provider_failed)
                    snapshot.fastbootCommandDelivery == FastbootCommandDelivery.NOT_STARTED -> when (snapshot.streamError) {
                        NativeUsbSession.STREAM_TIMEOUT -> context.getString(R.string.usb_fastboot_flash_timeout_before_write,
                            snapshot.transferBytes)
                        NativeUsbSession.STREAM_DETACHED -> context.getString(R.string.usb_fastboot_flash_detached_before_write,
                            snapshot.transferBytes)
                        else -> context.getString(R.string.usb_fastboot_flash_failed_before_write,
                            snapshot.error, snapshot.streamError, snapshot.transferBytes)
                    }
                    snapshot.streamError == NativeUsbSession.STREAM_TIMEOUT -> context.getString(R.string.usb_fastboot_flash_timeout)
                    snapshot.streamError == NativeUsbSession.STREAM_DETACHED -> context.getString(R.string.usb_fastboot_flash_detached)
                    else -> context.getString(R.string.usb_fastboot_flash_failed,
                        snapshot.error, snapshot.streamError, snapshot.transferBytes)
                }
                else -> null
            }
        } else message
        lifecycle.updateAdbOperation(token, operationId,
            if (current.interactiveShell) renderShellTranscript(snapshot.stdout) else String(snapshot.stdout, Charsets.UTF_8),
            if (current.interactiveShell) renderShellTranscript(snapshot.stderr) else String(snapshot.stderr, Charsets.UTF_8),
            snapshot.shellV2, snapshot.exitCodeKnown, snapshot.exitCode,
            snapshot.outputTruncated, phase, operationMessage, snapshot.rebootDelivery, snapshot.rebootObservation,
            rebootFailureObserved = snapshot.error != 0,
            transferBytes = snapshot.transferBytes,
            transferLength = snapshot.transferLength,
            transferLengthKnown = snapshot.transferLengthKnown,
            fastbootRebootTarget = snapshot.fastbootRebootTarget,
            fastbootCommandDelivery = snapshot.fastbootCommandDelivery ?: FastbootCommandDelivery.NOT_STARTED,
            fastbootFlashAwaitingConfirmation = snapshot.fastbootFlashAwaitingConfirmation,
            transferStage = if (snapshot.kind == AdbOperationKind.FASTBOOT_DOWNLOAD) "download" else
                if (snapshot.kind == AdbOperationKind.FASTBOOT_FLASH) "flash" else
                if (snapshot.kind == AdbOperationKind.FASTBOOT_ERASE) "erase" else
                if (snapshot.kind == AdbOperationKind.SYNC_PUSH) "push" else
                    if (snapshot.kind == AdbOperationKind.SYNC_PULL) "pull" else null)
    }

    private fun getFastbootRebootMessage(delivery: FastbootCommandDelivery): String = context.getString(when (delivery) {
        FastbootCommandDelivery.NOT_STARTED -> R.string.usb_fastboot_reboot_not_started
        FastbootCommandDelivery.MAY_HAVE_BEEN_SENT, FastbootCommandDelivery.SENT -> R.string.usb_fastboot_reboot_uncertain
        FastbootCommandDelivery.OKAY_RECEIVED -> R.string.usb_fastboot_reboot_accepted
    })

    private fun getRebootMessage(delivery: AdbRebootDelivery, observation: AdbRebootObservation): String =
        context.getString(when {
            observation == AdbRebootObservation.EXPECTED_DISCONNECT -> R.string.usb_adb_reboot_detached
            observation == AdbRebootObservation.PEER_CLOSED -> R.string.usb_adb_reboot_closed
            delivery == AdbRebootDelivery.SERVICE_ACCEPTED -> R.string.usb_adb_reboot_accepted
            delivery == AdbRebootDelivery.SENT -> R.string.usb_adb_reboot_sent
            delivery == AdbRebootDelivery.MAY_HAVE_BEEN_SENT -> R.string.usb_adb_reboot_uncertain
            else -> R.string.usb_adb_reboot_not_started
        })

    internal fun adbOperationCancelledBeforeStart(token: Long, operationId: Long) {
        val current = state.value.adbOperation ?: return
        lifecycle.updateAdbOperation(token, operationId, "", "", false, false, 0, false,
            AdbOperationPhase.CANCELLED, if (current.kind == AdbOperationKind.REBOOT)
                getRebootMessage(AdbRebootDelivery.NOT_STARTED, AdbRebootObservation.NONE)
            else if (current.kind == AdbOperationKind.FASTBOOT_GETVAR)
                context.getString(R.string.usb_fastboot_not_started)
            else if (current.kind == AdbOperationKind.FASTBOOT_REBOOT)
                getFastbootRebootMessage(FastbootCommandDelivery.NOT_STARTED)
            else context.getString(R.string.usb_adb_shell_cancelled))
    }

    internal fun adbOperationFailed(token: Long, operationId: Long, message: String) {
        val current = state.value.adbOperation ?: return
        if (current.operationId != operationId || !isCurrent(token)) return
        lifecycle.updateAdbOperation(token, operationId, current.stdout, current.stderr,
            current.shellV2, current.exitCodeKnown, current.exitCode,
            current.outputTruncated, AdbOperationPhase.FAILED, message)
    }
    private fun cancelPermission() {
        permissionIntent?.cancel()
        permissionIntent = null
    }
    internal fun serviceCreated(close: () -> Unit,
                                input: (Long, Long, ByteArray) -> Boolean,
                                resize: (Long, Long, Int, Int) -> Boolean,
                                snapshot: () -> Pair<Long, NativeAdbOperationSnapshot>?) {
        closeSession = close
        shellInput = input
        shellResize = resize
        operationSnapshot = snapshot
    }
    internal fun serviceDestroyed(token: Long) {
        closeSession = null
        shellInput = null
        shellResize = null
        operationSnapshot = null
        lifecycle.serviceDestroyed(token, context.getString(R.string.usb_service_stopped))
    }
    private val permissionAction get() = "${context.packageName}.USB_PERMISSION"

    companion object {
        private const val TAG = "LibreBugUsb"
        @Volatile private var instance: UsbHostController? = null
        fun get(context: Context): UsbHostController = instance ?: synchronized(this) {
            instance ?: UsbHostController(context.applicationContext).also { instance = it }
        }
        @Suppress("DEPRECATION")
        internal fun deviceExtra(intent: Intent): UsbDevice? = intent.getParcelableExtra(UsbManager.EXTRA_DEVICE)
    }
}

// Reserve space for the longest service prefix, shell,v2,raw:, within the native service limit.
private const val MAX_ADB_SHELL_COMMAND_BYTES = 4095 - 13

internal fun parseAdbShellInput(input: String): String? {
    if (input.length > 8192 || input.any { it == '\u0000' || it == '\n' || it == '\r' }) return null
    if (input == "adb shell") return ""
    val command = input.removePrefix("adb shell ").takeIf { input.startsWith("adb shell ") }?.trim()
    return command?.takeIf { it.isNotEmpty() && it.toByteArray(Charsets.UTF_8).size <= MAX_ADB_SHELL_COMMAND_BYTES }
}

internal fun validAdbTransferPath(path: String): Boolean =
    path.isNotBlank() && path.toByteArray(Charsets.UTF_8).let { it.size <= 1018 && it.toString(Charsets.UTF_8) == path } &&
        path.none { it < ' ' || it == '\u007f' || it == ',' }

internal sealed class AdbConsoleCommand(val kind: AdbOperationKind) {
    class FastbootGetvar(val variable: String) : AdbConsoleCommand(AdbOperationKind.FASTBOOT_GETVAR)
    class FastbootReboot(val target: FastbootRebootTarget) : AdbConsoleCommand(AdbOperationKind.FASTBOOT_REBOOT)
    class FastbootDownload(val uri: Uri, val displayName: String,
                           val timeouts: FastbootTimeouts) : AdbConsoleCommand(AdbOperationKind.FASTBOOT_DOWNLOAD) {
        val destination: String = "bootloader RAM"
    }
    class FastbootErase(val partition: String, val slotPolicy: FastbootSlotPolicy,
                        val timeouts: FastbootTimeouts) : AdbConsoleCommand(AdbOperationKind.FASTBOOT_ERASE)
    class FastbootFlash(val uri: Uri, val displayName: String, val partition: String,
                        val slotPolicy: FastbootSlotPolicy,
                        val timeouts: FastbootTimeouts) : AdbConsoleCommand(AdbOperationKind.FASTBOOT_FLASH)
    class Shell(val command: String) : AdbConsoleCommand(AdbOperationKind.SHELL)
    class Reboot(val target: AdbRebootTarget) : AdbConsoleCommand(AdbOperationKind.REBOOT)
    class Transfer(val transferKind: AdbOperationKind, val uri: Uri, val remotePath: String,
                   val displayName: String = "file") :
        AdbConsoleCommand(transferKind)
}

internal fun parseAdbConsoleInput(input: String): AdbConsoleCommand? {
    val target = when (input) {
        "adb reboot" -> AdbRebootTarget.NORMAL
        "adb reboot bootloader" -> AdbRebootTarget.BOOTLOADER
        "adb reboot recovery" -> AdbRebootTarget.RECOVERY
        else -> null
    }
    if (target != null) return AdbConsoleCommand.Reboot(target)
    return parseAdbShellInput(input)?.let { AdbConsoleCommand.Shell(it) }
}
