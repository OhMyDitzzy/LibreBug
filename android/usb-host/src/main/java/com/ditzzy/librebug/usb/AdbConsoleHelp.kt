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

internal val ADB_CONSOLE_HELP = """
    LibreBug USB ADB console

    Local commands (no connection required):
      adb help | adb --help
      adb version | adb --version
      adb devices [-l]

    Target commands:
      adb [-s SERIAL] shell <command>
      adb [-s SERIAL] reboot [bootloader|recovery]
      adb [-s SERIAL] push <absolute local path or @file> <remote destination>
      adb [-s SERIAL] pull <remote source>

    Target selection:
      Connect using Devices and wait for ADB ready.
      Without -s, commands use that explicitly selected device.
      -s must exactly match its readable USB serial from adb devices.
      A different, missing, unreadable or duplicate serial is an error.
      -s does not connect or switch devices. usb:<address> is not a serial.
      Local commands do not accept -s. Run one operation at a time.

    Files:
      Quote paths containing spaces. @file uses the attached/dropped file.
      A typed local path requests Android file access when needed.
      For a remote folder, end the push destination with /.
      Pull opens the Android destination picker. Transfers handle one file.

    Examples:
      adb -s SERIAL123 shell id
      adb -s SERIAL123 push @file /sdcard/Download/
      adb push /storage/emulated/0/command.txt /sdcard/

    Shell currently runs one command. Cancel stops local waiting;
    termination of the target process is not confirmed.
    Interactive shell, Ctrl-C, compression and --sync are not available yet.
""".trimIndent() + "\n"

internal fun formatLibreBugVersion(versionName: String?, versionCode: Long): String {
    val name = versionName.orEmpty().filterNot { it.isISOControl() || it == '\u2028' || it == '\u2029' }
        .take(80).ifBlank { "unknown" }
    return "LibreBug $name (versionCode $versionCode)\nLibreBug USB ADB client for Android\n"
}
