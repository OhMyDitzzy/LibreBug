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
      adb [-s SERIAL] shell [command]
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

    Shell:
      adb shell opens a persistent line console (requires shell_v2).
      Enter commands without the adb shell prefix; cd and variables persist.
      Send submits one line, including an empty line. Input is at most 4095 UTF-8 bytes.
      Ctrl-C sends the PTY interrupt character; Ctrl-D sends its EOF character.
      Type exit to leave the shell. Close/Cancel stops local waiting;
      termination of the target process is not confirmed.
      The line console uses TERM=dumb and shows recent output. Full screen
      terminal applications and cursor addressing are not supported.
      adb shell <command> still runs one separate command with stdin closed.
      Compression and --sync are not available yet.
""".trimIndent() + "\n"

internal fun formatLibreBugVersion(versionName: String?, versionCode: Long): String {
    val name = versionName.orEmpty().filterNot { it.isISOControl() || it == '\u2028' || it == '\u2029' }
        .take(80).ifBlank { "unknown" }
    return "LibreBug $name (versionCode $versionCode)\nLibreBug USB ADB/Fastboot client for Android\n"
}

internal val FASTBOOT_CONSOLE_HELP = """
    LibreBug USB Fastboot console

    Local commands:
      fastboot help | fastboot --help
      fastboot version | fastboot --version
      fastboot devices [-l]

    Target commands:
      fastboot [-s SERIAL] getvar <name>
      fastboot [-s SERIAL] getvar all
      fastboot [-s SERIAL] reboot [bootloader|fastboot]
      fastboot [-s SERIAL] reboot-bootloader
      fastboot [-s SERIAL] download @file
      fastboot [-s SERIAL] [--slot current|all] flash PARTITION @file
      fastboot [-s SERIAL] [--slot current|all] erase PARTITION

    Operation options (before download/flash/erase, seconds, apply to this command):
      --data-timeout SECONDS    Download/flash data I/O wait; default 120, range 1..3600.
      --flash-timeout SECONDS   Flash/erase response wait; default 900, range 1..7200.
      --total-timeout SECONDS   Total operation time; default 7200, range 1..86400.
    Total must be at least both timeout values. Erase rejects --data-timeout.
    --flash-timeout applies to flash/erase; download rejects it.
    Each completed data block renews the next I/O wait. INFO/TEXT renews the
    response wait. For flash/erase, the total starts after confirmation and covers all slots.
    The partition plan records the timeouts; they cannot change during that operation.
    Each partition command requires its full response window plus command time
    to fit within the remaining total; otherwise it stops before that command.

    Select and connect the Fastboot interface using Devices first.
    Without -s, commands use that explicitly selected session.
    -s must exactly match its readable USB serial from fastboot devices.
    Missing, unreadable, duplicate or different serials are errors.
    A selector never connects or switches devices. Local commands reject -s.
    Variable names use ASCII letters/digits, - _ . : (at most 57 characters).
    INFO/TEXT are diagnostics; only final OKAY confirms success.
    An empty value stays empty; an unsupported variable reports FAIL.
    Queries time out after 10 seconds. After cancellation, transport or
    protocol failure, disconnect and reconnect before another command.
    Reboot waits for the target's final response. If USB disconnects first,
    the command result is unknown; reconnect and inspect the device manually.
    Download streams one seekable image into bootloader RAM; it does not flash
    a partition. It requires the target's max-download-size and is limited to
    less than 4 GiB. Flash accepts raw images below the target download and
    partition-size limits. It resolves slotted partitions through has-slot and
    current-slot; --slot all targets both _a and _b. Explicit _a/_b names stay
    exact. The app shows the resolved plan for confirmation before writing.
    Dynamic partitions require fastbootd. Android sparse images and super are
    not supported by this raw path. A timeout or disconnect during writing may
    leave the partition changed; inspect the target before retrying.

    Erase resolves slots and asks for confirmation before removing partition
    contents. It needs no attachment and does not format a filesystem or delete
    a logical partition. Logical targets require fastbootd. Older bootloaders
    without is-logical are supported for known boot partitions, userdata, cache,
    metadata, and super. Unknown classification is refused. Erasing super clears
    its contents; it does not rebuild dynamic partition metadata like wipe-super.
    Format, -w, and wipe-super are not available yet. Flashing super is separate.
    Only final OKAY confirms each erase. If a later slot fails, earlier erased
    slots remain changed. Erase is not retried or rolled back automatically.

    Examples:
      fastboot getvar product
      fastboot getvar current-slot
      fastboot -s SERIAL123 getvar is-userspace
      fastboot -s SERIAL123 reboot bootloader
      fastboot -s SERIAL123 download @file
      fastboot --slot all flash boot @file
      fastboot erase userdata
      fastboot --slot all erase boot
      fastboot --flash-timeout 1800 --total-timeout 14400 erase userdata
      fastboot --data-timeout 300 --flash-timeout 1800 --total-timeout 14400 flash vendor_boot @file
""".trimIndent() + "\n"
