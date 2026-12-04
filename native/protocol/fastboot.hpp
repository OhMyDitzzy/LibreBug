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

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace librebug {

enum class FastbootStatus { Okay, Fail, Info, Text, Data };
enum class FastbootRebootTarget { System, Bootloader, Fastbootd };
enum class FastbootSlotPolicy { Current, All };
enum class FastbootSlotSupport { Unknown, No, Yes };
struct FastbootResponse {
    FastbootStatus status = FastbootStatus::Fail;
    std::string_view payload;
    std::uint32_t dataLength = 0;
};

// The view borrows one complete USB response, never a byte stream fragment.
bool parseFastbootResponse(const std::uint8_t* bytes, std::size_t size,
                           FastbootResponse* response) noexcept;
bool validFastbootVariable(std::string_view variable) noexcept;
bool parseFastbootMaxDownloadSize(std::string_view value, std::uint64_t* size) noexcept;
bool parseFastbootPartitionSize(std::string_view value, std::uint64_t* size) noexcept;
bool fastbootRebootCommand(FastbootRebootTarget target, std::string* command) noexcept;
bool validFastbootPartition(std::string_view partition) noexcept;
bool resolveFastbootPartitionTargets(std::string_view partition, FastbootSlotPolicy policy,
                                    FastbootSlotSupport support, std::string_view currentSlot,
                                    std::vector<std::string>* targets) noexcept;

}
