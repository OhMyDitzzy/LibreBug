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

#include "protocol/adb_packet.hpp"

#include <limits>

namespace librebug {
namespace {

bool knownCommand(std::uint32_t value) noexcept {
    switch (static_cast<AdbCommand>(value)) {
        case AdbCommand::Connect:
        case AdbCommand::Auth:
        case AdbCommand::Open:
        case AdbCommand::Okay:
        case AdbCommand::Write:
        case AdbCommand::Close:
        case AdbCommand::StartTls:
            return true;
    }
    return false;
}

std::uint32_t readLe32(const std::uint8_t* data) noexcept {
    return static_cast<std::uint32_t>(data[0]) |
        (static_cast<std::uint32_t>(data[1]) << 8) |
        (static_cast<std::uint32_t>(data[2]) << 16) |
        (static_cast<std::uint32_t>(data[3]) << 24);
}

void writeLe32(std::uint8_t* output, std::uint32_t value) noexcept {
    output[0] = static_cast<std::uint8_t>(value);
    output[1] = static_cast<std::uint8_t>(value >> 8);
    output[2] = static_cast<std::uint8_t>(value >> 16);
    output[3] = static_cast<std::uint8_t>(value >> 24);
}

}

std::uint32_t adbPayloadChecksum(const std::uint8_t* data, std::size_t size) noexcept {
    std::uint32_t sum = 0;
    for (std::size_t i = 0; i < size; ++i) { sum += data[i]; }
    return sum;
}

AdbPacketError encodeAdbPacket(const AdbPacket& packet, bool checksumEnabled,
                               std::vector<std::uint8_t>* output) {
    if (output == nullptr || !knownCommand(static_cast<std::uint32_t>(packet.header.command))) {
        return AdbPacketError::InvalidArgument;
    }
    if (packet.payload.size() > kAdbMaxPayload ||
        packet.payload.size() > std::numeric_limits<std::uint32_t>::max()) {
        return AdbPacketError::PayloadTooLarge;
    }

    const auto length = static_cast<std::uint32_t>(packet.payload.size());
    const auto checksum = checksumEnabled ? adbPayloadChecksum(packet.payload.data(), packet.payload.size()) : 0;
    std::vector<std::uint8_t> encoded(kAdbHeaderSize + packet.payload.size());
    auto* header = encoded.data();
    const auto command = static_cast<std::uint32_t>(packet.header.command);
    writeLe32(header, command);
    writeLe32(header + 4, packet.header.arg0);
    writeLe32(header + 8, packet.header.arg1);
    writeLe32(header + 12, length);
    writeLe32(header + 16, checksum);
    writeLe32(header + 20, command ^ 0xffffffffU);
    for (std::size_t i = 0; i < packet.payload.size(); ++i) {
        encoded[kAdbHeaderSize + i] = packet.payload[i];
    }
    output->swap(encoded);
    return AdbPacketError::None;
}

AdbPacketError decodeAdbHeader(const std::uint8_t* data, std::size_t size,
                               bool checksumEnabled, std::uint32_t maxPayload,
                               AdbPacketHeader* output) noexcept {
    if (data == nullptr || output == nullptr) { return AdbPacketError::InvalidArgument; }
    if (size != kAdbHeaderSize) { return AdbPacketError::InvalidHeaderSize; }

    const auto command = readLe32(data);
    if (!knownCommand(command)) { return AdbPacketError::UnknownCommand; }
    const auto magic = readLe32(data + 20);
    if (magic != (command ^ 0xffffffffU)) { return AdbPacketError::InvalidMagic; }

    const auto length = readLe32(data + 12);
    if (length > maxPayload || length > kAdbMaxPayload) { return AdbPacketError::PayloadTooLarge; }
    const auto checksum = readLe32(data + 16);
    if (!checksumEnabled && checksum != 0) { return AdbPacketError::InvalidChecksum; }

    output->command = static_cast<AdbCommand>(command);
    output->arg0 = readLe32(data + 4);
    output->arg1 = readLe32(data + 8);
    output->dataLength = length;
    output->dataCheck = checksum;
    return AdbPacketError::None;
}

AdbPacketError validateAdbPayload(const AdbPacketHeader& header, const std::uint8_t* data,
                                  std::size_t size, bool checksumEnabled,
                                  bool allowZeroChecksum) noexcept {
    if (size != header.dataLength || (size != 0 && data == nullptr)) {
        return AdbPacketError::PayloadLengthMismatch;
    }
    if (!checksumEnabled) {
        return header.dataCheck == 0 ? AdbPacketError::None : AdbPacketError::InvalidChecksum;
    }
    if (allowZeroChecksum && header.dataCheck == 0) { return AdbPacketError::None; }
    return adbPayloadChecksum(data, size) == header.dataCheck
        ? AdbPacketError::None : AdbPacketError::InvalidChecksum;
}

}
