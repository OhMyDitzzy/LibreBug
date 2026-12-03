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

#include "protocol/adb_stream.hpp"

#include <array>
#include <chrono>
#include <utility>

namespace librebug {
namespace {

AdbStreamError mapIoStatus(AdbIoStatus status) noexcept {
    switch (status) {
        case AdbIoStatus::Ok:
            return AdbStreamError::None;
        case AdbIoStatus::Eof:
            return AdbStreamError::EndOfStream;
        case AdbIoStatus::Detached:
            return AdbStreamError::Detached;
        case AdbIoStatus::Timeout:
            return AdbStreamError::Timeout;
        case AdbIoStatus::Cancelled:
            return AdbStreamError::Cancelled;
        case AdbIoStatus::Error:
            return AdbStreamError::TransportError;
    }
    return AdbStreamError::TransportError;
}

AdbStreamError readExact(AdbByteTransport& transport, std::uint8_t* destination,
                         std::size_t length, bool header) noexcept {
    std::size_t offset = 0;
    while (offset < length) {
        std::size_t actual = 0;
        const auto status = transport.read(destination + offset, length - offset, &actual);
        if (actual > length - offset) {
            return AdbStreamError::TransportError;
        }
        offset += actual;
        if (status == AdbIoStatus::Ok) {
            if (actual == 0) {
                return AdbStreamError::TransportError;
            }
            continue;
        }
        if (status == AdbIoStatus::Eof) {
            if (header && offset == 0) { return AdbStreamError::EndOfStream; }
            return header ? AdbStreamError::TruncatedHeader : AdbStreamError::TruncatedPayload;
        }
        return mapIoStatus(status);
    }
    return AdbStreamError::None;
}

AdbStreamError writeAll(AdbByteTransport& transport, const std::uint8_t* source,
                        std::size_t length) noexcept {
    std::size_t offset = 0;
    while (offset < length) {
        std::size_t actual = 0;
        const auto status = transport.write(source + offset, length - offset, &actual);
        if (actual > length - offset) {
            return AdbStreamError::TransportError;
        }
        offset += actual;
        if (status == AdbIoStatus::Ok) {
            if (actual == 0) {
                return AdbStreamError::TransportError;
            }
            continue;
        }
        return mapIoStatus(status);
    }
    return AdbStreamError::None;
}

AdbStreamError mapPacketError(AdbPacketError error) noexcept {
    switch (error) {
        case AdbPacketError::None: return AdbStreamError::None;
        case AdbPacketError::InvalidArgument: return AdbStreamError::InvalidPacketArgument;
        case AdbPacketError::InvalidHeaderSize: return AdbStreamError::InvalidPacketHeader;
        case AdbPacketError::UnknownCommand: return AdbStreamError::UnknownPacketCommand;
        case AdbPacketError::InvalidMagic: return AdbStreamError::InvalidPacketMagic;
        case AdbPacketError::PayloadTooLarge: return AdbStreamError::PayloadTooLarge;
        case AdbPacketError::PayloadLengthMismatch: return AdbStreamError::PacketLengthMismatch;
        case AdbPacketError::InvalidChecksum: return AdbStreamError::InvalidPacketChecksum;
    }
    return AdbStreamError::PacketError;
}

}

AdbStreamError readAdbPacket(AdbByteTransport& transport, bool checksumEnabled,
                             std::uint32_t maxPayload, AdbPacket* output,
                             std::chrono::milliseconds timeout, bool allowZeroChecksum, bool waitForHeader) {
    if (output == nullptr || maxPayload == 0 || maxPayload > kAdbMaxPayload) {
        return AdbStreamError::InvalidArgument;
    }
    output->header = AdbPacketHeader{};
    output->payload.clear();

    std::array<std::uint8_t, kAdbHeaderSize> encodedHeader{};
    std::size_t received = 0;
    if (waitForHeader) {
        // Idle sessions need no timer. Once USB returns any header bytes, the
        // remaining frame is bounded. Never read just one byte from a USB packet.
        transport.setReadDeadline(std::chrono::steady_clock::time_point::max());
        const auto status = transport.read(encodedHeader.data(), encodedHeader.size(), &received);
        if (received > encodedHeader.size()) { return AdbStreamError::TransportError; }
        if (status != AdbIoStatus::Ok) {
            if (status == AdbIoStatus::Eof && received != 0) { return AdbStreamError::TruncatedHeader; }
            return mapIoStatus(status);
        }
        if (received == 0) { return AdbStreamError::TransportError; }
    }
    transport.setReadDeadline(std::chrono::steady_clock::now() + timeout);
    const auto headerResult = readExact(transport, encodedHeader.data() + received,
                                        encodedHeader.size() - received, true);
    if (headerResult != AdbStreamError::None) {
        return received != 0 && headerResult == AdbStreamError::EndOfStream
            ? AdbStreamError::TruncatedHeader : headerResult;
    }

    AdbPacketHeader header;
    const auto headerError = decodeAdbHeader(encodedHeader.data(), encodedHeader.size(),
                                             checksumEnabled, maxPayload, &header);
    const auto mappedHeaderError = mapPacketError(headerError);
    if (mappedHeaderError != AdbStreamError::None) {
        return mappedHeaderError;
    }

    try {
        std::vector<std::uint8_t> payload(header.dataLength);
        const auto payloadResult = readExact(transport, payload.data(), payload.size(), false);
        if (payloadResult != AdbStreamError::None) {
            return payloadResult;
        }
        const auto payloadError = validateAdbPayload(header, payload.data(), payload.size(),
                                                     checksumEnabled, allowZeroChecksum);
        const auto mappedPayloadError = mapPacketError(payloadError);
        if (mappedPayloadError != AdbStreamError::None) {
            return mappedPayloadError;
        }
        output->header = header;
        output->payload = std::move(payload);
        return AdbStreamError::None;
    } catch (...) {
        return AdbStreamError::AllocationFailure;
    }
}

AdbStreamError writeAdbPacket(AdbByteTransport& transport, const AdbPacket& packet,
                              bool checksumEnabled, std::chrono::milliseconds timeout) {
    try {
        std::vector<std::uint8_t> encoded;
        const auto packetError = encodeAdbPacket(packet, checksumEnabled, &encoded);
        const auto mappedError = mapPacketError(packetError);
        if (mappedError != AdbStreamError::None) {
            return mappedError;
        }
        transport.setWriteDeadline(std::chrono::steady_clock::now() + timeout);
        // USB ADB sends the header and payload as separate transfers. Keep the
        // same deadline across both and never send payload after a failed header.
        const auto headerResult = writeAll(transport, encoded.data(), kAdbHeaderSize);
        if (headerResult != AdbStreamError::None) { return headerResult; }
        return writeAll(transport, encoded.data() + kAdbHeaderSize,
                        encoded.size() - kAdbHeaderSize);
    } catch (...) {
        return AdbStreamError::AllocationFailure;
    }
}

}
