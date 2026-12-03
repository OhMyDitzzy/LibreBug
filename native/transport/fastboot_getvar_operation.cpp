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

#include "transport/fastboot_getvar_operation.hpp"
#include "protocol/fastboot.hpp"

#include <algorithm>
#include <array>
#include <utility>

namespace librebug {

FastbootGetvarOperation::FastbootGetvarOperation(AdbByteTransport& transport,
    std::chrono::milliseconds timeout) noexcept : transport_(transport), timeout_(timeout) {
    snapshot_.kind = AdbOperationKind::FastbootGetvar;
}
FastbootGetvarOperation::~FastbootGetvarOperation() { cancel(); join(); }

bool FastbootGetvarOperation::submit(std::string variable) noexcept {
    if (!validFastbootVariable(variable) || timeout_.count() <= 0) { return false; }
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_ || !usable_ || queued_ || snapshot_.status == AdbServiceOperationStatus::Running) { return false; }
    try {
        variable_ = std::move(variable);
        snapshot_ = {};
        snapshot_.kind = AdbOperationKind::FastbootGetvar;
        snapshot_.status = AdbServiceOperationStatus::Running;
        queued_ = true;
        if (!thread_.joinable()) { thread_ = std::thread([this] { run(); }); }
        changed_.notify_all();
        return true;
    } catch (...) {
        queued_ = false;
        usable_ = false;
        snapshot_.status = AdbServiceOperationStatus::Failed;
        snapshot_.error = AdbServiceOperationError::AllocationFailure;
        return false;
    }
}
void FastbootGetvarOperation::cancel() noexcept {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
        usable_ = false;
        changed_.notify_all();
    }
    transport_.cancel();
}
void FastbootGetvarOperation::join() noexcept { if (thread_.joinable()) { thread_.join(); } }
AdbServiceOperationSnapshot FastbootGetvarOperation::snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return snapshot_;
}
void FastbootGetvarOperation::append(std::string_view text, bool error) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto& output = error ? snapshot_.stderrBytes : snapshot_.stdoutBytes;
    for (const unsigned char c : text) {
        if (output.size() == 65536) { snapshot_.outputTruncated = true; break; }
        // Keep diagnostics legible without interpreting terminal escapes or other controls.
        output.push_back(c == '\n' || c == '\r' || c == '\t' || (c >= 0x20 && c != 0x7f) ? c : '?');
    }
}
bool FastbootGetvarOperation::fail(AdbServiceOperationError error, AdbIoStatus io) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    snapshot_.error = error;
    snapshot_.streamError = io == AdbIoStatus::Detached ? AdbStreamError::Detached :
        io == AdbIoStatus::Timeout ? AdbStreamError::Timeout :
        io == AdbIoStatus::Cancelled ? AdbStreamError::Cancelled : AdbStreamError::TransportError;
    return false;
}
void FastbootGetvarOperation::run() noexcept {
    std::unique_lock<std::mutex> lock(mutex_);
    for (;;) {
        changed_.wait(lock, [this] { return queued_ || stopping_; });
        if (stopping_) {
            if (snapshot_.status == AdbServiceOperationStatus::Running) {
                snapshot_.status = AdbServiceOperationStatus::Cancelled;
            }
            return;
        }
        auto variable = std::move(variable_);
        queued_ = false;
        lock.unlock();
        const bool reusable = execute(variable);
        // A failed exchange may leave unread replies. Never reuse it for another command.
        if (!reusable) { transport_.cancel(); }
        lock.lock();
        usable_ = usable_ && reusable;
        snapshot_.status = stopping_ ? AdbServiceOperationStatus::Cancelled :
            snapshot_.error == AdbServiceOperationError::None ? AdbServiceOperationStatus::Complete :
                AdbServiceOperationStatus::Failed;
    }
}
bool FastbootGetvarOperation::execute(const std::string& variable) noexcept {
    try {
        const auto deadline = std::chrono::steady_clock::now() + timeout_;
        transport_.setDeadline(deadline);
        const std::string command = "getvar:" + variable;
        std::size_t actual = 0;
        auto io = transport_.write(reinterpret_cast<const std::uint8_t*>(command.data()), command.size(), &actual);
        if (io != AdbIoStatus::Ok || actual != command.size()) {
            return fail(AdbServiceOperationError::StreamFailure, io);
        }
        std::array<std::uint8_t, 256> buffer{};
        for (std::size_t responses = 0; responses < 4096; ++responses) {
            if (std::chrono::steady_clock::now() >= deadline) {
                return fail(AdbServiceOperationError::Timeout, AdbIoStatus::Timeout);
            }
            actual = 0;
            io = transport_.read(buffer.data(), buffer.size(), &actual);
            if (io != AdbIoStatus::Ok) { return fail(AdbServiceOperationError::StreamFailure, io); }
            if (std::chrono::steady_clock::now() >= deadline) {
                return fail(AdbServiceOperationError::Timeout, AdbIoStatus::Timeout);
            }
            FastbootResponse response;
            if (!parseFastbootResponse(buffer.data(), actual, &response)) {
                return fail(AdbServiceOperationError::ProtocolFailure);
            }
            switch (response.status) {
                case FastbootStatus::Info:
                    append("(bootloader) "); append(response.payload); append("\n"); break;
                case FastbootStatus::Text:
                    append(response.payload); break;
                case FastbootStatus::Okay:
                    append("\nOKAY");
                    if (!response.payload.empty()) { append(" "); append(response.payload); }
                    append("\n"); return true;
                case FastbootStatus::Fail: {
                    append("FAIL ", true); append(response.payload, true); append("\n", true);
                    std::lock_guard<std::mutex> lock(mutex_);
                    snapshot_.error = AdbServiceOperationError::RemoteFailure;
                    return true;
                }
                case FastbootStatus::Data:
                    return fail(AdbServiceOperationError::ProtocolFailure);
            }
        }
        return fail(AdbServiceOperationError::ProtocolFailure);
    } catch (...) { return fail(AdbServiceOperationError::AllocationFailure); }
}

}
