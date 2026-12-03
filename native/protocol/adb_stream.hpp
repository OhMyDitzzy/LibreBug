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

#include "protocol/adb_packet.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>

namespace librebug {

enum class AdbIoStatus {
    Ok,
    Eof,
    Detached,
    Timeout,
    Cancelled,
    Error,
};

class AdbByteTransport {
public:
    virtual ~AdbByteTransport() = default;

    // Implementations may return a short transfer. The bytes reported in actualLength
    // are consumed even when the status is not Ok. A failure remains terminal when
    // actualLength equals requested; callers must not retry that operation.
    virtual AdbIoStatus read(std::uint8_t* destination, std::size_t requested,
                             std::size_t* actualLength) noexcept = 0;
    virtual AdbIoStatus write(const std::uint8_t* source, std::size_t requested,
                              std::size_t* actualLength) noexcept = 0;

    // A session may cancel the event pump while a protocol worker is blocked.
    // Implementations that do not own asynchronous work can keep the default.
    virtual void cancel() noexcept {}
    // True requires one concurrent reader/writer and independent direction deadlines.
    virtual bool supportsConcurrentReadWrite() const noexcept { return false; }
    virtual void setDeadline(std::chrono::steady_clock::time_point) noexcept {}
    virtual void setReadDeadline(std::chrono::steady_clock::time_point deadline) noexcept { setDeadline(deadline); }
    virtual void setWriteDeadline(std::chrono::steady_clock::time_point deadline) noexcept { setDeadline(deadline); }
};

enum class AdbStreamError {
    None,
    InvalidArgument,
    AllocationFailure,
    EndOfStream,
    TruncatedHeader,
    TruncatedPayload,
    Detached,
    Timeout,
    Cancelled,
    TransportError,
    PayloadTooLarge,
    InvalidPacketArgument,
    InvalidPacketHeader,
    UnknownPacketCommand,
    InvalidPacketMagic,
    InvalidPacketChecksum,
    PacketLengthMismatch,
    PacketError,
};

// waitForHeader is for an idle authenticated session. The owner must separately
// enforce OPEN/ACK/close deadlines and cancel the transport when they expire.
AdbStreamError readAdbPacket(AdbByteTransport& transport, bool checksumEnabled,
                             std::uint32_t maxPayload, AdbPacket* output,
                             std::chrono::milliseconds timeout = std::chrono::seconds(30),
                             bool allowZeroChecksum = false, bool waitForHeader = false);
AdbStreamError writeAdbPacket(AdbByteTransport& transport, const AdbPacket& packet,
                              bool checksumEnabled,
                              std::chrono::milliseconds timeout = std::chrono::seconds(30));

}
