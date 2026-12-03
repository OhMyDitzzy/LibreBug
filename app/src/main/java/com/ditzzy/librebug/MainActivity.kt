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
import android.net.Uri
import android.os.Build
import android.os.Bundle
import android.os.CancellationSignal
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
import com.ditzzy.librebug.usb.consoleDisplayName
import com.ditzzy.librebug.usb.parseConsoleInput
import com.ditzzy.librebug.usb.quoteConsoleArgument
import java.util.concurrent.Executors

class MainActivity : ComponentActivity() {
    private val controller by lazy { UsbHostController.get(this) }
    private val metadataWorker = Executors.newSingleThreadExecutor()
    private var metadataCancellation: CancellationSignal? = null
    private var metadataVersion = 0L
    private var dropPermission: DragAndDropPermissions? = null
    private var pendingCandidateKey: String? = null
    private var pendingPullPath: String? = null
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
        val path = pendingPullPath
        pendingPullPath = null
        if (uri != null && path != null) {
            val name = consoleDisplayName(path.substringAfterLast('/'))
            if (!controller.runAdbTransfer(AdbOperationKind.SYNC_PULL, uri, path, pickerGeneration, name))
                message = getString(R.string.console_not_ready)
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
            pendingPullPath = saved.getString("pullPath")
            if (saved.getBoolean("dropAttachment")) message = getString(R.string.console_drop_reattach)
            saved.getString("attachmentUri")?.let { uri ->
                attachment = ConsoleAttachment(uri, saved.getString("attachmentName") ?: "file",
                    saved.getLong("attachmentGeneration", -1))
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
                    attachment = ConsoleAttachment(uri.toString(), displayName, generation, permission != null)
                    if (!input.trimStart().startsWith("adb push ")) {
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
        message = null
        when (val request = parseConsoleInput(input)) {
            null -> message = getString(R.string.console_invalid_command)
            is ConsoleInput.Execute -> {
                if (attachment != null) { message = getString(R.string.console_attachment_push_only); return }
                if (!controller.runAdbCommand(request.input)) message = getString(R.string.console_not_ready)
            }
            is ConsoleInput.Push -> {
                val file = attachment
                if (file == null) { chooseAttachment(); return }
                if (controller.runAdbTransfer(AdbOperationKind.SYNC_PUSH, Uri.parse(file.uri), request.remotePath,
                        file.generation, file.name)) removeAttachment()
                else message = getString(R.string.console_not_ready)
            }
            is ConsoleInput.Pull -> {
                if (attachment != null) { message = getString(R.string.console_attachment_push_only); return }
                pendingPullPath = request.remotePath
                pickerGeneration = controller.transferGeneration()
                pickerOpen = true
                try { createDocument.launch(consoleDisplayName(request.remotePath.substringAfterLast('/'))) }
                catch (_: RuntimeException) {
                    pickerOpen = false; pendingPullPath = null; message = getString(R.string.console_picker_failed)
                }
            }
        }
    }

    override fun onSaveInstanceState(outState: Bundle) {
        outState.putString("notificationCandidate", pendingCandidateKey)
        outState.putString("runtimeId", controller.runtimeId)
        outState.putString("consoleInput", input)
        outState.putLong("pickerGeneration", pickerGeneration)
        outState.putBoolean("pickerOpen", pickerOpen)
        outState.putString("pullPath", pendingPullPath)
        outState.putBoolean("dropAttachment", attachment?.fromDrop == true || dropPermission != null)
        // Drop grants belong to this Activity. Pending drops must be selected again
        // after recreation; submitted transfers carry a grant in the service Intent.
        attachment?.takeUnless { it.fromDrop }?.let {
            outState.putString("attachmentUri", it.uri)
            outState.putString("attachmentName", it.name)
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
}
