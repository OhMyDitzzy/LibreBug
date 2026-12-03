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

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace librebug {

// Legacy shell output has no stdout/stderr framing or reliable exit status.
enum class AdbShellProtocol { Legacy, V2 };
enum class AdbShellServiceError { None, InvalidArgument, ServiceTooLong, AllocationFailure };

bool adbBannerAdvertisesFeature(const std::uint8_t* banner, std::size_t size,
                                std::string_view feature) noexcept;
AdbShellProtocol selectAdbShellProtocol(bool peerSupportsShellV2) noexcept;
// Empty command selects a shell_v2 PTY; command mode keeps legacy fallback.
AdbShellServiceError makeAdbShellService(bool peerSupportsShellV2, std::string_view command,
                                         std::string* service) noexcept;

enum class AdbShellEventType { Stdout, Stderr, Exit };
struct AdbShellEvent {
    AdbShellEventType type = AdbShellEventType::Stdout;
    const std::uint8_t* data = nullptr;
    std::size_t size = 0;
    std::uint8_t exitCode = 0;
};

enum class AdbShellDecoderError {
    None,
    InvalidArgument,
    PayloadTooLarge,
    InvalidPacketId,
    InvalidPayloadLength,
    DataAfterExit,
    TruncatedPacket,
    MissingExitCode,
    ConsumerRejected,
    AllocationFailure,
};

using AdbShellEventSink = bool (*)(void* context, const AdbShellEvent& event) noexcept;

// Event data is valid only for the duration of the sink call. The decoder
// retains one bounded frame, so callers can apply backpressure in their sink.
class AdbShellV2Decoder final {
public:
    explicit AdbShellV2Decoder(std::uint32_t maxPayload = kAdbMaxPayload) noexcept;
    AdbShellDecoderError feed(const std::uint8_t* data, std::size_t size,
                              AdbShellEventSink sink, void* context) noexcept;
    AdbShellDecoderError finish() const noexcept;
    bool exitReceived() const noexcept { return exitReceived_; }

private:
    AdbShellDecoderError fail(AdbShellDecoderError error) noexcept;
    AdbShellDecoderError emit(AdbShellEventSink sink, void* context) noexcept;
    bool configurationValid_ = false;
    std::uint32_t maxPayload_ = 0;
    std::array<std::uint8_t, 5> header_{};
    std::size_t headerSize_ = 0;
    std::uint8_t packetId_ = 0;
    std::uint32_t expectedPayload_ = 0;
    bool packetReady_ = false;
    std::vector<std::uint8_t> payload_;
    bool exitReceived_ = false;
    AdbShellDecoderError failure_ = AdbShellDecoderError::None;
};

}
