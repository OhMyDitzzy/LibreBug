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

#include "protocol/adb_shell.hpp"
#include "protocol/adb_reboot.hpp"
#include "protocol/fastboot.hpp"
#include "transport/adb_handshake_worker.hpp"
#include "core/unique_fd.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace librebug {

// Append-only console operation codes shared with Kotlin snapshots.
enum class AdbOperationKind { Shell, Reboot, SyncPush, SyncPull, FastbootGetvar, FastbootReboot, FastbootDownload, FastbootFlash, FastbootErase };
enum class AdbRebootDelivery { NotStarted, MayHaveBeenSent, Sent, ServiceAccepted };
enum class AdbRebootObservation { None, PeerClosed, ExpectedDisconnect };
enum class FastbootCommandDelivery { NotStarted, MayHaveBeenSent, Sent, OkayReceived };

enum class AdbServiceOperationStatus { Idle, Running, Complete, Failed, Cancelled };
enum class AdbServiceOperationError { None, InvalidArgument, AllocationFailure, ChannelFailure,
                                    StreamFailure, DecoderFailure, Timeout, ServiceResponse,
                                    SourceIo, SinkIo, RemoteFailure, ProtocolFailure, ProviderIo };

struct AdbServiceOperationSnapshot {
    AdbServiceOperationStatus status = AdbServiceOperationStatus::Idle;
    AdbServiceOperationError error = AdbServiceOperationError::None;
    AdbChannelError channelError = AdbChannelError::None;
    AdbStreamError streamError = AdbStreamError::None;
    AdbShellDecoderError decoderError = AdbShellDecoderError::None;
    AdbOperationKind kind = AdbOperationKind::Shell;
    AdbRebootTarget rebootTarget = AdbRebootTarget::Normal;
    AdbRebootDelivery rebootDelivery = AdbRebootDelivery::NotStarted;
    AdbRebootObservation rebootObservation = AdbRebootObservation::None;
    FastbootRebootTarget fastbootRebootTarget = FastbootRebootTarget::System;
    FastbootCommandDelivery fastbootCommandDelivery = FastbootCommandDelivery::NotStarted;
    // Shared by flash and erase; the wire snapshot retains its original field layout.
    bool fastbootFlashAwaitingConfirmation = false;
    bool fastbootFlashCommitReady = false;
    std::uint32_t fastbootFlashCommitSequence = 0;
    bool shellV2 = false;
    bool exitCodeKnown = false;
    std::uint8_t exitCode = 0;
    bool outputTruncated = false;
    std::uint64_t transferBytes = 0;
    std::uint64_t transferLength = 0;
    bool transferLengthKnown = false;
    std::vector<std::uint8_t> stdoutBytes;
    std::vector<std::uint8_t> stderrBytes;
};

// One service worker exclusively consumes channel completions in this session.
// Shell and reboot share this dispatcher and reuse its thread.
// Terminal state is published after channel cleanup.
class AdbServiceOperation final {
public:
    AdbServiceOperation(AdbHandshakeWorker& worker, std::string command, bool shellV2,
                      std::chrono::milliseconds timeout = std::chrono::minutes(5),
                      std::size_t outputLimit = 64 * 1024) noexcept;
    AdbServiceOperation(AdbHandshakeWorker& worker, AdbRebootTarget target,
                        std::chrono::milliseconds timeout = std::chrono::minutes(5),
                        bool shellV2 = false) noexcept;
    AdbServiceOperation(AdbHandshakeWorker& worker, AdbOperationKind kind, UniqueFd file,
                        std::string remotePath, bool shellV2,
                        std::chrono::milliseconds timeout = std::chrono::minutes(30)) noexcept;
    ~AdbServiceOperation();
    AdbServiceOperation(const AdbServiceOperation&) = delete;
    AdbServiceOperation& operator=(const AdbServiceOperation&) = delete;

    bool start() noexcept;
    bool submit(std::string command) noexcept;
    bool submit(AdbRebootTarget target) noexcept;
    bool submit(AdbOperationKind kind, UniqueFd file, std::string remotePath) noexcept;
    bool writeShellInput(std::vector<std::uint8_t> data) noexcept;
    bool resizeShell(int rows, int columns) noexcept;
    void cancel() noexcept;
    void join() noexcept;
    AdbServiceOperationSnapshot snapshot() const;

private:
    using Clock = std::chrono::steady_clock;
    static bool collectEvent(void* context, const AdbShellEvent& event) noexcept;
    bool appendEvent(const AdbShellEvent& event) noexcept;
    bool cancelled() const noexcept;
    void run() noexcept;
    AdbServiceOperationStatus execute(const std::string& command) noexcept;
    AdbServiceOperationStatus executeReboot(AdbRebootTarget target) noexcept;
    AdbServiceOperationStatus executeSync(int fileFd, const std::string& remotePath) noexcept;
    bool sendSyncBytes(const std::uint8_t* data, std::size_t size,
                       Clock::time_point deadline) noexcept;
    bool readSyncBytes(std::uint8_t* data, std::size_t size,
                       Clock::time_point deadline) noexcept;
    bool writeSyncFrame(const char* id, const std::uint8_t* data, std::size_t size,
                        Clock::time_point deadline) noexcept;
    bool readSyncStatus(Clock::time_point deadline) noexcept;
    void observeRebootAcceptance() noexcept;
    bool exchange(AdbChannelCommand command, Clock::time_point deadline,
                  AdbChannelCompletion* result, bool observeCancel = true) noexcept;
    void setFailure(AdbServiceOperationError error, AdbChannelError channelError = AdbChannelError::None,
                    AdbStreamError streamError = AdbStreamError::None,
                    AdbShellDecoderError decoderError = AdbShellDecoderError::None) noexcept;
    bool cleanup() noexcept;

    AdbHandshakeWorker& worker_;
    std::string command_;
    bool shellV2_;
    AdbOperationKind kind_ = AdbOperationKind::Shell;
    AdbRebootTarget rebootTarget_ = AdbRebootTarget::Normal;
    UniqueFd transferFd_;
    std::string transferPath_;
    std::vector<std::uint8_t> syncInput_;
    std::size_t syncInputOffset_ = 0;
    std::chrono::milliseconds timeout_;
    std::size_t outputLimit_;
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    std::thread thread_;
    AdbServiceOperationSnapshot snapshot_;
    std::atomic<std::uint32_t> localId_{0};
    bool started_ = false;
    bool stopping_ = false;
    bool queued_ = false;
    bool cancelRequested_ = false;
    bool interactiveShell_ = false;
    std::vector<std::vector<std::uint8_t>> shellInput_;
    std::size_t shellInputBytes_ = 0;
    std::vector<std::uint8_t> shellResize_;
};

}
