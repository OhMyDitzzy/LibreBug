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

#include <cstddef>
#include <cstdint>
#include <vector>

namespace librebug {

constexpr std::uint32_t kAdbProtocolVersion = 0x01000001;
constexpr std::uint32_t kAdbMinimumProtocolVersion = 0x01000000;
constexpr std::uint32_t kAdbSkipChecksumVersion = 0x01000001;
constexpr std::uint32_t kAdbAuthTokenSize = 20;
constexpr std::uint32_t kAdbAuthSignatureSize = 256;
constexpr std::uint32_t kAdbPreConnectPayloadLimit = 4096;

enum class AdbAuthType : std::uint32_t {
    Token = 1,
    Signature = 2,
    PublicKey = 3,
};

enum class AdbIdentityResult {
    Success,
    Unavailable,
    Failure,
};

class AdbHostIdentity {
public:
    virtual ~AdbHostIdentity() = default;
    virtual AdbIdentityResult signToken(const std::uint8_t* token, std::size_t size,
                                        std::vector<std::uint8_t>* signature) noexcept = 0;
    virtual bool publicKey(std::vector<std::uint8_t>* nulTerminatedKey) noexcept = 0;
};

enum class AdbHandshakeState {
    Idle,
    AwaitingPeer,
    AwaitingAuthResult,
    AwaitingAuthorization,
    Ready,
    Failed,
};

enum class AdbHandshakeError {
    None,
    InvalidArgument,
    InvalidState,
    InvalidMessage,
    UnsupportedPeerVersion,
    InvalidPeerPayloadLimit,
    InvalidPeerBannerEncoding,
    InvalidPeerBannerType,
    IdentityFailure,
};

class AdbHandshake final {
public:
    explicit AdbHandshake(AdbHostIdentity& identity) noexcept : identity_(identity) {}

    AdbHandshakeError start(std::vector<AdbPacket>* outbound);
    AdbHandshakeError receive(const AdbPacket& packet, std::vector<AdbPacket>* outbound);

    AdbHandshakeState state() const noexcept { return state_; }
    std::uint32_t negotiatedVersion() const noexcept { return negotiatedVersion_; }
    std::uint32_t negotiatedPayloadLimit() const noexcept { return negotiatedPayloadLimit_; }
    bool peerSupportsShellV2() const noexcept { return peerSupportsShellV2_; }
    bool checksumEnabled() const noexcept;
    bool checksumMayBeOmitted() const noexcept { return negotiatedVersion_ == 0; }

private:
    AdbHandshakeError fail(AdbHandshakeError error) noexcept;
    AdbHandshakeError queuePublicKey(std::vector<AdbPacket>* outbound);

    AdbHostIdentity& identity_;
    AdbHandshakeState state_ = AdbHandshakeState::Idle;
    std::uint32_t negotiatedVersion_ = 0;
    std::uint32_t negotiatedPayloadLimit_ = 0;
    bool peerSupportsShellV2_ = false;
};

}
