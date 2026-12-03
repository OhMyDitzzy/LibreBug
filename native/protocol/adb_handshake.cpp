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

#include "protocol/adb_handshake.hpp"

#include "protocol/adb_shell.hpp"

#include <algorithm>
#include <array>
#include <utility>

namespace librebug {
namespace {

AdbPacket makePacket(AdbCommand command, std::uint32_t arg0, std::uint32_t arg1,
                     std::vector<std::uint8_t> payload) {
    AdbPacket packet;
    packet.header.command = command;
    packet.header.arg0 = arg0;
    packet.header.arg1 = arg1;
    packet.header.dataLength = static_cast<std::uint32_t>(payload.size());
    packet.payload = std::move(payload);
    return packet;
}

bool validCStringPayload(const std::vector<std::uint8_t>& payload) noexcept {
    if (payload.empty() || payload.size() > kAdbPreConnectPayloadLimit || payload.back() != 0) {
        return false;
    }
    return std::find(payload.begin(), payload.end() - 1, 0) == payload.end() - 1;
}

bool validBannerEncoding(const std::vector<std::uint8_t>& payload) noexcept {
    // ADB banners are length-delimited bytes; adbd sends no terminator, though older peers may.
    if (payload.empty() || payload.size() > kAdbPreConnectPayloadLimit) { return false; }
    auto end = payload.end();
    if (payload.back() == 0) { --end; }
    return end != payload.begin() && std::all_of(payload.begin(), end, [](std::uint8_t value) {
        return value >= 0x20 && value != 0x7f;
    });
}

bool validTransportBanner(const std::vector<std::uint8_t>& payload) noexcept {
    auto end = payload.end();
    if (payload.back() == 0) { --end; }
    const auto separator = std::find(payload.begin(), end, static_cast<std::uint8_t>(':'));
    if (separator == payload.begin() || separator == end || separator + 1 == end || *(separator + 1) != ':') {
        return false;
    }
    return std::all_of(payload.begin(), separator, [](std::uint8_t value) {
        return (value >= 'a' && value <= 'z') || (value >= 'A' && value <= 'Z') ||
            (value >= '0' && value <= '9') || value == '_' || value == '-';
    });
}

}

AdbHandshakeError AdbHandshake::fail(AdbHandshakeError error) noexcept {
    state_ = AdbHandshakeState::Failed;
    return error;
}

AdbHandshakeError AdbHandshake::start(std::vector<AdbPacket>* outbound) {
    if (outbound == nullptr) { return AdbHandshakeError::InvalidArgument; }
    outbound->clear();
    if (state_ != AdbHandshakeState::Idle) { return AdbHandshakeError::InvalidState; }

    constexpr std::array<std::uint8_t, 14> banner{
        'h', 'o', 's', 't', ':', ':', 'L', 'i', 'b', 'r', 'e', 'B', 'u', 'g'
    };
    std::vector<std::uint8_t> payload(banner.begin(), banner.end());
    outbound->push_back(makePacket(AdbCommand::Connect, kAdbProtocolVersion,
                                   kAdbMaxPayload, std::move(payload)));
    state_ = AdbHandshakeState::AwaitingPeer;
    return AdbHandshakeError::None;
}

AdbHandshakeError AdbHandshake::queuePublicKey(std::vector<AdbPacket>* outbound) {
    std::vector<std::uint8_t> key;
    if (!identity_.publicKey(&key) || !validCStringPayload(key)) {
        return fail(AdbHandshakeError::IdentityFailure);
    }
    outbound->push_back(makePacket(AdbCommand::Auth,
        static_cast<std::uint32_t>(AdbAuthType::PublicKey), 0, std::move(key)));
    state_ = AdbHandshakeState::AwaitingAuthorization;
    return AdbHandshakeError::None;
}

AdbHandshakeError AdbHandshake::receive(const AdbPacket& packet,
                                        std::vector<AdbPacket>* outbound) {
    if (outbound == nullptr) { return AdbHandshakeError::InvalidArgument; }
    outbound->clear();
    if (state_ != AdbHandshakeState::AwaitingPeer &&
        state_ != AdbHandshakeState::AwaitingAuthResult &&
        state_ != AdbHandshakeState::AwaitingAuthorization) {
        return AdbHandshakeError::InvalidState;
    }
    if (packet.header.dataLength != packet.payload.size() ||
        packet.payload.size() > kAdbMaxPayload) {
        return fail(AdbHandshakeError::InvalidMessage);
    }

    if (packet.header.command == AdbCommand::Connect) {
        if (packet.header.arg0 < kAdbMinimumProtocolVersion)
            return fail(AdbHandshakeError::UnsupportedPeerVersion);
        if (packet.header.arg1 == 0)
            return fail(AdbHandshakeError::InvalidPeerPayloadLimit);
        if (!validBannerEncoding(packet.payload))
            return fail(AdbHandshakeError::InvalidPeerBannerEncoding);
        if (!validTransportBanner(packet.payload))
            return fail(AdbHandshakeError::InvalidPeerBannerType);
        peerSupportsShellV2_ = adbBannerAdvertisesFeature(
            packet.payload.data(), packet.payload.size(), "shell_v2");
        negotiatedVersion_ = std::min(packet.header.arg0, kAdbProtocolVersion);
        negotiatedPayloadLimit_ = std::min(packet.header.arg1, kAdbMaxPayload);
        state_ = AdbHandshakeState::Ready;
        return AdbHandshakeError::None;
    }

    if (packet.header.command != AdbCommand::Auth || packet.header.arg1 != 0 ||
        packet.header.arg0 != static_cast<std::uint32_t>(AdbAuthType::Token) ||
        packet.payload.size() != kAdbAuthTokenSize ||
        state_ == AdbHandshakeState::AwaitingAuthorization) {
        return fail(AdbHandshakeError::InvalidMessage);
    }

    if (state_ == AdbHandshakeState::AwaitingAuthResult) {
        return queuePublicKey(outbound);
    }

    std::vector<std::uint8_t> signature;
    const auto result = identity_.signToken(packet.payload.data(), packet.payload.size(), &signature);
    if (result == AdbIdentityResult::Failure) {
        return fail(AdbHandshakeError::IdentityFailure);
    }
    if (result == AdbIdentityResult::Unavailable) {
        return queuePublicKey(outbound);
    }
    if (signature.size() != kAdbAuthSignatureSize) {
        return fail(AdbHandshakeError::IdentityFailure);
    }
    outbound->push_back(makePacket(AdbCommand::Auth,
        static_cast<std::uint32_t>(AdbAuthType::Signature), 0, std::move(signature)));
    state_ = AdbHandshakeState::AwaitingAuthResult;
    return AdbHandshakeError::None;
}

bool AdbHandshake::checksumEnabled() const noexcept {
    return state_ != AdbHandshakeState::Ready || negotiatedVersion_ < kAdbSkipChecksumVersion;
}

}
