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

#include "protocol/fastboot.hpp"

namespace librebug {

bool validFastbootVariable(std::string_view variable) noexcept {
    if (variable.empty() || variable.size() > 57 || variable.front() == '-') { return false; }
    for (const unsigned char c : variable) {
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == ':')) {
            return false;
        }
    }
    return true;
}

bool fastbootRebootCommand(FastbootRebootTarget target, std::string* command) noexcept {
    if (command == nullptr) { return false; }
    try {
        switch (target) {
            case FastbootRebootTarget::System: *command = "reboot"; return true;
            case FastbootRebootTarget::Bootloader: *command = "reboot-bootloader"; return true;
            case FastbootRebootTarget::Fastbootd: *command = "reboot-fastboot"; return true;
        }
    } catch (...) { return false; }
    return false;
}

bool parseFastbootResponse(const std::uint8_t* bytes, std::size_t size,
                           FastbootResponse* response) noexcept {
    if (bytes == nullptr || response == nullptr || size < 4 || size > 256) { return false; }
    FastbootResponse parsed;
    const std::string_view packet(reinterpret_cast<const char*>(bytes), size);
    const auto prefix = packet.substr(0, 4);
    if (prefix == "OKAY") { parsed.status = FastbootStatus::Okay; }
    else if (prefix == "FAIL") { parsed.status = FastbootStatus::Fail; }
    else if (prefix == "INFO") { parsed.status = FastbootStatus::Info; }
    else if (prefix == "TEXT") { parsed.status = FastbootStatus::Text; }
    else if (prefix == "DATA") { parsed.status = FastbootStatus::Data; }
    else { return false; }
    parsed.payload = packet.substr(4);
    if (parsed.status == FastbootStatus::Data) {
        if (parsed.payload.size() != 8) { return false; }
        for (const char c : parsed.payload) {
            const int digit = c >= '0' && c <= '9' ? c - '0' :
                c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
            if (digit < 0) { return false; }
            parsed.dataLength = (parsed.dataLength << 4U) | static_cast<std::uint32_t>(digit);
        }
    } else {
        // Some bootloaders include a terminator/padding. Never render bytes after it.
        const auto end = parsed.payload.find('\0');
        if (end != std::string_view::npos) { parsed.payload = parsed.payload.substr(0, end); }
    }
    *response = parsed;
    return true;
}

}
