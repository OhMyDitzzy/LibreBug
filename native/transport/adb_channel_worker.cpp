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

#include "transport/adb_channel_worker.hpp"

#include <algorithm>
#include <limits>
#include <utility>

namespace librebug {

AdbChannelWorker::AdbChannelWorker(AdbByteTransport& transport, std::chrono::milliseconds timeout) noexcept
    : transport_(transport), timeout_(timeout) {}
AdbChannelWorker::~AdbChannelWorker() { cancel(); join(); }

bool AdbChannelWorker::start(const AdbHandshake& handshake) noexcept {
    std::unique_lock<std::mutex> lock(mutex_);
    if (started_ || stopping_) { return false; }
    if (timeout_.count() <= 0 || timeout_ > std::chrono::minutes(5) || !transport_.supportsConcurrentReadWrite() ||
        mux_.activate(handshake) != AdbChannelError::None) { return false; }
    payloadLimit_ = handshake.negotiatedPayloadLimit();
    checksumEnabled_ = handshake.checksumEnabled();
    started_ = true;
    snapshot_.state = AdbChannelWorkerState::Running;
    try {
        reader_ = std::thread([this] { readFrames(); });
        owner_ = std::thread([this] { run(); });
        return true;
    } catch (...) {
        failLocked(AdbStreamError::AllocationFailure);
        mux_.stop();
        lock.unlock();
        transport_.cancel();
        join();
        return false;
    }
}

AdbChannelSubmission AdbChannelWorker::submit(AdbChannelCommand command) noexcept {
    AdbChannelSubmission result;
    std::lock_guard<std::mutex> lock(mutex_);
    if (!started_ || stopping_) { result.error = AdbChannelError::NotReady; return result; }
    std::size_t charge = 0;
    switch (command.type) {
        case AdbChannelCommandType::Open:
            if (command.service.size() > kAdbServiceNameLimit) { result.error = AdbChannelError::PayloadTooLarge; return result; }
            break;
        case AdbChannelCommandType::Write: charge = command.data.size(); break;
        case AdbChannelCommandType::Read: charge = payloadLimit_; break;
        case AdbChannelCommandType::Close:
        case AdbChannelCommandType::Release: break;
        default: result.error = AdbChannelError::InvalidArgument; return result;
    }
    // Only fields used by the command may retain caller-provided storage.
    if ((command.type != AdbChannelCommandType::Write && !command.data.empty()) ||
        (command.type != AdbChannelCommandType::Open && !command.service.empty())) {
        result.error = AdbChannelError::InvalidArgument; return result;
    }
    if (charge > payloadLimit_) { result.error = AdbChannelError::PayloadTooLarge; return result; }
    if (charge > kAdbChannelQueueBytes - reservedBytes_) { result.error = AdbChannelError::WouldBlock; return result; }
    auto slot = std::find_if(requests_.begin(), requests_.end(), [](const Request& request) {
        return request.state == RequestState::Free;
    });
    if (slot == requests_.end()) { result.error = AdbChannelError::WouldBlock; return result; }
    if (nextRequest_ == std::numeric_limits<std::uint64_t>::max()) { result.error = AdbChannelError::IdExhausted; return result; }
    slot->id = nextRequest_++;
    slot->charge = charge;
    slot->deadline = Clock::now() + timeout_;
    slot->command = std::move(command);
    slot->state = RequestState::Queued;
    reservedBytes_ += charge;
    result.requestId = slot->id;
    changed_.notify_all();
    return result;
}

std::optional<AdbChannelCompletion> AdbChannelWorker::takeCompletion() noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    Request* first = nullptr;
    for (auto& request : requests_) {
        if (request.state == RequestState::Completed && (first == nullptr || request.id < first->id)) { first = &request; }
    }
    if (first == nullptr) { return std::nullopt; }
    auto result = std::move(first->completion);
    reservedBytes_ -= first->charge;
    *first = Request{};
    return result;
}
std::optional<AdbChannelSnapshot> AdbChannelWorker::channelSnapshot(std::uint32_t id) const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& channel : channels_) {
        if (channel.view && channel.view->localId == id) { return channel.view; }
    }
    return std::nullopt;
}
AdbChannelWorkerSnapshot AdbChannelWorker::snapshot() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return snapshot_;
}
void AdbChannelWorker::failLocked(AdbStreamError error, AdbChannelError channelError) noexcept {
    if (!stopping_) {
        snapshot_.state = AdbChannelWorkerState::Failed;
        snapshot_.streamError = error;
        snapshot_.channelError = channelError;
    }
    stopping_ = true;
    changed_.notify_all();
}
void AdbChannelWorker::cancel() noexcept {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!stopping_) {
            snapshot_.state = AdbChannelWorkerState::Cancelled;
            snapshot_.streamError = AdbStreamError::Cancelled;
        }
        stopping_ = true;
        changed_.notify_all();
    }
    transport_.cancel();
}
void AdbChannelWorker::join() noexcept {
    if (owner_.joinable()) { owner_.join(); }
    if (reader_.joinable()) { reader_.join(); }
}
void AdbChannelWorker::readFrames() noexcept {
    try {
        for (;;) {
            {
                std::unique_lock<std::mutex> lock(mutex_);
                changed_.wait(lock, [this] { return stopping_ || !inbound_; });
                if (stopping_) { return; }
            }
            AdbPacket packet;
            const auto error = readAdbPacket(transport_, checksumEnabled_, payloadLimit_, &packet, timeout_, false, true);
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (stopping_) { return; }
                if (error != AdbStreamError::None) { failLocked(error); }
                else { inbound_ = std::move(packet); changed_.notify_all(); }
            }
            if (error != AdbStreamError::None) { transport_.cancel(); return; }
        }
    } catch (...) {
        { std::lock_guard<std::mutex> lock(mutex_); failLocked(AdbStreamError::AllocationFailure); }
        transport_.cancel();
    }
}
AdbChannelWorker::Clock::time_point AdbChannelWorker::deadlineLocked() const noexcept {
    auto deadline = Clock::time_point::max();
    for (const auto& channel : channels_) {
        deadline = std::min({deadline, channel.opening, channel.writing, channel.closing});
    }
    for (const auto& request : requests_) {
        if (request.state == RequestState::Queued) { deadline = std::min(deadline, request.deadline); }
    }
    return deadline;
}
void AdbChannelWorker::updateLocked(Channel& channel, std::optional<AdbChannelSnapshot> view) noexcept {
    const auto now = Clock::now();
    if (view && view->state == AdbChannelState::Opening) {
        if (!channel.view || channel.view->state != AdbChannelState::Opening) { channel.opening = now + timeout_; }
    } else { channel.opening = Clock::time_point::max(); }
    if (view && view->state == AdbChannelState::Closing) {
        if (!channel.view || channel.view->state != AdbChannelState::Closing) { channel.closing = now + timeout_; }
    } else { channel.closing = Clock::time_point::max(); }
    if (view && view->writePending) {
        if (!channel.view || !channel.view->writePending) { channel.writing = now + timeout_; }
    } else { channel.writing = Clock::time_point::max(); }
    channel.view = view;
}
void AdbChannelWorker::refreshLocked(std::uint32_t newId) noexcept {
    bool known = newId == 0;
    for (auto& channel : channels_) {
        if (!channel.view) { continue; }
        const auto id = channel.view->localId;
        if (id == newId) { known = true; }
        updateLocked(channel, mux_.snapshot(id));
    }
    if (!known) {
        for (auto& channel : channels_) {
            if (!channel.view) { updateLocked(channel, mux_.snapshot(newId)); break; }
        }
    }
}
AdbChannelResult AdbChannelWorker::execute(AdbChannelCommand& command, AdbChannelCompletion& completion) {
    switch (command.type) {
        case AdbChannelCommandType::Open: return mux_.open(command.service);
        case AdbChannelCommandType::Write: return mux_.write(command.localId, command.data.data(), command.data.size());
        case AdbChannelCommandType::Read: return mux_.takeReceived(command.localId, &completion.data);
        case AdbChannelCommandType::Close: return mux_.close(command.localId);
        case AdbChannelCommandType::Release: {
            AdbChannelResult result;
            result.localId = command.localId;
            result.error = mux_.release(command.localId);
            return result;
        }
    }
    AdbChannelResult result;
    result.error = AdbChannelError::InvalidArgument;
    return result;
}
void AdbChannelWorker::run() noexcept {
    bool preferInbound = true;
    try {
        for (;;) {
            std::optional<AdbPacket> packet;
            Request* selected = nullptr;
            AdbChannelCommand command;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                const auto hasWork = [this] {
                    return stopping_ || inbound_ || std::any_of(requests_.begin(), requests_.end(), [](const Request& request) {
                        return request.state == RequestState::Queued;
                    });
                };
                const auto deadline = deadlineLocked();
                if (deadline == Clock::time_point::max()) { changed_.wait(lock, hasWork); }
                else { changed_.wait_until(lock, deadline, hasWork); }
                if (stopping_) { break; }
                if (Clock::now() >= deadlineLocked()) { failLocked(AdbStreamError::Timeout); break; }
                for (auto& request : requests_) {
                    if (request.state == RequestState::Queued && (selected == nullptr || request.id < selected->id)) { selected = &request; }
                }
                if (inbound_ && (preferInbound || selected == nullptr)) {
                    packet = std::move(inbound_);
                    inbound_.reset();
                    selected = nullptr;
                    preferInbound = false;
                    changed_.notify_all();
                } else if (selected != nullptr) {
                    command = std::move(selected->command);
                    selected->state = RequestState::Running;
                    preferInbound = true;
                } else { continue; }
            }
            AdbChannelCompletion completion;
            if (selected != nullptr) { completion.requestId = selected->id; completion.localId = command.localId; }
            auto result = packet ? mux_.receive(std::move(*packet)) : execute(command, completion);
            if (result.localId != 0) { completion.localId = result.localId; }
            completion.error = result.error;
            if (result.outbound) { completion.streamError = writeAdbPacket(transport_, *result.outbound, checksumEnabled_, timeout_); }
            {
                std::lock_guard<std::mutex> lock(mutex_);
                refreshLocked(result.localId);
                if (completion.streamError != AdbStreamError::None) { failLocked(completion.streamError); }
                if (result.error == AdbChannelError::ProtocolViolation) { failLocked(AdbStreamError::PacketError, result.error); }
                if (selected != nullptr) {
                    selected->completion = std::move(completion);
                    selected->state = RequestState::Completed;
                }
                changed_.notify_all();
            }
        }
    } catch (...) {
        std::lock_guard<std::mutex> lock(mutex_);
        failLocked(AdbStreamError::AllocationFailure);
    }
    transport_.cancel();
    mux_.stop();
    std::lock_guard<std::mutex> lock(mutex_);
    inbound_.reset();
    refreshLocked();
    for (auto& request : requests_) {
        if (request.state != RequestState::Queued && request.state != RequestState::Running) { continue; }
        request.completion.requestId = request.id;
        request.completion.localId = request.command.localId;
        request.completion.error = AdbChannelError::NotReady;
        request.completion.streamError = snapshot_.streamError;
        request.command = AdbChannelCommand{};
        request.state = RequestState::Completed;
    }
    changed_.notify_all();
}

}
