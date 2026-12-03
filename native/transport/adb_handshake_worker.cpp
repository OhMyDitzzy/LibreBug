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

#include "transport/adb_handshake_worker.hpp"

#include <algorithm>
#include <utility>
#include <vector>

namespace librebug {
namespace {

class HandshakeDeadlineTransport final : public AdbByteTransport {
public:
    HandshakeDeadlineTransport(AdbByteTransport& transport,
                               std::chrono::steady_clock::time_point deadline) noexcept
        : transport_(transport), deadline_(deadline) {}

    AdbIoStatus read(std::uint8_t* destination, std::size_t requested,
                     std::size_t* actualLength) noexcept override {
        return transport_.read(destination, requested, actualLength);
    }

    AdbIoStatus write(const std::uint8_t* source, std::size_t requested,
                      std::size_t* actualLength) noexcept override {
        return transport_.write(source, requested, actualLength);
    }

    void cancel() noexcept override { transport_.cancel(); }

    void setDeadline(std::chrono::steady_clock::time_point deadline) noexcept override {
        transport_.setDeadline(std::min(deadline, deadline_));
    }

    void extendDeadline(std::chrono::steady_clock::time_point deadline) noexcept {
        deadline_ = deadline;
    }

private:
    AdbByteTransport& transport_;
    std::chrono::steady_clock::time_point deadline_;
};

}

AdbHandshakeWorker::AdbHandshakeWorker(AdbByteTransport& transport,
                                       std::unique_ptr<AdbHostIdentity> identity,
                                       std::chrono::milliseconds timeout,
                                       std::chrono::milliseconds authorizationTimeout, bool runChannels) noexcept
    : transport_(transport), identity_(std::move(identity)), timeout_(timeout),
      authorizationTimeout_(authorizationTimeout), runChannels_(runChannels) {}

AdbHandshakeWorker::~AdbHandshakeWorker() {
    cancel();
    join();
}

bool AdbHandshakeWorker::start() noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (started_ || cancelRequested_ || identity_ == nullptr || timeout_.count() <= 0 ||
        authorizationTimeout_.count() <= 0) { return false; }
    started_ = true;
    snapshot_.status = AdbHandshakeWorkerStatus::Running;
    try {
        thread_ = std::thread([this] { run(); });
        return true;
    } catch (...) {
        snapshot_.status = AdbHandshakeWorkerStatus::Failed;
        snapshot_.streamError = AdbStreamError::AllocationFailure;
        return false;
    }
}

void AdbHandshakeWorker::cancel() noexcept {
    bool shouldCancel = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        cancelRequested_ = true;
        shouldCancel = snapshot_.status == AdbHandshakeWorkerStatus::Running ||
            snapshot_.status == AdbHandshakeWorkerStatus::AwaitingAuthorization ||
            (runChannels_ && snapshot_.status == AdbHandshakeWorkerStatus::Ready);
        if (channels_) { channels_->cancel(); }
    }
    if (shouldCancel) { transport_.cancel(); }
}

void AdbHandshakeWorker::join() noexcept {
    if (thread_.joinable() && thread_.get_id() != std::this_thread::get_id()) {
        try { thread_.join(); } catch (...) {}
    }
    AdbChannelWorker* channels = nullptr;
    { std::lock_guard<std::mutex> lock(mutex_); channels = channels_.get(); }
    if (channels != nullptr) { channels->join(); }
}

AdbHandshakeWorkerSnapshot AdbHandshakeWorker::snapshot() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    auto result = snapshot_;
    if (channels_) {
        const auto state = channels_->snapshot();
        if (state.state == AdbChannelWorkerState::Failed || state.state == AdbChannelWorkerState::Cancelled) {
            result.status = state.state == AdbChannelWorkerState::Failed
                ? AdbHandshakeWorkerStatus::Failed : AdbHandshakeWorkerStatus::Cancelled;
            result.streamError = state.streamError;
        }
    }
    return result;
}

AdbChannelSubmission AdbHandshakeWorker::submitChannel(AdbChannelCommand command) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (channels_) { return channels_->submit(std::move(command)); }
    AdbChannelSubmission result;
    result.error = AdbChannelError::NotReady;
    return result;
}
std::optional<AdbChannelCompletion> AdbHandshakeWorker::takeChannelCompletion() noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return channels_ ? channels_->takeCompletion() : std::nullopt;
}
std::optional<AdbChannelSnapshot> AdbHandshakeWorker::channelSnapshot(std::uint32_t id) const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return channels_ ? channels_->channelSnapshot(id) : std::nullopt;
}

void AdbHandshakeWorker::setHandshakeState(AdbHandshakeState state) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    snapshot_.handshakeState = state;
}

void AdbHandshakeWorker::setHandshakeFailure(AdbHandshakeError error) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    snapshot_.handshakeError = error;
    snapshot_.status = AdbHandshakeWorkerStatus::Failed;
}

void AdbHandshakeWorker::setStreamFailure(AdbStreamError error) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    snapshot_.streamError = error;
    if (error == AdbStreamError::Cancelled) {
        snapshot_.status = AdbHandshakeWorkerStatus::Cancelled;
    } else {
        snapshot_.status = AdbHandshakeWorkerStatus::Failed;
    }
}

void AdbHandshakeWorker::run() noexcept {
    try {
        AdbHandshake handshake(*identity_);
        std::vector<AdbPacket> outbound;
        auto error = handshake.start(&outbound);
        if (error != AdbHandshakeError::None) {
            setHandshakeFailure(error);
            return;
        }
        setHandshakeState(handshake.state());

        const auto deadline = std::chrono::steady_clock::now() + timeout_;
        HandshakeDeadlineTransport boundedTransport(transport_, deadline);
        const auto sendOutbound = [&]() -> AdbStreamError {
            for (const auto& packet : outbound) {
                const auto result = writeAdbPacket(boundedTransport, packet,
                                                  handshake.checksumEnabled(), timeout_);
                if (result != AdbStreamError::None) { return result; }
                if (packet.header.command == AdbCommand::Auth &&
                    packet.header.arg0 == static_cast<std::uint32_t>(AdbAuthType::PublicKey)) {
                    boundedTransport.extendDeadline(std::chrono::steady_clock::now() +
                                                    authorizationTimeout_);
                    std::lock_guard<std::mutex> lock(mutex_);
                    snapshot_.status = AdbHandshakeWorkerStatus::AwaitingAuthorization;
                }
            }
            return AdbStreamError::None;
        };

        auto streamError = sendOutbound();
        if (streamError != AdbStreamError::None) {
            setStreamFailure(streamError);
            return;
        }

        while (handshake.state() != AdbHandshakeState::Ready) {
            AdbPacket inbound;
            std::chrono::milliseconds packetTimeout = timeout_;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (snapshot_.status == AdbHandshakeWorkerStatus::AwaitingAuthorization) {
                    packetTimeout = authorizationTimeout_;
                }
            }
            streamError = readAdbPacket(boundedTransport, handshake.checksumEnabled(),
                                        kAdbPreConnectPayloadLimit, &inbound, packetTimeout,
                                        handshake.checksumMayBeOmitted());
            if (streamError != AdbStreamError::None) {
                setStreamFailure(streamError);
                return;
            }

            outbound.clear();
            error = handshake.receive(inbound, &outbound);
            setHandshakeState(handshake.state());
            if (error != AdbHandshakeError::None) {
                setHandshakeFailure(error);
                return;
            }

            streamError = sendOutbound();
            if (streamError != AdbStreamError::None) {
                setStreamFailure(streamError);
                return;
            }
        }

        std::unique_ptr<AdbChannelWorker> channels;
        if (runChannels_) {
            channels = std::make_unique<AdbChannelWorker>(transport_, timeout_);
            if (!channels->start(handshake)) {
                const auto error = channels->snapshot().streamError;
                setStreamFailure(error == AdbStreamError::None ? AdbStreamError::InvalidArgument : error);
                return;
            }
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (cancelRequested_) {
            if (channels) { channels->cancel(); }
            snapshot_.status = AdbHandshakeWorkerStatus::Cancelled;
            snapshot_.streamError = AdbStreamError::Cancelled;
            return;
        }
        channels_ = std::move(channels);
        snapshot_.negotiatedVersion = handshake.negotiatedVersion();
        snapshot_.negotiatedPayloadLimit = handshake.negotiatedPayloadLimit();
        snapshot_.peerSupportsShellV2 = handshake.peerSupportsShellV2();
        snapshot_.handshakeState = AdbHandshakeState::Ready;
        snapshot_.status = AdbHandshakeWorkerStatus::Ready;
    } catch (...) {
        std::lock_guard<std::mutex> lock(mutex_);
        snapshot_.status = AdbHandshakeWorkerStatus::Failed;
        snapshot_.streamError = AdbStreamError::AllocationFailure;
    }
}

}
