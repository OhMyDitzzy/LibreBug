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
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.content.pm.PackageManager
import android.hardware.usb.UsbDevice
import android.hardware.usb.UsbManager
import android.net.Uri
import android.util.Log
import androidx.core.content.ContextCompat
import com.ditzzy.librebug.service.UsbSessionService
import com.ditzzy.librebug.nativebridge.NativeAdbShellSnapshot
import com.ditzzy.librebug.nativebridge.NativeUsbSession
import com.ditzzy.librebug.usbhost.R

class UsbHostController private constructor(private val context: Context) {
    private val manager = context.getSystemService(UsbManager::class.java)
    private val lifecycle = UsbSessionLifecycle(
        context.packageManager.hasSystemFeature(PackageManager.FEATURE_USB_HOST))
    val state = lifecycle.state
    private val attachments = UsbAttachmentRegistry()
    private var permissionIntent: PendingIntent? = null
    private var closeSession: (() -> Unit)? = null

    private val usbEvents = object : BroadcastReceiver() {
        override fun onReceive(context: Context, intent: Intent) {
            val device = deviceExtra(intent) ?: return
            if (intent.action == UsbManager.ACTION_USB_DEVICE_DETACHED) {
                Log.w(TAG, "USB detached device=${device.deviceName} vid=${device.vendorId} pid=${device.productId} selected=${state.value.selected?.deviceName}")
                attachments.detached(device.deviceName)
                if (state.value.selected?.deviceName == device.deviceName) {
                    disconnect(context.getString(R.string.usb_detached_broadcast))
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
                disconnect(context.getString(R.string.usb_interface_disappeared))
            }
        } catch (error: RuntimeException) {
            Log.e(TAG, "USB enumeration failed", error)
            if (state.value.canConnect) lifecycle.failCurrent(context.getString(R.string.usb_enumeration_failed))
        }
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
    fun disconnect(message: String? = null) {
        cancelPermission()
        lifecycle.disconnect(message)
        closeSession?.invoke()
    }

    fun runAdbShell(input: String): Boolean {
        val command = parseAdbShellInput(input) ?: return false
        val token = lifecycle.currentGeneration()
        val operationId = lifecycle.beginAdbShell(token, input) ?: return false
        val intent = Intent(context, UsbSessionService::class.java)
            .setAction(UsbSessionService.ACTION_RUN_ADB_SHELL)
            .putExtra(UsbSessionService.EXTRA_GENERATION, token)
            .putExtra(UsbSessionService.EXTRA_SHELL_OPERATION_ID, operationId)
            .putExtra(UsbSessionService.EXTRA_SHELL_COMMAND, command)
        return try {
            checkNotNull(context.startService(intent))
            true
        } catch (_: RuntimeException) {
            val operation = state.value.adbShell
            if (operation?.operationId == operationId) {
                lifecycle.updateAdbShell(token, operationId, operation.stdout, operation.stderr,
                    operation.shellV2, operation.exitCodeKnown, operation.exitCode,
                    operation.outputTruncated, AdbShellPhase.FAILED,
                    context.getString(R.string.usb_adb_shell_service_failed))
            }
            false
        }
    }

    fun cancelAdbShell(): Boolean {
        val operation = state.value.adbShell ?: return false
        if (operation.phase != AdbShellPhase.RUNNING) return false
        val token = lifecycle.currentGeneration()
        lifecycle.cancelAdbShell(token, operation.operationId)
        return try {
            checkNotNull(context.startService(Intent(context, UsbSessionService::class.java)
                .setAction(UsbSessionService.ACTION_CANCEL_ADB_SHELL)
                .putExtra(UsbSessionService.EXTRA_GENERATION, token)
                .putExtra(UsbSessionService.EXTRA_SHELL_OPERATION_ID, operation.operationId)))
            true
        } catch (_: RuntimeException) {
            lifecycle.adbShellCancelFailed(token, operation.operationId,
                context.getString(R.string.usb_adb_shell_cancel_failed))
            false
        }
    }

    internal fun adbShellSnapshot(token: Long, operationId: Long, snapshot: NativeAdbShellSnapshot) {
        val current = state.value.adbShell ?: return
        if (current.operationId != operationId || !isCurrent(token)) return
        val phase: AdbShellPhase
        val message: String?
        when (snapshot.status) {
            NativeUsbSession.SHELL_RUNNING, NativeUsbSession.SHELL_IDLE -> {
                phase = if (current.phase == AdbShellPhase.CANCELLING) AdbShellPhase.CANCELLING
                    else AdbShellPhase.RUNNING
                message = null
            }
            NativeUsbSession.SHELL_COMPLETE -> {
                phase = if (snapshot.exitCodeKnown && snapshot.exitCode != 0)
                    AdbShellPhase.FAILED else AdbShellPhase.COMPLETE
                message = if (!snapshot.shellV2) context.getString(R.string.usb_adb_shell_legacy_exit_unknown)
                    else context.getString(R.string.usb_adb_shell_exit_code, snapshot.exitCode)
            }
            NativeUsbSession.SHELL_CANCELLED -> {
                phase = AdbShellPhase.CANCELLED
                message = context.getString(R.string.usb_adb_shell_cancelled)
            }
            else -> {
                phase = AdbShellPhase.FAILED
                message = context.getString(R.string.usb_adb_shell_failed,
                    snapshot.error, snapshot.channelError, snapshot.streamError, snapshot.decoderError)
            }
        }
        lifecycle.updateAdbShell(token, operationId,
            String(snapshot.stdout, Charsets.UTF_8), String(snapshot.stderr, Charsets.UTF_8),
            snapshot.shellV2, snapshot.exitCodeKnown, snapshot.exitCode,
            snapshot.outputTruncated, phase, message)
    }

    internal fun adbShellFailed(token: Long, operationId: Long, message: String) {
        val current = state.value.adbShell ?: return
        if (current.operationId != operationId || !isCurrent(token)) return
        lifecycle.updateAdbShell(token, operationId, current.stdout, current.stderr,
            current.shellV2, current.exitCodeKnown, current.exitCode,
            current.outputTruncated, AdbShellPhase.FAILED, message)
    }
    private fun cancelPermission() {
        permissionIntent?.cancel()
        permissionIntent = null
    }
    internal fun serviceCreated(close: () -> Unit) {
        closeSession = close
    }
    internal fun serviceDestroyed(token: Long) {
        closeSession = null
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
    val command = input.removePrefix("adb shell ").takeIf { input.startsWith("adb shell ") }?.trim()
    return command?.takeIf { it.isNotEmpty() && it.toByteArray(Charsets.UTF_8).size <= MAX_ADB_SHELL_COMMAND_BYTES }
}
