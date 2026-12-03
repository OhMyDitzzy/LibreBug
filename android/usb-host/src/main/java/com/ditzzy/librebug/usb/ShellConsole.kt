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

import com.ditzzy.librebug.nativebridge.AdbOperationKind
import java.nio.ByteBuffer
import java.nio.CharBuffer
import java.nio.charset.CodingErrorAction

fun encodeShellLine(line: String): ByteArray? {
    if (line.length > 4095 || line.any { it.isISOControl() || it == '\u2028' || it == '\u2029' }) return null
    val bytes = line.toByteArray(Charsets.UTF_8)
    if (bytes.size > 4095 || bytes.toString(Charsets.UTF_8) != line) return null
    return bytes + byteArrayOf(10)
}

internal fun canSendShellInput(state: UsbUiState, operationId: Long): Boolean {
    val operation = state.adbOperation ?: return false
    return state.phase == UsbPhase.CONNECTED && state.selected?.spec?.protocol == UsbProtocol.ADB &&
        state.adbHandshakePhase == AdbHandshakePhase.READY && operation.operationId == operationId &&
        operation.kind == AdbOperationKind.SHELL && operation.interactiveShell && !operation.isLocal &&
        operation.shellV2 && !operation.exitCodeKnown && operation.phase == AdbOperationPhase.RUNNING
}

// TERM=dumb offers a line console. Consume control sequences without claiming a
// full screen terminal; retain CR overwrite, backspace, tabs and erase-line.
internal fun renderShellTranscript(bytes: ByteArray): String {
    var start = (bytes.size - 65536).coerceAtLeast(0)
    while (start < bytes.size && (bytes[start].toInt() and 0xc0) == 0x80) start++
    val chars = CharBuffer.allocate(bytes.size - start)
    Charsets.UTF_8.newDecoder().onMalformedInput(CodingErrorAction.REPLACE)
        .onUnmappableCharacter(CodingErrorAction.REPLACE)
        .decode(ByteBuffer.wrap(bytes, start, bytes.size - start), chars, false)
    chars.flip()
    val output = StringBuilder()
    val line = StringBuilder()
    val parameters = StringBuilder()
    var cursor = 0
    var escape = 0
    var stringEscape = 0
    fun put(c: Char) {
        if (cursor >= 65536) {
            line.delete(0, 32768)
            cursor -= 32768
        }
        while (line.length <= cursor) line.append(' ')
        line.setCharAt(cursor++, c)
    }
    for (c in chars.toString()) {
        when (escape) {
            1 -> escape = when (c) {
                '[' -> { parameters.setLength(0); 2 }
                ']' -> 3
                'P', '^', '_' -> 4
                '\u001b' -> 1
                in '\u0020'..'\u002f' -> 5
                else -> 0
            }
            2 -> if (c in '\u0040'..'\u007e') {
                val amount = parameters.toString().toIntOrNull() ?: 0
                if (c == 'K') when (amount) {
                    0 -> if (cursor < line.length) line.setLength(cursor)
                    1 -> for (i in 0 until minOf(cursor + 1, line.length)) line.setCharAt(i, ' ')
                    2 -> for (i in line.indices) line.setCharAt(i, ' ')
                }
                escape = 0
            } else if (c == '\u001b') escape = 1
            else if (parameters.length < 32) parameters.append(c)
            3, 4 -> when {
                c == '\u001b' -> { stringEscape = escape; escape = 6 }
                c == '\u0007' && escape == 3 -> escape = 0
            }
            5 -> if (c in '\u0030'..'\u007e') escape = 0
            6 -> escape = if (c == '\\') 0 else stringEscape
            else -> when (c) {
                '\u001b' -> escape = 1
                '\r' -> cursor = 0
                '\n' -> {
                    output.append(line).append('\n')
                    if (output.length > 131072) output.delete(0, output.length - 65536)
                    line.setLength(0)
                    cursor = 0
                }
                '\b' -> cursor = (cursor - 1).coerceAtLeast(0)
                '\t' -> repeat(8 - cursor % 8) { put(' ') }
                else -> if (!c.isISOControl() && c != '\u2028' && c != '\u2029') put(c)
            }
        }
    }
    output.append(line)
    return output.toString().takeLast(65536)
}
