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

#include "transport/adb_service_operation.hpp"
#include <string_view>

namespace librebug {

// Uses the existing bounded console snapshot; Fastboot has no ADB handshake or channels.
class FastbootOperation final {
public:
    explicit FastbootOperation(AdbByteTransport& transport,
        std::chrono::milliseconds timeout = std::chrono::seconds(10)) noexcept;
    ~FastbootOperation();
    FastbootOperation(const FastbootOperation&) = delete;
    FastbootOperation& operator=(const FastbootOperation&) = delete;
    bool submit(std::string variable) noexcept;
    bool submitReboot(FastbootRebootTarget target) noexcept;
    void cancel() noexcept;
    void join() noexcept;
    AdbServiceOperationSnapshot snapshot() const;
private:
    void run() noexcept;
    bool execute(const std::string& command, bool reboot) noexcept;
    void append(std::string_view text, bool error = false);
    void appendRebootTarget(FastbootRebootTarget target);
    bool fail(AdbServiceOperationError error, AdbIoStatus io = AdbIoStatus::Ok) noexcept;
    AdbByteTransport& transport_;
    std::chrono::milliseconds timeout_;
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    std::thread thread_;
    AdbServiceOperationSnapshot snapshot_;
    std::string command_;
    FastbootRebootTarget rebootTarget_ = FastbootRebootTarget::System;
    bool reboot_ = false;
    bool queued_ = false;
    bool stopping_ = false;
    bool usable_ = true;
};

}
