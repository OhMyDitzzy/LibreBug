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

#include "transport/adb_shell_operation.hpp"

#include <algorithm>
#include <optional>
#include <utility>

namespace librebug {

AdbShellOperation::AdbShellOperation(AdbHandshakeWorker& worker, std::string command,
                                     bool shellV2, std::chrono::milliseconds timeout,
                                     std::size_t outputLimit) noexcept
    : worker_(worker), command_(std::move(command)), shellV2_(shellV2), timeout_(timeout),
      outputLimit_(outputLimit) {
    snapshot_.shellV2 = shellV2_;
}

AdbShellOperation::~AdbShellOperation() { cancel(); join(); }

bool AdbShellOperation::start() noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (started_) { return false; }
    if (stopping_ || command_.empty() || timeout_.count() <= 0 ||
        timeout_ > std::chrono::minutes(30) || outputLimit_ == 0 || outputLimit_ > 1024 * 1024) {
        snapshot_.status = AdbShellOperationStatus::Failed;
        snapshot_.error = AdbShellOperationError::InvalidArgument;
        return false;
    }
    started_ = true;
    queued_ = true;
    snapshot_.status = AdbShellOperationStatus::Running;
    try {
        thread_ = std::thread([this] { run(); });
        return true;
    } catch (...) {
        queued_ = false;
        snapshot_.status = AdbShellOperationStatus::Failed;
        snapshot_.error = AdbShellOperationError::AllocationFailure;
        return false;
    }
}

bool AdbShellOperation::submit(std::string command) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!started_ || stopping_ || queued_ || snapshot_.status == AdbShellOperationStatus::Running) {
        return false;
    }
    command_ = std::move(command);
    snapshot_ = AdbShellOperationSnapshot{};
    snapshot_.shellV2 = shellV2_;
    snapshot_.status = AdbShellOperationStatus::Running;
    cancelRequested_ = false;
    queued_ = true;
    changed_.notify_all();
    return true;
}

void AdbShellOperation::cancel() noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (snapshot_.status == AdbShellOperationStatus::Running) { cancelRequested_ = true; }
    changed_.notify_all();
}

bool AdbShellOperation::cancelled() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return cancelRequested_;
}

void AdbShellOperation::join() noexcept {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
        changed_.notify_all();
    }
    if (thread_.joinable() && thread_.get_id() != std::this_thread::get_id()) {
        try { thread_.join(); } catch (...) {}
    }
}

AdbShellOperationSnapshot AdbShellOperation::snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return snapshot_;
}

bool AdbShellOperation::collectEvent(void* context, const AdbShellEvent& event) noexcept {
    auto* operation = static_cast<AdbShellOperation*>(context);
    return operation != nullptr && operation->appendEvent(event);
}

bool AdbShellOperation::appendEvent(const AdbShellEvent& event) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (event.type == AdbShellEventType::Exit) {
        snapshot_.exitCodeKnown = true;
        snapshot_.exitCode = event.exitCode;
        return true;
    }
    auto& output = event.type == AdbShellEventType::Stdout
        ? snapshot_.stdoutBytes : snapshot_.stderrBytes;
    const auto accepted = std::min(outputLimit_ - output.size(), event.size);
    try {
        if (accepted != 0) { output.insert(output.end(), event.data, event.data + accepted); }
    } catch (...) { return false; }
    // Keep draining after truncation so the target can deliver its final exit packet.
    if (accepted != event.size) { snapshot_.outputTruncated = true; }
    return true;
}

void AdbShellOperation::setFailure(AdbShellOperationError error, AdbChannelError channelError,
                                   AdbStreamError streamError,
                                   AdbShellDecoderError decoderError) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (snapshot_.error != AdbShellOperationError::None) { return; }
    snapshot_.error = error;
    snapshot_.channelError = channelError;
    snapshot_.streamError = streamError;
    snapshot_.decoderError = decoderError;
}

bool AdbShellOperation::exchange(AdbChannelCommand command, Clock::time_point deadline,
                                  AdbChannelCompletion* result, bool observeCancel) noexcept {
    const auto type = command.type;
    const auto submission = worker_.submitChannel(std::move(command));
    if (submission.error != AdbChannelError::None) {
        setFailure(AdbShellOperationError::ChannelFailure, submission.error);
        return false;
    }
    auto cancelDeadline = Clock::time_point::max();
    for (;;) {
        auto completion = worker_.takeChannelCompletion();
        if (completion) {
            if (completion->requestId != submission.requestId) {
                setFailure(AdbShellOperationError::ChannelFailure, AdbChannelError::InvalidState);
                worker_.cancel();
                return false;
            }
            *result = std::move(*completion);
            if (type == AdbChannelCommandType::Open) { localId_ = result->localId; }
            if (result->streamError != AdbStreamError::None) {
                setFailure(AdbShellOperationError::StreamFailure, result->error, result->streamError);
                return false;
            }
            const auto view = type == AdbChannelCommandType::Write
                ? worker_.channelSnapshot(localId_) : std::optional<AdbChannelSnapshot>{};
            const bool peerAlreadyClosed = type == AdbChannelCommandType::Write &&
                result->error == AdbChannelError::InvalidState && view &&
                view->state == AdbChannelState::Closed &&
                view->closeReason == AdbChannelCloseReason::PeerClosed;
            if (result->error != AdbChannelError::None && !peerAlreadyClosed &&
                !(type == AdbChannelCommandType::Read && result->error == AdbChannelError::WouldBlock)) {
                setFailure(AdbShellOperationError::ChannelFailure, result->error);
                return false;
            }
            return true;
        }
        const auto now = Clock::now();
        if (observeCancel && cancelled() && cancelDeadline == Clock::time_point::max()) {
            cancelDeadline = now + std::chrono::milliseconds(50);
        }
        if (now >= deadline || now >= cancelDeadline) {
            const bool cancel = now >= cancelDeadline;
            setFailure(cancel ? AdbShellOperationError::StreamFailure : AdbShellOperationError::Timeout,
                       AdbChannelError::None, cancel ? AdbStreamError::Cancelled : AdbStreamError::Timeout);
            // A blocked frame write cannot be abandoned or replayed on this connection.
            worker_.cancel();
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
}

AdbShellOperationStatus AdbShellOperation::execute(const std::string& command) noexcept {
    try {
        if (cancelled()) { return AdbShellOperationStatus::Cancelled; }
        std::string service;
        const auto serviceError = makeAdbShellService(shellV2_, command, &service);
        if (serviceError != AdbShellServiceError::None) {
            setFailure(serviceError == AdbShellServiceError::AllocationFailure
                ? AdbShellOperationError::AllocationFailure : AdbShellOperationError::InvalidArgument);
            return AdbShellOperationStatus::Failed;
        }
        const auto deadline = Clock::now() + timeout_;
        AdbChannelCommand open;
        open.type = AdbChannelCommandType::Open;
        open.service = std::move(service);
        AdbChannelCompletion completion;
        if (!exchange(std::move(open), deadline, &completion)) {
            return cancelled() ? AdbShellOperationStatus::Cancelled : AdbShellOperationStatus::Failed;
        }
        if (localId_ == 0) {
            setFailure(AdbShellOperationError::ChannelFailure, AdbChannelError::InvalidState);
            return AdbShellOperationStatus::Failed;
        }
        AdbShellV2Decoder decoder;
        bool stdinClosed = false;
        for (;;) {
            if (cancelled()) { return AdbShellOperationStatus::Cancelled; }
            if (Clock::now() >= deadline) {
                setFailure(AdbShellOperationError::Timeout, AdbChannelError::None, AdbStreamError::Timeout);
                return AdbShellOperationStatus::Failed;
            }
            const auto worker = worker_.snapshot();
            if (worker.status != AdbHandshakeWorkerStatus::Ready) {
                setFailure(AdbShellOperationError::StreamFailure, AdbChannelError::NotReady, worker.streamError);
                return AdbShellOperationStatus::Failed;
            }
            const auto view = worker_.channelSnapshot(localId_);
            if (!view) {
                setFailure(AdbShellOperationError::ChannelFailure, AdbChannelError::UnknownChannel);
                return AdbShellOperationStatus::Failed;
            }
            if (view->state == AdbChannelState::Closed &&
                view->closeReason != AdbChannelCloseReason::PeerClosed) {
                const auto failedWorker = worker_.snapshot();
                if (failedWorker.status != AdbHandshakeWorkerStatus::Ready) {
                    setFailure(AdbShellOperationError::StreamFailure, AdbChannelError::NotReady,
                               failedWorker.streamError);
                } else {
                    setFailure(AdbShellOperationError::ChannelFailure, AdbChannelError::InvalidState);
                }
                return AdbShellOperationStatus::Failed;
            }
            if (view->readPending) {
                AdbChannelCommand read;
                read.type = AdbChannelCommandType::Read;
                read.localId = localId_;
                if (!exchange(std::move(read), deadline, &completion)) {
                    return cancelled() ? AdbShellOperationStatus::Cancelled : AdbShellOperationStatus::Failed;
                }
                if (completion.error == AdbChannelError::WouldBlock) { continue; }
                if (shellV2_) {
                    const auto error = decoder.feed(completion.data.data(), completion.data.size(), collectEvent, this);
                    if (error != AdbShellDecoderError::None) {
                        setFailure(AdbShellOperationError::DecoderFailure, AdbChannelError::None,
                                   AdbStreamError::None, error);
                        return AdbShellOperationStatus::Failed;
                    }
                } else {
                    const AdbShellEvent event{AdbShellEventType::Stdout, completion.data.data(),
                                              completion.data.size(), 0};
                    if (!appendEvent(event)) {
                        setFailure(AdbShellOperationError::AllocationFailure);
                        return AdbShellOperationStatus::Failed;
                    }
                }
                continue;
            }
            if (view->state == AdbChannelState::Closed) {
                if (shellV2_ && decoder.finish() != AdbShellDecoderError::None) {
                    setFailure(AdbShellOperationError::DecoderFailure, AdbChannelError::None,
                               AdbStreamError::None, decoder.finish());
                    return AdbShellOperationStatus::Failed;
                }
                return AdbShellOperationStatus::Complete;
            }
            if (shellV2_ && !stdinClosed && view->state == AdbChannelState::Open) {
                // AOSP shell_protocol.h/daemon/shell_service.cpp at ce023afef190b0cea7f8939e9dd5ee3ee79b137b:
                // a noninteractive raw command receives EOF through the close-stdin frame.
                AdbChannelCommand eof;
                eof.type = AdbChannelCommandType::Write;
                eof.localId = localId_;
                eof.data = {4, 0, 0, 0, 0};
                if (!exchange(std::move(eof), deadline, &completion)) {
                    return cancelled() ? AdbShellOperationStatus::Cancelled : AdbShellOperationStatus::Failed;
                }
                stdinClosed = true;
                continue;
            }
            std::unique_lock<std::mutex> lock(mutex_);
            changed_.wait_for(lock, std::chrono::milliseconds(5), [this] { return cancelRequested_; });
        }
    } catch (...) {
        setFailure(AdbShellOperationError::AllocationFailure);
        return AdbShellOperationStatus::Failed;
    }
}

bool AdbShellOperation::cleanup() noexcept {
    if (localId_ == 0) { return true; }
    const auto deadline = Clock::now() + std::chrono::seconds(2);
    auto view = worker_.channelSnapshot(localId_);
    if (!view) { localId_ = 0; return true; }
    if (worker_.snapshot().status != AdbHandshakeWorkerStatus::Ready) { return false; }
    AdbChannelCompletion completion;
    if (view->state != AdbChannelState::Closed && view->state != AdbChannelState::Closing) {
        AdbChannelCommand close;
        close.type = AdbChannelCommandType::Close;
        close.localId = localId_;
        if (!exchange(std::move(close), deadline, &completion, false)) { return false; }
    }
    while (Clock::now() < deadline) {
        view = worker_.channelSnapshot(localId_);
        if (view && view->state == AdbChannelState::Closed) {
            AdbChannelCommand release;
            release.type = AdbChannelCommandType::Release;
            release.localId = localId_;
            if (!exchange(std::move(release), deadline, &completion, false)) { return false; }
            localId_ = 0;
            return true;
        }
        if (worker_.snapshot().status != AdbHandshakeWorkerStatus::Ready) { return false; }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    setFailure(AdbShellOperationError::Timeout, AdbChannelError::None, AdbStreamError::Timeout);
    return false;
}

void AdbShellOperation::run() noexcept {
    for (;;) {
        std::string command;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            changed_.wait(lock, [this] { return stopping_ || queued_; });
            if (!queued_) { return; }
            command = std::move(command_);
            queued_ = false;
        }
        localId_ = 0;
        auto terminal = execute(command);
        if (!cleanup()) {
            worker_.cancel();
            if (terminal == AdbShellOperationStatus::Complete) {
                setFailure(AdbShellOperationError::ChannelFailure, AdbChannelError::NotReady);
                terminal = AdbShellOperationStatus::Failed;
            }
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            snapshot_.status = cancelRequested_ ? AdbShellOperationStatus::Cancelled : terminal;
            if (stopping_) { return; }
        }
    }
}

}
