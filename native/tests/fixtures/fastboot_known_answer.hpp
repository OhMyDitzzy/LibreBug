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

#pragma once

#include <string_view>

namespace fastboot_fixture {
// Literal messages specified from the pinned AOSP protocol; no implementation copied.
inline constexpr std::string_view VersionCommand = "getvar:version";
inline constexpr std::string_view VersionReply = "OKAY0.4";
inline constexpr std::string_view MissingReply = "FAILUnknown variable";
inline constexpr std::string_view Info = "INFOproduct: test-device";
inline constexpr char Text[] = "TEXTworking...\0";
inline constexpr std::string_view Data = "DATA00001234";
inline constexpr std::string_view RebootSystemCommand = "reboot";
inline constexpr std::string_view RebootBootloaderCommand = "reboot-bootloader";
inline constexpr std::string_view RebootFastbootdCommand = "reboot-fastboot";
inline constexpr std::string_view RebootOkayReply = "OKAY";
inline constexpr std::string_view MaxDownloadSizeCommand = "getvar:max-download-size";
inline constexpr std::string_view MaxDownloadSizeReply = "OKAY0x1000";
inline constexpr std::string_view DownloadLimitTooSmallReply = "OKAY4";
inline constexpr std::string_view DownloadCommandFiveBytes = "download:00000005";
inline constexpr std::string_view DownloadDataFiveBytes = "DATA00000005";
inline constexpr std::string_view DownloadOkayReply = "OKAY";
}
