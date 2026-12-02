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
#include <vector>

namespace librebug {

constexpr std::size_t kAdbHeaderSize = 24;
constexpr std::uint32_t kAdbMaxPayload = 1024 * 1024;

enum class AdbCommand : std::uint32_t {
    Connect = 0x4e584e43,
    Auth = 0x48545541,
    Open = 0x4e45504f,
    Okay = 0x59414b4f,
    Write = 0x45545257,
    Close = 0x45534c43,
    StartTls = 0x534c5453,
};

enum class AdbPacketError {
    None,
    InvalidArgument,
    InvalidHeaderSize,
    UnknownCommand,
    InvalidMagic,
    PayloadTooLarge,
    PayloadLengthMismatch,
    InvalidChecksum,
};

struct AdbPacketHeader {
    AdbCommand command = AdbCommand::Connect;
    std::uint32_t arg0 = 0;
    std::uint32_t arg1 = 0;
    std::uint32_t dataLength = 0;
    std::uint32_t dataCheck = 0;
};

struct AdbPacket {
    AdbPacketHeader header;
    std::vector<std::uint8_t> payload;
};

std::uint32_t adbPayloadChecksum(const std::uint8_t* data, std::size_t size) noexcept;
AdbPacketError encodeAdbPacket(const AdbPacket& packet, bool checksumEnabled,
                               std::vector<std::uint8_t>* output);
AdbPacketError decodeAdbHeader(const std::uint8_t* data, std::size_t size,
                               bool checksumEnabled, std::uint32_t maxPayload,
                               AdbPacketHeader* output) noexcept;
AdbPacketError validateAdbPayload(const AdbPacketHeader& header, const std::uint8_t* data,
                                  std::size_t size, bool checksumEnabled,
                                  bool allowZeroChecksum = false) noexcept;

}
