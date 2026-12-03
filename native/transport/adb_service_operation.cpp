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
#include <array>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <optional>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace librebug {

namespace {

// Poll readiness alone cannot bound a blocking pipe write larger than its free space.
// This operation is the only user of the provider's data FD; restore shared flags
// before handing control back to the retained Android descriptor.
class NonblockingFileGuard final {
public:
    explicit NonblockingFileGuard(int fd) noexcept : fd_(fd), flags_(fcntl(fd, F_GETFL)) {
        active_ = flags_ >= 0 && ((flags_ & O_NONBLOCK) != 0 ||
                                  fcntl(fd_, F_SETFL, flags_ | O_NONBLOCK) == 0);
    }
    ~NonblockingFileGuard() {
        if (active_ && (flags_ & O_NONBLOCK) == 0) (void)fcntl(fd_, F_SETFL, flags_);
    }
    bool active() const noexcept { return active_; }
private:
    int fd_;
    int flags_;
    bool active_ = false;
};

class SigpipeGuard final {
public:
    SigpipeGuard() noexcept {
        sigset_t set;
        sigemptyset(&set);
        sigaddset(&set, SIGPIPE);
        if (pthread_sigmask(SIG_BLOCK, &set, &previous_) != 0) return;
        active_ = true;
        sigset_t pending;
        if (sigpending(&pending) == 0) wasPending_ = sigismember(&pending, SIGPIPE) == 1;
    }
    ~SigpipeGuard() {
        if (!active_) return;
        if (!wasPending_) {
            sigset_t pending;
            if (sigpending(&pending) == 0 && sigismember(&pending, SIGPIPE) == 1) {
                sigset_t pipeOnly;
                sigemptyset(&pipeOnly);
                sigaddset(&pipeOnly, SIGPIPE);
                timespec timeout{0, 0};
                (void)sigtimedwait(&pipeOnly, nullptr, &timeout);
            }
        }
        (void)pthread_sigmask(SIG_SETMASK, &previous_, nullptr);
    }
    bool active() const noexcept { return active_; }
private:
    sigset_t previous_{};
    bool active_ = false;
    bool wasPending_ = false;
};

}

AdbServiceOperation::AdbServiceOperation(AdbHandshakeWorker& worker, std::string command,
                                     bool shellV2, std::chrono::milliseconds timeout,
                                     std::size_t outputLimit) noexcept
    : worker_(worker), command_(std::move(command)), shellV2_(shellV2), timeout_(timeout),
      outputLimit_(outputLimit) {
    snapshot_.shellV2 = shellV2_;
    interactiveShell_ = command_.empty();
}

AdbServiceOperation::AdbServiceOperation(AdbHandshakeWorker& worker, AdbRebootTarget target,
                                         std::chrono::milliseconds timeout, bool shellV2) noexcept
    : AdbServiceOperation(worker, std::string{}, shellV2, timeout) {
    kind_ = AdbOperationKind::Reboot;
    interactiveShell_ = false;
    rebootTarget_ = target;
    snapshot_.kind = kind_;
    snapshot_.shellV2 = false;
    snapshot_.rebootTarget = target;
}

AdbServiceOperation::AdbServiceOperation(AdbHandshakeWorker& worker, AdbOperationKind kind,
                                         UniqueFd file, std::string remotePath, bool shellV2,
                                         std::chrono::milliseconds timeout) noexcept
    : AdbServiceOperation(worker, std::string{}, shellV2, timeout) {
    kind_ = kind;
    interactiveShell_ = false;
    transferFd_ = std::move(file);
    transferPath_ = std::move(remotePath);
    snapshot_.kind = kind;
    snapshot_.shellV2 = false;
}

AdbServiceOperation::~AdbServiceOperation() { cancel(); join(); }

bool AdbServiceOperation::start() noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (started_) { return false; }
    if (stopping_ || (kind_ == AdbOperationKind::Shell && command_.empty() && !shellV2_) ||
        (kind_ == AdbOperationKind::Reboot && adbRebootService(rebootTarget_) == nullptr) ||
        ((kind_ == AdbOperationKind::SyncPush || kind_ == AdbOperationKind::SyncPull) &&
            (transferFd_.get() < 0 || transferPath_.empty())) || timeout_.count() <= 0 ||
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
    if ((!shellV2_ && command.empty()) || !started_ || stopping_ || queued_ ||
        snapshot_.status == AdbServiceOperationStatus::Running) {
        return false;
    }
    kind_ = AdbOperationKind::Shell;
    command_ = std::move(command);
    interactiveShell_ = command_.empty();
    shellInput_.clear();
    shellInputBytes_ = 0;
    shellResize_.clear();
    timeout_ = std::chrono::minutes(5);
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
    interactiveShell_ = false;
    rebootTarget_ = target;
    timeout_ = std::chrono::minutes(5);
    snapshot_ = AdbServiceOperationSnapshot{};
    snapshot_.kind = kind_;
    snapshot_.rebootTarget = target;
    snapshot_.status = AdbServiceOperationStatus::Running;
    cancelRequested_ = false;
    queued_ = true;
    changed_.notify_all();
    return true;
}

bool AdbServiceOperation::submit(AdbOperationKind kind, UniqueFd file, std::string remotePath) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if ((kind != AdbOperationKind::SyncPush && kind != AdbOperationKind::SyncPull) ||
        file.get() < 0 || remotePath.empty() || !started_ || stopping_ || queued_ ||
        snapshot_.status == AdbServiceOperationStatus::Running) { return false; }
    kind_ = kind;
    interactiveShell_ = false;
    transferFd_ = std::move(file);
    transferPath_ = std::move(remotePath);
    timeout_ = std::chrono::minutes(30);
    snapshot_ = AdbServiceOperationSnapshot{};
    snapshot_.kind = kind;
    snapshot_.shellV2 = false;
    snapshot_.status = AdbServiceOperationStatus::Running;
    syncInput_.clear();
    syncInputOffset_ = 0;
    cancelRequested_ = false;
    queued_ = true;
    changed_.notify_all();
    return true;
}

bool AdbServiceOperation::writeShellInput(std::vector<std::uint8_t> data) noexcept {
    if (data.empty() || data.size() > 4096) { return false; }
    std::lock_guard<std::mutex> lock(mutex_);
    if (!started_ || stopping_ || cancelRequested_ || !interactiveShell_ || !shellV2_ ||
        kind_ != AdbOperationKind::Shell || snapshot_.exitCodeKnown ||
        snapshot_.status != AdbServiceOperationStatus::Running ||
        shellInput_.size() >= 32 || data.size() + 5 > 16384 - shellInputBytes_) { return false; }
    try {
        const auto length = static_cast<std::uint32_t>(data.size());
        data.insert(data.begin(), {0, static_cast<std::uint8_t>(length),
            static_cast<std::uint8_t>(length >> 8), 0, 0});
        const auto size = data.size();
        shellInput_.push_back(std::move(data));
        shellInputBytes_ += size;
        changed_.notify_all();
        return true;
    } catch (...) { return false; }
}

bool AdbServiceOperation::resizeShell(int rows, int columns) noexcept {
    if (rows < 1 || rows > 512 || columns < 1 || columns > 512) { return false; }
    std::lock_guard<std::mutex> lock(mutex_);
    if (!started_ || stopping_ || cancelRequested_ || !interactiveShell_ || !shellV2_ ||
        kind_ != AdbOperationKind::Shell || snapshot_.exitCodeKnown ||
        snapshot_.status != AdbServiceOperationStatus::Running) { return false; }
    try {
        const auto size = std::to_string(rows) + "x" + std::to_string(columns) + ",0x0";
        std::vector<std::uint8_t> frame{5, static_cast<std::uint8_t>(size.size() + 1), 0, 0, 0};
        frame.insert(frame.end(), size.begin(), size.end());
        frame.push_back(0);
        // Only the newest unsent dimensions matter; resize cannot fill the input queue.
        shellResize_ = std::move(frame);
        changed_.notify_all();
        return true;
    } catch (...) { return false; }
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
    try {
        if (interactiveShell_) {
            // Keep recent output so a prompt remains visible after an unbounded log.
            if (event.size >= outputLimit_) {
                if (!output.empty() || event.size > outputLimit_) snapshot_.outputTruncated = true;
                output.assign(event.data + event.size - outputLimit_, event.data + event.size);
            } else {
                if (output.size() + event.size > outputLimit_) {
                    output.erase(output.begin(), output.begin() + (output.size() + event.size - outputLimit_));
                    snapshot_.outputTruncated = true;
                }
                if (event.size != 0) output.insert(output.end(), event.data, event.data + event.size);
            }
            return true;
        }
        const auto accepted = std::min(outputLimit_ - output.size(), event.size);
        if (accepted != 0) { output.insert(output.end(), event.data, event.data + accepted); }
        if (accepted != event.size) { snapshot_.outputTruncated = true; }
    } catch (...) { return false; }
    // Keep draining after truncation so the target can deliver its final exit packet.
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
        const bool interactive = command.empty();
        const auto ioTimeout = std::min(timeout_, std::chrono::milliseconds(10000));
        const auto deadline = Clock::now() + (interactive ? ioTimeout : timeout_);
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
        // A PTY stays alive while idle; OPEN, writes/ACKs and final close remain bounded.
        auto progressDeadline = deadline;
        std::vector<std::uint8_t> pendingInput;
        if (interactive) pendingInput = {5, 10, 0, 0, 0, '2', '4', 'x', '8', '0', ',', '0', 'x', '0', 0};
        std::size_t inputOffset = 0;
        bool inputTurn = true;
        for (;;) {
            if (cancelled()) { return AdbServiceOperationStatus::Cancelled; }
            if (!interactive && Clock::now() >= deadline) {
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
            if (interactive) {
                if (view->state == AdbChannelState::Open && !view->writePending && !decoder.exitReceived()) {
                    progressDeadline = Clock::now() + ioTimeout;
                }
                if (Clock::now() >= progressDeadline) {
                    setFailure(AdbServiceOperationError::Timeout, AdbChannelError::None, AdbStreamError::Timeout);
                    return AdbServiceOperationStatus::Failed;
                }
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
            if (interactive && !decoder.exitReceived() && view->state == AdbChannelState::Open &&
                !view->writePending && (inputTurn || !view->readPending)) {
                if (pendingInput.empty()) {
                    std::lock_guard<std::mutex> lock(mutex_);
                    if (!shellResize_.empty()) {
                        pendingInput = std::move(shellResize_);
                        shellResize_.clear();
                    } else if (!shellInput_.empty()) {
                        shellInputBytes_ -= shellInput_.front().size();
                        pendingInput = std::move(shellInput_.front());
                        shellInput_.erase(shellInput_.begin());
                    }
                    inputOffset = 0;
                }
                if (!pendingInput.empty()) {
                    const auto count = std::min<std::size_t>(pendingInput.size() - inputOffset,
                                                            worker.negotiatedPayloadLimit);
                    if (count == 0) {
                        setFailure(AdbServiceOperationError::ProtocolFailure);
                        return AdbServiceOperationStatus::Failed;
                    }
                    AdbChannelCommand write;
                    write.type = AdbChannelCommandType::Write;
                    write.localId = localId_;
                    write.data.assign(pendingInput.begin() + inputOffset, pendingInput.begin() + inputOffset + count);
                    if (!exchange(std::move(write), Clock::now() + ioTimeout, &completion)) {
                        return cancelled() ? AdbServiceOperationStatus::Cancelled : AdbServiceOperationStatus::Failed;
                    }
                    inputOffset += count;
                    if (inputOffset == pendingInput.size()) pendingInput.clear();
                    inputTurn = false;
                    continue;
                }
            }
            if (view->readPending) {
                AdbChannelCommand read;
                read.type = AdbChannelCommandType::Read;
                read.localId = localId_;
                if (!exchange(std::move(read), interactive ? Clock::now() + ioTimeout : deadline, &completion)) {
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
                    if (interactive && decoder.exitReceived()) progressDeadline = Clock::now() + ioTimeout;
                } else {
                    const AdbShellEvent event{AdbShellEventType::Stdout, completion.data.data(),
                                              completion.data.size(), 0};
                    if (!appendEvent(event)) {
                        setFailure(AdbServiceOperationError::AllocationFailure);
                        return AdbServiceOperationStatus::Failed;
                    }
                }
                inputTurn = true;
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
            if (shellV2_ && !interactive && !stdinClosed && view->state == AdbChannelState::Open) {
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

bool AdbServiceOperation::sendSyncBytes(const std::uint8_t* data, std::size_t size,
                                        Clock::time_point deadline) noexcept {
    if (data == nullptr && size != 0) { setFailure(AdbServiceOperationError::InvalidArgument); return false; }
    while (size != 0) {
        if (cancelled()) { setFailure(AdbServiceOperationError::StreamFailure, AdbChannelError::None,
                                      AdbStreamError::Cancelled); return false; }
        const auto connection = worker_.snapshot();
        const auto count = std::min<std::size_t>(size,
            std::min<std::size_t>(64 * 1024, connection.negotiatedPayloadLimit));
        if (count == 0) { setFailure(AdbServiceOperationError::ProtocolFailure); return false; }
        AdbChannelCommand write;
        write.type = AdbChannelCommandType::Write;
        write.localId = localId_;
        try { write.data.assign(data, data + count); }
        catch (...) { setFailure(AdbServiceOperationError::AllocationFailure); return false; }
        AdbChannelCompletion completion;
        if (!exchange(std::move(write), deadline, &completion)) { return false; }
        for (;;) {
            if (cancelled()) { setFailure(AdbServiceOperationError::StreamFailure, AdbChannelError::None,
                                          AdbStreamError::Cancelled); return false; }
            if (Clock::now() >= deadline) {
                setFailure(AdbServiceOperationError::Timeout, AdbChannelError::None, AdbStreamError::Timeout);
                return false;
            }
            const auto view = worker_.channelSnapshot(localId_);
            if (view && view->state == AdbChannelState::Closed && size == count && view->readPending) {
                // A final sync response may arrive with CLSE immediately after the write ACK.
                break;
            }
            if (!view || view->state == AdbChannelState::Closed) {
                setFailure(AdbServiceOperationError::ChannelFailure, AdbChannelError::InvalidState);
                return false;
            }
            if (!view->writePending) { break; }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        data += count;
        size -= count;
    }
    return true;
}

bool AdbServiceOperation::readSyncBytes(std::uint8_t* data, std::size_t size,
                                        Clock::time_point deadline) noexcept {
    if (data == nullptr && size != 0) { setFailure(AdbServiceOperationError::InvalidArgument); return false; }
    while (size != 0) {
        if (cancelled()) { setFailure(AdbServiceOperationError::StreamFailure, AdbChannelError::None,
                                      AdbStreamError::Cancelled); return false; }
        if (syncInputOffset_ < syncInput_.size()) {
            const auto count = std::min(size, syncInput_.size() - syncInputOffset_);
            std::memcpy(data, syncInput_.data() + syncInputOffset_, count);
            syncInputOffset_ += count;
            data += count;
            size -= count;
            if (syncInputOffset_ == syncInput_.size()) { syncInput_.clear(); syncInputOffset_ = 0; }
            continue;
        }
        if (Clock::now() >= deadline) {
            setFailure(AdbServiceOperationError::Timeout, AdbChannelError::None, AdbStreamError::Timeout);
            return false;
        }
        const auto connection = worker_.snapshot();
        if (connection.status != AdbHandshakeWorkerStatus::Ready) {
            setFailure(AdbServiceOperationError::StreamFailure, AdbChannelError::NotReady,
                       connection.streamError);
            return false;
        }
        const auto view = worker_.channelSnapshot(localId_);
        if (!view || (view->state == AdbChannelState::Closed && !view->readPending)) {
            setFailure(AdbServiceOperationError::ChannelFailure, AdbChannelError::InvalidState);
            return false;
        }
        if (!view->readPending) { std::this_thread::sleep_for(std::chrono::milliseconds(2)); continue; }
        AdbChannelCommand read;
        read.type = AdbChannelCommandType::Read;
        read.localId = localId_;
        AdbChannelCompletion completion;
        if (!exchange(std::move(read), deadline, &completion)) { return false; }
        if (completion.error == AdbChannelError::WouldBlock) { continue; }
        if (completion.data.empty() || completion.data.size() > kAdbMaxPayload) {
            setFailure(AdbServiceOperationError::ProtocolFailure);
            return false;
        }
        syncInput_ = std::move(completion.data);
    }
    return true;
}

bool AdbServiceOperation::writeSyncFrame(const char* id, const std::uint8_t* data, std::size_t size,
                                         Clock::time_point deadline) noexcept {
    if (id == nullptr || size > 64 * 1024 || size > std::numeric_limits<std::uint32_t>::max()) {
        setFailure(AdbServiceOperationError::InvalidArgument); return false;
    }
    std::vector<std::uint8_t> frame;
    try {
        frame.resize(8 + size);
        std::memcpy(frame.data(), id, 4);
        const auto length = static_cast<std::uint32_t>(size);
        for (unsigned int i = 0; i < 4; ++i) frame[4 + i] = static_cast<std::uint8_t>(length >> (i * 8));
        if (size != 0) std::memcpy(frame.data() + 8, data, size);
    } catch (...) { setFailure(AdbServiceOperationError::AllocationFailure); return false; }
    return sendSyncBytes(frame.data(), frame.size(), deadline);
}

bool AdbServiceOperation::readSyncStatus(Clock::time_point deadline) noexcept {
    std::array<std::uint8_t, 8> header{};
    if (!readSyncBytes(header.data(), header.size(), deadline)) { return false; }
    const auto length = static_cast<std::uint32_t>(header[4]) |
        (static_cast<std::uint32_t>(header[5]) << 8) |
        (static_cast<std::uint32_t>(header[6]) << 16) |
        (static_cast<std::uint32_t>(header[7]) << 24);
    if (length > 64 * 1024) { setFailure(AdbServiceOperationError::ProtocolFailure); return false; }
    if (std::memcmp(header.data(), "OKAY", 4) == 0 && length == 0) { return true; }
    if (std::memcmp(header.data(), "FAIL", 4) != 0) {
        setFailure(AdbServiceOperationError::ProtocolFailure); return false;
    }
    std::vector<std::uint8_t> message;
    try { message.resize(length); }
    catch (...) { setFailure(AdbServiceOperationError::AllocationFailure); return false; }
    if (length != 0 && !readSyncBytes(message.data(), message.size(), deadline)) { return false; }
    try {
        std::lock_guard<std::mutex> lock(mutex_);
        snapshot_.stderrBytes = std::move(message);
    } catch (...) { setFailure(AdbServiceOperationError::AllocationFailure); return false; }
    setFailure(AdbServiceOperationError::RemoteFailure);
    return false;
}

AdbServiceOperationStatus AdbServiceOperation::executeSync(int fileFd,
                                                            const std::string& remotePath) noexcept {
    try {
        SigpipeGuard sigpipeGuard;
        if (!sigpipeGuard.active()) {
            setFailure(AdbServiceOperationError::SinkIo);
            return AdbServiceOperationStatus::Failed;
        }
        if (cancelled()) { return AdbServiceOperationStatus::Cancelled; }
        if (fileFd < 0 || remotePath.empty() || remotePath.size() > 1018 ||
            std::any_of(remotePath.begin(), remotePath.end(), [](unsigned char c) { return c < 0x20 || c == 0x7f || c == ','; })) {
            setFailure(AdbServiceOperationError::InvalidArgument);
            return AdbServiceOperationStatus::Failed;
        }
        static_assert(sizeof(off_t) >= 8, "ADB sync requires 64-bit file offsets");
        const bool push = kind_ == AdbOperationKind::SyncPush;
        NonblockingFileGuard fileGuard(fileFd);
        struct stat metadata{};
        if (!fileGuard.active() || fstat(fileFd, &metadata) != 0 || metadata.st_size < 0) {
            setFailure(push ? AdbServiceOperationError::SourceIo : AdbServiceOperationError::SinkIo);
            return AdbServiceOperationStatus::Failed;
        }
        const bool knownLength = push && S_ISREG(metadata.st_mode);
        const std::uint64_t total = knownLength ? static_cast<std::uint64_t>(metadata.st_size) : 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            snapshot_.transferLength = total;
            snapshot_.transferLengthKnown = knownLength;
        }
        const auto deadline = Clock::now() + timeout_;
        const auto waitForFile = [&](short events) {
            while (!cancelled() && Clock::now() < deadline) {
                pollfd descriptor{fileFd, events, 0};
                const auto result = poll(&descriptor, 1, 100);
                if (result > 0) return (descriptor.revents & (events | POLLERR | POLLHUP)) != 0;
                if (result < 0 && errno != EINTR) return false;
            }
            setFailure(cancelled() ? AdbServiceOperationError::StreamFailure : AdbServiceOperationError::Timeout,
                       AdbChannelError::None, cancelled() ? AdbStreamError::Cancelled : AdbStreamError::Timeout);
            return false;
        };
        AdbChannelCommand open;
        open.type = AdbChannelCommandType::Open;
        open.service = "sync:";
        AdbChannelCompletion completion;
        if (!exchange(std::move(open), deadline, &completion) || localId_ == 0) {
            return cancelled() ? AdbServiceOperationStatus::Cancelled : AdbServiceOperationStatus::Failed;
        }
        for (;;) {
            if (cancelled()) return AdbServiceOperationStatus::Cancelled;
            if (Clock::now() >= deadline) {
                setFailure(AdbServiceOperationError::Timeout, AdbChannelError::None, AdbStreamError::Timeout);
                return AdbServiceOperationStatus::Failed;
            }
            const auto connection = worker_.snapshot();
            if (connection.status != AdbHandshakeWorkerStatus::Ready) {
                setFailure(AdbServiceOperationError::StreamFailure, AdbChannelError::NotReady, connection.streamError);
                return AdbServiceOperationStatus::Failed;
            }
            const auto channel = worker_.channelSnapshot(localId_);
            if (!channel || channel->state == AdbChannelState::Closed || channel->state == AdbChannelState::Closing) {
                setFailure(AdbServiceOperationError::ChannelFailure, AdbChannelError::InvalidState);
                return AdbServiceOperationStatus::Failed;
            }
            if (channel->state == AdbChannelState::Open && channel->openAccepted) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        std::vector<std::uint8_t> path;
        if (push) {
            path.assign(remotePath.begin(), remotePath.end());
            const auto mode = std::to_string(static_cast<unsigned int>(S_IFREG | 0644));
            path.push_back(','); path.insert(path.end(), mode.begin(), mode.end());
            if (!writeSyncFrame("SEND", path.data(), path.size(), deadline)) {
                return cancelled() ? AdbServiceOperationStatus::Cancelled : AdbServiceOperationStatus::Failed;
            }
            std::array<std::uint8_t, 64 * 1024> buffer{};
            const auto negotiated = worker_.snapshot().negotiatedPayloadLimit;
            const auto dataLimit = std::min<std::size_t>(buffer.size(), negotiated > 8 ? negotiated - 8 : 0);
            if (dataLimit == 0) { setFailure(AdbServiceOperationError::ProtocolFailure); return AdbServiceOperationStatus::Failed; }
            std::uint64_t offset = 0;
            while (!knownLength || offset < total) {
                std::size_t wanted = knownLength ? dataLimit : std::min<std::size_t>(4096, dataLimit);
                if (knownLength) wanted = static_cast<std::size_t>(std::min<std::uint64_t>(wanted, total - offset));
                ssize_t count = 0;
                if (knownLength) {
                    while (static_cast<std::size_t>(count) < wanted) {
                        if (!waitForFile(POLLIN)) return cancelled() ? AdbServiceOperationStatus::Cancelled : AdbServiceOperationStatus::Failed;
                        ssize_t part;
                        do { part = pread(fileFd, buffer.data() + count,
                            wanted - static_cast<std::size_t>(count), static_cast<off_t>(offset + count)); }
                        while (part < 0 && errno == EINTR);
                        if (part < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                            if (!waitForFile(POLLIN)) { setFailure(cancelled() ? AdbServiceOperationError::StreamFailure
                                : AdbServiceOperationError::SourceIo); return cancelled() ? AdbServiceOperationStatus::Cancelled : AdbServiceOperationStatus::Failed; }
                            continue;
                        }
                        if (part <= 0) { setFailure(AdbServiceOperationError::SourceIo); return AdbServiceOperationStatus::Failed; }
                        count += part;
                    }
                } else {
                    if (!waitForFile(POLLIN)) { setFailure(cancelled() ? AdbServiceOperationError::StreamFailure
                        : AdbServiceOperationError::SourceIo); return cancelled() ? AdbServiceOperationStatus::Cancelled : AdbServiceOperationStatus::Failed; }
                    do { count = read(fileFd, buffer.data(), wanted); } while (count < 0 && errno == EINTR);
                    if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) continue;
                }
                if (count < 0) { setFailure(AdbServiceOperationError::SourceIo); return AdbServiceOperationStatus::Failed; }
                if (count == 0) break;
                if (offset > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) - static_cast<std::uint64_t>(count)) {
                    setFailure(AdbServiceOperationError::SourceIo); return AdbServiceOperationStatus::Failed;
                }
                if (!writeSyncFrame("DATA", buffer.data(), static_cast<std::size_t>(count), deadline)) {
                    return cancelled() ? AdbServiceOperationStatus::Cancelled : AdbServiceOperationStatus::Failed;
                }
                offset += static_cast<std::uint64_t>(count);
                std::lock_guard<std::mutex> lock(mutex_); snapshot_.transferBytes = offset;
            }
            if (knownLength) {
                std::uint8_t extra = 0;
                ssize_t extraCount;
                do { extraCount = pread(fileFd, &extra, 1, static_cast<off_t>(total)); }
                while (extraCount < 0 && errno == EINTR);
                if (extraCount != 0) { setFailure(AdbServiceOperationError::SourceIo); return AdbServiceOperationStatus::Failed; }
            }
            std::array<std::uint8_t, 8> done{'D','O','N','E',0,0,0,0};
            if (!sendSyncBytes(done.data(), done.size(), deadline) || !readSyncStatus(deadline)) {
                return cancelled() ? AdbServiceOperationStatus::Cancelled : AdbServiceOperationStatus::Failed;
            }
        } else {
            path.assign(remotePath.begin(), remotePath.end());
            if (!writeSyncFrame("RECV", path.data(), path.size(), deadline)) {
                return cancelled() ? AdbServiceOperationStatus::Cancelled : AdbServiceOperationStatus::Failed;
            }
            std::array<std::uint8_t, 64 * 1024> buffer{};
            for (;;) {
                std::array<std::uint8_t, 8> header{};
                if (!readSyncBytes(header.data(), header.size(), deadline)) {
                    return cancelled() ? AdbServiceOperationStatus::Cancelled : AdbServiceOperationStatus::Failed;
                }
                const auto length = static_cast<std::uint32_t>(header[4]) |
                    (static_cast<std::uint32_t>(header[5]) << 8) |
                    (static_cast<std::uint32_t>(header[6]) << 16) |
                    (static_cast<std::uint32_t>(header[7]) << 24);
                if (std::memcmp(header.data(), "DONE", 4) == 0) {
                    { std::lock_guard<std::mutex> lock(mutex_); snapshot_.transferLength = snapshot_.transferBytes; snapshot_.transferLengthKnown = true; }
                    break;
                }
                if (std::memcmp(header.data(), "FAIL", 4) == 0) {
                    if (length > buffer.size() || !readSyncBytes(buffer.data(), length, deadline)) {
                        setFailure(AdbServiceOperationError::ProtocolFailure); return AdbServiceOperationStatus::Failed;
                    }
                    { std::lock_guard<std::mutex> lock(mutex_); snapshot_.stderrBytes.assign(buffer.begin(), buffer.begin() + length); }
                    setFailure(AdbServiceOperationError::RemoteFailure); return AdbServiceOperationStatus::Failed;
                }
                if (std::memcmp(header.data(), "DATA", 4) != 0 || length == 0 || length > buffer.size() ||
                    !readSyncBytes(buffer.data(), length, deadline)) {
                    setFailure(AdbServiceOperationError::ProtocolFailure); return AdbServiceOperationStatus::Failed;
                }
                std::size_t written = 0;
                while (written < length) {
                    if (!waitForFile(POLLOUT)) {
                        setFailure(cancelled() ? AdbServiceOperationError::StreamFailure : AdbServiceOperationError::SinkIo);
                        return cancelled() ? AdbServiceOperationStatus::Cancelled : AdbServiceOperationStatus::Failed;
                    }
                    ssize_t count;
                    do { count = write(fileFd, buffer.data() + written, length - written); }
                    while (count < 0 && errno == EINTR);
                    if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) continue;
                    if (count <= 0) { setFailure(AdbServiceOperationError::SinkIo); return AdbServiceOperationStatus::Failed; }
                    written += static_cast<std::size_t>(count);
                    std::lock_guard<std::mutex> lock(mutex_);
                    if (snapshot_.transferBytes > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) - static_cast<std::uint64_t>(count)) {
                        snapshot_.error = AdbServiceOperationError::ProtocolFailure;
                        return AdbServiceOperationStatus::Failed;
                    }
                    snapshot_.transferBytes += static_cast<std::uint64_t>(count);
                }
            }
            if (fsync(fileFd) != 0 && errno != EINVAL && errno != EROFS) {
                setFailure(AdbServiceOperationError::SinkIo);
                return AdbServiceOperationStatus::Failed;
            }
        }
        if (!syncInput_.empty()) {
            setFailure(AdbServiceOperationError::ProtocolFailure);
            return AdbServiceOperationStatus::Failed;
        }
        return AdbServiceOperationStatus::Complete;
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
        std::string remotePath;
        UniqueFd transferFile;
        AdbOperationKind kind;
        AdbRebootTarget rebootTarget;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            changed_.wait(lock, [this] { return stopping_ || queued_; });
            if (!queued_) { return; }
            command = std::move(command_);
            remotePath = std::move(transferPath_);
            transferFile = std::move(transferFd_);
            kind = kind_;
            rebootTarget = rebootTarget_;
            queued_ = false;
        }
        localId_ = 0;
        auto terminal = kind == AdbOperationKind::Reboot ? executeReboot(rebootTarget) :
            (kind == AdbOperationKind::SyncPush || kind == AdbOperationKind::SyncPull
                ? executeSync(transferFile.get(), remotePath) : execute(command));
        if (kind == AdbOperationKind::SyncPush || kind == AdbOperationKind::SyncPull) {
            transferFile.reset();
        }
        if (!cleanup()) {
            worker_.cancel();
            if (terminal == AdbServiceOperationStatus::Complete) {
                setFailure(AdbServiceOperationError::ChannelFailure, AdbChannelError::NotReady);
                terminal = AdbServiceOperationStatus::Failed;
            }
        }
        if (kind == AdbOperationKind::Reboot && worker_.snapshot().status != AdbHandshakeWorkerStatus::Ready) {
            worker_.cancel();
            worker_.join();
            localId_ = 0;
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            shellInput_.clear();
            shellInputBytes_ = 0;
            shellResize_.clear();
            snapshot_.status = cancelRequested_ ? AdbServiceOperationStatus::Cancelled : terminal;
            if (stopping_) { return; }
        }
    }
}

}
