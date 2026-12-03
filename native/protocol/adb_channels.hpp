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

#include "protocol/adb_handshake.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

namespace librebug {

constexpr std::size_t kAdbChannelLimit = 8;
constexpr std::size_t kAdbServiceNameLimit = 4095;

enum class AdbChannelState { Opening, Open, Closing, Closed };
enum class AdbChannelCloseReason { None, PeerClosed, OpenRejected, LocalClosed, Aborted, ProtocolFailure };
enum class AdbChannelError {
    None,
    NotReady,
    InvalidArgument,
    InvalidState,
    UnknownChannel,
    ChannelLimit,
    IdExhausted,
    PayloadTooLarge,
    WouldBlock,
    ProtocolViolation,
};
enum class AdbChannelEvent { None, Opened, Readable, WriteAcknowledged, Closed, Rejected };

struct AdbChannelSnapshot {
    std::uint32_t localId = 0;
    std::uint32_t remoteId = 0;
    AdbChannelState state = AdbChannelState::Opening;
    AdbChannelCloseReason closeReason = AdbChannelCloseReason::None;
    bool openAccepted = false;
    bool writePending = false;
    bool readPending = false;
    std::size_t bufferedBytes = 0;
};

struct AdbChannelResult {
    AdbChannelError error = AdbChannelError::None;
    AdbChannelEvent event = AdbChannelEvent::None;
    std::uint32_t localId = 0;
    std::optional<AdbPacket> outbound;
};

// Owned by one protocol worker, after framing/checksum validation. Each result
// holds at most one packet to send once, before processing another action.
// Any send/read failure, detach or deadline must call stop(); replaying an
// action after partial I/O is not safe. A stopped mux cannot be reactivated.
class AdbChannelMux final {
public:
    AdbChannelMux() = default;
    AdbChannelMux(const AdbChannelMux&) = delete;
    AdbChannelMux& operator=(const AdbChannelMux&) = delete;

    AdbChannelError activate(const AdbHandshake& handshake) noexcept;
    bool ready() const noexcept { return ready_; }
    std::uint32_t payloadLimit() const noexcept { return payloadLimit_; }

    AdbChannelResult open(std::string_view service);
    AdbChannelResult write(std::uint32_t localId, const std::uint8_t* data, std::size_t size);
    AdbChannelResult receive(AdbPacket packet);

    // Move one received packet into an empty consumer buffer, then grant one ACK.
    // Closed channels can still be drained, but no longer emit ACKs.
    AdbChannelResult takeReceived(std::uint32_t localId, std::vector<std::uint8_t>* data);
    AdbChannelResult close(std::uint32_t localId);
    AdbChannelError release(std::uint32_t localId) noexcept;
    std::optional<AdbChannelSnapshot> snapshot(std::uint32_t localId) const noexcept;
    void stop() noexcept;

private:
    struct Channel {
        AdbChannelSnapshot view;
        bool closeSent = false;
        std::vector<std::uint8_t> received;
    };

    Channel* find(std::uint32_t localId) noexcept;
    const Channel* find(std::uint32_t localId) const noexcept;
    bool remoteIdAvailable(std::uint32_t remoteId, std::uint32_t localId) const noexcept;
    AdbChannelResult protocolFailure() noexcept;
    void closeAll(AdbChannelCloseReason reason) noexcept;

    // One unacknowledged incoming packet per slot; no outgoing packet queue.
    // Closed slots remain owned until release(), including any unread final data.
    std::array<Channel, kAdbChannelLimit> channels_;
    std::uint64_t nextId_ = 1;
    std::uint32_t payloadLimit_ = 0;
    bool activated_ = false;
    bool ready_ = false;
};

}
