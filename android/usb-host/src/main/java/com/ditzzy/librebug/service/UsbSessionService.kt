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
import android.os.Looper
import android.util.Log
import androidx.core.app.NotificationCompat
import com.ditzzy.librebug.nativebridge.NativeAdbShellSnapshot
import com.ditzzy.librebug.nativebridge.NativeUsbSession
import com.ditzzy.librebug.usb.AdbHandshakePhase
import com.ditzzy.librebug.usb.AdbIdentityStore
import com.ditzzy.librebug.usb.AdbShellPhase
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
    @Volatile private var cancelledShellOperationId = 0L
    private var activeShellOperationId = 0L
    private val shellUpdateLock = Any()
    private var shellUpdatePosted = false
    private var pendingShellUpdate: (() -> Unit)? = null
    private var pollingLease: Lease? = null
    private var lastHandshakeNotification = Int.MIN_VALUE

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
        controller.serviceCreated(::closeConnection)
        if (Build.VERSION.SDK_INT >= 26) getSystemService(NotificationManager::class.java).createNotificationChannel(
            NotificationChannel(CHANNEL, getString(R.string.usb_notification_channel), NotificationManager.IMPORTANCE_LOW))
    }

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        val token = intent?.getLongExtra(EXTRA_GENERATION, -1) ?: -1
        if (intent != null) {
            when (intent.action) {
                ACTION_RUN_ADB_SHELL -> {
                    startShellOperation(intent, token)
                    return START_NOT_STICKY
                }
                ACTION_CANCEL_ADB_SHELL -> {
                    cancelShellOperation(intent, token)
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

    private fun startShellOperation(intent: Intent, token: Long) {
        val operationId = intent.getLongExtra(EXTRA_SHELL_OPERATION_ID, -1)
        val command = intent.getStringExtra(EXTRA_SHELL_COMMAND)
        val current = lease
        if (destroyed || operationId <= 0 || command.isNullOrBlank() || token != openingToken || closing ||
            current == null || current.generation != token || !controller.isCurrent(token) ||
            controller.state.value.adbHandshakePhase != AdbHandshakePhase.READY) {
            if (operationId > 0) {
                controller.adbShellFailed(token, operationId, getString(R.string.usb_adb_shell_not_ready))
            }
            return
        }
        if (controller.state.value.adbShell?.operationId != operationId ||
            activeShellOperationId == operationId) return
        cancelledShellOperationId = if (controller.state.value.adbShell?.phase ==
            AdbShellPhase.CANCELLING) operationId else 0L
        activeShellOperationId = operationId
        worker.execute { runShellOperation(current, operationId, command) }
    }

    private fun cancelShellOperation(intent: Intent, token: Long) {
        val operationId = intent.getLongExtra(EXTRA_SHELL_OPERATION_ID, -1)
        val current = lease ?: return
        if (operationId <= 0 || operationId != activeShellOperationId || current.generation != token ||
            !controller.isCurrent(token)) return
        cancelledShellOperationId = operationId
        try { NativeUsbSession.cancelAdbShell(current.id, current.generation) }
        catch (error: RuntimeException) { Log.w(TAG, "Could not request shell cancellation", error) }
        catch (_: LinkageError) { }
    }

    private fun runShellOperation(current: Lease, operationId: Long, command: String) {
        if (destroyed || closing || !controller.isCurrent(current.generation)) return
        val start = try {
            NativeUsbSession.startAdbShell(current.id, current.generation, command)
        } catch (error: RuntimeException) {
            Log.e(TAG, "Could not start ADB shell operation generation=${current.generation}", error)
            postShellFailure(current.generation, operationId,
                getString(R.string.usb_adb_shell_start_failed, -1))
            return
        } catch (_: LinkageError) {
            postShellFailure(current.generation, operationId,
                getString(R.string.usb_adb_shell_start_failed, -1))
            return
        }
        if (start != 0) {
            postShellFailure(current.generation, operationId,
                getString(R.string.usb_adb_shell_start_failed, start))
            return
        }

        if (cancelledShellOperationId == operationId) {
            try { NativeUsbSession.cancelAdbShell(current.id, current.generation) }
            catch (_: RuntimeException) { }
            catch (_: LinkageError) { }
        }
        var lastStatus = -1
        var lastStdoutSize = -1
        var lastStderrSize = -1
        var lastTruncated = false
        while (!destroyed && !closing && controller.isCurrent(current.generation)) {
            val snapshot = try {
                NativeUsbSession.adbShellSnapshot(current.id, current.generation)
            } catch (error: RuntimeException) {
                Log.e(TAG, "Could not read ADB shell status generation=${current.generation}", error)
                postShellFailure(current.generation, operationId,
                    getString(R.string.usb_adb_shell_status_failed))
                return
            } catch (_: LinkageError) {
                postShellFailure(current.generation, operationId,
                    getString(R.string.usb_adb_shell_status_failed))
                return
            }

            if (snapshot.status != lastStatus || snapshot.stdout.size != lastStdoutSize ||
                snapshot.stderr.size != lastStderrSize || snapshot.outputTruncated != lastTruncated) {
                postShellSnapshot(current.generation, operationId, snapshot)
                lastStatus = snapshot.status
                lastStdoutSize = snapshot.stdout.size
                lastStderrSize = snapshot.stderr.size
                lastTruncated = snapshot.outputTruncated
            }
            if (snapshot.status in listOf(NativeUsbSession.SHELL_COMPLETE,
                    NativeUsbSession.SHELL_FAILED, NativeUsbSession.SHELL_CANCELLED)) return
            try { Thread.sleep(SHELL_POLL_INTERVAL_MS) }
            catch (_: InterruptedException) {
                Thread.currentThread().interrupt()
                try { NativeUsbSession.cancelAdbShell(current.id, current.generation) } catch (_: RuntimeException) {}
                return
            }
        }
    }

    private fun postShellSnapshot(generation: Long, operationId: Long,
                                  snapshot: NativeAdbShellSnapshot) {
        postShellUpdate {
            if (!destroyed && controller.isCurrent(generation)) {
                controller.adbShellSnapshot(generation, operationId, snapshot)
            }
        }
    }

    private fun postShellFailure(generation: Long, operationId: Long, message: String) {
        postShellUpdate {
            if (!destroyed && controller.isCurrent(generation)) {
                controller.adbShellFailed(generation, operationId, message)
            }
        }
    }

    private fun postShellUpdate(update: () -> Unit) {
        synchronized(shellUpdateLock) {
            pendingShellUpdate = update
            if (shellUpdatePosted) return
            shellUpdatePosted = true
        }
        main.post {
            val latest = synchronized(shellUpdateLock) {
                shellUpdatePosted = false
                pendingShellUpdate.also { pendingShellUpdate = null }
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
        lease?.let { current ->
            try { NativeUsbSession.cancelAdbShell(current.id, current.generation) }
            catch (_: RuntimeException) { }
        }
        worker.execute {
            try { lease?.close() }
            finally {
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
        // Cleanup follows any queued open; the UI stays busy until both descriptors are closed.
        worker.execute {
            try { lease?.close() }
            finally {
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
        const val EXTRA_SHELL_OPERATION_ID = "com.ditzzy.librebug.SHELL_OPERATION_ID"
        const val EXTRA_SHELL_COMMAND = "com.ditzzy.librebug.SHELL_COMMAND"
        const val ACTION_RUN_ADB_SHELL = "com.ditzzy.librebug.action.RUN_ADB_SHELL"
        const val ACTION_CANCEL_ADB_SHELL = "com.ditzzy.librebug.action.CANCEL_ADB_SHELL"
        private const val TAG = "LibreBugUsb"
        private const val CHANNEL = "usb_connection"
        private const val NOTIFICATION = 1
        private const val HANDSHAKE_POLL_INTERVAL_MS = 250L
        private const val HANDSHAKE_RUNNING = 1
        private const val HANDSHAKE_AWAITING_AUTHORIZATION = 2
        private const val HANDSHAKE_READY = 3
        private const val HANDSHAKE_FAILED = 4
        private const val HANDSHAKE_CANCELLED = 5
        private const val SHELL_POLL_INTERVAL_MS = 100L
    }
}
