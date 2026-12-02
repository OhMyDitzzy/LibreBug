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
#include "protocol/adb_stream.hpp"

#include <chrono>
#include <memory>
#include <mutex>
#include <thread>

namespace librebug {

enum class AdbHandshakeWorkerStatus {
    Idle = 0,
    Running = 1,
    AwaitingAuthorization = 2,
    Ready = 3,
    Failed = 4,
    Cancelled = 5,
};

struct AdbHandshakeWorkerSnapshot {
    AdbHandshakeWorkerStatus status = AdbHandshakeWorkerStatus::Idle;
    AdbHandshakeState handshakeState = AdbHandshakeState::Idle;
    AdbHandshakeError handshakeError = AdbHandshakeError::None;
    AdbStreamError streamError = AdbStreamError::None;
};

class AdbHandshakeWorker final {
public:
    AdbHandshakeWorker(AdbByteTransport& transport,
                       std::unique_ptr<AdbHostIdentity> identity,
                       std::chrono::milliseconds timeout = std::chrono::seconds(30),
                       std::chrono::milliseconds authorizationTimeout = std::chrono::minutes(5)) noexcept;
    ~AdbHandshakeWorker();
    AdbHandshakeWorker(const AdbHandshakeWorker&) = delete;
    AdbHandshakeWorker& operator=(const AdbHandshakeWorker&) = delete;

    bool start() noexcept;
    void cancel() noexcept;
    void join() noexcept;
    AdbHandshakeWorkerSnapshot snapshot() const noexcept;

private:
    void run() noexcept;
    void setHandshakeState(AdbHandshakeState state) noexcept;
    void setHandshakeFailure(AdbHandshakeError error) noexcept;
    void setStreamFailure(AdbStreamError error) noexcept;

    AdbByteTransport& transport_;
    std::unique_ptr<AdbHostIdentity> identity_;
    std::chrono::milliseconds timeout_;
    std::chrono::milliseconds authorizationTimeout_;
    mutable std::mutex mutex_;
    std::thread thread_;
    AdbHandshakeWorkerSnapshot snapshot_;
    bool started_ = false;
};

}
