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

import org.junit.Assert.*
import org.junit.Test

class ConsoleInputTest {
    @Test fun transferCommandsUseAnExplicitAttachmentAndPreserveQuotedPaths() {
        assertEquals(ConsoleInput.Push("/sdcard/a b.zip"), parseConsoleInput("adb push @file \"/sdcard/a b.zip\""))
        assertEquals(ConsoleInput.Pull("/sdcard/a b.zip"), parseConsoleInput("adb pull '/sdcard/a b.zip'"))
        for (path in listOf("/sdcard/日本語.zip", "/sdcard/a\\b", "/sdcard/a\"b", "/sdcard/a b")) {
            assertEquals(ConsoleInput.Push(path), parseConsoleInput("adb push @file ${quoteConsoleArgument(path)}"))
        }
        assertEquals(ConsoleInput.Execute("adb shell echo a | cat"), parseConsoleInput("adb shell echo a | cat"))
        assertEquals(ConsoleInput.Execute("adb reboot recovery"), parseConsoleInput("adb reboot recovery"))
    }

    @Test fun hostSyntaxCannotFallThroughToShellOrTreatTypedPathsAsAttachments() {
        for (input in listOf("adb push /local/file /sdcard/x", "adb push @file", "adb push @file /x extra",
                "adb pull /x /local/file", "adb pull \"unterminated", "adb pull /x\\", "adb pull ''",
                "adb push @file /x | id", "adb pull /x\nadb reboot", "adb pull /x\u0000", "adb pull a,b",
                "fastboot flash boot @file", "adb shell", "adb reboot fastboot")) {
            assertNull(input, parseConsoleInput(input))
        }
        assertNotNull(parseConsoleInput("adb pull " + "x".repeat(1018)))
        assertNull(parseConsoleInput("adb pull " + "x".repeat(1019)))
        assertEquals("abc", consoleDisplayName("a\nb\rc\u0000"))
        assertEquals("file", consoleDisplayName("\n"))
        assertEquals(160, consoleDisplayName("x".repeat(200)).length)
        assertEquals("x".repeat(159), consoleDisplayName("x".repeat(159) + "\uD83D\uDE00"))
    }
}
