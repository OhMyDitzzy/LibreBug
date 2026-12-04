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
    @Test fun bareShellOpensInteractiveModeWithAnOptionalSelector() {
        assertEquals(ConsoleInput.Execute("adb shell"), parseConsoleInput("adb shell"))
        assertEquals(ConsoleInput.Execute("adb shell", "SERIAL"), parseConsoleInput("  adb -s SERIAL shell  "))
        assertEquals("", (parseAdbConsoleInput("adb shell") as AdbConsoleCommand.Shell).command)
        assertEquals("id", (parseAdbConsoleInput("adb shell id") as AdbConsoleCommand.Shell).command)
        assertNull(parseConsoleInput("adb -s SERIAL shell\n"))
    }

    @Test fun helpAndVersionAreStrictLocalCommandsWithAliases() {
        for (input in listOf("adb help", "adb --help", "  adb\t--help  ")) {
            assertEquals(ConsoleInput.Help, parseConsoleInput(input))
            assertTrue(parseConsoleInput(input)!!.isLocal)
        }
        for (input in listOf("adb version", "adb --version")) {
            assertEquals(ConsoleInput.Version, parseConsoleInput(input))
            assertTrue(parseConsoleInput(input)!!.isLocal)
        }
        for (input in listOf("adb help extra", "adb --version extra", "adb --help; reboot", "adb version | cat",
                "adb -s SERIAL help", "adb -s SERIAL --version", "adb -s SERIAL devices", "adb --help\nadb reboot")) {
            assertNull(input, parseConsoleInput(input))
        }
    }

    @Test fun targetSelectorIsRemovedOnlyFromTheHostPrefixAndPreservesTheShellProgram() {
        val program = "printf '%s' \"a b\" | cat; echo -s OTHER; echo \\\"literal\\\""
        val request = parseConsoleInput("  adb\t-s 'SERIAL123' shell\t$program") as ConsoleInput.Execute
        assertEquals("SERIAL123", request.targetSerial)
        assertEquals("adb shell $program", request.input)
        assertEquals(program, (parseAdbConsoleInput(request.input) as AdbConsoleCommand.Shell).command)
        assertFalse(request.isLocal)
        assertNull((parseConsoleInput("adb shell echo -s OTHER") as ConsoleInput.Execute).targetSerial)
        assertEquals(ConsoleInput.Execute("adb reboot recovery", "SERIAL123"),
            parseConsoleInput("adb -s SERIAL123 reboot recovery"))
        assertEquals(ConsoleInput.Push("/sdcard/", targetSerial = "SERIAL123"),
            parseConsoleInput("adb -s SERIAL123 push @file /sdcard/"))
        assertEquals(ConsoleInput.Push("/sdcard/", "/sdcard/a b.txt", "SERIAL123"),
            parseConsoleInput("adb -s SERIAL123 push '/sdcard/a b.txt' /sdcard/"))
        assertEquals(ConsoleInput.Pull("/sdcard/a b.txt", "SERIAL123"),
            parseConsoleInput("adb -s SERIAL123 pull '/sdcard/a b.txt'"))
    }

    @Test fun invalidSelectorsCannotFallBackToADefaultTarget() {
        for (input in listOf("adb -s", "adb -s SERIAL", "adb -s '' shell id", "adb -s -s SERIAL shell id",
                "adb -s SERIAL -s OTHER shell id", "adb -sSERIAL shell id", "adb -d shell id", "adb -t 1 shell id",
                "adb -s SERIAL push @file /x extra", "adb push -s SERIAL @file /x",
                "adb -s SERIAL reboot fastboot", "adb -s 'broken shell id")) {
            assertNull(input, parseConsoleInput(input))
        }
        for (serial in listOf("usb:/dev/bus/usb/001/002", "a b", "a\tb", "a\nb", "a\u0000b", "a\u001bb",
                "a;b", "a|b", "x".repeat(161), "\uD800")) {
            assertNull(serial, parseConsoleInput("adb -s ${quoteConsoleArgument(serial)} shell id"))
        }
        assertNotNull(parseConsoleInput("adb -s ${"x".repeat(160)} shell id"))
    }

    @Test fun devicesCommandsAreLocalAndAcceptOnlyTheLongListingFlag() {
        assertEquals(ConsoleInput.Devices(), parseConsoleInput("adb devices"))
        assertEquals(ConsoleInput.Devices(true), parseConsoleInput("  adb\tdevices -l  "))
        assertNull(parseAdbConsoleInput("adb devices"))
        for (input in listOf("adb devices -a", "adb devices --long", "adb devices -l extra", "adb devices -l -l",
                "adb devices | cat", "adb devices; reboot", "adb devices\nadb reboot", "adb devices\u0000")) {
            assertNull(input, parseConsoleInput(input))
        }
    }

    @Test fun transferCommandsUseAnExplicitAttachmentAndPreserveQuotedPaths() {
        assertEquals(ConsoleInput.Push("/sdcard/a b.zip"), parseConsoleInput("adb push @file \"/sdcard/a b.zip\""))
        assertEquals(ConsoleInput.Pull("/sdcard/a b.zip"), parseConsoleInput("adb pull '/sdcard/a b.zip'"))
        for (path in listOf("/sdcard/日本語.zip", "/sdcard/a\\b", "/sdcard/a\"b", "/sdcard/a b")) {
            assertEquals(ConsoleInput.Push(path), parseConsoleInput("adb push @file ${quoteConsoleArgument(path)}"))
        }
        assertEquals(ConsoleInput.Execute("adb shell echo a | cat"), parseConsoleInput("adb shell echo a | cat"))
        assertEquals(ConsoleInput.Execute("adb reboot recovery"), parseConsoleInput("adb reboot recovery"))
    }

    @Test fun fastbootFlashIsParsedAsAHostCommand() {
        assertTrue(parseConsoleInput("fastboot flash boot @file") is ConsoleInput.FastbootFlash)
    }

    @Test fun invalidHostSyntaxCannotFallThroughToShell() {
        for (input in listOf("adb push relative.txt /sdcard/x", "adb push content://provider/file /sdcard/x",
                "adb push @file", "adb push @file /x extra",
                "adb pull /x /local/file", "adb pull \"unterminated", "adb pull /x\\", "adb pull ''",
                "adb push @file /x | id", "adb pull /x\nadb reboot", "adb pull /x\u0000", "adb pull a,b",
                "adb reboot fastboot")) {
            assertNull(input, parseConsoleInput(input))
        }
        assertNotNull(parseConsoleInput("adb pull " + "x".repeat(1018)))
        assertNull(parseConsoleInput("adb pull " + "x".repeat(1019)))
        assertEquals("abc", consoleDisplayName("a\nb\rc\u0000"))
        assertEquals("file", consoleDisplayName("\n"))
        assertEquals(160, consoleDisplayName("x".repeat(200)).length)
        assertEquals("x".repeat(159), consoleDisplayName("x".repeat(159) + "\uD83D\uDE00"))
    }

    @Test fun manualPushPreservesSourceAndDirectoryDestination() {
        assertEquals(ConsoleInput.Push("/sdcard/", "/storage/emulated/0/command.txt"),
            parseConsoleInput("adb push /storage/emulated/0/command.txt /sdcard/"))
        for (path in listOf("/sdcard/a b.txt", "/sdcard/日本語.txt", "/sdcard/a\"b.txt", "/sdcard/a\\b.txt")) {
            assertEquals(ConsoleInput.Push("/sdcard/target/", path),
                parseConsoleInput("adb push ${quoteConsoleArgument(path)} '/sdcard/target/'"))
        }
        assertEquals(ConsoleInput.Push("/sdcard/new.txt", "/sdcard/old.txt"),
            parseConsoleInput("adb push /sdcard/old.txt /sdcard/new.txt"))
        for (path in listOf("/", "/sdcard/", "/sdcard//x", "/sdcard/../x", "/sdcard/./x", "/sdcard/a\tb",
                "/sdcard/a\u0000b", "/sdcard/a\u007fb", "/sdcard/\uD800", "/sdcard/a\u2028b")) {
            assertNull(path, parseConsoleInput("adb push ${quoteConsoleArgument(path)} /sdcard/"))
        }
        val maxPath = "/sdcard/" + "x".repeat(4087)
        assertNotNull(parseConsoleInput("adb push ${quoteConsoleArgument(maxPath)} /sdcard/"))
        assertNull(parseConsoleInput("adb push ${quoteConsoleArgument(maxPath + "x")} /sdcard/"))
        assertNull(parseConsoleInput("adb push ${quoteConsoleArgument("/sdcard/" + "日".repeat(1363))} /sdcard/"))
    }

    @Test fun sharedStorageAliasesResolveOnlyWithinTheCurrentUser() {
        for (root in listOf("/storage/emulated/0", "/storage/emulated/10")) {
            for (prefix in listOf(root, "/sdcard", "/storage/self/primary")) {
                assertEquals("primary:Download/a b日本語.txt",
                    manualStorageDocumentId("$prefix/Download/a b日本語.txt", root))
            }
        }
        assertEquals("1234-ABCD:folder/file.txt",
            manualStorageDocumentId("/storage/1234-ABCD/folder/file.txt", "/storage/emulated/0"))
        assertEquals("primary:a%b:c.txt", manualStorageDocumentId("/sdcard/a%b:c.txt", "/storage/emulated/0"))
        for (path in listOf("/storage/emulated/10/x", "/sdcard-other/x", "/storage/emulated/0-other/x",
                "/storage/self/primary-other/x", "/data/local/tmp/x", "/storage/primary/x", "/storage/1234-ABC/x",
                "/sdcard", "/sdcard/", "/sdcard/../x", "/sdcard//x", "/sdcard/./x")) {
            assertNull(path, manualStorageDocumentId(path, "/storage/emulated/0"))
        }
        assertNull(manualStorageDocumentId("/storage/emulated/0/x", "/storage/emulated/10"))
    }

    @Test fun folderDestinationUsesTheFullOriginalBasenameAndChecksTheCombinedWireLimit() {
        assertEquals("/sdcard/command.txt", resolvePushDestination("/sdcard/", "command.txt"))
        assertEquals("/command.txt", resolvePushDestination("/", "command.txt"))
        assertEquals("/sdcard/a b日本語.txt", resolvePushDestination("/sdcard/", "a b日本語.txt"))
        val fullName = "x".repeat(180) + ".txt"
        assertEquals("/sdcard/$fullName", resolvePushDestination("/sdcard/", fullName))
        assertNotEquals(fullName, consoleDisplayName(fullName))
        assertEquals("/sdcard/renamed.txt", resolvePushDestination("/sdcard/renamed.txt", "original.txt"))
        assertEquals("/sdcard/renamed.txt", resolvePushDestination("/sdcard/renamed.txt", "a,b.txt"))
        for (name in listOf("", ".", "..", "nested/file", "bad,wire.txt", "a\u0000b", "a\nb", "\uD800")) {
            assertNull(name, resolvePushDestination("/sdcard/", name))
        }
        assertNotNull(resolvePushDestination("/sdcard/", "x".repeat(1010)))
        assertNull(resolvePushDestination("/sdcard/", "x".repeat(1011)))
        assertNotNull(resolvePushDestination("/sdcard/", "日".repeat(336) + "xx"))
        assertNull(resolvePushDestination("/sdcard/", "日".repeat(337)))
        assertNull(resolvePushDestination("/bad,path/", "file.txt"))
    }
}
