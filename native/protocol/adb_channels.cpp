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

#include <algorithm>
#include <limits>
#include <utility>

namespace librebug {
namespace {

AdbChannelResult failure(AdbChannelError error) {
    AdbChannelResult result;
    result.error = error;
    return result;
}

AdbChannelResult action(std::uint32_t id, AdbChannelEvent event = AdbChannelEvent::None) {
    AdbChannelResult result;
    result.localId = id;
    result.event = event;
    return result;
}

AdbPacket packet(AdbCommand command, std::uint32_t localId, std::uint32_t remoteId,
                  std::vector<std::uint8_t> payload = {}) {
    AdbPacket result;
    result.header.command = command;
    result.header.arg0 = localId;
    result.header.arg1 = remoteId;
    result.header.dataLength = static_cast<std::uint32_t>(payload.size());
    result.payload = std::move(payload);
    return result;
}

}

AdbChannelError AdbChannelMux::activate(const AdbHandshake& handshake) noexcept {
    if (activated_) { return AdbChannelError::InvalidState; }
    if (handshake.state() != AdbHandshakeState::Ready) { return AdbChannelError::NotReady; }
    payloadLimit_ = handshake.negotiatedPayloadLimit();
    if (payloadLimit_ == 0 || payloadLimit_ > kAdbMaxPayload) {
        return AdbChannelError::InvalidArgument;
    }
    activated_ = true;
    ready_ = true;
    return AdbChannelError::None;
}

AdbChannelMux::Channel* AdbChannelMux::find(std::uint32_t localId) noexcept {
    if (localId == 0) { return nullptr; }
    for (auto& channel : channels_) {
        if (channel.view.localId == localId) { return &channel; }
    }
    return nullptr;
}

const AdbChannelMux::Channel* AdbChannelMux::find(std::uint32_t localId) const noexcept {
    if (localId == 0) { return nullptr; }
    for (const auto& channel : channels_) {
        if (channel.view.localId == localId) { return &channel; }
    }
    return nullptr;
}

bool AdbChannelMux::remoteIdAvailable(std::uint32_t remoteId, std::uint32_t localId) const noexcept {
    return std::none_of(channels_.begin(), channels_.end(), [=](const Channel& channel) {
        return channel.view.localId != 0 && channel.view.localId != localId &&
            channel.view.state != AdbChannelState::Closed && channel.view.remoteId == remoteId;
    });
}

AdbChannelResult AdbChannelMux::open(std::string_view service) {
    if (!ready_) { return failure(AdbChannelError::NotReady); }
    if (service.empty() || service.find('\0') != std::string_view::npos) {
        return failure(AdbChannelError::InvalidArgument);
    }
    if (service.size() > kAdbServiceNameLimit || service.size() >= payloadLimit_) {
        return failure(AdbChannelError::PayloadTooLarge);
    }
    const auto slot = std::find_if(channels_.begin(), channels_.end(), [](const Channel& channel) {
        return channel.view.localId == 0;
    });
    if (slot == channels_.end()) { return failure(AdbChannelError::ChannelLimit); }
    if (nextId_ > std::numeric_limits<std::uint32_t>::max()) {
        return failure(AdbChannelError::IdExhausted);
    }
    const auto id = static_cast<std::uint32_t>(nextId_);
    std::vector<std::uint8_t> destination(service.begin(), service.end());
    destination.push_back(0);
    auto result = action(id);
    result.outbound = packet(AdbCommand::Open, id, 0, std::move(destination));
    slot->view.localId = id;
    ++nextId_;
    return result;
}

AdbChannelResult AdbChannelMux::write(std::uint32_t localId, const std::uint8_t* data, std::size_t size) {
    if (!ready_) { return failure(AdbChannelError::NotReady); }
    auto* channel = find(localId);
    if (channel == nullptr) { return failure(AdbChannelError::UnknownChannel); }
    if (channel->view.state != AdbChannelState::Open) { return failure(AdbChannelError::InvalidState); }
    if (data == nullptr || size == 0) { return failure(AdbChannelError::InvalidArgument); }
    if (size > payloadLimit_) { return failure(AdbChannelError::PayloadTooLarge); }
    if (channel->view.writePending) { return failure(AdbChannelError::WouldBlock); }
    auto result = action(localId);
    result.outbound = packet(AdbCommand::Write, localId, channel->view.remoteId,
                              std::vector<std::uint8_t>(data, data + size));
    channel->view.writePending = true;
    return result;
}

AdbChannelResult AdbChannelMux::receive(AdbPacket inbound) {
    if (!ready_) { return failure(AdbChannelError::NotReady); }
    if (inbound.header.dataLength != inbound.payload.size() || inbound.payload.size() > payloadLimit_) {
        return protocolFailure();
    }
    const auto command = inbound.header.command;
    const auto remote = inbound.header.arg0;
    const auto local = inbound.header.arg1;

    // No reverse services are exposed. Packet/ID rules match adb.cpp and sockets.cpp
    // in AOSP packages/modules/adb, tag android-16.0.0_r1; delayed ACK is not negotiated.
    if (command == AdbCommand::Open) {
        if (remote == 0) { return protocolFailure(); }
        auto result = action(0);
        result.outbound = packet(AdbCommand::Close, 0, remote);
        return result;
    }
    if (command != AdbCommand::Okay && command != AdbCommand::Write && command != AdbCommand::Close) {
        return protocolFailure();
    }
    if (local == 0 || (command != AdbCommand::Close && remote == 0) ||
        (command != AdbCommand::Write && !inbound.payload.empty())) {
        return protocolFailure();
    }

    auto* channel = find(local);
    if (channel == nullptr || channel->view.state == AdbChannelState::Closed) {
        auto result = action(local);
        // A late OPEN acknowledgement still owns a remote service that needs closing.
        if (command == AdbCommand::Okay) { result.outbound = packet(AdbCommand::Close, local, remote); }
        return result;
    }
    auto& view = channel->view;
    if (view.remoteId != 0 && remote != view.remoteId &&
        !(command == AdbCommand::Close && remote == 0)) {
        return action(local);
    }

    if (command == AdbCommand::Okay) {
        if (view.remoteId == 0) {
            if (!remoteIdAvailable(remote, local)) { return protocolFailure(); }
            view.remoteId = remote;
            view.openAccepted = true;
            if (view.state == AdbChannelState::Closing) {
                channel->closeSent = true;
                auto result = action(local);
                result.outbound = packet(AdbCommand::Close, local, remote);
                return result;
            }
            view.state = AdbChannelState::Open;
            return action(local, AdbChannelEvent::Opened);
        }
        if (view.state == AdbChannelState::Open && view.writePending) {
            view.writePending = false;
            return action(local, AdbChannelEvent::WriteAcknowledged);
        }
        return action(local);
    }

    if (command == AdbCommand::Write) {
        if (view.state == AdbChannelState::Closing) { return action(local); }
        if (view.state != AdbChannelState::Open || view.readPending) { return protocolFailure(); }
        channel->received = std::move(inbound.payload);
        view.readPending = true;
        view.bufferedBytes = channel->received.size();
        return action(local, AdbChannelEvent::Readable);
    }

    const bool rejected = view.state == AdbChannelState::Opening;
    const bool localClose = view.state == AdbChannelState::Closing;
    auto result = action(local, rejected ? AdbChannelEvent::Rejected : AdbChannelEvent::Closed);
    const auto peerId = view.remoteId == 0 ? remote : view.remoteId;
    if (!channel->closeSent && peerId != 0) { result.outbound = packet(AdbCommand::Close, local, peerId); }
    view.remoteId = remote == 0 ? view.remoteId : remote;
    view.state = AdbChannelState::Closed;
    view.closeReason = rejected ? AdbChannelCloseReason::OpenRejected :
        (localClose ? AdbChannelCloseReason::LocalClosed : AdbChannelCloseReason::PeerClosed);
    view.writePending = false;
    return result;
}

AdbChannelResult AdbChannelMux::takeReceived(std::uint32_t localId, std::vector<std::uint8_t>* data) {
    auto* channel = find(localId);
    if (channel == nullptr) { return failure(AdbChannelError::UnknownChannel); }
    if (data == nullptr || !data->empty()) { return failure(AdbChannelError::InvalidArgument); }
    if (!channel->view.readPending) { return failure(AdbChannelError::WouldBlock); }
    auto result = action(localId);
    if (channel->view.state == AdbChannelState::Open) {
        result.outbound = packet(AdbCommand::Okay, localId, channel->view.remoteId);
    }
    *data = std::move(channel->received);
    channel->view.readPending = false;
    channel->view.bufferedBytes = 0;
    return result;
}

AdbChannelResult AdbChannelMux::close(std::uint32_t localId) {
    if (!ready_) { return failure(AdbChannelError::NotReady); }
    auto* channel = find(localId);
    if (channel == nullptr) { return failure(AdbChannelError::UnknownChannel); }
    auto result = action(localId);
    if (channel->view.state == AdbChannelState::Closed || channel->view.state == AdbChannelState::Closing) {
        return result;
    }
    if (channel->view.remoteId != 0) {
        result.outbound = packet(AdbCommand::Close, localId, channel->view.remoteId);
        channel->closeSent = true;
    }
    // Cancellation during OPEN waits for the peer ID instead of sending CLSE(id, 0).
    channel->view.state = AdbChannelState::Closing;
    channel->view.writePending = false;
    return result;
}

AdbChannelError AdbChannelMux::release(std::uint32_t localId) noexcept {
    auto* channel = find(localId);
    if (channel == nullptr) { return AdbChannelError::UnknownChannel; }
    if (channel->view.state != AdbChannelState::Closed) { return AdbChannelError::InvalidState; }
    *channel = Channel{};
    return AdbChannelError::None;
}

std::optional<AdbChannelSnapshot> AdbChannelMux::snapshot(std::uint32_t localId) const noexcept {
    const auto* channel = find(localId);
    if (channel == nullptr) { return std::nullopt; }
    return channel->view;
}

void AdbChannelMux::closeAll(AdbChannelCloseReason reason) noexcept {
    activated_ = true;
    ready_ = false;
    for (auto& channel : channels_) {
        if (channel.view.localId == 0) { continue; }
        if (channel.view.state != AdbChannelState::Closed) {
            channel.view.state = AdbChannelState::Closed;
            channel.view.closeReason = reason;
        }
        channel.view.writePending = false;
        channel.view.readPending = false;
        channel.view.bufferedBytes = 0;
        std::vector<std::uint8_t>().swap(channel.received);
    }
}

AdbChannelResult AdbChannelMux::protocolFailure() noexcept {
    closeAll(AdbChannelCloseReason::ProtocolFailure);
    return failure(AdbChannelError::ProtocolViolation);
}

void AdbChannelMux::stop() noexcept {
    closeAll(AdbChannelCloseReason::Aborted);
}

}
