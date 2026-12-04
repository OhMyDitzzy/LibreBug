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
    val targetSerial: String? get() = null
    val isLocal: Boolean get() = this is Help || this is Version || this is Devices || this is FastbootDevices || this is FastbootHelp
    data object FastbootHelp : ConsoleInput
    data class FastbootDevices(val longFormat: Boolean = false) : ConsoleInput
    data class FastbootGetvar(val variable: String, override val targetSerial: String? = null) : ConsoleInput
    data class FastbootReboot(val target: String?, override val targetSerial: String? = null) : ConsoleInput
    data class FastbootDownload(override val targetSerial: String? = null) : ConsoleInput
    data object Help : ConsoleInput
    data object Version : ConsoleInput
    data class Devices(val longFormat: Boolean = false) : ConsoleInput
    data class Execute(val input: String, override val targetSerial: String? = null) : ConsoleInput
    data class Push(val remotePath: String, val localPath: String? = null,
                    override val targetSerial: String? = null) : ConsoleInput
    data class Pull(val remotePath: String, override val targetSerial: String? = null) : ConsoleInput
}

// @file refers to the attached document, never to a filesystem path derived from its URI.
fun parseConsoleInput(input: String): ConsoleInput? {
    if (input.length > 8192 || input.any { it == '\u0000' || it == '\n' || it == '\r' }) return null
    val host = consoleWord(input, 0)?.takeIf { it.value == "adb" || it.value == "fastboot" } ?: return null
    var command = consoleWord(input, host.end) ?: return null
    var serial: String? = null
    if (command.value == "-s") {
        val selector = consoleWord(input, command.end)?.takeIf { validAdbSerial(it.value) } ?: return null
        serial = selector.value
        command = consoleWord(input, selector.end) ?: return null
    }
    if (host.value == "fastboot") {
        val args = consoleArguments(input.substring(command.end)) ?: return null
        return when {
            serial == null && args.isEmpty() && command.value in setOf("help", "--help") -> ConsoleInput.FastbootHelp
            serial == null && args.isEmpty() && command.value in setOf("version", "--version") -> ConsoleInput.Version
            serial == null && command.value == "devices" && args.isEmpty() -> ConsoleInput.FastbootDevices()
            serial == null && command.value == "devices" && args == listOf("-l") -> ConsoleInput.FastbootDevices(true)
            command.value == "getvar" && args.size == 1 && validFastbootVariable(args[0]) ->
                ConsoleInput.FastbootGetvar(args[0], serial)
            command.value == "reboot" && args.isEmpty() -> ConsoleInput.FastbootReboot(null, serial)
            command.value == "reboot" && args == listOf("bootloader") -> ConsoleInput.FastbootReboot("bootloader", serial)
            command.value == "reboot" && args == listOf("fastboot") -> ConsoleInput.FastbootReboot("fastboot", serial)
            command.value == "reboot-bootloader" && args.isEmpty() -> ConsoleInput.FastbootReboot("bootloader", serial)
            command.value == "download" && args == listOf("@file") -> ConsoleInput.FastbootDownload(serial)
            else -> null
        }
    }
    if (command.value !in setOf("help", "--help", "version", "--version", "devices", "shell", "reboot", "push", "pull")) return null
    // Only host words are tokenized here. The remote shell command retains its quoting and operators.
    val remainder = input.substring(command.end).trimStart(' ', '\t')
    val canonical = "adb ${command.value}" + if (remainder.isEmpty()) "" else " $remainder"
    if (parseAdbConsoleInput(canonical) != null) return ConsoleInput.Execute(canonical, serial)
    val args = consoleArguments(canonical) ?: return null
    return when {
        serial == null && args in listOf(listOf("adb", "help"), listOf("adb", "--help")) -> ConsoleInput.Help
        serial == null && args in listOf(listOf("adb", "version"), listOf("adb", "--version")) -> ConsoleInput.Version
        serial == null && args == listOf("adb", "devices") -> ConsoleInput.Devices()
        serial == null && args == listOf("adb", "devices", "-l") -> ConsoleInput.Devices(longFormat = true)
        args.size == 4 && args.take(2) == listOf("adb", "push") && validAdbTransferPath(args[3]) &&
            (args[2] == "@file" || validManualSourcePath(args[2])) ->
            ConsoleInput.Push(args[3], args[2].takeUnless { it == "@file" }, serial)
        args.size == 3 && args.take(2) == listOf("adb", "pull") && validAdbTransferPath(args[2]) ->
            ConsoleInput.Pull(args[2], serial)
        else -> null
    }
}

internal fun validFastbootVariable(variable: String): Boolean =
    variable.length in 1..57 && !variable.startsWith('-') && variable.all {
        it in 'a'..'z' || it in 'A'..'Z' || it in '0'..'9' || it in "-_.:"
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

private data class ConsoleWord(val value: String, val end: Int)

private fun consoleWord(input: String, start: Int): ConsoleWord? {
    var index = start
    while (index < input.length && input[index] in " \t") ++index
    if (index == input.length) return null
    val word = StringBuilder()
    var quote: Char? = null
    var escaped = false
    while (index < input.length) {
        val c = input[index]
        when {
            escaped -> { word.append(c); escaped = false }
            c == '\\' && quote != '\'' -> escaped = true
            c == quote -> quote = null
            quote != null -> word.append(c)
            c == '\'' || c == '"' -> quote = c
            c == ' ' || c == '\t' -> break
            else -> word.append(c)
        }
        ++index
    }
    if (quote != null || escaped) return null
    return ConsoleWord(word.toString(), index)
}

private fun consoleArguments(input: String): List<String>? {
    val result = mutableListOf<String>()
    var index = 0
    while (index < input.length) {
        if (input.substring(index).all { it in " \t" }) break
        val word = consoleWord(input, index) ?: return null
        result += word.value
        if (result.size > 4) return null
        index = word.end
    }
    return result
}

fun consoleDisplayName(name: String): String {
    val clean = name.filterNot { it.isISOControl() || it == '\u2028' || it == '\u2029' }.take(160)
    return clean.dropLast(if (clean.lastOrNull()?.let { it in '\uD800'..'\uDBFF' } == true) 1 else 0).ifBlank { "file" }
}

fun quoteConsoleArgument(value: String): String =
    "\"" + value.replace("\\", "\\\\").replace("\"", "\\\"") + "\""
