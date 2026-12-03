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

#include "protocol/adb_channels.hpp"
#include "protocol/adb_stream.hpp"

#include <array>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

namespace librebug {

constexpr std::size_t kAdbChannelRequestLimit = 16;
constexpr std::size_t kAdbChannelQueueBytes = kAdbMaxPayload;

enum class AdbChannelCommandType { Open, Write, Read, Close, Release };
struct AdbChannelCommand {
    AdbChannelCommandType type = AdbChannelCommandType::Open;
    std::uint32_t localId = 0;
    std::string service;
    std::vector<std::uint8_t> data;
};
struct AdbChannelSubmission {
    AdbChannelError error = AdbChannelError::None;
    std::uint64_t requestId = 0;
};
// Completion confirms the command's local/transport result. A write still needs
// the peer ACK (snapshot.writePending), and close still needs snapshot.Closed.
struct AdbChannelCompletion {
    std::uint64_t requestId = 0;
    std::uint32_t localId = 0;
    AdbChannelError error = AdbChannelError::None;
    AdbStreamError streamError = AdbStreamError::None;
    std::vector<std::uint8_t> data;
};
enum class AdbChannelWorkerState { Idle, Running, Failed, Cancelled };
struct AdbChannelWorkerSnapshot {
    AdbChannelWorkerState state = AdbChannelWorkerState::Idle;
    AdbStreamError streamError = AdbStreamError::None;
    AdbChannelError channelError = AdbChannelError::None;
};

// The owner thread alone touches the mux and writes frames. A separate reader
// publishes at most one pending frame, so a waiting read cannot block commands.
// All public queue/snapshot operations are nonblocking with respect to USB I/O.
class AdbChannelWorker final {
public:
    explicit AdbChannelWorker(AdbByteTransport& transport,
        std::chrono::milliseconds timeout = std::chrono::seconds(30)) noexcept;
    ~AdbChannelWorker();
    AdbChannelWorker(const AdbChannelWorker&) = delete;
    AdbChannelWorker& operator=(const AdbChannelWorker&) = delete;
    bool start(const AdbHandshake& handshake) noexcept;
    // Read drains one already-pending packet; otherwise it completes WouldBlock.
    // A request slot and its byte credit stay reserved until takeCompletion().
    AdbChannelSubmission submit(AdbChannelCommand command) noexcept;
    std::optional<AdbChannelCompletion> takeCompletion() noexcept;
    std::optional<AdbChannelSnapshot> channelSnapshot(std::uint32_t id) const noexcept;
    AdbChannelWorkerSnapshot snapshot() const noexcept;
    void cancel() noexcept;
    void join() noexcept;

private:
    using Clock = std::chrono::steady_clock;
    enum class RequestState { Free, Queued, Running, Completed };
    struct Request {
        RequestState state = RequestState::Free;
        std::uint64_t id = 0;
        std::size_t charge = 0;
        Clock::time_point deadline{};
        AdbChannelCommand command;
        AdbChannelCompletion completion;
    };
    struct Channel {
        std::optional<AdbChannelSnapshot> view;
        Clock::time_point opening = Clock::time_point::max();
        Clock::time_point writing = Clock::time_point::max();
        Clock::time_point closing = Clock::time_point::max();
    };
    void run() noexcept;
    void readFrames() noexcept;
    void failLocked(AdbStreamError error, AdbChannelError channelError = AdbChannelError::None) noexcept;
    Clock::time_point deadlineLocked() const noexcept;
    void refreshLocked(std::uint32_t newId = 0) noexcept;
    void updateLocked(Channel& channel, std::optional<AdbChannelSnapshot> view) noexcept;
    AdbChannelResult execute(AdbChannelCommand& command, AdbChannelCompletion& completion);

    AdbByteTransport& transport_;
    std::chrono::milliseconds timeout_;
    AdbChannelMux mux_;
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    std::thread owner_;
    std::thread reader_;
    std::array<Request, kAdbChannelRequestLimit> requests_{};
    std::array<Channel, kAdbChannelLimit> channels_{};
    std::optional<AdbPacket> inbound_;
    AdbChannelWorkerSnapshot snapshot_;
    std::uint64_t nextRequest_ = 1;
    std::size_t reservedBytes_ = 0;
    std::uint32_t payloadLimit_ = 0;
    bool checksumEnabled_ = true;
    bool started_ = false;
    bool stopping_ = false;
};

}
