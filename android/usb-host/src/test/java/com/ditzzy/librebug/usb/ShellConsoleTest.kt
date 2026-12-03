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
import org.junit.Assert.*
import org.junit.Test

class ShellConsoleTest {
    @Test fun lineInputHasAnExplicitNewlineAndBoundsUtf8WithoutExecutingPastedLines() {
        assertArrayEquals(byteArrayOf(10), encodeShellLine(""))
        assertArrayEquals("cd /sdcard\n".toByteArray(), encodeShellLine("cd /sdcard"))
        assertEquals(4096, encodeShellLine("x".repeat(4095))!!.size)
        assertNotNull(encodeShellLine("é".repeat(2047)))
        assertNull(encodeShellLine("é".repeat(2048)))
        assertNull(encodeShellLine("x".repeat(4096)))
        for (line in listOf("id\nreboot", "id\rreboot", "x\u0000", "\u0003", "\t", "\u007f", "\u0085", "\u2028", "\u2029", "\uD800")) {
            assertNull(line, encodeShellLine(line))
        }
        assertArrayEquals("echo 'a b' | cat; pwd\n".toByteArray(), encodeShellLine("echo 'a b' | cat; pwd"))
    }

    @Test fun lineTranscriptHandlesPtyLineEndingsAndConsumesEscapeSequences() {
        fun render(value: String) = renderShellTranscript(value.toByteArray())
        assertEquals("a\nb\n", render("a\r\nb\r\n"))
        assertEquals("20%", render("Sending 10%\r20%\u001b[K"))
        assertEquals("abZ", render("abc\bZ"))
        assertEquals("a       b", render("a\tb"))
        assertEquals("red prompt", render("\u001b[31mred\u001b[0m \u001b]0;title\u0007prompt"))
        assertEquals("ok", render("\u001bPignored\u001b\\ok"))
        assertEquals("prompt", render("\u001b]title\u001b\\prompt\u001b["))
        assertEquals("clean", render("\u0000\u0007clean"))
    }

    @Test fun fragmentedUtf8DoesNotDisplayAnIncompleteCharacterAsAReplacement() {
        val text = "Aé中😀".toByteArray()
        val completeSizes = listOf(0, 1, 3, 6, 10)
        for (size in 0..text.size) {
            val complete = completeSizes.last { it <= size }
            assertEquals(text.copyOf(complete).toString(Charsets.UTF_8), renderShellTranscript(text.copyOf(size)))
        }
        assertEquals("ok", renderShellTranscript(byteArrayOf(0x80.toByte(), 0xbf.toByte()) + "ok".toByteArray()))
        assertEquals("a�b", renderShellTranscript(byteArrayOf(97, 0xff.toByte(), 98)))
    }

    @Test fun longTranscriptsKeepRecentLinesAndBoundTabsAndSingleLines() {
        val output = renderShellTranscript(("old\n".repeat(30000) + "new prompt$ ").toByteArray())
        assertTrue(output.endsWith("new prompt$ "))
        assertTrue(output.length <= 65536)
        assertEquals(65536, renderShellTranscript("x".repeat(65536).toByteArray()).length)
        assertTrue(renderShellTranscript(("x".repeat(70000) + "prompt$ ").toByteArray()).endsWith("prompt$ "))
        assertTrue(renderShellTranscript("\t\n".repeat(32768).toByteArray()).length <= 65536)
    }

    @Test fun inputRequiresTheSameReadyInteractiveOperationAndStopsOnExitOrCancellation() {
        val device = UsbCandidate("bus/test", 1, "Target", 1, 2,
            UsbInterfaceSpec(0, 0, 0x81, 2, UsbProtocol.ADB))
        val operation = AdbConsoleOperation(7, "adb -s SERIAL shell", AdbOperationPhase.RUNNING,
            shellV2 = true, interactiveShell = true)
        val ready = UsbUiState(devices = listOf(device), selected = device, phase = UsbPhase.CONNECTED,
            adbHandshakePhase = AdbHandshakePhase.READY, adbOperation = operation)
        assertTrue(canSendShellInput(ready, 7))
        assertFalse(canSendShellInput(ready, 6))
        for (phase in UsbPhase.values().filter { it != UsbPhase.CONNECTED })
            assertFalse(canSendShellInput(ready.copy(phase = phase), 7))
        for (phase in AdbHandshakePhase.values().filter { it != AdbHandshakePhase.READY })
            assertFalse(canSendShellInput(ready.copy(adbHandshakePhase = phase), 7))
        for (phase in AdbOperationPhase.values().filter { it != AdbOperationPhase.RUNNING })
            assertFalse(canSendShellInput(ready.copy(adbOperation = operation.copy(phase = phase)), 7))
        for (op in listOf(operation.copy(shellV2 = false), operation.copy(interactiveShell = false),
                operation.copy(exitCodeKnown = true), operation.copy(isLocal = true), operation.copy(kind = AdbOperationKind.REBOOT)))
            assertFalse(canSendShellInput(ready.copy(adbOperation = op), 7))
        assertFalse(canSendShellInput(ready.copy(selected = null), 7))
        assertFalse(canSendShellInput(ready.copy(adbOperation = null), 7))
    }
}
