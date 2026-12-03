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

package com.ditzzy.librebug

import android.Manifest
import android.content.pm.PackageManager
import android.os.Build
import android.os.Bundle
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import androidx.activity.enableEdgeToEdge
import androidx.activity.result.contract.ActivityResultContracts
import androidx.activity.result.contract.ActivityResultContracts.CreateDocument
import androidx.activity.result.contract.ActivityResultContracts.OpenDocument
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.material3.Button
import androidx.compose.material3.Card
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Scaffold
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.unit.dp
import androidx.core.content.ContextCompat
import com.ditzzy.librebug.ui.theme.LibreBugTheme
import com.ditzzy.librebug.usbhost.R as UsbR
import com.ditzzy.librebug.usb.UsbCandidate
import com.ditzzy.librebug.usb.AdbHandshakePhase
import com.ditzzy.librebug.usb.AdbConsoleOperation
import com.ditzzy.librebug.usb.AdbOperationPhase
import com.ditzzy.librebug.usb.UsbHostController
import com.ditzzy.librebug.usb.UsbPhase
import com.ditzzy.librebug.usb.UsbProtocol
import com.ditzzy.librebug.nativebridge.AdbOperationKind
import java.util.Locale

class MainActivity : ComponentActivity() {
    private val controller by lazy { UsbHostController.get(this) }
    private var pendingCandidateKey: String? = null
    private var pendingTransfer: Pair<AdbOperationKind, String>? = null
    private var pendingTransferGeneration = -1L
    private val pushPicker = registerForActivityResult(OpenDocument()) { uri ->
        val pending = pendingTransfer ?: return@registerForActivityResult
        pendingTransfer = null
        if (uri != null) {
            controller.runAdbTransfer(pending.first, uri, pending.second, pendingTransferGeneration)
        }
    }
    private val pullPicker = registerForActivityResult(CreateDocument("application/octet-stream")) { uri ->
        val pending = pendingTransfer ?: return@registerForActivityResult
        pendingTransfer = null
        if (uri != null) {
            controller.runAdbTransfer(pending.first, uri, pending.second, pendingTransferGeneration)
        }
    }
    private val notifications = registerForActivityResult(ActivityResultContracts.RequestPermission()) {
        controller.state.value.devices.firstOrNull { it.key == pendingCandidateKey }?.let(controller::connect)
        pendingCandidateKey = null
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        pendingCandidateKey = savedInstanceState?.getString("notificationCandidate")
        savedInstanceState?.let { saved ->
            saved.getString("transferPath")?.let { path ->
                AdbOperationKind.values().getOrNull(saved.getInt("transferKind", -1))?.let { kind ->
                    pendingTransfer = kind to path
                    pendingTransferGeneration = saved.getLong("transferGeneration", -1)
                }
            }
        }
        enableEdgeToEdge()
        setContent {
            LibreBugTheme {
                Surface(Modifier.fillMaxSize()) {
                    UsbDevicesScreen(controller,
                        onPush = { path -> launchTransfer(AdbOperationKind.SYNC_PUSH, path) },
                        onPull = { path -> launchTransfer(AdbOperationKind.SYNC_PULL, path) }) { candidate ->
                        if (pendingCandidateKey != null) return@UsbDevicesScreen
                        if (Build.VERSION.SDK_INT >= 33 && ContextCompat.checkSelfPermission(this,
                                Manifest.permission.POST_NOTIFICATIONS) != PackageManager.PERMISSION_GRANTED) {
                            pendingCandidateKey = candidate.key
                            notifications.launch(Manifest.permission.POST_NOTIFICATIONS)
                        } else controller.connect(candidate)
                    }
                }
            }
        }
    }

    private fun launchTransfer(kind: AdbOperationKind, path: String): Boolean {
        if (pendingTransfer != null || !controller.isValidTransferPath(path)) return false
        pendingTransfer = kind to path
        pendingTransferGeneration = controller.transferGeneration()
        try {
            if (kind == AdbOperationKind.SYNC_PUSH) pushPicker.launch(arrayOf("*/*"))
            else pullPicker.launch(path.substringAfterLast('/').ifBlank { "download.bin" })
        } catch (_: RuntimeException) {
            pendingTransfer = null
            return false
        }
        return true
    }

    override fun onSaveInstanceState(outState: Bundle) {
        pendingTransfer?.let { (kind, path) ->
            outState.putString("transferPath", path)
            outState.putInt("transferKind", kind.ordinal)
            outState.putLong("transferGeneration", pendingTransferGeneration)
        }
        outState.putString("notificationCandidate", pendingCandidateKey)
        super.onSaveInstanceState(outState)
    }

    override fun onStart() {
        super.onStart()
        controller.refresh()
    }
}

@Composable
private fun UsbDevicesScreen(controller: UsbHostController, onPush: (String) -> Boolean,
                             onPull: (String) -> Boolean, connect: (UsbCandidate) -> Unit) {
    val state by controller.state.collectAsState()
    Scaffold { padding ->
        LazyColumn(Modifier.fillMaxSize().padding(padding), contentPadding = PaddingValues(24.dp),
            verticalArrangement = Arrangement.spacedBy(16.dp)) {
            item {
                Text(stringResource(R.string.app_name), style = MaterialTheme.typography.headlineLarge)
                Text(stringResource(UsbR.string.usb_screen_title), style = MaterialTheme.typography.titleMedium)
            }
            item {
                Text(stringResource(when (state.phase) {
                    UsbPhase.IDLE -> UsbR.string.usb_choose_device
                    UsbPhase.PERMISSION -> UsbR.string.usb_waiting_permission
                    UsbPhase.OPENING -> UsbR.string.usb_opening
                    UsbPhase.CONNECTED -> UsbR.string.usb_connection_open
                    UsbPhase.CLOSING -> UsbR.string.usb_closing
                    UsbPhase.ERROR -> UsbR.string.usb_connection_failed
                }), style = MaterialTheme.typography.titleMedium)
                state.message?.let { Text(it) }
                state.selected?.let { Text("${it.label} · ${it.spec.protocol.label}") }
                if (state.phase in listOf(UsbPhase.PERMISSION, UsbPhase.OPENING, UsbPhase.CLOSING)) {
                    CircularProgressIndicator(Modifier.padding(top = 12.dp))
                }
                if (state.phase == UsbPhase.CONNECTED) {
                    val status = when (state.selected?.spec?.protocol) {
                        UsbProtocol.ADB -> when (state.adbHandshakePhase) {
                            AdbHandshakePhase.NOT_STARTED -> UsbR.string.usb_adb_handshake_not_started
                            AdbHandshakePhase.HANDSHAKING -> UsbR.string.usb_adb_handshaking
                            AdbHandshakePhase.AWAITING_AUTHORIZATION -> UsbR.string.usb_adb_waiting_authorization
                            AdbHandshakePhase.READY -> UsbR.string.usb_adb_ready
                            AdbHandshakePhase.FAILED -> UsbR.string.usb_adb_handshake_failed
                            AdbHandshakePhase.CANCELLED -> UsbR.string.usb_adb_handshake_cancelled
                        }
                        UsbProtocol.FASTBOOT -> UsbR.string.usb_fastboot_transport_only
                        null -> UsbR.string.usb_transport_only
                    }
                    Text(stringResource(status))
                }
                if (state.busy && state.phase != UsbPhase.CLOSING) {
                    OutlinedButton(onClick = { controller.disconnect() }) {
                        Text(stringResource(if (state.phase == UsbPhase.CONNECTED)
                            UsbR.string.usb_disconnect else UsbR.string.usb_cancel))
                    }
                }
            }
            val adbReady = state.phase == UsbPhase.CONNECTED &&
                state.selected?.spec?.protocol == UsbProtocol.ADB &&
                state.adbHandshakePhase == AdbHandshakePhase.READY
            if (adbReady || state.adbOperation != null) {
                item {
                    AdbConsoleCard(state.adbOperation, controller, adbReady,
                        onPush = onPush, onPull = onPull)
                }
            }
            if (!state.hostSupported) {
                item { Text(stringResource(UsbR.string.usb_host_unavailable)) }
            } else if (state.devices.isEmpty()) {
                item { Text(stringResource(UsbR.string.usb_no_devices)) }
            }
            items(state.devices, key = { it.key }) { candidate ->
                Card(Modifier.fillMaxWidth()) {
                    Column(Modifier.padding(16.dp), verticalArrangement = Arrangement.spacedBy(8.dp)) {
                        Text(candidate.label, style = MaterialTheme.typography.titleMedium)
                        Text(candidate.spec.protocol.label)
                        Text(String.format(Locale.ROOT, "%04X:%04X · Interface %d · Alt %d",
                            candidate.vendorId, candidate.productId, candidate.spec.number, candidate.spec.alternate))
                        Button(onClick = { connect(candidate) }, enabled = state.canConnect) {
                            Text(stringResource(UsbR.string.usb_connect))
                        }
                    }
                }
            }
            item { OutlinedButton(onClick = controller::refresh) { Text(stringResource(UsbR.string.usb_refresh)) } }
        }
    }
}

@Composable
private fun AdbConsoleCard(operation: AdbConsoleOperation?, controller: UsbHostController,
                                canRun: Boolean, onPush: (String) -> Boolean, onPull: (String) -> Boolean) {
    var input by remember { mutableStateOf("adb shell id") }
    var invalidInput by remember { mutableStateOf(false) }
    val active = operation?.phase == AdbOperationPhase.RUNNING ||
        operation?.phase == AdbOperationPhase.CANCELLING
    Card(Modifier.fillMaxWidth()) {
        Column(Modifier.padding(16.dp), verticalArrangement = Arrangement.spacedBy(8.dp)) {
            Text(stringResource(UsbR.string.usb_adb_shell_title), style = MaterialTheme.typography.titleMedium)
            OutlinedTextField(value = input, onValueChange = { if (it.length <= 8192) input = it; invalidInput = false },
                modifier = Modifier.fillMaxWidth(), singleLine = true,
                label = { Text(stringResource(UsbR.string.usb_adb_shell_input_hint)) })
            var invalidPath by remember { mutableStateOf(false) }
            var remotePath by remember { mutableStateOf("/sdcard/Download/librebug.bin") }
            OutlinedTextField(value = remotePath, onValueChange = { if (it.length <= 1024) remotePath = it; invalidPath = false },
                modifier = Modifier.fillMaxWidth(), singleLine = true, label = { Text(stringResource(UsbR.string.usb_adb_sync_remote_path)) })
            Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                OutlinedButton(onClick = { invalidPath = !onPush(remotePath) }, enabled = canRun && !active) { Text(stringResource(UsbR.string.usb_adb_sync_push)) }
                OutlinedButton(onClick = { invalidPath = !onPull(remotePath) }, enabled = canRun && !active) { Text(stringResource(UsbR.string.usb_adb_sync_pull)) }
            }
            if (invalidPath) Text(stringResource(UsbR.string.usb_adb_sync_invalid_path),
                color = MaterialTheme.colorScheme.error)
            if (invalidInput) Text(stringResource(UsbR.string.usb_adb_shell_syntax),
                color = MaterialTheme.colorScheme.error)
            if (active) {
                OutlinedButton(onClick = { controller.cancelAdbOperation() },
                    enabled = operation?.phase == AdbOperationPhase.RUNNING) {
                    Text(stringResource(UsbR.string.usb_adb_shell_cancel))
                }
            } else {
                Button(onClick = { invalidInput = !controller.runAdbCommand(input) }, enabled = canRun) {
                    Text(stringResource(UsbR.string.usb_adb_shell_run))
                }
            }
            operation?.let { current ->
                val status = when (current.phase) {
                    AdbOperationPhase.RUNNING -> current.message ?: stringResource(UsbR.string.usb_adb_shell_running)
                    AdbOperationPhase.CANCELLING -> stringResource(UsbR.string.usb_adb_shell_cancelling) + " " + current.message.orEmpty()
                    AdbOperationPhase.COMPLETE -> if (current.exitCodeKnown && current.exitCode == 0)
                        stringResource(UsbR.string.usb_adb_shell_okay)
                    else current.message.orEmpty()
                    AdbOperationPhase.FAILED -> current.message.orEmpty()
                    AdbOperationPhase.CANCELLED -> current.message
                        ?: stringResource(UsbR.string.usb_adb_shell_cancelled)
                }
                Text("${current.input}  $status", style = MaterialTheme.typography.labelLarge)
                if (current.kind == AdbOperationKind.SYNC_PUSH || current.kind == AdbOperationKind.SYNC_PULL) {
                    val total = if (current.transferLengthKnown) current.transferLength.toString() else "?"
                    Text("${current.transferBytes} / $total bytes · ${current.transferStage.orEmpty()}")
                }
                if (current.stdout.isNotEmpty()) {
                    Text(stringResource(if (current.shellV2) UsbR.string.usb_adb_shell_stdout
                        else UsbR.string.usb_adb_shell_merged_output),
                        style = MaterialTheme.typography.labelMedium)
                    Text(current.stdout)
                }
                if (current.stderr.isNotEmpty()) {
                    Text(stringResource(UsbR.string.usb_adb_shell_stderr),
                        style = MaterialTheme.typography.labelMedium,
                        color = MaterialTheme.colorScheme.error)
                    Text(current.stderr, color = MaterialTheme.colorScheme.error)
                }
                if (current.outputTruncated) {
                    Text(stringResource(UsbR.string.usb_adb_shell_output_truncated),
                        color = MaterialTheme.colorScheme.error)
                }
            }
        }
    }
}
