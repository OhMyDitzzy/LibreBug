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

#include <array>
#include <cstdlib>
#include <iostream>

namespace {

#define CHECK(condition) do { if (!(condition)) { \
    std::cerr << "Check failed at " << __LINE__ << ": " #condition "\n"; std::abort(); \
} } while (false)

using librebug::AdbCommand;
using librebug::AdbPacket;
using librebug::AdbPacketError;
using librebug::AdbPacketHeader;

void checkRoundTrip(bool checksumEnabled) {
    const std::array<std::uint8_t, 14> banner{
        'h', 'o', 's', 't', ':', ':', 'f', 'e', 'a', 't', 'u', 'r', 'e', 's'
    };
    AdbPacket packet;
    packet.header.command = AdbCommand::Connect;
    packet.header.arg0 = 0x01000001;
    packet.header.arg1 = 1024 * 1024;
    packet.payload.assign(banner.begin(), banner.end());

    std::vector<std::uint8_t> encoded;
    CHECK(librebug::encodeAdbPacket(packet, checksumEnabled, &encoded) == AdbPacketError::None);
    CHECK(encoded.size() == librebug::kAdbHeaderSize + banner.size());
    CHECK(encoded[0] == 'C' && encoded[1] == 'N' && encoded[2] == 'X' && encoded[3] == 'N');
    CHECK(encoded[12] == banner.size() && encoded[13] == 0 && encoded[14] == 0 && encoded[15] == 0);
    CHECK(encoded[20] == 0xbc && encoded[21] == 0xb1 && encoded[22] == 0xa7 && encoded[23] == 0xb1);

    AdbPacketHeader header;
    CHECK(librebug::decodeAdbHeader(encoded.data(), librebug::kAdbHeaderSize, checksumEnabled,
        librebug::kAdbMaxPayload, &header) == AdbPacketError::None);
    CHECK(header.command == packet.header.command && header.arg0 == packet.header.arg0);
    CHECK(header.arg1 == packet.header.arg1 && header.dataLength == banner.size());
    CHECK(librebug::validateAdbPayload(header, encoded.data() + librebug::kAdbHeaderSize,
        banner.size(), checksumEnabled) == AdbPacketError::None);
}

void checkRejectedFrames() {
    AdbPacket packet;
    packet.header.command = AdbCommand::Auth;
    packet.payload = {1, 2, 3};
    std::vector<std::uint8_t> encoded;
    CHECK(librebug::encodeAdbPacket(packet, true, &encoded) == AdbPacketError::None);

    AdbPacketHeader header;
    CHECK(librebug::decodeAdbHeader(encoded.data(), 23, true, 64, &header) == AdbPacketError::InvalidHeaderSize);
    CHECK(librebug::decodeAdbHeader(encoded.data(), 24, true, 2, &header) == AdbPacketError::PayloadTooLarge);

    auto corrupt = encoded;
    corrupt[20] ^= 1;
    CHECK(librebug::decodeAdbHeader(corrupt.data(), 24, true, 64, &header) == AdbPacketError::InvalidMagic);

    corrupt = encoded;
    corrupt[0] = 'X';
    CHECK(librebug::decodeAdbHeader(corrupt.data(), 24, true, 64, &header) == AdbPacketError::UnknownCommand);

    CHECK(librebug::decodeAdbHeader(encoded.data(), 24, false, 64, &header) == AdbPacketError::InvalidChecksum);
    CHECK(librebug::decodeAdbHeader(encoded.data(), 24, true, 64, &header) == AdbPacketError::None);
    corrupt = encoded;
    corrupt.back() ^= 1;
    CHECK(librebug::validateAdbPayload(header, corrupt.data() + 24, 3, true) == AdbPacketError::InvalidChecksum);
    CHECK(librebug::validateAdbPayload(header, encoded.data() + 24, 2, true) == AdbPacketError::PayloadLengthMismatch);

    packet.header.command = static_cast<AdbCommand>(0x434e5953);
    CHECK(librebug::encodeAdbPacket(packet, true, &encoded) == AdbPacketError::InvalidArgument);
}

void checkChecksumMode() {
    const std::array<std::uint8_t, 3> payload{0xff, 0x01, 0x02};
    CHECK(librebug::adbPayloadChecksum(payload.data(), payload.size()) == 258);
    AdbPacket packet;
    packet.header.command = AdbCommand::Auth;
    packet.payload.assign(payload.begin(), payload.end());
    std::vector<std::uint8_t> encoded;
    CHECK(librebug::encodeAdbPacket(packet, false, &encoded) == AdbPacketError::None);
    CHECK(encoded[16] == 0 && encoded[17] == 0 && encoded[18] == 0 && encoded[19] == 0);
}

}

int main() {
    checkRoundTrip(true);
    checkRoundTrip(false);
    checkRejectedFrames();
    checkChecksumMode();
    std::cout << "ADB packet codec passed: framing, bounds, checksum and malformed input\n";
}
