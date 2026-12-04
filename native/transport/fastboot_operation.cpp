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

#include "transport/fastboot_operation.hpp"
#include "protocol/fastboot.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <limits>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace librebug {

bool fastbootDownloadFileLength(int fd, std::uint64_t* length) noexcept {
    if (fd < 0 || length == nullptr) { return false; }
    struct stat metadata{};
    const int flags = fcntl(fd, F_GETFL);
    if (flags < 0 || (flags & O_ACCMODE) == O_WRONLY || fstat(fd, &metadata) != 0 ||
        !S_ISREG(metadata.st_mode) || metadata.st_size <= 0 ||
        static_cast<std::uint64_t>(metadata.st_size) > std::numeric_limits<std::uint32_t>::max()) { return false; }
    *length = static_cast<std::uint64_t>(metadata.st_size);
    return true;
}

FastbootOperation::FastbootOperation(AdbByteTransport& transport,
    std::chrono::milliseconds timeout) noexcept : transport_(transport), timeout_(timeout) {
    snapshot_.kind = AdbOperationKind::FastbootGetvar;
}
FastbootOperation::~FastbootOperation() { cancel(); join(); }

bool FastbootOperation::submit(std::string variable) noexcept {
    if (!validFastbootVariable(variable) || timeout_.count() <= 0) { return false; }
    std::string command;
    try { command = "getvar:" + variable; } catch (...) { return false; }
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_ || !usable_ || queued_ || snapshot_.status == AdbServiceOperationStatus::Running) { return false; }
    try {
        command_ = std::move(command);
        reboot_ = false;
        downloading_ = false;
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
bool FastbootOperation::submitReboot(FastbootRebootTarget target) noexcept {
    if (timeout_.count() <= 0) { return false; }
    std::string command;
    if (!fastbootRebootCommand(target, &command)) { return false; }
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_ || !usable_ || queued_ || snapshot_.status == AdbServiceOperationStatus::Running) { return false; }
    try {
        command_ = std::move(command);
        rebootTarget_ = target;
        reboot_ = true;
        downloading_ = false;
        snapshot_ = {};
        snapshot_.kind = AdbOperationKind::FastbootReboot;
        snapshot_.fastbootRebootTarget = target;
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
bool FastbootOperation::submitDownload(UniqueFd source) noexcept {
    static_assert(sizeof(off_t) >= 8, "Fastboot download requires 64-bit file offsets");
    if (timeout_.count() <= 0) { return false; }
    std::uint64_t length = 0;
    if (!fastbootDownloadFileLength(source.get(), &length)) { return false; }
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_ || !usable_ || queued_ || snapshot_.status == AdbServiceOperationStatus::Running) { return false; }
    try {
        command_.clear();
        source_ = std::move(source);
        downloadLength_ = length;
        downloading_ = true;
        reboot_ = false;
        snapshot_ = {};
        snapshot_.kind = AdbOperationKind::FastbootDownload;
        snapshot_.status = AdbServiceOperationStatus::Running;
        snapshot_.transferLength = length;
        snapshot_.transferLengthKnown = true;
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
void FastbootOperation::cancel() noexcept {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
        usable_ = false;
        changed_.notify_all();
    }
    transport_.cancel();
}
void FastbootOperation::join() noexcept { if (thread_.joinable()) { thread_.join(); } }
AdbServiceOperationSnapshot FastbootOperation::snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return snapshot_;
}
void FastbootOperation::append(std::string_view text, bool error) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto& output = error ? snapshot_.stderrBytes : snapshot_.stdoutBytes;
    for (const unsigned char c : text) {
        if (output.size() == 65536) { snapshot_.outputTruncated = true; break; }
        // Keep diagnostics legible without interpreting terminal escapes or other controls.
        output.push_back(c == '\n' || c == '\r' || c == '\t' || (c >= 0x20 && c != 0x7f) ? c : '?');
    }
}
void FastbootOperation::appendRebootTarget(FastbootRebootTarget target) {
    switch (target) {
        case FastbootRebootTarget::System: append("system"); break;
        case FastbootRebootTarget::Bootloader: append("bootloader"); break;
        case FastbootRebootTarget::Fastbootd: append("fastbootd"); break;
    }
}
bool FastbootOperation::fail(AdbServiceOperationError error, AdbIoStatus io) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    snapshot_.error = error;
    snapshot_.streamError = io == AdbIoStatus::Detached ? AdbStreamError::Detached :
        io == AdbIoStatus::Timeout ? AdbStreamError::Timeout :
        io == AdbIoStatus::Cancelled ? AdbStreamError::Cancelled : AdbStreamError::TransportError;
    return false;
}
void FastbootOperation::run() noexcept {
    std::unique_lock<std::mutex> lock(mutex_);
    for (;;) {
        changed_.wait(lock, [this] { return queued_ || stopping_; });
        if (stopping_) {
            if (snapshot_.status == AdbServiceOperationStatus::Running) {
                snapshot_.status = AdbServiceOperationStatus::Cancelled;
            }
            return;
        }
        auto command = std::move(command_);
        const auto reboot = reboot_;
        const auto downloading = downloading_;
        const auto length = downloadLength_;
        auto source = std::move(source_);
        downloading_ = false;
        queued_ = false;
        lock.unlock();
        const bool reusable = downloading ? executeDownload(std::move(source), length) : execute(command, reboot);
        // A failed exchange may leave unread replies. Never reuse it for another command.
        if (!reusable) { transport_.cancel(); }
        lock.lock();
        usable_ = usable_ && reusable;
        snapshot_.status = stopping_ ? AdbServiceOperationStatus::Cancelled :
            snapshot_.error == AdbServiceOperationError::None ? AdbServiceOperationStatus::Complete :
                AdbServiceOperationStatus::Failed;
    }
}

bool FastbootOperation::executeDownload(UniqueFd source, std::uint64_t length) noexcept {
    try {
        auto failSource = [this]() {
            append("Could not read the selected image.\n", true);
            return fail(AdbServiceOperationError::SourceIo);
        };
        const auto setIoDeadline = [this](std::chrono::steady_clock::time_point totalDeadline) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= totalDeadline) { return false; }
            transport_.setDeadline(std::min(totalDeadline, now + std::chrono::seconds(10)));
            return true;
        };
        const auto writeExact = [this, &setIoDeadline](const std::uint8_t* data, std::size_t size,
                                                       std::chrono::steady_clock::time_point deadline,
                                                       std::size_t* transferred) {
            if (!setIoDeadline(deadline)) { return fail(AdbServiceOperationError::Timeout, AdbIoStatus::Timeout); }
            std::size_t actual = 0;
            const auto io = transport_.write(data, size, &actual);
            if (transferred != nullptr) { *transferred = actual; }
            if (io != AdbIoStatus::Ok || actual != size) {
                return fail(AdbServiceOperationError::StreamFailure, io);
            }
            return true;
        };
        const auto readFinalStatus = [this, &setIoDeadline](std::chrono::steady_clock::time_point deadline,
                                                           std::string* payload, bool* remoteFailure) {
            std::array<std::uint8_t, 256> packet{};
            for (std::size_t responses = 0; responses < 4096; ++responses) {
                if (!setIoDeadline(deadline)) { return fail(AdbServiceOperationError::Timeout, AdbIoStatus::Timeout); }
                std::size_t actual = 0;
                const auto io = transport_.read(packet.data(), packet.size(), &actual);
                if (io != AdbIoStatus::Ok) { return fail(AdbServiceOperationError::StreamFailure, io); }
                if (std::chrono::steady_clock::now() >= deadline) {
                    return fail(AdbServiceOperationError::Timeout, AdbIoStatus::Timeout);
                }
                FastbootResponse response;
                if (!parseFastbootResponse(packet.data(), actual, &response)) {
                    return fail(AdbServiceOperationError::ProtocolFailure);
                }
                if (response.status == FastbootStatus::Info) {
                    append("(bootloader) "); append(response.payload); append("\n");
                } else if (response.status == FastbootStatus::Text) {
                    append(response.payload);
                } else if (response.status == FastbootStatus::Fail) {
                    append("FAIL ", true); append(response.payload, true); append("\n", true);
                    std::lock_guard<std::mutex> lock(mutex_);
                    snapshot_.error = AdbServiceOperationError::RemoteFailure;
                    *remoteFailure = true;
                    return false;
                } else if (response.status == FastbootStatus::Okay) {
                    payload->assign(response.payload);
                    return true;
                } else {
                    return fail(AdbServiceOperationError::ProtocolFailure);
                }
            }
            return fail(AdbServiceOperationError::ProtocolFailure);
        };

        struct stat initial{};
        if (source.get() < 0 || fstat(source.get(), &initial) != 0 || !S_ISREG(initial.st_mode) ||
            initial.st_size <= 0 || static_cast<std::uint64_t>(initial.st_size) != length) { return failSource(); }
        const auto queryDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        constexpr std::string_view maxCommand = "getvar:max-download-size";
        if (!writeExact(reinterpret_cast<const std::uint8_t*>(maxCommand.data()), maxCommand.size(),
                        queryDeadline, nullptr)) { return false; }
        std::string maxPayload;
        bool remoteFailure = false;
        if (!readFinalStatus(queryDeadline, &maxPayload, &remoteFailure)) { return remoteFailure; }
        std::uint64_t targetLimit = 0;
        if (!parseFastbootMaxDownloadSize(maxPayload, &targetLimit)) {
            append("Target returned an invalid max-download-size value.\n", true);
            return fail(AdbServiceOperationError::ProtocolFailure);
        }
        if (length > targetLimit || length > std::numeric_limits<std::uint32_t>::max()) {
            append("Image is larger than the target's advertised download limit.\n", true);
            std::lock_guard<std::mutex> lock(mutex_);
            snapshot_.error = AdbServiceOperationError::InvalidArgument;
            return true;
        }

        struct stat current{};
        if (fstat(source.get(), &current) != 0 || current.st_size <= 0 ||
            static_cast<std::uint64_t>(current.st_size) != length) { return failSource(); }
        char command[18]{};
        const int commandLength = std::snprintf(command, sizeof(command), "download:%08x",
            static_cast<unsigned>(length));
        if (commandLength != 17) { return fail(AdbServiceOperationError::InvalidArgument); }
        const auto transferDeadline = std::chrono::steady_clock::now() + std::chrono::minutes(30);
        if (!writeExact(reinterpret_cast<const std::uint8_t*>(command), static_cast<std::size_t>(commandLength),
                        transferDeadline, nullptr)) { return false; }
        std::array<std::uint8_t, 256> packet{};
        if (!setIoDeadline(transferDeadline)) { return fail(AdbServiceOperationError::Timeout, AdbIoStatus::Timeout); }
        std::size_t actual = 0;
        auto io = transport_.read(packet.data(), packet.size(), &actual);
        if (io != AdbIoStatus::Ok) { return fail(AdbServiceOperationError::StreamFailure, io); }
        if (std::chrono::steady_clock::now() >= transferDeadline) {
            return fail(AdbServiceOperationError::Timeout, AdbIoStatus::Timeout);
        }
        FastbootResponse dataResponse;
        if (!parseFastbootResponse(packet.data(), actual, &dataResponse) || dataResponse.status != FastbootStatus::Data ||
            dataResponse.dataLength != length) { return fail(AdbServiceOperationError::ProtocolFailure); }

        std::array<std::uint8_t, 64 * 1024> buffer{};
        std::uint64_t offset = 0;
        while (offset < length) {
            if (std::chrono::steady_clock::now() >= transferDeadline) {
                return fail(AdbServiceOperationError::Timeout, AdbIoStatus::Timeout);
            }
            const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(buffer.size(), length - offset));
            std::size_t readCount = 0;
            while (readCount < count) {
                const auto result = pread(source.get(), buffer.data() + readCount, count - readCount,
                    static_cast<off_t>(offset + readCount));
                if (result < 0 && errno == EINTR) { continue; }
                if (result <= 0) { return failSource(); }
                readCount += static_cast<std::size_t>(result);
            }
            actual = 0;
            io = setIoDeadline(transferDeadline)
                ? transport_.write(buffer.data(), count, &actual) : AdbIoStatus::Timeout;
            if (actual > count) { return fail(AdbServiceOperationError::ProtocolFailure); }
            {
                std::lock_guard<std::mutex> lock(mutex_);
                snapshot_.transferBytes += actual;
            }
            if (io != AdbIoStatus::Ok || actual != count) {
                return fail(AdbServiceOperationError::StreamFailure, io);
            }
            offset += count;
        }
        struct stat finalMetadata{};
        const bool sourceChanged = fstat(source.get(), &finalMetadata) != 0 ||
            finalMetadata.st_size < 0 || static_cast<std::uint64_t>(finalMetadata.st_size) != length;
        std::string finalPayload;
        remoteFailure = false;
        if (!readFinalStatus(transferDeadline, &finalPayload, &remoteFailure)) { return remoteFailure; }
        if (sourceChanged) { return failSource(); }
        return true;
    } catch (...) { return fail(AdbServiceOperationError::AllocationFailure); }
}
bool FastbootOperation::execute(const std::string& command, bool reboot) noexcept {
    try {
        const auto deadline = std::chrono::steady_clock::now() + timeout_;
        transport_.setDeadline(deadline);
        std::size_t actual = 0;
        if (reboot) {
            append("[i] Starting reboot to ");
            appendRebootTarget(rebootTarget_);
            append("\n[*] Sending ");
            append(command);
            append("...");
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (reboot) { snapshot_.fastbootCommandDelivery = FastbootCommandDelivery::MayHaveBeenSent; }
        }
        auto io = transport_.write(reinterpret_cast<const std::uint8_t*>(command.data()), command.size(), &actual);
        if (io != AdbIoStatus::Ok || actual != command.size()) {
            return fail(AdbServiceOperationError::StreamFailure, io);
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (reboot) { snapshot_.fastbootCommandDelivery = FastbootCommandDelivery::Sent; }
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
                    if (reboot) {
                        {
                            std::lock_guard<std::mutex> lock(mutex_);
                            snapshot_.fastbootCommandDelivery = FastbootCommandDelivery::OkayReceived;
                        }
                        append(" OKAY");
                        if (!response.payload.empty()) { append(" "); append(response.payload); }
                        append("\n");
                    } else {
                        append("\nOKAY");
                        if (!response.payload.empty()) { append(" "); append(response.payload); }
                        append("\n");
                    }
                    return !reboot;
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
