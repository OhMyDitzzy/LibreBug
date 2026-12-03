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

#include "protocol/adb_channels.hpp"
#include "protocol/adb_stream.hpp"

#include <array>
#include <cstdlib>
#include <iostream>
#include <string>
#include <utility>

namespace {

#define CHECK(condition) do { if (!(condition)) { \
    std::cerr << "Check failed at " << __LINE__ << ": " #condition "\n"; std::abort(); \
} } while (false)

using librebug::AdbChannelCloseReason;
using librebug::AdbChannelError;
using librebug::AdbChannelEvent;
using librebug::AdbChannelMux;
using librebug::AdbChannelResult;
using librebug::AdbChannelState;
using librebug::AdbCommand;
using librebug::AdbHandshake;
using librebug::AdbHandshakeError;
using librebug::AdbHostIdentity;
using librebug::AdbIdentityResult;
using librebug::AdbPacket;

class UnusedIdentity final : public AdbHostIdentity {
public:
    AdbIdentityResult signToken(const std::uint8_t*, std::size_t,
                                std::vector<std::uint8_t>*) noexcept override {
        return AdbIdentityResult::Failure;
    }
    bool publicKey(std::vector<std::uint8_t>*) noexcept override { return false; }
};

AdbPacket peer(AdbCommand command, std::uint32_t remote, std::uint32_t local,
                std::vector<std::uint8_t> data = {}) {
    AdbPacket result;
    result.header.command = command;
    result.header.arg0 = remote;
    result.header.arg1 = local;
    result.header.dataLength = static_cast<std::uint32_t>(data.size());
    result.payload = std::move(data);
    return result;
}

void activate(AdbChannelMux& mux, std::uint32_t limit = 4096) {
    UnusedIdentity identity;
    AdbHandshake handshake(identity);
    std::vector<AdbPacket> outbound;
    CHECK(handshake.start(&outbound) == AdbHandshakeError::None);
    CHECK(handshake.receive(peer(AdbCommand::Connect, librebug::kAdbProtocolVersion, limit,
                                  {'d', 'e', 'v', 'i', 'c', 'e', ':', ':'}), &outbound) == AdbHandshakeError::None);
    CHECK(mux.activate(handshake) == AdbChannelError::None);
    CHECK(mux.activate(handshake) == AdbChannelError::InvalidState);
    CHECK(mux.ready() && mux.payloadLimit() == limit);
}

void checkPacket(const AdbChannelResult& result, AdbCommand command,
                  std::uint32_t local, std::uint32_t remote,
                  const std::vector<std::uint8_t>& payload = {}) {
    CHECK(result.error == AdbChannelError::None);
    CHECK(result.outbound.has_value());
    const auto& packet = *result.outbound;
    CHECK(packet.header.command == command);
    CHECK(packet.header.arg0 == local && packet.header.arg1 == remote);
    CHECK(packet.header.dataLength == payload.size());
    CHECK(packet.payload == payload);
}

std::uint32_t openChannel(AdbChannelMux& mux, std::uint32_t remote) {
    const auto opened = mux.open("sync:");
    CHECK(opened.error == AdbChannelError::None && opened.localId != 0);
    checkPacket(opened, AdbCommand::Open, opened.localId, 0, {'s', 'y', 'n', 'c', ':', 0});
    CHECK(mux.snapshot(opened.localId)->state == AdbChannelState::Opening);
    const auto ack = mux.receive(peer(AdbCommand::Okay, remote, opened.localId));
    CHECK(ack.error == AdbChannelError::None && ack.event == AdbChannelEvent::Opened);
    CHECK(!ack.outbound && ack.localId == opened.localId);
    CHECK(mux.snapshot(opened.localId)->remoteId == remote);
    CHECK(mux.snapshot(opened.localId)->state == AdbChannelState::Open);
    return opened.localId;
}

void testReadyGateAndArguments() {
    AdbChannelMux mux;
    UnusedIdentity identity;
    AdbHandshake handshake(identity);
    CHECK(mux.activate(handshake) == AdbChannelError::NotReady);
    CHECK(mux.open("sync:").error == AdbChannelError::NotReady);
    CHECK(mux.write(1, nullptr, 0).error == AdbChannelError::NotReady);
    CHECK(mux.receive(peer(AdbCommand::Okay, 2, 1)).error == AdbChannelError::NotReady);
    CHECK(mux.close(1).error == AdbChannelError::NotReady);
    CHECK(!mux.snapshot(0) && !mux.snapshot(1));
    activate(mux);
    CHECK(mux.open("").error == AdbChannelError::InvalidArgument);
    CHECK(mux.open(std::string("sync:\0hidden", 12)).error == AdbChannelError::InvalidArgument);
    CHECK(mux.open(std::string(4096, 's')).error == AdbChannelError::PayloadTooLarge);
    CHECK(mux.close(0).error == AdbChannelError::UnknownChannel);
    CHECK(mux.write(42, nullptr, 0).error == AdbChannelError::UnknownChannel);
    CHECK(mux.release(0) == AdbChannelError::UnknownChannel);
    const auto id = openChannel(mux, 90);
    CHECK(id == 1);
    CHECK(mux.write(id, nullptr, 1).error == AdbChannelError::InvalidArgument);
    const std::uint8_t byte = 1;
    CHECK(mux.write(id, &byte, 0).error == AdbChannelError::InvalidArgument);
    CHECK(mux.write(id, &byte, 4097).error == AdbChannelError::PayloadTooLarge);
    CHECK(!mux.snapshot(id)->writePending);
    CHECK(mux.takeReceived(id, nullptr).error == AdbChannelError::InvalidArgument);
    std::vector<std::uint8_t> data;
    CHECK(mux.takeReceived(id, &data).error == AdbChannelError::WouldBlock);
    CHECK(mux.takeReceived(42, &data).error == AdbChannelError::UnknownChannel);
    CHECK(mux.release(id) == AdbChannelError::InvalidState);
    const auto maximum = mux.open(std::string(4095, 's'));
    CHECK(maximum.error == AdbChannelError::None && maximum.outbound->payload.size() == 4096);
}

void testWriteWindowAndReadBackpressure() {
    AdbChannelMux mux;
    activate(mux);
    const auto id = openChannel(mux, 90);
    const std::array<std::uint8_t, 3> data{'a', 0, 'b'};
    checkPacket(mux.write(id, data.data(), data.size()), AdbCommand::Write, id, 90, {'a', 0, 'b'});
    CHECK(mux.snapshot(id)->writePending);
    CHECK(mux.write(id, data.data(), data.size()).error == AdbChannelError::WouldBlock);

    const auto incoming = mux.receive(peer(AdbCommand::Write, 90, id, {'x', 0, 'y'}));
    CHECK(incoming.event == AdbChannelEvent::Readable && !incoming.outbound);
    CHECK(mux.snapshot(id)->readPending && mux.snapshot(id)->bufferedBytes == 3);
    CHECK(mux.snapshot(id)->writePending);
    std::vector<std::uint8_t> received{1};
    CHECK(mux.takeReceived(id, &received).error == AdbChannelError::InvalidArgument);
    CHECK(mux.snapshot(id)->readPending);
    received.clear();
    checkPacket(mux.takeReceived(id, &received), AdbCommand::Okay, id, 90);
    CHECK(received == std::vector<std::uint8_t>({'x', 0, 'y'}));
    CHECK(!mux.snapshot(id)->readPending && mux.snapshot(id)->bufferedBytes == 0);
    CHECK(mux.snapshot(id)->writePending);

    const auto ack = mux.receive(peer(AdbCommand::Okay, 90, id));
    CHECK(ack.event == AdbChannelEvent::WriteAcknowledged && !ack.outbound);
    CHECK(!mux.snapshot(id)->writePending);
    const auto duplicate = mux.receive(peer(AdbCommand::Okay, 90, id));
    CHECK(duplicate.error == AdbChannelError::None && duplicate.event == AdbChannelEvent::None);
    CHECK(!duplicate.outbound);
    CHECK(mux.write(id, data.data(), data.size()).error == AdbChannelError::None);

    CHECK(mux.receive(peer(AdbCommand::Write, 90, id)).event == AdbChannelEvent::Readable);
    CHECK(mux.snapshot(id)->readPending && mux.snapshot(id)->bufferedBytes == 0);
    received.clear();
    checkPacket(mux.takeReceived(id, &received), AdbCommand::Okay, id, 90);
    CHECK(received.empty() && !mux.snapshot(id)->readPending);
}

void testMultiplexingLimitsAndStop() {
    AdbChannelMux mux;
    activate(mux, 16);
    std::array<std::uint32_t, librebug::kAdbChannelLimit> ids{};
    const std::vector<std::uint8_t> bytes(16, 0x7f);
    for (std::size_t i = 0; i < ids.size(); ++i) {
        const auto remote = static_cast<std::uint32_t>(100 + i);
        ids[i] = openChannel(mux, remote);
        CHECK(mux.write(ids[i], bytes.data(), bytes.size()).error == AdbChannelError::None);
        const auto received = mux.receive(peer(AdbCommand::Write, remote, ids[i], bytes));
        CHECK(received.event == AdbChannelEvent::Readable && !received.outbound);
    }
    CHECK(mux.open("sync:").error == AdbChannelError::ChannelLimit);
    std::size_t buffered = 0;
    for (const auto id : ids) { buffered += mux.snapshot(id)->bufferedBytes; }
    CHECK(buffered == ids.size() * mux.payloadLimit());
    CHECK(mux.receive(peer(AdbCommand::Okay, 103, ids[3])).event == AdbChannelEvent::WriteAcknowledged);
    CHECK(mux.snapshot(ids[2])->writePending && !mux.snapshot(ids[3])->writePending);
    std::vector<std::uint8_t> received;
    checkPacket(mux.takeReceived(ids[5], &received), AdbCommand::Okay, ids[5], 105);
    CHECK(mux.snapshot(ids[4])->readPending && !mux.snapshot(ids[5])->readPending);
    mux.stop();
    mux.stop();
    CHECK(!mux.ready());
    CHECK(mux.open("sync:").error == AdbChannelError::NotReady);
    CHECK(mux.receive(peer(AdbCommand::Okay, 100, ids[0])).error == AdbChannelError::NotReady);
    for (const auto id : ids) {
        const auto state = mux.snapshot(id);
        CHECK(state->state == AdbChannelState::Closed && state->closeReason == AdbChannelCloseReason::Aborted);
        CHECK(!state->readPending && !state->writePending && state->bufferedBytes == 0);
        CHECK(mux.release(id) == AdbChannelError::None);
        CHECK(!mux.snapshot(id));
    }
}

void testNegotiatedPayloadBounds() {
    AdbChannelMux mux;
    activate(mux, 6);
    CHECK(mux.open("toolong").error == AdbChannelError::PayloadTooLarge);
    const auto id = openChannel(mux, 7);
    const std::array<std::uint8_t, 7> bytes{};
    CHECK(mux.write(id, bytes.data(), bytes.size()).error == AdbChannelError::PayloadTooLarge);
    checkPacket(mux.write(id, bytes.data(), 6), AdbCommand::Write, id, 7,
                  std::vector<std::uint8_t>(6, 0));
    CHECK(mux.receive(peer(AdbCommand::Write, 7, id, std::vector<std::uint8_t>(7, 0))).error ==
          AdbChannelError::ProtocolViolation);
    CHECK(!mux.ready());
}

void testMismatchedAndStaleIds() {
    AdbChannelMux mux;
    activate(mux);
    const auto first = openChannel(mux, 80);
    const auto second = openChannel(mux, 81);
    const std::uint8_t byte = 1;
    CHECK(mux.write(first, &byte, 1).error == AdbChannelError::None);
    for (const auto command : {AdbCommand::Okay, AdbCommand::Write, AdbCommand::Close}) {
        const auto ignored = mux.receive(peer(command, 81, first));
        CHECK(ignored.error == AdbChannelError::None && ignored.event == AdbChannelEvent::None);
        CHECK(!ignored.outbound);
        CHECK(mux.snapshot(first)->state == AdbChannelState::Open && mux.snapshot(first)->writePending);
        CHECK(mux.snapshot(second)->state == AdbChannelState::Open && !mux.snapshot(second)->writePending);
        CHECK(!mux.snapshot(first)->readPending && !mux.snapshot(second)->readPending);
    }
    checkPacket(mux.receive(peer(AdbCommand::Okay, 99, 999)), AdbCommand::Close, 999, 99);
    CHECK(!mux.receive(peer(AdbCommand::Write, 99, 999, {1})).outbound);
    CHECK(!mux.receive(peer(AdbCommand::Close, 99, 999)).outbound);
    checkPacket(mux.receive(peer(AdbCommand::Open, 99, 0, {'t', 'c', 'p', ':', '7', 0})),
                  AdbCommand::Close, 0, 99);
    CHECK(mux.snapshot(first)->writePending && mux.ready());
}

void testRemoteCloseKeepsFinalData() {
    AdbChannelMux mux;
    activate(mux);
    const auto id = openChannel(mux, 90);
    CHECK(mux.receive(peer(AdbCommand::Write, 90, id, {'e', 'n', 'd'})).event == AdbChannelEvent::Readable);
    const auto closed = mux.receive(peer(AdbCommand::Close, 90, id));
    checkPacket(closed, AdbCommand::Close, id, 90);
    CHECK(closed.event == AdbChannelEvent::Closed);
    CHECK(mux.snapshot(id)->closeReason == AdbChannelCloseReason::PeerClosed);
    CHECK(mux.snapshot(id)->state == AdbChannelState::Closed && mux.snapshot(id)->readPending);
    std::vector<std::uint8_t> received;
    const auto drained = mux.takeReceived(id, &received);
    CHECK(drained.error == AdbChannelError::None && !drained.outbound);
    CHECK(received == std::vector<std::uint8_t>({'e', 'n', 'd'}));
    CHECK(!mux.receive(peer(AdbCommand::Close, 90, id)).outbound);
    CHECK(!mux.receive(peer(AdbCommand::Write, 90, id, {1})).outbound);
    CHECK(!mux.close(id).outbound);
    CHECK(mux.release(id) == AdbChannelError::None);
    checkPacket(mux.receive(peer(AdbCommand::Okay, 90, id)), AdbCommand::Close, id, 90);
    const auto next = openChannel(mux, 90);
    CHECK(next > id);
    CHECK(mux.receive(peer(AdbCommand::Close, 90, id)).event == AdbChannelEvent::None);
    CHECK(mux.snapshot(next)->state == AdbChannelState::Open);
    const auto legacyClose = mux.receive(peer(AdbCommand::Close, 0, next));
    // Old adbd used a zero sender ID even after a successful OPEN, on this transport only.
    CHECK(legacyClose.event == AdbChannelEvent::Closed);
    checkPacket(legacyClose, AdbCommand::Close, next, 90);
}

void testLocalCloseAndOpeningRaces() {
    AdbChannelMux mux;
    activate(mux);
    const auto id = openChannel(mux, 90);
    checkPacket(mux.close(id), AdbCommand::Close, id, 90);
    CHECK(mux.snapshot(id)->state == AdbChannelState::Closing);
    CHECK(!mux.close(id).outbound);
    CHECK(!mux.receive(peer(AdbCommand::Okay, 90, id)).outbound);
    CHECK(!mux.receive(peer(AdbCommand::Write, 90, id, {'x'})).outbound);
    CHECK(mux.write(id, nullptr, 0).error == AdbChannelError::InvalidState);
    const auto closed = mux.receive(peer(AdbCommand::Close, 90, id));
    CHECK(closed.event == AdbChannelEvent::Closed && !closed.outbound);
    CHECK(mux.snapshot(id)->closeReason == AdbChannelCloseReason::LocalClosed);
    CHECK(mux.release(id) == AdbChannelError::None);

    const auto pending = mux.open("sync:").localId;
    CHECK(mux.write(pending, nullptr, 0).error == AdbChannelError::InvalidState);
    CHECK(!mux.close(pending).outbound);
    CHECK(mux.snapshot(pending)->state == AdbChannelState::Closing);
    CHECK(mux.release(pending) == AdbChannelError::InvalidState);
    checkPacket(mux.receive(peer(AdbCommand::Okay, 91, pending)), AdbCommand::Close, pending, 91);
    CHECK(mux.snapshot(pending)->state == AdbChannelState::Closing);
    CHECK(!mux.receive(peer(AdbCommand::Okay, 91, pending)).outbound);
    CHECK(mux.receive(peer(AdbCommand::Close, 91, pending)).event == AdbChannelEvent::Closed);
    CHECK(mux.snapshot(pending)->closeReason == AdbChannelCloseReason::LocalClosed);

    const auto rejected = mux.open("sync:").localId;
    const auto rejection = mux.receive(peer(AdbCommand::Close, 0, rejected));
    CHECK(rejection.event == AdbChannelEvent::Rejected && !rejection.outbound);
    CHECK(mux.snapshot(rejected)->closeReason == AdbChannelCloseReason::OpenRejected);
    const auto cancelled = mux.open("sync:").localId;
    CHECK(!mux.close(cancelled).outbound);
    const auto cancelledRejection = mux.receive(peer(AdbCommand::Close, 0, cancelled));
    CHECK(cancelledRejection.event == AdbChannelEvent::Closed && !cancelledRejection.outbound);
    CHECK(mux.snapshot(cancelled)->closeReason == AdbChannelCloseReason::LocalClosed);

    const auto closedBeforeAck = mux.open("sync:").localId;
    const auto earlyClose = mux.receive(peer(AdbCommand::Close, 92, closedBeforeAck));
    checkPacket(earlyClose, AdbCommand::Close, closedBeforeAck, 92);
    CHECK(earlyClose.event == AdbChannelEvent::Rejected);
    CHECK(mux.snapshot(closedBeforeAck)->closeReason == AdbChannelCloseReason::OpenRejected);
}

void testClosingDrainAndPermanentStop() {
    AdbChannelMux mux;
    activate(mux);
    const auto id = openChannel(mux, 90);
    CHECK(mux.receive(peer(AdbCommand::Write, 90, id, {'x'})).event == AdbChannelEvent::Readable);
    checkPacket(mux.close(id), AdbCommand::Close, id, 90);
    std::vector<std::uint8_t> received;
    const auto drained = mux.takeReceived(id, &received);
    CHECK(drained.error == AdbChannelError::None && !drained.outbound);
    CHECK(received == std::vector<std::uint8_t>({'x'}));
    CHECK(mux.snapshot(id)->state == AdbChannelState::Closing);
    const auto opening = mux.open("sync:").localId;
    CHECK(!mux.close(opening).outbound);
    mux.stop();
    CHECK(mux.snapshot(id)->closeReason == AdbChannelCloseReason::Aborted);
    CHECK(mux.snapshot(opening)->closeReason == AdbChannelCloseReason::Aborted);

    UnusedIdentity identity;
    AdbHandshake handshake(identity);
    std::vector<AdbPacket> outbound;
    CHECK(handshake.start(&outbound) == AdbHandshakeError::None);
    CHECK(handshake.receive(peer(AdbCommand::Connect, librebug::kAdbProtocolVersion, 4096,
                                 {'d', 'e', 'v', 'i', 'c', 'e', ':', ':'}), &outbound) == AdbHandshakeError::None);
    CHECK(mux.activate(handshake) == AdbChannelError::InvalidState);
    AdbChannelMux stoppedBeforeActivation;
    stoppedBeforeActivation.stop();
    CHECK(stoppedBeforeActivation.activate(handshake) == AdbChannelError::InvalidState);
}

void testClosedSlotsNeedReleaseAndNeverReuseIds() {
    AdbChannelMux mux;
    activate(mux);
    std::array<std::uint32_t, librebug::kAdbChannelLimit> ids{};
    for (auto& id : ids) {
        id = mux.open("sync:").localId;
        CHECK(mux.receive(peer(AdbCommand::Close, 0, id)).event == AdbChannelEvent::Rejected);
    }
    CHECK(mux.open("sync:").error == AdbChannelError::ChannelLimit);
    for (const auto id : ids) { CHECK(mux.release(id) == AdbChannelError::None); }
    auto previous = ids.back();
    for (int i = 0; i < 1000; ++i) {
        const auto id = mux.open("sync:").localId;
        CHECK(id > previous);
        CHECK(mux.receive(peer(AdbCommand::Close, 0, id)).event == AdbChannelEvent::Rejected);
        CHECK(mux.release(id) == AdbChannelError::None);
        previous = id;
    }
}

void expectProtocolFailure(AdbPacket packet) {
    AdbChannelMux mux;
    activate(mux);
    const auto id = openChannel(mux, 90);
    CHECK(mux.receive(peer(AdbCommand::Write, 90, id, {1})).event == AdbChannelEvent::Readable);
    CHECK(mux.receive(std::move(packet)).error == AdbChannelError::ProtocolViolation);
    CHECK(!mux.ready());
    const auto state = mux.snapshot(id);
    CHECK(state->state == AdbChannelState::Closed);
    CHECK(state->closeReason == AdbChannelCloseReason::ProtocolFailure);
    CHECK(!state->readPending && state->bufferedBytes == 0);
}

void testMalformedAndOutOfOrderPackets() {
    auto mismatch = peer(AdbCommand::Okay, 90, 1);
    mismatch.header.dataLength = 1;
    expectProtocolFailure(std::move(mismatch));
    expectProtocolFailure(peer(AdbCommand::Okay, 0, 1));
    expectProtocolFailure(peer(AdbCommand::Okay, 90, 0));
    expectProtocolFailure(peer(AdbCommand::Close, 90, 0));
    expectProtocolFailure(peer(AdbCommand::Write, 0, 1));
    expectProtocolFailure(peer(AdbCommand::Write, 90, 0));
    expectProtocolFailure(peer(AdbCommand::Okay, 90, 1, {1, 0, 0, 0}));
    expectProtocolFailure(peer(AdbCommand::Close, 90, 1, {1}));
    expectProtocolFailure(peer(AdbCommand::Open, 0, 0));
    expectProtocolFailure(peer(AdbCommand::Auth, 1, 0));
    expectProtocolFailure(peer(AdbCommand::Connect, 1, 1));
    expectProtocolFailure(peer(AdbCommand::StartTls, 1, 1));
    expectProtocolFailure(peer(static_cast<AdbCommand>(0), 1, 1));
    // A second WRTE cannot arrive before the consumer grants the first ACK.
    expectProtocolFailure(peer(AdbCommand::Write, 90, 1, {2}));

    AdbChannelMux early;
    activate(early);
    const auto pending = early.open("sync:").localId;
    CHECK(early.receive(peer(AdbCommand::Write, 7, pending, {1})).error == AdbChannelError::ProtocolViolation);
    CHECK(!early.ready());

    AdbChannelMux collision;
    activate(collision);
    const auto first = openChannel(collision, 90);
    const auto second = collision.open("sync:").localId;
    CHECK(collision.receive(peer(AdbCommand::Okay, 90, second)).error == AdbChannelError::ProtocolViolation);
    CHECK(collision.snapshot(first)->state == AdbChannelState::Closed);
    CHECK(collision.snapshot(second)->state == AdbChannelState::Closed);
}

class WireTransport final : public librebug::AdbByteTransport {
public:
    std::vector<std::uint8_t> wire;
    std::size_t offset = 0;
    librebug::AdbIoStatus read(std::uint8_t* destination, std::size_t size,
                              std::size_t* actual) noexcept override {
        *actual = 0;
        if (offset == wire.size()) { return librebug::AdbIoStatus::Eof; }
        // Exercise framing independently of USB transfer boundaries.
        while (*actual < size && *actual < 3 && offset < wire.size()) {
            destination[(*actual)++] = wire[offset++];
        }
        return librebug::AdbIoStatus::Ok;
    }
    librebug::AdbIoStatus write(const std::uint8_t*, std::size_t,
                               std::size_t* actual) noexcept override {
        *actual = 0;
        return librebug::AdbIoStatus::Error;
    }
};

void testWireFixturesAndMaximumPayload() {
    AdbChannelMux mux;
    activate(mux, librebug::kAdbMaxPayload);
    const auto opened = mux.open("sync:");
    std::vector<std::uint8_t> wire;
    CHECK(librebug::encodeAdbPacket(*opened.outbound, true, &wire) == librebug::AdbPacketError::None);
    const std::vector<std::uint8_t> expected{
        0x4f, 0x50, 0x45, 0x4e, 1, 0, 0, 0, 0, 0, 0, 0,
        6, 0, 0, 0, 0xf7, 1, 0, 0, 0xb0, 0xaf, 0xba, 0xb1,
        's', 'y', 'n', 'c', ':', 0,
    };
    CHECK(wire == expected);
    WireTransport transport;
    transport.wire = {
        0x4f, 0x4b, 0x41, 0x59, 90, 0, 0, 0, 1, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 0, 0xb0, 0xb4, 0xbe, 0xa6,
    };
    AdbPacket decoded;
    CHECK(librebug::readAdbPacket(transport, false, mux.payloadLimit(), &decoded) == librebug::AdbStreamError::None);
    CHECK(mux.receive(std::move(decoded)).event == AdbChannelEvent::Opened);
    const std::vector<std::uint8_t> maximum(librebug::kAdbMaxPayload, 0x5a);
    const auto written = mux.write(opened.localId, maximum.data(), maximum.size());
    CHECK(written.error == AdbChannelError::None);
    CHECK(written.outbound->payload == maximum);
    CHECK(mux.receive(peer(AdbCommand::Write, 90, opened.localId, maximum)).event == AdbChannelEvent::Readable);
    CHECK(mux.snapshot(opened.localId)->bufferedBytes == maximum.size());
    mux.stop();
    CHECK(mux.snapshot(opened.localId)->bufferedBytes == 0);
}

}

int main() {
    testReadyGateAndArguments();
    testWriteWindowAndReadBackpressure();
    testMultiplexingLimitsAndStop();
    testNegotiatedPayloadBounds();
    testMismatchedAndStaleIds();
    testRemoteCloseKeepsFinalData();
    testLocalCloseAndOpeningRaces();
    testClosingDrainAndPermanentStop();
    testClosedSlotsNeedReleaseAndNeverReuseIds();
    testMalformedAndOutOfOrderPackets();
    testWireFixturesAndMaximumPayload();
    std::cout << "ADB channel tests passed: OPEN/OKAY/WRTE/CLSE, bounded multiplexing, backpressure and close races\n";
}
