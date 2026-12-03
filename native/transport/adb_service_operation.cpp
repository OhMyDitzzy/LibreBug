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

#include "transport/adb_service_operation.hpp"

#include <algorithm>
#include <optional>
#include <utility>

namespace librebug {

AdbServiceOperation::AdbServiceOperation(AdbHandshakeWorker& worker, std::string command,
                                     bool shellV2, std::chrono::milliseconds timeout,
                                     std::size_t outputLimit) noexcept
    : worker_(worker), command_(std::move(command)), shellV2_(shellV2), timeout_(timeout),
      outputLimit_(outputLimit) {
    snapshot_.shellV2 = shellV2_;
}

AdbServiceOperation::AdbServiceOperation(AdbHandshakeWorker& worker, AdbRebootTarget target,
                                         std::chrono::milliseconds timeout, bool shellV2) noexcept
    : AdbServiceOperation(worker, std::string{}, shellV2, timeout) {
    kind_ = AdbOperationKind::Reboot;
    rebootTarget_ = target;
    snapshot_.kind = kind_;
    snapshot_.shellV2 = false;
    snapshot_.rebootTarget = target;
}

AdbServiceOperation::~AdbServiceOperation() { cancel(); join(); }

bool AdbServiceOperation::start() noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (started_) { return false; }
    if (stopping_ || (kind_ == AdbOperationKind::Shell && command_.empty()) ||
        (kind_ == AdbOperationKind::Reboot && adbRebootService(rebootTarget_) == nullptr) || timeout_.count() <= 0 ||
        timeout_ > std::chrono::minutes(30) || outputLimit_ == 0 || outputLimit_ > 1024 * 1024) {
        snapshot_.status = AdbServiceOperationStatus::Failed;
        snapshot_.error = AdbServiceOperationError::InvalidArgument;
        return false;
    }
    started_ = true;
    queued_ = true;
    snapshot_.status = AdbServiceOperationStatus::Running;
    try {
        thread_ = std::thread([this] { run(); });
        return true;
    } catch (...) {
        queued_ = false;
        snapshot_.status = AdbServiceOperationStatus::Failed;
        snapshot_.error = AdbServiceOperationError::AllocationFailure;
        return false;
    }
}

bool AdbServiceOperation::submit(std::string command) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!started_ || stopping_ || queued_ || snapshot_.status == AdbServiceOperationStatus::Running) {
        return false;
    }
    kind_ = AdbOperationKind::Shell;
    command_ = std::move(command);
    snapshot_ = AdbServiceOperationSnapshot{};
    snapshot_.shellV2 = shellV2_;
    snapshot_.status = AdbServiceOperationStatus::Running;
    cancelRequested_ = false;
    queued_ = true;
    changed_.notify_all();
    return true;
}

bool AdbServiceOperation::submit(AdbRebootTarget target) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!started_ || stopping_ || queued_ || snapshot_.status == AdbServiceOperationStatus::Running ||
        adbRebootService(target) == nullptr) { return false; }
    kind_ = AdbOperationKind::Reboot;
    rebootTarget_ = target;
    snapshot_ = AdbServiceOperationSnapshot{};
    snapshot_.kind = kind_;
    snapshot_.rebootTarget = target;
    snapshot_.status = AdbServiceOperationStatus::Running;
    cancelRequested_ = false;
    queued_ = true;
    changed_.notify_all();
    return true;
}

void AdbServiceOperation::cancel() noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!started_ || snapshot_.status == AdbServiceOperationStatus::Running) { cancelRequested_ = true; }
    changed_.notify_all();
}

bool AdbServiceOperation::cancelled() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return cancelRequested_;
}

void AdbServiceOperation::join() noexcept {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
        changed_.notify_all();
    }
    if (thread_.joinable() && thread_.get_id() != std::this_thread::get_id()) {
        try { thread_.join(); } catch (...) {}
    }
}

AdbServiceOperationSnapshot AdbServiceOperation::snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto result = snapshot_;
    if (result.kind == AdbOperationKind::Reboot && result.status == AdbServiceOperationStatus::Running) {
        const auto view = worker_.channelSnapshot(localId_.load());
        if (view && view->openAccepted) { result.rebootDelivery = AdbRebootDelivery::ServiceAccepted; }
    }
    return result;
}

bool AdbServiceOperation::collectEvent(void* context, const AdbShellEvent& event) noexcept {
    auto* operation = static_cast<AdbServiceOperation*>(context);
    return operation != nullptr && operation->appendEvent(event);
}

bool AdbServiceOperation::appendEvent(const AdbShellEvent& event) noexcept {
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

void AdbServiceOperation::setFailure(AdbServiceOperationError error, AdbChannelError channelError,
                                   AdbStreamError streamError,
                                   AdbShellDecoderError decoderError) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (snapshot_.error != AdbServiceOperationError::None) { return; }
    snapshot_.error = error;
    snapshot_.channelError = channelError;
    snapshot_.streamError = streamError;
    snapshot_.decoderError = decoderError;
}

bool AdbServiceOperation::exchange(AdbChannelCommand command, Clock::time_point deadline,
                                  AdbChannelCompletion* result, bool observeCancel) noexcept {
    const auto type = command.type;
    if (observeCancel && cancelled()) { return false; }
    const auto submission = worker_.submitChannel(std::move(command));
    if (submission.error != AdbChannelError::None) {
        setFailure(AdbServiceOperationError::ChannelFailure, submission.error);
        return false;
    }
    if (kind_ == AdbOperationKind::Reboot && type == AdbChannelCommandType::Open) {
        std::lock_guard<std::mutex> lock(mutex_);
        // Submission can race a partial USB write; cancellation cannot undo it.
        snapshot_.rebootDelivery = AdbRebootDelivery::MayHaveBeenSent;
    }
    auto cancelDeadline = Clock::time_point::max();
    for (;;) {
        auto completion = worker_.takeChannelCompletion();
        if (completion) {
            if (completion->requestId != submission.requestId) {
                setFailure(AdbServiceOperationError::ChannelFailure, AdbChannelError::InvalidState);
                worker_.cancel();
                return false;
            }
            *result = std::move(*completion);
            if (type == AdbChannelCommandType::Open) { localId_ = result->localId; }
            if (result->streamError != AdbStreamError::None) {
                setFailure(AdbServiceOperationError::StreamFailure, result->error, result->streamError);
                return false;
            }
            if (kind_ == AdbOperationKind::Reboot && type == AdbChannelCommandType::Open &&
                result->error == AdbChannelError::None) {
                std::lock_guard<std::mutex> lock(mutex_);
                snapshot_.rebootDelivery = AdbRebootDelivery::Sent;
            }
            const auto view = type == AdbChannelCommandType::Write
                ? worker_.channelSnapshot(localId_) : std::optional<AdbChannelSnapshot>{};
            const bool peerAlreadyClosed = type == AdbChannelCommandType::Write &&
                result->error == AdbChannelError::InvalidState && view &&
                view->state == AdbChannelState::Closed &&
                view->closeReason == AdbChannelCloseReason::PeerClosed;
            if (result->error != AdbChannelError::None && !peerAlreadyClosed &&
                !(type == AdbChannelCommandType::Read && result->error == AdbChannelError::WouldBlock)) {
                setFailure(AdbServiceOperationError::ChannelFailure, result->error);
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
            setFailure(cancel ? AdbServiceOperationError::StreamFailure : AdbServiceOperationError::Timeout,
                       AdbChannelError::None, cancel ? AdbStreamError::Cancelled : AdbStreamError::Timeout);
            // A blocked frame write cannot be abandoned or replayed on this connection.
            worker_.cancel();
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
}

AdbServiceOperationStatus AdbServiceOperation::execute(const std::string& command) noexcept {
    try {
        if (cancelled()) { return AdbServiceOperationStatus::Cancelled; }
        std::string service;
        const auto serviceError = makeAdbShellService(shellV2_, command, &service);
        if (serviceError != AdbShellServiceError::None) {
            setFailure(serviceError == AdbShellServiceError::AllocationFailure
                ? AdbServiceOperationError::AllocationFailure : AdbServiceOperationError::InvalidArgument);
            return AdbServiceOperationStatus::Failed;
        }
        const auto deadline = Clock::now() + timeout_;
        AdbChannelCommand open;
        open.type = AdbChannelCommandType::Open;
        open.service = std::move(service);
        AdbChannelCompletion completion;
        if (!exchange(std::move(open), deadline, &completion)) {
            return cancelled() ? AdbServiceOperationStatus::Cancelled : AdbServiceOperationStatus::Failed;
        }
        if (localId_ == 0) {
            setFailure(AdbServiceOperationError::ChannelFailure, AdbChannelError::InvalidState);
            return AdbServiceOperationStatus::Failed;
        }
        AdbShellV2Decoder decoder;
        bool stdinClosed = false;
        for (;;) {
            if (cancelled()) { return AdbServiceOperationStatus::Cancelled; }
            if (Clock::now() >= deadline) {
                setFailure(AdbServiceOperationError::Timeout, AdbChannelError::None, AdbStreamError::Timeout);
                return AdbServiceOperationStatus::Failed;
            }
            const auto worker = worker_.snapshot();
            if (worker.status != AdbHandshakeWorkerStatus::Ready) {
                setFailure(AdbServiceOperationError::StreamFailure, AdbChannelError::NotReady, worker.streamError);
                return AdbServiceOperationStatus::Failed;
            }
            const auto view = worker_.channelSnapshot(localId_);
            if (!view) {
                setFailure(AdbServiceOperationError::ChannelFailure, AdbChannelError::UnknownChannel);
                return AdbServiceOperationStatus::Failed;
            }
            if (view->state == AdbChannelState::Closed &&
                view->closeReason != AdbChannelCloseReason::PeerClosed) {
                const auto failedWorker = worker_.snapshot();
                if (failedWorker.status != AdbHandshakeWorkerStatus::Ready) {
                    setFailure(AdbServiceOperationError::StreamFailure, AdbChannelError::NotReady,
                               failedWorker.streamError);
                } else {
                    setFailure(AdbServiceOperationError::ChannelFailure, AdbChannelError::InvalidState);
                }
                return AdbServiceOperationStatus::Failed;
            }
            if (view->readPending) {
                AdbChannelCommand read;
                read.type = AdbChannelCommandType::Read;
                read.localId = localId_;
                if (!exchange(std::move(read), deadline, &completion)) {
                    return cancelled() ? AdbServiceOperationStatus::Cancelled : AdbServiceOperationStatus::Failed;
                }
                if (completion.error == AdbChannelError::WouldBlock) { continue; }
                if (shellV2_) {
                    const auto error = decoder.feed(completion.data.data(), completion.data.size(), collectEvent, this);
                    if (error != AdbShellDecoderError::None) {
                        setFailure(AdbServiceOperationError::DecoderFailure, AdbChannelError::None,
                                   AdbStreamError::None, error);
                        return AdbServiceOperationStatus::Failed;
                    }
                } else {
                    const AdbShellEvent event{AdbShellEventType::Stdout, completion.data.data(),
                                              completion.data.size(), 0};
                    if (!appendEvent(event)) {
                        setFailure(AdbServiceOperationError::AllocationFailure);
                        return AdbServiceOperationStatus::Failed;
                    }
                }
                continue;
            }
            if (view->state == AdbChannelState::Closed) {
                if (shellV2_ && decoder.finish() != AdbShellDecoderError::None) {
                    setFailure(AdbServiceOperationError::DecoderFailure, AdbChannelError::None,
                               AdbStreamError::None, decoder.finish());
                    return AdbServiceOperationStatus::Failed;
                }
                return AdbServiceOperationStatus::Complete;
            }
            if (shellV2_ && !stdinClosed && view->state == AdbChannelState::Open) {
                // AOSP shell_protocol.h/daemon/shell_service.cpp at ce023afef190b0cea7f8939e9dd5ee3ee79b137b:
                // a noninteractive raw command receives EOF through the close-stdin frame.
                AdbChannelCommand eof;
                eof.type = AdbChannelCommandType::Write;
                eof.localId = localId_;
                eof.data = {4, 0, 0, 0, 0};
                if (!exchange(std::move(eof), deadline, &completion)) {
                    return cancelled() ? AdbServiceOperationStatus::Cancelled : AdbServiceOperationStatus::Failed;
                }
                stdinClosed = true;
                continue;
            }
            std::unique_lock<std::mutex> lock(mutex_);
            changed_.wait_for(lock, std::chrono::milliseconds(5), [this] { return cancelRequested_; });
        }
    } catch (...) {
        setFailure(AdbServiceOperationError::AllocationFailure);
        return AdbServiceOperationStatus::Failed;
    }
}

void AdbServiceOperation::observeRebootAcceptance() noexcept {
    const auto view = worker_.channelSnapshot(localId_);
    if (view && view->openAccepted) {
        std::lock_guard<std::mutex> lock(mutex_);
        snapshot_.rebootDelivery = AdbRebootDelivery::ServiceAccepted;
    }
}

AdbServiceOperationStatus AdbServiceOperation::executeReboot(AdbRebootTarget target) noexcept {
    try {
        if (cancelled()) { return AdbServiceOperationStatus::Cancelled; }
        const auto* service = adbRebootService(target);
        if (service == nullptr) {
            setFailure(AdbServiceOperationError::InvalidArgument);
            return AdbServiceOperationStatus::Failed;
        }
        // Reboot keeps a short total deadline even after a long shell command.
        const auto deadline = Clock::now() + std::min(timeout_, std::chrono::milliseconds(10000));
        AdbChannelCommand open;
        open.type = AdbChannelCommandType::Open;
        open.service = service;
        AdbChannelCompletion completion;
        if (!exchange(std::move(open), deadline, &completion)) {
            observeRebootAcceptance();
            return cancelled() ? AdbServiceOperationStatus::Cancelled : AdbServiceOperationStatus::Failed;
        }
        for (;;) {
            observeRebootAcceptance();
            if (cancelled()) { worker_.cancel(); return AdbServiceOperationStatus::Cancelled; }
            if (Clock::now() >= deadline) {
                setFailure(AdbServiceOperationError::Timeout, AdbChannelError::None, AdbStreamError::Timeout);
                worker_.cancel();
                return AdbServiceOperationStatus::Failed;
            }
            const auto connection = worker_.snapshot();
            const auto view = worker_.channelSnapshot(localId_);
            if (connection.status != AdbHandshakeWorkerStatus::Ready) {
                const auto current = snapshot();
                if (connection.streamError == AdbStreamError::Detached &&
                    current.rebootDelivery == AdbRebootDelivery::ServiceAccepted &&
                    current.stdoutBytes.empty() && current.error == AdbServiceOperationError::None) {
                    std::lock_guard<std::mutex> lock(mutex_);
                    snapshot_.rebootObservation = AdbRebootObservation::ExpectedDisconnect;
                    return AdbServiceOperationStatus::Complete;
                }
                setFailure(AdbServiceOperationError::StreamFailure, AdbChannelError::NotReady,
                           connection.streamError);
                return AdbServiceOperationStatus::Failed;
            }
            if (!view) {
                setFailure(AdbServiceOperationError::ChannelFailure, AdbChannelError::UnknownChannel);
                return AdbServiceOperationStatus::Failed;
            }
            if (view->readPending) {
                AdbChannelCommand read;
                read.type = AdbChannelCommandType::Read;
                read.localId = localId_;
                if (!exchange(std::move(read), deadline, &completion)) {
                    return cancelled() ? AdbServiceOperationStatus::Cancelled : AdbServiceOperationStatus::Failed;
                }
                if (completion.error == AdbChannelError::WouldBlock) { continue; }
                if (!completion.data.empty()) {
                    // The raw reboot service has no success body. Preserve diagnostics,
                    // but never interpret target text as proof that reboot succeeded.
                    setFailure(AdbServiceOperationError::ServiceResponse);
                    if (!appendEvent({AdbShellEventType::Stdout, completion.data.data(), completion.data.size(), 0})) {
                        return AdbServiceOperationStatus::Failed;
                    }
                }
                continue;
            }
            if (view->state == AdbChannelState::Closed) {
                if (view->closeReason != AdbChannelCloseReason::PeerClosed) {
                    setFailure(AdbServiceOperationError::ChannelFailure, AdbChannelError::InvalidState);
                    return AdbServiceOperationStatus::Failed;
                }
                if (snapshot().error != AdbServiceOperationError::None) { return AdbServiceOperationStatus::Failed; }
                std::lock_guard<std::mutex> lock(mutex_);
                snapshot_.rebootObservation = AdbRebootObservation::PeerClosed;
                return AdbServiceOperationStatus::Complete;
            }
            std::unique_lock<std::mutex> lock(mutex_);
            changed_.wait_for(lock, std::chrono::milliseconds(5), [this] { return cancelRequested_; });
        }
    } catch (...) {
        setFailure(AdbServiceOperationError::AllocationFailure);
        return AdbServiceOperationStatus::Failed;
    }
}

bool AdbServiceOperation::cleanup() noexcept {
    if (localId_ == 0) { return true; }
    const auto deadline = Clock::now() + std::chrono::seconds(2);
    auto view = worker_.channelSnapshot(localId_);
    if (!view) { localId_ = 0; return true; }
    if (worker_.snapshot().status != AdbHandshakeWorkerStatus::Ready) {
        if (kind_ != AdbOperationKind::Reboot) { return false; }
        worker_.cancel();
        worker_.join();
        localId_ = 0;
        return true;
    }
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
    setFailure(AdbServiceOperationError::Timeout, AdbChannelError::None, AdbStreamError::Timeout);
    return false;
}

void AdbServiceOperation::run() noexcept {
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
        auto terminal = kind_ == AdbOperationKind::Reboot ? executeReboot(rebootTarget_) : execute(command);
        if (!cleanup()) {
            worker_.cancel();
            if (terminal == AdbServiceOperationStatus::Complete) {
                setFailure(AdbServiceOperationError::ChannelFailure, AdbChannelError::NotReady);
                terminal = AdbServiceOperationStatus::Failed;
            }
        }
        if (kind_ == AdbOperationKind::Reboot && worker_.snapshot().status != AdbHandshakeWorkerStatus::Ready) {
            worker_.cancel();
            worker_.join();
            localId_ = 0;
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            snapshot_.status = cancelRequested_ ? AdbServiceOperationStatus::Cancelled : terminal;
            if (stopping_) { return; }
        }
    }
}

}
