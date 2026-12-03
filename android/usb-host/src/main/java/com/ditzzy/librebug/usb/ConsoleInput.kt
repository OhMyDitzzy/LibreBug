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

sealed interface ConsoleInput {
    data class Devices(val longFormat: Boolean = false) : ConsoleInput
    data class Execute(val input: String) : ConsoleInput
    data class Push(val remotePath: String, val localPath: String? = null) : ConsoleInput
    data class Pull(val remotePath: String) : ConsoleInput
}

// @file refers to the attached document, never to a filesystem path derived from its URI.
fun parseConsoleInput(input: String): ConsoleInput? {
    if (input.length > 8192 || input.any { it == '\u0000' || it == '\n' || it == '\r' }) return null
    if (parseAdbConsoleInput(input) != null) return ConsoleInput.Execute(input)
    val args = consoleArguments(input) ?: return null
    return when {
        args == listOf("adb", "devices") -> ConsoleInput.Devices()
        args == listOf("adb", "devices", "-l") -> ConsoleInput.Devices(longFormat = true)
        args.size == 4 && args.take(2) == listOf("adb", "push") && validAdbTransferPath(args[3]) &&
            (args[2] == "@file" || validManualSourcePath(args[2])) ->
            ConsoleInput.Push(args[3], args[2].takeUnless { it == "@file" })
        args.size == 3 && args.take(2) == listOf("adb", "pull") && validAdbTransferPath(args[2]) ->
            ConsoleInput.Pull(args[2])
        else -> null
    }
}

internal fun validManualSourcePath(path: String): Boolean =
    path.startsWith('/') && path.toByteArray(Charsets.UTF_8).let {
        it.size <= 4095 && it.toString(Charsets.UTF_8) == path
    } && path.none { it.isISOControl() || it == '\u2028' || it == '\u2029' } &&
        path.substring(1).split('/').none { it.isEmpty() || it == "." || it == ".." }

// Resolve only known shared-storage aliases. This never infers a disk path from a document URI.
fun manualStorageDocumentId(path: String, primaryStorageRoot: String): String? {
    if (!validManualSourcePath(path)) return null
    val primary = listOf("/sdcard", "/storage/self/primary", primaryStorageRoot.trimEnd('/'))
        .firstOrNull { it.length > 1 && path.startsWith("$it/") }
    if (primary != null) return "primary:${path.substring(primary.length + 1)}"
    val removable = Regex("^/storage/([0-9A-Fa-f]{4}-[0-9A-Fa-f]{4})/(.+)$").matchEntire(path) ?: return null
    return "${removable.groupValues[1]}:${removable.groupValues[2]}"
}

fun resolvePushDestination(remotePath: String, fileName: String): String? {
    if (!validAdbTransferPath(remotePath)) return null
    if (!remotePath.endsWith('/')) return remotePath
    if (fileName.isEmpty() || fileName == "." || fileName == ".." || '/' in fileName) return null
    return "$remotePath$fileName".takeIf(::validAdbTransferPath)
}

private fun consoleArguments(input: String): List<String>? {
    val result = mutableListOf<String>()
    val word = StringBuilder()
    var quote: Char? = null
    var escaped = false
    var started = false
    for (c in input) {
        when {
            escaped -> { word.append(c); escaped = false; started = true }
            c == '\\' && quote != '\'' -> { escaped = true; started = true }
            c == quote -> quote = null
            quote != null -> word.append(c)
            c == '\'' || c == '"' -> { quote = c; started = true }
            c == ' ' || c == '\t' -> if (started) {
                result += word.toString(); word.clear(); started = false
            }
            else -> { word.append(c); started = true }
        }
        if (result.size > 4) return null
    }
    if (quote != null || escaped) return null
    if (started) result += word.toString()
    return result
}

fun consoleDisplayName(name: String): String {
    val clean = name.filterNot { it.isISOControl() || it == '\u2028' || it == '\u2029' }.take(160)
    return clean.dropLast(if (clean.lastOrNull()?.let { it in '\uD800'..'\uDBFF' } == true) 1 else 0).ifBlank { "file" }
}

fun quoteConsoleArgument(value: String): String =
    "\"" + value.replace("\\", "\\\\").replace("\"", "\\\"") + "\""
