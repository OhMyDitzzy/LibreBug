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
import android.content.Intent
import android.content.pm.PackageManager
import android.net.Uri
import android.os.Build
import android.os.Bundle
import android.os.CancellationSignal
import android.os.Environment
import android.provider.DocumentsContract
import android.provider.OpenableColumns
import android.view.DragEvent
import android.view.DragAndDropPermissions
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import androidx.activity.enableEdgeToEdge
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import androidx.core.content.ContextCompat
import com.ditzzy.librebug.nativebridge.AdbOperationKind
import com.ditzzy.librebug.ui.ConsoleAttachment
import com.ditzzy.librebug.ui.LibreBugScreen
import com.ditzzy.librebug.ui.theme.LibreBugTheme
import com.ditzzy.librebug.usb.ConsoleInput
import com.ditzzy.librebug.usb.UsbCandidate
import com.ditzzy.librebug.usb.UsbHostController
import com.ditzzy.librebug.usb.UsbProtocol
import com.ditzzy.librebug.usb.consoleDisplayName
import com.ditzzy.librebug.usb.manualStorageDocumentId
import com.ditzzy.librebug.usb.parseConsoleInput
import com.ditzzy.librebug.usb.quoteConsoleArgument
import com.ditzzy.librebug.usb.resolvePushDestination
import java.io.FileNotFoundException
import java.util.concurrent.Executors

class MainActivity : ComponentActivity() {
    private val controller by lazy { UsbHostController.get(this) }
    private val metadataWorker = Executors.newSingleThreadExecutor()
    private var metadataCancellation: CancellationSignal? = null
    private var metadataVersion = 0L
    private var dropPermission: DragAndDropPermissions? = null
    private var pendingCandidateKey: String? = null
    private var pendingPullInput: String? = null
    private var pendingManualPush: ManualPushRequest? = null
    private var pickerGeneration = -1L
    private var input by mutableStateOf("adb shell id")
    private var attachment by mutableStateOf<ConsoleAttachment?>(null)
    private var message by mutableStateOf<String?>(null)
    private var preparing by mutableStateOf(false)
    private var pickerOpen by mutableStateOf(false)

    private val openDocument = registerForActivityResult(ActivityResultContracts.OpenDocument()) { uri ->
        pickerOpen = false
        if (uri != null && pickerGeneration == controller.transferGeneration()) attachDocument(uri, null)
        else if (uri != null) message = getString(R.string.console_session_changed)
    }
    private val createDocument = registerForActivityResult(ActivityResultContracts.CreateDocument("application/octet-stream")) { uri ->
        pickerOpen = false
        val command = pendingPullInput
        val request = command?.let(::parseConsoleInput) as? ConsoleInput.Pull
        pendingPullInput = null
        if (uri != null && request != null) {
            if (command != input) {
                message = getString(R.string.console_command_changed); return@registerForActivityResult
            }
            val name = consoleDisplayName(request.remotePath.substringAfterLast('/'))
            if (!controller.runAdbTransfer(AdbOperationKind.SYNC_PULL, uri, request.remotePath, pickerGeneration,
                    name, targetSerial = request.targetSerial))
                message = getString(R.string.console_not_ready)
        }
    }
    private val openManualDocument = registerForActivityResult(ActivityResultContracts.StartActivityForResult()) { result ->
        pickerOpen = false
        val pending = pendingManualPush
        pendingManualPush = null
        val data = result.data
        val uri = data?.data
        if (result.resultCode == RESULT_OK && pending != null && uri != null) {
            if (pending.generation != controller.transferGeneration()) {
                message = getString(R.string.console_session_changed); return@registerForActivityResult
            }
            if (pending.input != input) {
                message = getString(R.string.console_command_changed); return@registerForActivityResult
            }
            val documentId = try { DocumentsContract.getDocumentId(uri) } catch (_: RuntimeException) { null }
            if (uri.scheme != "content" || uri.authority != STORAGE_DOCUMENTS_AUTHORITY || documentId != pending.documentId) {
                message = getString(R.string.console_manual_file_mismatch, pending.localPath)
            } else {
                val flags = data?.flags ?: 0
                if (flags and Intent.FLAG_GRANT_PERSISTABLE_URI_PERMISSION != 0 &&
                    flags and Intent.FLAG_GRANT_READ_URI_PERMISSION != 0) {
                    try { contentResolver.takePersistableUriPermission(uri, Intent.FLAG_GRANT_READ_URI_PERMISSION) }
                    catch (_: SecurityException) { /* The current picker grant may still be usable. */ }
                }
                prepareManualPush(pending, uri, requestPermission = false)
            }
        }
    }
    private val notifications = registerForActivityResult(ActivityResultContracts.RequestPermission()) {
        controller.state.value.devices.firstOrNull { it.key == pendingCandidateKey }?.let(controller::connect)
        pendingCandidateKey = null
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        pendingCandidateKey = savedInstanceState?.getString("notificationCandidate")
        input = savedInstanceState?.getString("consoleInput") ?: input
        // A process restart must not reuse a request bound to an old native session.
        savedInstanceState?.takeIf { it.getString("runtimeId") == controller.runtimeId }?.let { saved ->
            pickerGeneration = saved.getLong("pickerGeneration", -1)
            pickerOpen = saved.getBoolean("pickerOpen")
            pendingPullInput = saved.getString("pullInput")
            pendingManualPush = saved.getString("manualPushInput")?.let { manualPushRequest(it, pickerGeneration) }
            if (saved.getBoolean("dropAttachment")) message = getString(R.string.console_drop_reattach)
            saved.getString("attachmentUri")?.let { uri ->
                attachment = ConsoleAttachment(uri, saved.getString("attachmentName") ?: "file",
                    saved.getLong("attachmentGeneration", -1), fileName = saved.getString("attachmentFileName") ?: "file")
            }
        }
        enableEdgeToEdge()
        setContent {
            LibreBugTheme {
                LibreBugScreen(controller = controller, input = input,
                    onInput = { input = it; message = null }, attachment = attachment,
                    preparing = preparing || pickerOpen, message = message,
                    onAttach = ::chooseAttachment, onRemoveAttachment = ::removeAttachment,
                    onRun = ::runInput, onDrop = ::receiveDrop, onConnect = ::connect)
            }
        }
    }

    private fun connect(candidate: UsbCandidate) {
        if (pendingCandidateKey != null) return
        removeAttachment()
        if (Build.VERSION.SDK_INT >= 33 && ContextCompat.checkSelfPermission(this,
                Manifest.permission.POST_NOTIFICATIONS) != PackageManager.PERMISSION_GRANTED) {
            pendingCandidateKey = candidate.key
            notifications.launch(Manifest.permission.POST_NOTIFICATIONS)
        } else controller.connect(candidate)
    }

    private fun chooseAttachment() {
        if (pickerOpen || preparing) return
        pickerGeneration = controller.transferGeneration()
        pickerOpen = true
        try { openDocument.launch(arrayOf("*/*")) }
        catch (_: RuntimeException) { pickerOpen = false; message = getString(R.string.console_picker_failed) }
    }

    private fun receiveDrop(event: DragEvent): Boolean {
        if (preparing || pickerOpen) return false
        val clip = event.clipData ?: return false
        if (clip.itemCount != 1) { message = getString(R.string.console_drop_one); return false }
        val uri = clip.getItemAt(0).uri?.takeIf { it.scheme == "content" } ?: run {
            message = getString(R.string.console_drop_one); return false
        }
        val permission = try { requestDragAndDropPermissions(event) } catch (_: RuntimeException) { null }
        attachDocument(uri, permission)
        return true
    }

    private fun attachDocument(uri: Uri, permission: DragAndDropPermissions?) {
        removeAttachment()
        dropPermission = permission
        preparing = true
        message = null
        val version = ++metadataVersion
        val generation = controller.transferGeneration()
        val signal = CancellationSignal().also { metadataCancellation = it }
        metadataWorker.execute {
            val name = try {
                contentResolver.query(uri, arrayOf(OpenableColumns.DISPLAY_NAME), null, null, null, signal)?.use { cursor ->
                    if (cursor.moveToFirst()) cursor.getString(0) else null
                } ?: "file"
            } catch (_: Exception) { null }
            runOnUiThread {
                if (isDestroyed || version != metadataVersion) return@runOnUiThread
                metadataCancellation = null
                preparing = false
                if (name == null || generation != controller.transferGeneration()) {
                    dropPermission?.release(); dropPermission = null
                    message = getString(if (name == null) R.string.console_document_failed else R.string.console_session_changed)
                } else {
                    val displayName = consoleDisplayName(name)
                    // Preserve the actual basename for a directory destination; display labels may be truncated.
                    attachment = ConsoleAttachment(uri.toString(), displayName, generation, permission != null,
                        name.takeIf { it.length <= 4095 } ?: "")
                    val fastbootReady = controller.state.value.selected?.spec?.protocol == UsbProtocol.FASTBOOT
                    if (fastbootReady && parseConsoleInput(input) !is ConsoleInput.FastbootDownload &&
                        parseConsoleInput(input) !is ConsoleInput.FastbootFlash) {
                        input = "fastboot download @file"
                    } else if (!fastbootReady && parseConsoleInput(input) !is ConsoleInput.Push &&
                        !input.trimStart().startsWith("adb push ")) {
                        val component = displayName.replace('/', '_').replace(',', '_')
                        val path = "/sdcard/Download/$component"
                        input = "adb push @file ${quoteConsoleArgument(path)}"
                    }
                }
            }
        }
    }

    private fun removeAttachment() {
        ++metadataVersion
        metadataCancellation?.cancel(); metadataCancellation = null
        preparing = false
        attachment = null
        dropPermission?.release(); dropPermission = null
    }

    private fun runInput() {
        if (preparing || pickerOpen) return
        message = null
        val request = parseConsoleInput(input)
        if (request != null && !request.isLocal && !controller.checkAdbTarget(input)) return
        when (request) {
            null -> message = getString(R.string.console_invalid_command)
            ConsoleInput.Help, ConsoleInput.FastbootHelp, ConsoleInput.Version, is ConsoleInput.Devices, is ConsoleInput.FastbootDevices -> {
                if (attachment != null) { message = getString(R.string.console_attachment_push_only); return }
                if (!controller.runLocalAdbCommand(input)) message = getString(R.string.console_not_ready)
            }
            is ConsoleInput.FastbootGetvar, is ConsoleInput.FastbootReboot, is ConsoleInput.FastbootErase -> {
                if (attachment != null) { message = getString(R.string.console_attachment_push_only); return }
                if (!controller.runFastbootCommand(input)) message = getString(R.string.console_not_ready)
            }
            is ConsoleInput.FastbootDownload -> {
                val file = attachment
                if (file == null) { chooseAttachment(); return }
                if (controller.runFastbootDownload(input, Uri.parse(file.uri), file.generation, file.fileName)) {
                    removeAttachment()
                } else message = getString(R.string.console_not_ready)
            }
            is ConsoleInput.FastbootFlash -> {
                val file = attachment
                if (file == null) { chooseAttachment(); return }
                if (controller.runFastbootFlash(input, Uri.parse(file.uri), file.generation, file.fileName)) {
                    removeAttachment()
                } else message = getString(R.string.console_not_ready)
            }
            is ConsoleInput.Execute -> {
                if (attachment != null) { message = getString(R.string.console_attachment_push_only); return }
                if (!controller.runAdbCommand(input)) message = getString(R.string.console_not_ready)
            }
            is ConsoleInput.Push -> {
                if (request.localPath != null) {
                    if (attachment != null) { message = getString(R.string.console_manual_remove_attachment); return }
                    val pending = manualPushRequest(input, controller.transferGeneration())
                    if (pending == null) { message = getString(R.string.console_manual_path_unsupported); return }
                    if (resolvePushDestination(pending.remotePath, pending.localPath.substringAfterLast('/')) == null) {
                        message = getString(R.string.console_invalid_destination); return
                    }
                    val uri = DocumentsContract.buildDocumentUri(STORAGE_DOCUMENTS_AUTHORITY, pending.documentId)
                    prepareManualPush(pending, uri, requestPermission = true)
                    return
                }
                val file = attachment
                if (file == null) { chooseAttachment(); return }
                if (startPush(Uri.parse(file.uri), request.remotePath, file.generation, file.fileName,
                        targetSerial = request.targetSerial)) removeAttachment()
            }
            is ConsoleInput.Pull -> {
                if (attachment != null) { message = getString(R.string.console_attachment_push_only); return }
                pendingPullInput = input
                pickerGeneration = controller.transferGeneration()
                pickerOpen = true
                try { createDocument.launch(consoleDisplayName(request.remotePath.substringAfterLast('/'))) }
                catch (_: RuntimeException) {
                    pickerOpen = false; pendingPullInput = null; message = getString(R.string.console_picker_failed)
                }
            }
        }
    }

    private fun startPush(uri: Uri, remotePath: String, generation: Long, fileName: String,
                          localPath: String? = null, targetSerial: String? = null): Boolean {
        val destination = resolvePushDestination(remotePath, fileName)
        if (destination == null) { message = getString(R.string.console_invalid_destination); return false }
        if (!controller.runAdbTransfer(AdbOperationKind.SYNC_PUSH, uri, destination, generation, fileName, localPath, targetSerial)) {
            message = getString(R.string.console_not_ready); return false
        }
        return true
    }

    private fun manualPushRequest(command: String, generation: Long): ManualPushRequest? {
        val request = parseConsoleInput(command) as? ConsoleInput.Push ?: return null
        val path = request.localPath ?: return null
        val documentId = manualStorageDocumentId(path, Environment.getExternalStorageDirectory().absolutePath) ?: return null
        return ManualPushRequest(command, path, request.remotePath, documentId, generation, request.targetSerial)
    }

    private fun prepareManualPush(pending: ManualPushRequest, uri: Uri, requestPermission: Boolean) {
        preparing = true
        val version = ++metadataVersion
        val signal = CancellationSignal().also { metadataCancellation = it }
        metadataWorker.execute {
            val failure = try {
                // Probe access without reading/copying file contents. The service owns the transfer descriptor.
                contentResolver.openFileDescriptor(uri, "r", signal)?.use { }
                    ?: throw FileNotFoundException("Document unavailable")
                null
            } catch (error: Exception) { error }
            runOnUiThread {
                if (isDestroyed || version != metadataVersion) return@runOnUiThread
                metadataCancellation = null
                preparing = false
                when {
                    pending.generation != controller.transferGeneration() -> message = getString(R.string.console_session_changed)
                    pending.input != input -> message = getString(R.string.console_command_changed)
                    failure == null -> startPush(uri, pending.remotePath, pending.generation,
                        pending.localPath.substringAfterLast('/'), pending.localPath, pending.targetSerial)
                    requestPermission && (failure is SecurityException || failure is FileNotFoundException) ->
                        chooseManualDocument(pending, uri)
                    else -> message = getString(R.string.console_manual_document_failed, pending.localPath)
                }
            }
        }
    }

    private fun chooseManualDocument(pending: ManualPushRequest, uri: Uri) {
        val intent = Intent(Intent.ACTION_OPEN_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE).setType("*/*")
            .addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION or Intent.FLAG_GRANT_PERSISTABLE_URI_PERMISSION)
        if (Build.VERSION.SDK_INT >= 26) intent.putExtra(DocumentsContract.EXTRA_INITIAL_URI, uri)
        pendingManualPush = pending
        pickerGeneration = pending.generation
        pickerOpen = true
        message = getString(R.string.console_manual_choose_file, pending.localPath)
        try { openManualDocument.launch(intent) }
        catch (_: RuntimeException) {
            pickerOpen = false; pendingManualPush = null; message = getString(R.string.console_picker_failed)
        }
    }

    override fun onSaveInstanceState(outState: Bundle) {
        outState.putString("notificationCandidate", pendingCandidateKey)
        outState.putString("runtimeId", controller.runtimeId)
        outState.putString("consoleInput", input)
        outState.putLong("pickerGeneration", pickerGeneration)
        outState.putBoolean("pickerOpen", pickerOpen)
        outState.putString("pullInput", pendingPullInput)
        outState.putString("manualPushInput", pendingManualPush?.input)
        outState.putBoolean("dropAttachment", attachment?.fromDrop == true || dropPermission != null)
        // Drop grants belong to this Activity. Pending drops must be selected again
        // after recreation; submitted transfers carry a grant in the service Intent.
        attachment?.takeUnless { it.fromDrop }?.let {
            outState.putString("attachmentUri", it.uri)
            outState.putString("attachmentName", it.name)
            outState.putString("attachmentFileName", it.fileName)
            outState.putLong("attachmentGeneration", it.generation)
        }
        super.onSaveInstanceState(outState)
    }

    override fun onStart() { super.onStart(); controller.refresh() }

    override fun onDestroy() {
        removeAttachment()
        metadataWorker.shutdownNow()
        super.onDestroy()
    }

    private data class ManualPushRequest(val input: String, val localPath: String, val remotePath: String,
                                         val documentId: String, val generation: Long, val targetSerial: String?)

    companion object {
        private const val STORAGE_DOCUMENTS_AUTHORITY = "com.android.externalstorage.documents"
    }
}
