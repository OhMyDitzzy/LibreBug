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

namespace librebug {

enum class AdbRebootTarget { Normal = 0, Bootloader = 1, Recovery = 2 };

// AOSP daemon/services.cpp and client/commandline.cpp at
// ce023afef190b0cea7f8939e9dd5ee3ee79b137b route these names to reboot:.
constexpr const char* adbRebootService(AdbRebootTarget target) noexcept {
    switch (target) {
        case AdbRebootTarget::Normal: return "reboot:";
        case AdbRebootTarget::Bootloader: return "reboot:bootloader";
        case AdbRebootTarget::Recovery: return "reboot:recovery";
    }
    return nullptr;
}

}
