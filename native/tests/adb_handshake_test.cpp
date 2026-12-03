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

#include <cstdlib>
#include <iostream>
#include <string>

namespace {

#define CHECK(condition) do { if (!(condition)) { \
    std::cerr << "Check failed at " << __LINE__ << ": " #condition "\n"; std::abort(); \
} } while (false)

using librebug::AdbAuthType;
using librebug::AdbCommand;
using librebug::AdbHandshake;
using librebug::AdbHandshakeError;
using librebug::AdbHandshakeState;
using librebug::AdbHostIdentity;
using librebug::AdbIdentityResult;
using librebug::AdbPacket;

class TestIdentity final : public AdbHostIdentity {
public:
    AdbIdentityResult signResult = AdbIdentityResult::Success;
    bool keyAvailable = true;
    int signCalls = 0;
    int publicKeyCalls = 0;

    AdbIdentityResult signToken(const std::uint8_t* token, std::size_t size,
                                std::vector<std::uint8_t>* signature) noexcept override {
        ++signCalls;
        if (token == nullptr || size != librebug::kAdbAuthTokenSize || signature == nullptr) {
            return AdbIdentityResult::Failure;
        }
        if (signResult == AdbIdentityResult::Success) {
            signature->assign(librebug::kAdbAuthSignatureSize, 0x5a);
        }
        return signResult;
    }

    bool publicKey(std::vector<std::uint8_t>* nulTerminatedKey) noexcept override {
        ++publicKeyCalls;
        if (!keyAvailable || nulTerminatedKey == nullptr) { return false; }
        *nulTerminatedKey = {'a', 'd', 'b', ' ', 'h', 'o', 's', 't', 0};
        return true;
    }
};

AdbPacket peerConnect(std::uint32_t version = librebug::kAdbProtocolVersion,
                      std::uint32_t maxPayload = 65536) {
    AdbPacket packet;
    packet.header.command = AdbCommand::Connect;
    packet.header.arg0 = version;
    packet.header.arg1 = maxPayload;
    packet.payload = {'d', 'e', 'v', 'i', 'c', 'e', ':', ':', 't', 'e', 's', 't'};
    packet.header.dataLength = static_cast<std::uint32_t>(packet.payload.size());
    return packet;
}

AdbPacket authToken() {
    AdbPacket packet;
    packet.header.command = AdbCommand::Auth;
    packet.header.arg0 = static_cast<std::uint32_t>(AdbAuthType::Token);
    packet.payload.assign(librebug::kAdbAuthTokenSize, 0x11);
    packet.header.dataLength = static_cast<std::uint32_t>(packet.payload.size());
    return packet;
}

void testConnectAndSignatureFlow() {
    TestIdentity identity;
    AdbHandshake handshake(identity);
    std::vector<AdbPacket> outbound;
    CHECK(handshake.start(&outbound) == AdbHandshakeError::None);
    CHECK(handshake.state() == AdbHandshakeState::AwaitingPeer);
    CHECK(outbound.size() == 1 && outbound[0].header.command == AdbCommand::Connect);
    CHECK(outbound[0].header.arg0 == librebug::kAdbProtocolVersion);
    CHECK(outbound[0].header.arg1 == librebug::kAdbMaxPayload);
    CHECK(outbound[0].payload.back() != 0);
    CHECK(handshake.checksumEnabled());

    CHECK(handshake.receive(authToken(), &outbound) == AdbHandshakeError::None);
    CHECK(outbound.size() == 1 && outbound[0].header.command == AdbCommand::Auth);
    CHECK(outbound[0].header.arg0 == static_cast<std::uint32_t>(AdbAuthType::Signature));
    CHECK(outbound[0].payload.size() == librebug::kAdbAuthSignatureSize);
    CHECK(handshake.state() == AdbHandshakeState::AwaitingAuthResult);
    CHECK(identity.signCalls == 1 && identity.publicKeyCalls == 0);

    const auto peer = peerConnect();
    CHECK(peer.payload.back() != 0);
    CHECK(handshake.receive(peer, &outbound) == AdbHandshakeError::None);
    CHECK(outbound.empty());
    CHECK(handshake.state() == AdbHandshakeState::Ready);
    CHECK(handshake.negotiatedVersion() == librebug::kAdbProtocolVersion);
    CHECK(handshake.negotiatedPayloadLimit() == 65536);
    CHECK(!handshake.checksumEnabled());
}

void testRejectedSignatureRequestsPublicKeyOnce() {
    TestIdentity identity;
    AdbHandshake handshake(identity);
    std::vector<AdbPacket> outbound;
    CHECK(handshake.start(&outbound) == AdbHandshakeError::None);
    CHECK(handshake.receive(authToken(), &outbound) == AdbHandshakeError::None);
    CHECK(outbound[0].header.arg0 == static_cast<std::uint32_t>(AdbAuthType::Signature));

    CHECK(handshake.receive(authToken(), &outbound) == AdbHandshakeError::None);
    CHECK(outbound.size() == 1 && outbound[0].header.arg0 == static_cast<std::uint32_t>(AdbAuthType::PublicKey));
    CHECK(outbound[0].payload.back() == 0);
    CHECK(handshake.state() == AdbHandshakeState::AwaitingAuthorization);
    CHECK(handshake.receive(peerConnect(), &outbound) == AdbHandshakeError::None);
    CHECK(handshake.state() == AdbHandshakeState::Ready);
    CHECK(identity.signCalls == 1 && identity.publicKeyCalls == 1);
}

void testMissingPrivateKeyRequestsPublicKey() {
    TestIdentity identity;
    identity.signResult = AdbIdentityResult::Unavailable;
    AdbHandshake handshake(identity);
    std::vector<AdbPacket> outbound;
    CHECK(handshake.start(&outbound) == AdbHandshakeError::None);
    CHECK(handshake.receive(authToken(), &outbound) == AdbHandshakeError::None);
    CHECK(outbound.size() == 1 && outbound[0].header.arg0 == static_cast<std::uint32_t>(AdbAuthType::PublicKey));
    CHECK(handshake.state() == AdbHandshakeState::AwaitingAuthorization);
    CHECK(identity.signCalls == 1 && identity.publicKeyCalls == 1);
}

void testPeerVersionAndBannerValidation() {
    TestIdentity identity;
    AdbHandshake handshake(identity);
    std::vector<AdbPacket> outbound;
    CHECK(handshake.start(&outbound) == AdbHandshakeError::None);
    auto oldPeer = peerConnect(librebug::kAdbMinimumProtocolVersion - 1);
    CHECK(handshake.receive(oldPeer, &outbound) == AdbHandshakeError::UnsupportedPeerVersion);
    CHECK(handshake.state() == AdbHandshakeState::Failed);

    TestIdentity secondIdentity;
    AdbHandshake second(secondIdentity);
    CHECK(second.start(&outbound) == AdbHandshakeError::None);
    auto malformedBanner = peerConnect();
    malformedBanner.payload.insert(malformedBanner.payload.end() - 1, 0);
    malformedBanner.header.dataLength = static_cast<std::uint32_t>(malformedBanner.payload.size());
    CHECK(second.receive(malformedBanner, &outbound) ==
          AdbHandshakeError::InvalidPeerBannerEncoding);
    CHECK(second.state() == AdbHandshakeState::Failed);

    TestIdentity thirdIdentity;
    AdbHandshake third(thirdIdentity);
    CHECK(third.start(&outbound) == AdbHandshakeError::None);
    auto wrongBanner = peerConnect();
    wrongBanner.payload = {'d', 'e', 'v', 'i', 'c', 'e', ':', 'x', 0};
    wrongBanner.header.dataLength = static_cast<std::uint32_t>(wrongBanner.payload.size());
    CHECK(third.receive(wrongBanner, &outbound) == AdbHandshakeError::InvalidPeerBannerType);
    CHECK(third.state() == AdbHandshakeState::Failed);

    TestIdentity recoveryIdentity;
    AdbHandshake recovery(recoveryIdentity);
    CHECK(recovery.start(&outbound) == AdbHandshakeError::None);
    auto recoveryBanner = peerConnect();
    recoveryBanner.payload = {'r', 'e', 'c', 'o', 'v', 'e', 'r', 'y', ':', ':', 't', 'e', 's', 't', 0};
    recoveryBanner.header.dataLength = static_cast<std::uint32_t>(recoveryBanner.payload.size());
    CHECK(recovery.receive(recoveryBanner, &outbound) == AdbHandshakeError::None);
    CHECK(recovery.state() == AdbHandshakeState::Ready);

    TestIdentity sideloadIdentity;
    AdbHandshake sideload(sideloadIdentity);
    CHECK(sideload.start(&outbound) == AdbHandshakeError::None);
    auto sideloadBanner = peerConnect();
    sideloadBanner.payload = {'s', 'i', 'd', 'e', 'l', 'o', 'a', 'd', ':', ':', 0};
    sideloadBanner.header.dataLength = static_cast<std::uint32_t>(sideloadBanner.payload.size());
    CHECK(sideload.receive(sideloadBanner, &outbound) == AdbHandshakeError::None);
    CHECK(sideload.state() == AdbHandshakeState::Ready);

    TestIdentity zeroLimitIdentity;
    AdbHandshake zeroLimit(zeroLimitIdentity);
    CHECK(zeroLimit.start(&outbound) == AdbHandshakeError::None);
    auto zeroLimitPeer = peerConnect(librebug::kAdbProtocolVersion, 0);
    CHECK(zeroLimit.receive(zeroLimitPeer, &outbound) ==
          AdbHandshakeError::InvalidPeerPayloadLimit);

    TestIdentity legacyIdentity;
    AdbHandshake legacy(legacyIdentity);
    CHECK(legacy.start(&outbound) == AdbHandshakeError::None);
    CHECK(legacy.receive(peerConnect(librebug::kAdbMinimumProtocolVersion, 4096), &outbound) ==
          AdbHandshakeError::None);
    CHECK(legacy.negotiatedVersion() == librebug::kAdbMinimumProtocolVersion);
    CHECK(legacy.negotiatedPayloadLimit() == 4096);
    CHECK(legacy.checksumEnabled());
}

void testMalformedTokenAndIdentityFailure() {
    TestIdentity identity;
    AdbHandshake handshake(identity);
    std::vector<AdbPacket> outbound;
    CHECK(handshake.start(&outbound) == AdbHandshakeError::None);
    auto badToken = authToken();
    badToken.payload.pop_back();
    badToken.header.dataLength = static_cast<std::uint32_t>(badToken.payload.size());
    CHECK(handshake.receive(badToken, &outbound) == AdbHandshakeError::InvalidMessage);
    CHECK(handshake.state() == AdbHandshakeState::Failed);

    TestIdentity failedIdentity;
    failedIdentity.signResult = AdbIdentityResult::Failure;
    AdbHandshake failed(failedIdentity);
    CHECK(failed.start(&outbound) == AdbHandshakeError::None);
    CHECK(failed.receive(authToken(), &outbound) == AdbHandshakeError::IdentityFailure);
    CHECK(failed.state() == AdbHandshakeState::Failed);

    TestIdentity missingPublicKey;
    missingPublicKey.signResult = AdbIdentityResult::Unavailable;
    missingPublicKey.keyAvailable = false;
    AdbHandshake missing(missingPublicKey);
    CHECK(missing.start(&outbound) == AdbHandshakeError::None);
    CHECK(missing.receive(authToken(), &outbound) == AdbHandshakeError::IdentityFailure);
    CHECK(missing.state() == AdbHandshakeState::Failed);
}

void testShellFeatureNegotiation() {
    TestIdentity identity;
    AdbHandshake handshake(identity);
    std::vector<AdbPacket> outbound;
    CHECK(handshake.start(&outbound) == AdbHandshakeError::None);
    auto peer = peerConnect();
    const std::string banner = "device::product:x;features=shell_v2,stat_v2";
    peer.payload.assign(banner.begin(), banner.end());
    peer.header.dataLength = static_cast<std::uint32_t>(peer.payload.size());
    CHECK(handshake.receive(peer, &outbound) == AdbHandshakeError::None);
    CHECK(handshake.peerSupportsShellV2());

    const std::string similar = "device::features=shell_v20";
    CHECK(!librebug::adbBannerAdvertisesFeature(
        reinterpret_cast<const std::uint8_t*>(similar.data()), similar.size(), "shell_v2"));
    const std::string duplicate = "device::features=shell_v2;features=other";
    CHECK(!librebug::adbBannerAdvertisesFeature(
        reinterpret_cast<const std::uint8_t*>(duplicate.data()), duplicate.size(), "shell_v2"));
}

}

int main() {
    testConnectAndSignatureFlow();
    testRejectedSignatureRequestsPublicKeyOnce();
    testMissingPrivateKeyRequestsPublicKey();
    testPeerVersionAndBannerValidation();
    testMalformedTokenAndIdentityFailure();
    testShellFeatureNegotiation();
    std::cout << "ADB handshake tests passed: CNXN, AUTH, shell feature, bounds and malformed transcript\n";
}
