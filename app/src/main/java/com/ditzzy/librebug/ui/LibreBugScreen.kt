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

package com.ditzzy.librebug.ui

import android.view.DragEvent
import androidx.compose.foundation.background
import androidx.compose.foundation.draganddrop.dragAndDropTarget
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.layout.*
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.lazy.rememberLazyListState
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.text.KeyboardActions
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.foundation.text.selection.SelectionContainer
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.*
import androidx.compose.runtime.*
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.draganddrop.DragAndDropEvent
import androidx.compose.ui.draganddrop.DragAndDropTarget
import androidx.compose.ui.draganddrop.toAndroidDragEvent
import androidx.compose.ui.focus.onFocusChanged
import androidx.compose.ui.platform.LocalFocusManager
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.input.key.*
import androidx.compose.ui.layout.onSizeChanged
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.res.painterResource
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.TextStyle
import androidx.compose.ui.text.rememberTextMeasurer
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.input.ImeAction
import androidx.compose.ui.text.input.KeyboardCapitalization
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.IntSize
import com.ditzzy.librebug.R
import com.ditzzy.librebug.nativebridge.AdbOperationKind
import com.ditzzy.librebug.usb.*
import java.util.Locale
import com.ditzzy.librebug.usbhost.R as UsbR

data class ConsoleAttachment(val uri: String, val name: String, val generation: Long,
                             val fromDrop: Boolean = false, val fileName: String = name)

@Composable
fun LibreBugScreen(controller: UsbHostController, input: String, onInput: (String) -> Unit,
                   attachment: ConsoleAttachment?, preparing: Boolean, message: String?,
                   onAttach: () -> Unit, onRemoveAttachment: () -> Unit, onRun: () -> Unit,
                   onDrop: (DragEvent) -> Boolean, onConnect: (UsbCandidate) -> Unit) {
    val state by controller.state.collectAsState()
    var devicesOpen by rememberSaveable { mutableStateOf(false) }
    val active = state.adbOperation?.phase in listOf(AdbOperationPhase.RUNNING, AdbOperationPhase.CANCELLING)
    val ready = state.phase == UsbPhase.CONNECTED && (state.selected?.spec?.protocol == UsbProtocol.FASTBOOT ||
        state.selected?.spec?.protocol == UsbProtocol.ADB && state.adbHandshakePhase == AdbHandshakePhase.READY)
    val shell = state.adbOperation?.takeIf { active && it.interactiveShell }
    var viewport by remember { mutableStateOf(IntSize.Zero) }
    val cell = rememberTextMeasurer().measure("M", style = MaterialTheme.typography.bodySmall).size
    val padding = with(LocalDensity.current) { 32.dp.roundToPx() }
    LaunchedEffect(shell?.operationId, shell?.shellV2, shell?.phase, ready, viewport, cell) {
        if (shell != null && shell.shellV2 && ready && viewport.width > padding && viewport.height > padding) {
            controller.resizeShell(shell.operationId,
                ((viewport.height - padding) / cell.height.coerceAtLeast(1)).coerceIn(2, 256),
                ((viewport.width - padding) / cell.width.coerceAtLeast(1)).coerceIn(10, 512))
        }
    }
    Surface(color = MaterialTheme.colorScheme.background) {
        BoxWithConstraints(Modifier.fillMaxSize().safeDrawingPadding().imePadding(), contentAlignment = Alignment.TopCenter) {
            val compact = maxHeight < 520.dp
            Column(Modifier.widthIn(max = 880.dp).fillMaxSize().padding(horizontal = 16.dp)) {
                Row(Modifier.fillMaxWidth().padding(top = 8.dp, bottom = if (compact) 8.dp else 16.dp),
                    verticalAlignment = Alignment.CenterVertically) {
                    Surface(shape = RoundedCornerShape(12.dp), color = MaterialTheme.colorScheme.primary) {
                        Icon(painterResource(R.drawable.ic_terminal), null, Modifier.padding(10.dp).size(24.dp),
                            tint = MaterialTheme.colorScheme.onPrimary)
                    }
                    Column(Modifier.weight(1f).padding(start = 12.dp)) {
                        Text(stringResource(R.string.app_name), style = MaterialTheme.typography.titleLarge)
                        Text(stringResource(if (compact && ready) {
                            if (state.selected?.spec?.protocol == UsbProtocol.FASTBOOT) UsbR.string.usb_fastboot_ready else R.string.console_ready
                        } else R.string.console_workspace),
                            style = MaterialTheme.typography.labelMedium,
                            color = MaterialTheme.colorScheme.onSurfaceVariant)
                    }
                    OutlinedButton(onClick = { controller.refresh(); devicesOpen = true }) {
                        Icon(painterResource(R.drawable.ic_usb), null, Modifier.size(18.dp))
                        Spacer(Modifier.width(6.dp))
                        Text(stringResource(R.string.console_devices))
                    }
                }
                if (!compact) {
                    SessionStrip(state, onDisconnect = { controller.disconnect() })
                    Spacer(Modifier.height(16.dp))
                }
                Row(Modifier.fillMaxWidth(), verticalAlignment = Alignment.CenterVertically) {
                    Text(stringResource(R.string.console_title), style = MaterialTheme.typography.titleMedium)
                    Spacer(Modifier.weight(1f))
                    if (state.adbHistory.isNotEmpty()) TextButton(onClick = controller::clearAdbHistory) {
                        Text(stringResource(R.string.console_clear))
                    }
                }
                ConsoleHistory(state.adbHistory, controller, state.selected?.label.orEmpty(),
                    Modifier.weight(1f).fillMaxWidth().onSizeChanged { viewport = it })
                Spacer(Modifier.height(12.dp))
                if (shell != null) ShellComposer(shell, controller, ready, compact) else CommandComposer(input, onInput, attachment, preparing, message, ready && !active,
                    onAttach, onRemoveAttachment, onRun, onDrop,
                    active, state.adbOperation?.let { it.phase == AdbOperationPhase.CANCELLING ||
                        it.kind in listOf(AdbOperationKind.FASTBOOT_FLASH, AdbOperationKind.FASTBOOT_ERASE) && it.fastbootCommandDelivery in listOf(
                            com.ditzzy.librebug.nativebridge.FastbootCommandDelivery.MAY_HAVE_BEEN_SENT,
                            com.ditzzy.librebug.nativebridge.FastbootCommandDelivery.SENT) } == true, compact,
                    onCancel = { controller.cancelAdbOperation() },
                    fastboot = state.selected?.spec?.protocol == UsbProtocol.FASTBOOT)
                Spacer(Modifier.height(12.dp))
            }
        }
    }
    if (devicesOpen) DeviceDialog(state, { devicesOpen = false }, controller::refresh,
        onDisconnect = { controller.disconnect(); devicesOpen = false }) { candidate ->
        onConnect(candidate); devicesOpen = false
    }
}

@Composable
private fun SessionStrip(state: UsbUiState, onDisconnect: () -> Unit) {
    val ready = state.phase == UsbPhase.CONNECTED && (state.selected?.spec?.protocol == UsbProtocol.FASTBOOT ||
        state.selected?.spec?.protocol == UsbProtocol.ADB && state.adbHandshakePhase == AdbHandshakePhase.READY)
    val status = when (state.phase) {
        UsbPhase.IDLE -> R.string.console_disconnected
        UsbPhase.ERROR -> UsbR.string.usb_connection_failed
        UsbPhase.PERMISSION -> UsbR.string.usb_waiting_permission
        UsbPhase.OPENING -> UsbR.string.usb_opening
        UsbPhase.CLOSING -> UsbR.string.usb_closing
        UsbPhase.CONNECTED -> when (state.selected?.spec?.protocol) {
            UsbProtocol.FASTBOOT -> UsbR.string.usb_fastboot_ready
            else -> when (state.adbHandshakePhase) {
                AdbHandshakePhase.READY -> R.string.console_ready
                AdbHandshakePhase.AWAITING_AUTHORIZATION -> UsbR.string.usb_adb_waiting_authorization
                AdbHandshakePhase.FAILED -> UsbR.string.usb_adb_handshake_failed
                AdbHandshakePhase.CANCELLED -> UsbR.string.usb_adb_handshake_cancelled
                else -> UsbR.string.usb_adb_handshaking
            }
        }
    }
    Surface(shape = RoundedCornerShape(14.dp), color = MaterialTheme.colorScheme.surfaceContainerLow) {
        Row(Modifier.fillMaxWidth().padding(start = 14.dp, end = 6.dp, top = 8.dp, bottom = 8.dp),
            verticalAlignment = Alignment.CenterVertically) {
            Box(Modifier.size(8.dp).clip(CircleShape).background(if (ready) MaterialTheme.colorScheme.tertiary
                else MaterialTheme.colorScheme.outline))
            Column(Modifier.weight(1f).padding(horizontal = 10.dp)) {
                Text(state.selected?.label ?: stringResource(R.string.console_connect_device),
                    style = MaterialTheme.typography.labelLarge, maxLines = 1, overflow = TextOverflow.Ellipsis)
                Text(stringResource(status), style = MaterialTheme.typography.labelSmall,
                    color = if (ready) MaterialTheme.colorScheme.primary else MaterialTheme.colorScheme.onSurfaceVariant)
            }
            if (state.busy && state.phase != UsbPhase.CLOSING) TextButton(onClick = onDisconnect) {
                Text(stringResource(if (state.phase == UsbPhase.CONNECTED) UsbR.string.usb_disconnect else UsbR.string.usb_cancel))
            }
        }
    }
    state.message?.let {
        Text(it, Modifier.padding(top = 6.dp), style = MaterialTheme.typography.labelSmall,
            color = MaterialTheme.colorScheme.error)
    }
}

@Composable
private fun ConsoleHistory(history: List<AdbConsoleOperation>, controller: UsbHostController,
                           targetName: String, modifier: Modifier) {
    val scroll = rememberLazyListState()
    var follow by remember { mutableStateOf(true) }
    var scrollingToOutput by remember { mutableStateOf(false) }
    LaunchedEffect(scroll.isScrollInProgress, scroll.canScrollForward) {
        if (!scrollingToOutput && scroll.isScrollInProgress) follow = !scroll.canScrollForward
    }
    val last = history.lastOrNull()
    LaunchedEffect(last) {
        if (follow && history.isNotEmpty()) {
            scrollingToOutput = true
            try { scroll.scrollToItem(history.size) } finally { scrollingToOutput = false }
        }
    }
    Surface(modifier, shape = RoundedCornerShape(16.dp), color = MaterialTheme.colorScheme.surfaceContainerLowest,
        border = androidx.compose.foundation.BorderStroke(1.dp, MaterialTheme.colorScheme.outlineVariant)) {
        if (history.isEmpty()) Column(Modifier.fillMaxSize().padding(24.dp),
            verticalArrangement = Arrangement.Center, horizontalAlignment = Alignment.CenterHorizontally) {
            Icon(painterResource(R.drawable.ic_terminal), null, Modifier.size(36.dp), tint = MaterialTheme.colorScheme.primary)
            Spacer(Modifier.height(16.dp))
            Text(stringResource(R.string.console_empty_title), style = MaterialTheme.typography.titleMedium)
            Text(stringResource(R.string.console_empty_body), Modifier.padding(top = 8.dp),
                style = MaterialTheme.typography.bodyMedium, color = MaterialTheme.colorScheme.onSurfaceVariant)
        } else LazyColumn(state = scroll, contentPadding = PaddingValues(16.dp),
            verticalArrangement = Arrangement.spacedBy(20.dp)) {
            items(history, key = { it.operationId }) { operation -> OperationOutput(operation, controller, targetName) }
            item(key = "output-end") { Spacer(Modifier.height(1.dp)) }
        }
    }
}

@Composable
private fun OperationOutput(operation: AdbConsoleOperation, controller: UsbHostController, targetName: String) {
    val fastbootDownload = operation.kind == AdbOperationKind.FASTBOOT_DOWNLOAD
    val fastbootFlash = operation.kind == AdbOperationKind.FASTBOOT_FLASH
    val fastbootErase = operation.kind == AdbOperationKind.FASTBOOT_ERASE
    val partitionWrite = fastbootFlash || fastbootErase
    val transfer = operation.kind == AdbOperationKind.SYNC_PUSH || operation.kind == AdbOperationKind.SYNC_PULL || fastbootDownload || fastbootFlash
    val push = operation.kind == AdbOperationKind.SYNC_PUSH
    val name = operation.transferName ?: "file"
    val resultUnconfirmed = (operation.kind == AdbOperationKind.FASTBOOT_REBOOT &&
        operation.phase == AdbOperationPhase.FAILED || fastbootErase &&
        operation.phase in listOf(AdbOperationPhase.FAILED, AdbOperationPhase.CANCELLED)) &&
        operation.fastbootCommandDelivery in listOf(
            com.ditzzy.librebug.nativebridge.FastbootCommandDelivery.MAY_HAVE_BEEN_SENT,
            com.ditzzy.librebug.nativebridge.FastbootCommandDelivery.SENT) && operation.message != null
    val failed = operation.phase in listOf(AdbOperationPhase.FAILED, AdbOperationPhase.CANCELLED) && !resultUnconfirmed
    val terminal = operation.phase == AdbOperationPhase.COMPLETE
    val status = when (operation.phase) {
        AdbOperationPhase.FAILED -> if (resultUnconfirmed) "UNCONFIRMED" else "FAILED"
        AdbOperationPhase.CANCELLED -> if (resultUnconfirmed) "UNCONFIRMED" else "CANCELLED"
        AdbOperationPhase.CANCELLING -> stringResource(R.string.console_cancelling)
        AdbOperationPhase.COMPLETE -> if (operation.isLocal) stringResource(R.string.console_done)
        else if (transfer || fastbootErase || operation.kind in listOf(AdbOperationKind.FASTBOOT_GETVAR, AdbOperationKind.FASTBOOT_REBOOT) || operation.kind == AdbOperationKind.SHELL && operation.exitCodeKnown && operation.exitCode == 0)
            "OKAY" else operation.message.orEmpty()
        AdbOperationPhase.RUNNING -> if (partitionWrite && operation.fastbootFlashAwaitingConfirmation) "Awaiting confirmation"
        else if (partitionWrite && operation.fastbootCommandDelivery in listOf(
                com.ditzzy.librebug.nativebridge.FastbootCommandDelivery.MAY_HAVE_BEEN_SENT,
                com.ditzzy.librebug.nativebridge.FastbootCommandDelivery.SENT))
            if (fastbootErase) "Erasing target…" else "Writing target…"
        else if (partitionWrite && operation.transferBytes == 0L) "Checking target…"
        else if (transfer && operation.transferLengthKnown && operation.transferBytes >= operation.transferLength)
            stringResource(R.string.console_finalizing)
        else if (transfer) stringResource(R.string.console_bytes_progress, operation.transferBytes,
            if (operation.transferLengthKnown) operation.transferLength.toString() else "?")
        else stringResource(if (operation.interactiveShell) R.string.console_shell_active else R.string.console_running)
    }
    SelectionContainer {
        Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
            ConsoleText("› ${operation.input}", MaterialTheme.colorScheme.primary, FontWeight.Medium)
            if (transfer) {
                ConsoleText(stringResource(when {
                    fastbootDownload -> R.string.console_start_fastboot_download
                    fastbootFlash -> R.string.console_start_fastboot_flash
                    push -> R.string.console_start_push
                    else -> R.string.console_start_pull
                }, name),
                    MaterialTheme.colorScheme.onSurfaceVariant)
                ConsoleText(if (fastbootDownload) stringResource(R.string.console_fastboot_downloading, name, status)
                    else if (fastbootFlash) stringResource(R.string.console_fastboot_flashing,
                        name, operation.remotePath.orEmpty(), status)
                    else stringResource(if (push) R.string.console_sending else R.string.console_receiving,
                        name, operation.remotePath.orEmpty(), status),
                    when { failed -> MaterialTheme.colorScheme.error; terminal -> MaterialTheme.colorScheme.tertiary
                        else -> MaterialTheme.colorScheme.onSurface })
            }
            if (fastbootErase) {
                ConsoleText(stringResource(R.string.console_start_fastboot_erase, operation.remotePath.orEmpty()),
                    MaterialTheme.colorScheme.onSurfaceVariant)
                ConsoleText(stringResource(R.string.console_fastboot_erasing, operation.remotePath.orEmpty(), status),
                    when { failed -> MaterialTheme.colorScheme.error; terminal -> MaterialTheme.colorScheme.tertiary
                        else -> MaterialTheme.colorScheme.onSurface })
            }
            if (operation.stdout.isNotEmpty()) ConsoleText(operation.stdout, MaterialTheme.colorScheme.onSurface)
            if (operation.stderr.isNotEmpty()) ConsoleText("[stderr] ${operation.stderr}", MaterialTheme.colorScheme.error)
            if (!transfer && !fastbootErase) ConsoleText("${if (failed) "[!]" else if (resultUnconfirmed) "[?]" else "[i]"} $status",
                when { failed -> MaterialTheme.colorScheme.error; terminal -> MaterialTheme.colorScheme.tertiary
                    else -> MaterialTheme.colorScheme.onSurfaceVariant })
            operation.message?.takeIf { failed || resultUnconfirmed }?.let { ConsoleText(it,
                if (failed) MaterialTheme.colorScheme.error else MaterialTheme.colorScheme.onSurfaceVariant) }
            if (operation.outputTruncated) ConsoleText(stringResource(if (operation.interactiveShell)
                R.string.console_shell_output_tail else UsbR.string.usb_adb_shell_output_truncated),
                MaterialTheme.colorScheme.onSurfaceVariant)
        }
    }
    if (partitionWrite && operation.phase == AdbOperationPhase.RUNNING &&
        operation.fastbootFlashAwaitingConfirmation) {
        var submitted by remember(operation.operationId) { mutableStateOf(false) }
        AlertDialog(onDismissRequest = {
            if (!submitted) submitted = controller.confirmFastbootFlash(operation.operationId, false)
        }, title = { Text(stringResource(if (fastbootErase) R.string.console_fastboot_erase_confirm_title
            else R.string.console_fastboot_flash_confirm_title)) },
            text = {
                Column(Modifier.heightIn(max = 360.dp).verticalScroll(rememberScrollState()),
                    verticalArrangement = Arrangement.spacedBy(8.dp)) {
                    if (fastbootErase) Text(stringResource(R.string.console_fastboot_erase_confirm_target, targetName))
                    else Text(stringResource(R.string.console_fastboot_flash_confirm_target, targetName, name))
                    Text(operation.stdout, style = MaterialTheme.typography.bodySmall,
                        fontFamily = FontFamily.Monospace)
                }
            }, confirmButton = {
                TextButton(enabled = !submitted, onClick = {
                    submitted = controller.confirmFastbootFlash(operation.operationId, true)
                }) { Text(stringResource(if (fastbootErase) R.string.console_fastboot_erase_confirm_button
                    else R.string.console_fastboot_flash_confirm_button)) }
            }, dismissButton = {
                TextButton(enabled = !submitted, onClick = {
                    submitted = controller.confirmFastbootFlash(operation.operationId, false)
                }) { Text(stringResource(R.string.console_fastboot_flash_cancel_button)) }
            })
    }
}

@Composable
private fun ConsoleText(text: String, color: Color, weight: FontWeight = FontWeight.Normal) {
    Text(text, style = MaterialTheme.typography.bodySmall, color = color, fontWeight = weight)
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun ShellComposer(operation: AdbConsoleOperation, controller: UsbHostController, ready: Boolean, compact: Boolean) {
    var line by remember(operation.operationId) { mutableStateOf("") }
    var inputFailed by remember(operation.operationId) { mutableStateOf(false) }
    val enabled = ready && operation.shellV2 && !operation.exitCodeKnown && operation.phase == AdbOperationPhase.RUNNING
    val valid = encodeShellLine(line) != null
    val focusManager = LocalFocusManager.current
    val imeVisible = WindowInsets.isImeVisible
    var imeWasVisible by remember { mutableStateOf(false) }
    var focused by remember { mutableStateOf(false) }
    LaunchedEffect(imeVisible) {
        if (imeWasVisible && !imeVisible && focused) focusManager.clearFocus()
        imeWasVisible = imeVisible
    }
    fun send() {
        if (!enabled || !valid) return
        inputFailed = !controller.sendShellLine(operation.operationId, line)
        if (!inputFailed) line = ""
    }
    fun control(code: Int) {
        if (!enabled) return
        inputFailed = !controller.sendShellControl(operation.operationId, code)
        if (!inputFailed && code == 3) line = ""
    }
    Surface(shape = RoundedCornerShape(16.dp), color = MaterialTheme.colorScheme.surfaceContainerLow) {
        Column(Modifier.fillMaxWidth().padding(12.dp), verticalArrangement = Arrangement.spacedBy(8.dp)) {
            OutlinedTextField(value = line,
                onValueChange = { if (it.length <= 4095) { line = it; inputFailed = false } },
                modifier = Modifier.fillMaxWidth().onFocusChanged { focused = it.isFocused }.onPreviewKeyEvent {
                    if (it.type != KeyEventType.KeyDown) false else when {
                        it.isCtrlPressed && it.key == Key.C -> { control(3); true }
                        it.isCtrlPressed && it.key == Key.D -> { control(4); true }
                        it.key == Key.Enter && !it.isShiftPressed && !it.isAltPressed && !it.isCtrlPressed -> { send(); true }
                        else -> false
                    }
                },
                enabled = enabled, singleLine = true,
                textStyle = TextStyle(fontFamily = FontFamily.Monospace),
                label = { Text(stringResource(R.string.console_shell_input)) },
                placeholder = { Text("cd /sdcard") }, isError = !valid,
                trailingIcon = {
                    IconButton(onClick = { send() }, enabled = enabled && valid) {
                        Icon(painterResource(R.drawable.ic_send), stringResource(R.string.console_shell_send))
                    }
                },
                keyboardOptions = KeyboardOptions(capitalization = KeyboardCapitalization.None,
                    autoCorrectEnabled = false, imeAction = ImeAction.Send),
                keyboardActions = KeyboardActions(onSend = { send() }), shape = RoundedCornerShape(10.dp))
            Row(Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.spacedBy(8.dp),
                verticalAlignment = Alignment.CenterVertically) {
                OutlinedButton(onClick = { control(3) }, enabled = enabled) { Text("Ctrl-C") }
                OutlinedButton(onClick = { control(4) }, enabled = enabled) { Text("Ctrl-D") }
                Spacer(Modifier.weight(1f))
                TextButton(onClick = { controller.cancelAdbOperation() },
                    enabled = operation.phase == AdbOperationPhase.RUNNING) {
                    Text(stringResource(R.string.console_shell_close))
                }
            }
            if (!compact) Text(stringResource(R.string.console_shell_hint),
                style = MaterialTheme.typography.labelSmall, color = MaterialTheme.colorScheme.onSurfaceVariant)
            if (inputFailed || !valid) Text(stringResource(if (!valid) R.string.console_shell_input_limit
                else R.string.console_shell_input_failed), color = MaterialTheme.colorScheme.error,
                style = MaterialTheme.typography.labelSmall)
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun CommandComposer(input: String, onInput: (String) -> Unit, attachment: ConsoleAttachment?,
                            preparing: Boolean, message: String?, enabled: Boolean,
                            onAttach: () -> Unit, onRemove: () -> Unit, onRun: () -> Unit,
                            onDrop: (DragEvent) -> Boolean, active: Boolean, cancelling: Boolean,
                            compact: Boolean, onCancel: () -> Unit, fastboot: Boolean) {
    val focusManager = LocalFocusManager.current
    val canRun = !active && (enabled || parseConsoleInput(input)?.isLocal == true)
    val imeVisible = WindowInsets.isImeVisible
    var imeWasVisible by remember { mutableStateOf(false) }
    var commandFocused by remember { mutableStateOf(false) }
    LaunchedEffect(imeVisible) {
        // Dismissing the IME ends editing; layout changes must not reopen it.
        if (imeWasVisible && !imeVisible && commandFocused) focusManager.clearFocus()
        imeWasVisible = imeVisible
    }
    var dragOver by remember { mutableStateOf(false) }
    val allowDrop by rememberUpdatedState(enabled && !preparing)
    val receive by rememberUpdatedState(onDrop)
    val target = remember {
        object : DragAndDropTarget {
            override fun onEntered(event: DragAndDropEvent) { dragOver = true }
            override fun onExited(event: DragAndDropEvent) { dragOver = false }
            override fun onEnded(event: DragAndDropEvent) { dragOver = false }
            override fun onDrop(event: DragAndDropEvent): Boolean {
                dragOver = false
                return allowDrop && receive(event.toAndroidDragEvent())
            }
        }
    }
    Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
        if (!compact) Row(Modifier.fillMaxWidth().horizontalScroll(rememberScrollState()), horizontalArrangement = Arrangement.spacedBy(8.dp)) {
            val suggestions = if (fastboot) listOf("Help" to "fastboot help", "Devices" to "fastboot devices",
                "Product" to "fastboot getvar product", "All variables" to "fastboot getvar all",
                "Reboot" to "fastboot reboot",
                "Bootloader" to "fastboot reboot bootloader", "Fastbootd" to "fastboot reboot fastboot",
                "Download" to "fastboot download @file", "Flash" to "fastboot flash boot @file") else
                listOf("Help" to "adb help", "Devices" to "adb devices", "Shell" to "adb shell", "Push" to "adb push @file /sdcard/Download/file.bin",
                    "Pull" to "adb pull /sdcard/Download/file.bin", "Reboot" to "adb reboot")
            suggestions.forEach { (label, command) ->
                SuggestionChip(onClick = { onInput(command) }, label = { Text(label) }, enabled = !active && !preparing)
            }
        }
        Surface(shape = RoundedCornerShape(16.dp), color = MaterialTheme.colorScheme.surfaceContainerLow,
            border = androidx.compose.foundation.BorderStroke(if (dragOver) 2.dp else 1.dp,
                if (dragOver) MaterialTheme.colorScheme.primary else MaterialTheme.colorScheme.outlineVariant),
            modifier = Modifier.fillMaxWidth()) {
            Column(Modifier.padding(12.dp), verticalArrangement = Arrangement.spacedBy(8.dp)) {
                OutlinedTextField(value = input, onValueChange = { if (it.length <= 8192) onInput(it) },
                    modifier = Modifier.fillMaxWidth().onFocusChanged { commandFocused = it.isFocused },
                    enabled = !active && !preparing,
                    // Keep IME options stable as keyboard insets change the compact layout.
                    textStyle = TextStyle(fontFamily = FontFamily.Monospace), singleLine = true,
                    label = { Text(stringResource(R.string.console_command)) },
                    placeholder = { Text(if (fastboot) "fastboot getvar product" else "adb shell id") },
                    keyboardOptions = KeyboardOptions(capitalization = KeyboardCapitalization.None,
                        autoCorrectEnabled = false, imeAction = ImeAction.Send),
                    keyboardActions = KeyboardActions(onSend = { if (canRun && !preparing) onRun() }),
                    shape = RoundedCornerShape(10.dp))
                if (attachment != null) InputChip(selected = true, onClick = onRemove,
                    shape = RoundedCornerShape(8.dp), enabled = !active && !preparing,
                    label = { Text("@file · ${attachment.name}", maxLines = 1, overflow = TextOverflow.Ellipsis) },
                    trailingIcon = { Icon(painterResource(R.drawable.ic_close),
                        stringResource(R.string.console_remove_file), Modifier.size(16.dp)) })
                Row(Modifier.fillMaxWidth().dragAndDropTarget(
                    shouldStartDragAndDrop = { allowDrop }, target = target),
                    verticalAlignment = Alignment.CenterVertically) {
                    IconButton(onClick = onAttach, enabled = enabled && !preparing) {
                        Icon(painterResource(R.drawable.ic_attach), stringResource(R.string.console_attach_file))
                    }
                    Text(stringResource(if (preparing) R.string.console_preparing else if (dragOver) R.string.console_drop_here
                        else if (fastboot) R.string.console_fastboot_hint else R.string.console_attach_hint), modifier = Modifier.weight(1f).padding(horizontal = 6.dp),
                        style = MaterialTheme.typography.labelSmall, color = MaterialTheme.colorScheme.onSurfaceVariant)
                    if (active) OutlinedButton(onClick = onCancel, enabled = !cancelling) {
                        Text(stringResource(UsbR.string.usb_cancel))
                    } else Button(onClick = onRun, enabled = canRun && !preparing && input.isNotBlank()) {
                        Icon(painterResource(R.drawable.ic_send), null, Modifier.size(18.dp))
                        Spacer(Modifier.width(6.dp))
                        Text(stringResource(R.string.console_run))
                    }
                }
                message?.let { Text(it, color = MaterialTheme.colorScheme.error, style = MaterialTheme.typography.labelSmall) }
            }
        }
    }
}

@Composable
private fun DeviceDialog(state: UsbUiState, dismiss: () -> Unit, refresh: () -> Unit,
                         onDisconnect: () -> Unit, connect: (UsbCandidate) -> Unit) {
    AlertDialog(onDismissRequest = dismiss, title = { Text(stringResource(R.string.console_devices)) },
        text = {
            Column(Modifier.heightIn(max = 400.dp).verticalScroll(rememberScrollState()),
                verticalArrangement = Arrangement.spacedBy(12.dp)) {
                if (state.busy || state.message != null) {
                    SessionStrip(state, onDisconnect)
                }
                if (!state.hostSupported) Text(stringResource(UsbR.string.usb_host_unavailable))
                else if (state.devices.isEmpty()) Text(stringResource(UsbR.string.usb_no_devices))
                state.devices.forEach { candidate ->
                    OutlinedCard {
                        Column(Modifier.fillMaxWidth().padding(14.dp)) {
                            Text(candidate.label, style = MaterialTheme.typography.titleSmall)
                            Text(String.format(Locale.ROOT, "%s · %04X:%04X", candidate.spec.protocol.label,
                                candidate.vendorId, candidate.productId), style = MaterialTheme.typography.labelSmall)
                            Text(stringResource(R.string.console_interface, candidate.spec.number, candidate.spec.alternate),
                                style = MaterialTheme.typography.labelSmall, color = MaterialTheme.colorScheme.onSurfaceVariant)
                            TextButton(onClick = { connect(candidate) }, enabled = state.canConnect) {
                                Text(stringResource(UsbR.string.usb_connect))
                            }
                        }
                    }
                }
            }
        }, dismissButton = { TextButton(onClick = refresh) { Text(stringResource(UsbR.string.usb_refresh)) } },
        confirmButton = { TextButton(onClick = dismiss) { Text(stringResource(R.string.console_done)) } })
}
