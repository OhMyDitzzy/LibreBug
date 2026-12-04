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

namespace {

bool isKnownPhysicalBootPartition(std::string_view partition) noexcept {
    if (partition.size() > 2 && partition[partition.size() - 2] == '_' &&
        (partition.back() == 'a' || partition.back() == 'b')) {
        partition.remove_suffix(2);
    }
    constexpr std::string_view known[] = {
        "boot", "init_boot", "vendor_boot", "recovery", "dtbo",
        "vbmeta", "vbmeta_boot", "vbmeta_system", "vbmeta_vendor"
    };
    for (const auto name : known) {
        if (partition == name) { return true; }
    }
    return false;
}

bool isUnknownFastbootVariable(std::string_view message) noexcept {
    std::string normalized;
    try {
        normalized.reserve(message.size());
        for (const unsigned char value : message) {
            normalized.push_back(value >= 'A' && value <= 'Z'
                ? static_cast<char>(value + ('a' - 'A')) : static_cast<char>(value));
        }
    } catch (...) { return false; }
    return normalized.find("variable not found") != std::string::npos ||
        normalized.find("unknown variable") != std::string::npos;
}

}

bool FastbootTransferTimeouts::valid() const noexcept {
    return dataIdle.count() > 0 && dataIdle <= std::chrono::hours(1) &&
        flashIdle.count() > 0 && flashIdle <= std::chrono::hours(2) &&
        total.count() > 0 && total <= std::chrono::hours(24) &&
        total >= dataIdle && total >= flashIdle;
}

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
        flashing_ = false;
        flashDeclined_ = false;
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
        flashing_ = false;
        flashDeclined_ = false;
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
bool FastbootOperation::submitDownload(UniqueFd source, FastbootTransferTimeouts timeouts) noexcept {
    static_assert(sizeof(off_t) >= 8, "Fastboot download requires 64-bit file offsets");
    if (timeout_.count() <= 0 || !timeouts.valid()) { return false; }
    std::uint64_t length = 0;
    if (!fastbootDownloadFileLength(source.get(), &length)) { return false; }
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_ || !usable_ || queued_ || snapshot_.status == AdbServiceOperationStatus::Running) { return false; }
    try {
        command_.clear();
        source_ = std::move(source);
        downloadLength_ = length;
        transferTimeouts_ = timeouts;
        downloading_ = true;
        reboot_ = false;
        flashing_ = false;
        flashDeclined_ = false;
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
bool FastbootOperation::submitFlash(UniqueFd source, std::string partition,
                                    FastbootSlotPolicy slotPolicy, FastbootTransferTimeouts timeouts) noexcept {
    return submitPartition(std::move(source), std::move(partition), slotPolicy, timeouts, false);
}
bool FastbootOperation::submitErase(std::string partition, FastbootSlotPolicy slotPolicy,
                                    FastbootTransferTimeouts timeouts) noexcept {
    return submitPartition(UniqueFd{}, std::move(partition), slotPolicy, timeouts, true);
}
bool FastbootOperation::submitPartition(UniqueFd source, std::string partition,
    FastbootSlotPolicy slotPolicy, FastbootTransferTimeouts timeouts, bool erasing) noexcept {
    static_assert(sizeof(off_t) >= 8, "Fastboot flash requires 64-bit file offsets");
    if (timeout_.count() <= 0 || !timeouts.valid() || !validFastbootPartition(partition) ||
        (slotPolicy != FastbootSlotPolicy::Current && slotPolicy != FastbootSlotPolicy::All)) { return false; }
    std::uint64_t length = 0;
    if (!erasing && !fastbootDownloadFileLength(source.get(), &length)) { return false; }
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_ || !usable_ || queued_ || snapshot_.status == AdbServiceOperationStatus::Running) { return false; }
    try {
        command_ = std::move(partition);
        source_ = std::move(source);
        downloadLength_ = length;
        transferTimeouts_ = timeouts;
        flashSlotPolicy_ = slotPolicy;
        flashConfirmed_ = false;
        flashDecisionMade_ = false;
        flashDeclined_ = false;
        flashing_ = true;
        downloading_ = false;
        reboot_ = false;
        snapshot_ = {};
        snapshot_.kind = erasing ? AdbOperationKind::FastbootErase : AdbOperationKind::FastbootFlash;
        snapshot_.status = AdbServiceOperationStatus::Running;
        snapshot_.transferLength = length;
        snapshot_.transferLengthKnown = !erasing;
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
bool FastbootOperation::confirmFlash(bool approve) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_ || (snapshot_.kind != AdbOperationKind::FastbootFlash &&
                      snapshot_.kind != AdbOperationKind::FastbootErase) ||
        snapshot_.status != AdbServiceOperationStatus::Running ||
        (!snapshot_.fastbootFlashAwaitingConfirmation && !snapshot_.fastbootFlashCommitReady) ||
        flashDecisionMade_) { return false; }
    flashConfirmed_ = approve;
    if (!approve && snapshot_.fastbootFlashAwaitingConfirmation && !snapshot_.fastbootFlashCommitReady) {
        flashDeclined_ = true;
    }
    flashDecisionMade_ = true;
    changed_.notify_all();
    return true;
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
        const auto flashing = flashing_;
        const bool erasing = snapshot_.kind == AdbOperationKind::FastbootErase;
        const auto slotPolicy = flashSlotPolicy_;
        const auto length = downloadLength_;
        const auto timeouts = transferTimeouts_;
        auto source = std::move(source_);
        downloading_ = false;
        flashing_ = false;
        queued_ = false;
        lock.unlock();
        const bool reusable = flashing ? executePartition(std::move(source), length, command, slotPolicy, timeouts, erasing) :
            downloading ? executeDownload(std::move(source), length, timeouts) : execute(command, reboot);
        // A failed exchange may leave unread replies. Never reuse it for another command.
        if (!reusable) { transport_.cancel(); }
        lock.lock();
        usable_ = usable_ && reusable;
        snapshot_.status = stopping_ ? AdbServiceOperationStatus::Cancelled :
            flashDeclined_ ? AdbServiceOperationStatus::Cancelled :
            snapshot_.error == AdbServiceOperationError::None ? AdbServiceOperationStatus::Complete :
                AdbServiceOperationStatus::Failed;
    }
}

bool FastbootOperation::readDownloadReady(std::uint64_t length,
    std::chrono::steady_clock::time_point deadline, std::chrono::milliseconds idleTimeout,
    bool* remoteFailure) noexcept {
    try {
        *remoteFailure = false;
        std::array<std::uint8_t, 256> packet{};
        for (std::size_t count = 0; count < 4096; ++count) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) { return fail(AdbServiceOperationError::Timeout, AdbIoStatus::Timeout); }
            transport_.setDeadline(std::min(deadline, now + idleTimeout));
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
            } else if (response.status == FastbootStatus::Data && response.dataLength == length) {
                return true;
            } else {
                return fail(AdbServiceOperationError::ProtocolFailure);
            }
        }
        return fail(AdbServiceOperationError::ProtocolFailure);
    } catch (...) { return fail(AdbServiceOperationError::AllocationFailure); }
}

bool FastbootOperation::executeDownload(UniqueFd source, std::uint64_t length,
                                        const FastbootTransferTimeouts& timeouts) noexcept {
    try {
        auto failSource = [this]() {
            append("Could not read the selected image.\n", true);
            return fail(AdbServiceOperationError::SourceIo);
        };
        const auto setIoDeadline = [this, &timeouts](std::chrono::steady_clock::time_point totalDeadline) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= totalDeadline) { return false; }
            transport_.setDeadline(std::min(totalDeadline, now + timeouts.dataIdle));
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
        const auto transferDeadline = std::chrono::steady_clock::now() + timeouts.total;
        if (!writeExact(reinterpret_cast<const std::uint8_t*>(command), static_cast<std::size_t>(commandLength),
                        transferDeadline, nullptr)) { return false; }
        if (!readDownloadReady(length, transferDeadline, timeouts.dataIdle, &remoteFailure)) { return remoteFailure; }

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
            std::size_t actual = 0;
            const auto io = setIoDeadline(transferDeadline)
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

bool FastbootOperation::executePartition(UniqueFd source, std::uint64_t length,
                                     const std::string& partition,
                                     FastbootSlotPolicy slotPolicy, const FastbootTransferTimeouts& timeouts, bool erasing) noexcept {
    try {
        using Clock = std::chrono::steady_clock;
        auto invalid = [this](std::string_view message) {
            append(message, true);
            std::lock_guard<std::mutex> lock(mutex_);
            snapshot_.error = AdbServiceOperationError::InvalidArgument;
            return true;
        };
        auto writeExact = [this](std::string_view command, Clock::time_point deadline) {
            if (std::chrono::steady_clock::now() >= deadline) {
                return fail(AdbServiceOperationError::Timeout, AdbIoStatus::Timeout);
            }
            transport_.setDeadline(std::min(deadline, std::chrono::steady_clock::now() + std::chrono::seconds(10)));
            std::size_t actual = 0;
            const auto io = transport_.write(reinterpret_cast<const std::uint8_t*>(command.data()), command.size(), &actual);
            if (io != AdbIoStatus::Ok || actual != command.size()) {
                return fail(AdbServiceOperationError::StreamFailure, io);
            }
            return true;
        };
        auto finalResponse = [this](Clock::time_point deadline, std::string* payload,
                                    bool* remoteFailure, std::string* remoteFailurePayload,
                                    std::chrono::milliseconds idleTimeout) {
            std::array<std::uint8_t, 256> packet{};
            for (std::size_t count = 0; count < 4096; ++count) {
                const auto now = Clock::now();
                if (now >= deadline) { return fail(AdbServiceOperationError::Timeout, AdbIoStatus::Timeout); }
                transport_.setDeadline(std::min(deadline, now + idleTimeout));
                std::size_t actual = 0;
                const auto io = transport_.read(packet.data(), packet.size(), &actual);
                if (io != AdbIoStatus::Ok) { return fail(AdbServiceOperationError::StreamFailure, io); }
                if (Clock::now() >= deadline) { return fail(AdbServiceOperationError::Timeout, AdbIoStatus::Timeout); }
                FastbootResponse response;
                if (!parseFastbootResponse(packet.data(), actual, &response)) {
                    return fail(AdbServiceOperationError::ProtocolFailure);
                }
                if (response.status == FastbootStatus::Info) {
                    append("(bootloader) "); append(response.payload); append("\n");
                } else if (response.status == FastbootStatus::Text) {
                    append(response.payload);
                } else if (response.status == FastbootStatus::Okay) {
                    payload->assign(response.payload);
                    return true;
                } else if (response.status == FastbootStatus::Fail) {
                    *remoteFailure = true;
                    if (remoteFailurePayload != nullptr) {
                        remoteFailurePayload->assign(response.payload);
                    } else {
                        append("FAIL ", true); append(response.payload, true); append("\n", true);
                        std::lock_guard<std::mutex> lock(mutex_);
                        snapshot_.error = AdbServiceOperationError::RemoteFailure;
                    }
                    return false;
                } else {
                    return fail(AdbServiceOperationError::ProtocolFailure);
                }
            }
            return fail(AdbServiceOperationError::ProtocolFailure);
        };
        auto query = [&](std::string_view variable, std::string* value, bool* remoteFailure,
                         std::string* remoteFailurePayload) {
            *remoteFailure = false;
            if (remoteFailurePayload != nullptr) { remoteFailurePayload->clear(); }
            std::string command = "getvar:";
            command.append(variable);
            const auto deadline = Clock::now() + timeout_;
            if (!writeExact(command, deadline)) { return false; }
            if (!finalResponse(deadline, value, remoteFailure, remoteFailurePayload, timeout_)) { return false; }
            append("(host) "); append(variable); append(": "); append(*value); append("\n");
            return true;
        };
        auto parseYesNo = [](std::string_view value, bool* parsed) {
            if (value == "yes" || value == "true" || value == "1") { *parsed = true; return true; }
            if (value == "no" || value == "false" || value == "0") { *parsed = false; return true; }
            return false;
        };
        struct stat before{};
        if (!erasing && (source.get() < 0 || fstat(source.get(), &before) != 0 || !S_ISREG(before.st_mode) ||
            before.st_size <= 0 || static_cast<std::uint64_t>(before.st_size) != length)) {
            return invalid("Selected image is not a stable regular file.");
        }
        const auto sourceUnchanged = [&]() {
            struct stat current{};
            return fstat(source.get(), &current) == 0 && S_ISREG(current.st_mode) &&
                current.st_dev == before.st_dev && current.st_ino == before.st_ino &&
                current.st_size == before.st_size && current.st_mtim.tv_sec == before.st_mtim.tv_sec &&
                current.st_mtim.tv_nsec == before.st_mtim.tv_nsec && current.st_ctim.tv_sec == before.st_ctim.tv_sec &&
                current.st_ctim.tv_nsec == before.st_ctim.tv_nsec;
        };
        bool remoteFailure = false;
        std::string value;
        if (!erasing) {
            std::array<std::uint8_t, 4> magic{};
            std::size_t magicBytes = 0;
            while (magicBytes < magic.size()) {
                const auto result = pread(source.get(), magic.data() + magicBytes, magic.size() - magicBytes,
                    static_cast<off_t>(magicBytes));
                if (result < 0 && errno == EINTR) { continue; }
                if (result <= 0) { return invalid("Could not inspect the selected image."); }
                magicBytes += static_cast<std::size_t>(result);
            }
            if (!sourceUnchanged()) {
                return invalid("Could not inspect the selected image.");
            }
            if (magic == std::array<std::uint8_t, 4>{0x3a, 0xff, 0x26, 0xed}) {
                return invalid("Android sparse images are not supported yet. No partition data was sent.");
            }
            const auto asciiLower = [](char value) {
                return value >= 'A' && value <= 'Z' ? static_cast<char>(value + ('a' - 'A')) : value;
            };
            bool isSuperPartition = false;
            for (const std::string_view reserved : {"super", "super_a", "super_b"}) {
                if (partition.size() != reserved.size()) { continue; }
                isSuperPartition = true;
                for (std::size_t index = 0; index < partition.size(); ++index) {
                    if (asciiLower(partition[index]) != reserved[index]) {
                        isSuperPartition = false;
                        break;
                    }
                }
                if (isSuperPartition) { break; }
            }
            if (isSuperPartition) {
                return invalid("The super partition needs a separate metadata-aware workflow. No data was sent.");
            }

            std::uint64_t downloadLimit = 0;
            if (!query("max-download-size", &value, &remoteFailure, nullptr)) { return remoteFailure; }
            if (!parseFastbootMaxDownloadSize(value, &downloadLimit)) {
                return invalid("Target returned an invalid max-download-size. No partition data was sent.");
            }
            if (length > downloadLimit || length > std::numeric_limits<std::uint32_t>::max()) {
                return invalid("Image exceeds the target download limit. No partition data was sent.");
            }
        }

        std::vector<std::string> targets;
        const bool explicitSlot = partition.size() >= 2 && partition[partition.size() - 2] == '_' &&
            (partition.back() == 'a' || partition.back() == 'b');
        FastbootSlotSupport slotSupport = FastbootSlotSupport::Unknown;
        std::string currentSlot;
        if (!explicitSlot) {
            value.clear();
            if (!query("has-slot:" + partition, &value, &remoteFailure, nullptr)) { return remoteFailure; }
            bool hasSlot = false;
            if (!parseYesNo(value, &hasSlot)) {
                return invalid("Target returned an unknown has-slot value. No partition data was sent.");
            }
            slotSupport = hasSlot ? FastbootSlotSupport::Yes : FastbootSlotSupport::No;
            if (hasSlot && slotPolicy == FastbootSlotPolicy::Current) {
                if (!query("current-slot", &currentSlot, &remoteFailure, nullptr)) { return remoteFailure; }
                if (currentSlot != "a" && currentSlot != "b") {
                    return invalid("Target returned an unsupported current-slot value. No partition data was sent.");
                }
            }
        }
        if (!resolveFastbootPartitionTargets(partition, slotPolicy, slotSupport, currentSlot, &targets)) {
            return invalid("Could not resolve the requested partition slot. No partition data was sent.");
        }

        struct TargetInfo { std::string name; std::uint64_t size; bool logical; };
        std::vector<TargetInfo> plan;
        plan.reserve(targets.size());
        bool hasLogical = false;
        for (const auto& target : targets) {
            if (!validFastbootPartition(target)) {
                return invalid("Resolved partition name exceeds the command limit. No partition command was sent.");
            }
            value.clear();
            bool logical = false;
            std::string logicalQueryFailure;
            if (!query("is-logical:" + target, &value, &remoteFailure, &logicalQueryFailure)) {
                if (!remoteFailure) { return false; }
                if (!isUnknownFastbootVariable(logicalQueryFailure)) {
                    append("FAIL ", true); append(logicalQueryFailure, true); append("\n", true);
                    std::lock_guard<std::mutex> lock(mutex_);
                    snapshot_.error = AdbServiceOperationError::RemoteFailure;
                    return true;
                }
                if (!isKnownPhysicalBootPartition(target) && !(erasing &&
                    (target == "userdata" || target == "cache" || target == "metadata" || target == "super"))) {
                    return invalid("Target does not support is-logical; refusing an unclassified partition. No partition command was sent.");
                }
                append("[i] Target does not support is-logical; treating "); append(target);
                append(erasing ? " as a physical partition.\n" : " as a physical boot partition.\n");
                logical = false;
            } else if (!parseYesNo(value, &logical)) {
                return invalid("Target returned an unknown is-logical value. No partition data was sent.");
            }
            hasLogical = hasLogical || logical;
            plan.push_back({target, 0, logical});
        }
        bool userspace = false;
        if (hasLogical) {
            value.clear();
            if (!query("is-userspace", &value, &remoteFailure, nullptr)) { return remoteFailure; }
            if (!parseYesNo(value, &userspace) || !userspace) {
                return invalid("Logical partitions require fastbootd. Run fastboot reboot fastboot first.");
            }
        }
        for (auto& target : plan) {
            value.clear();
            if (!query("partition-size:" + target.name, &value, &remoteFailure, nullptr)) { return remoteFailure; }
            if (!parseFastbootPartitionSize(value, &target.size)) {
                return invalid("Target did not report a valid partition size. No partition data was sent.");
            }
            if (length > target.size) {
                return invalid("Image is larger than " + target.name + " (image: " + std::to_string(length) +
                    " bytes; partition: " + std::to_string(target.size) + " bytes). No partition data was sent.");
            }
        }
        if (length > std::numeric_limits<std::uint64_t>::max() / plan.size()) {
            return invalid("Flash plan size overflowed. No partition data was sent.");
        }
        if (!erasing) {
            std::lock_guard<std::mutex> lock(mutex_);
            snapshot_.transferLength = length * plan.size();
            snapshot_.transferLengthKnown = true;
        }
        append(erasing ? "[i] Erase plan for " : "[i] Flash plan for "); append(partition); append(":\n");
        for (const auto& target : plan) {
            append("[i] "); append(target.name); append(" · ");
            append(std::to_string(target.size)); append(" bytes · ");
            append(target.logical ? "logical" : "physical");
            append(target.logical ? " · fastbootd\n" : "\n");
        }
        if (!erasing) {
            append("[i] Image size: "); append(std::to_string(length)); append(" bytes\n");
            append("[i] Android sparse and super images are not accepted by this raw flash path.\n");
        }
        append(erasing ? "[i] Timeouts: erase " : "[i] Timeouts: data ");
        if (!erasing) {
            append(std::to_string(timeouts.dataIdle.count() / 1000)); append("s, flash ");
        }
        append(std::to_string(timeouts.flashIdle.count() / 1000));
        append("s, total "); append(std::to_string(timeouts.total.count() / 1000)); append("s\n");
        append(erasing ? "[i] Erase removes partition contents; it does not format a filesystem.\n"
                         "[i] Confirm to erase the listed partition(s).\n"
                       : "[i] Confirm to write the listed partition(s).\n");
        {
            std::unique_lock<std::mutex> lock(mutex_);
            snapshot_.fastbootFlashAwaitingConfirmation = true;
            changed_.notify_all();
            const bool decided = changed_.wait_for(lock, std::chrono::minutes(10), [this] {
                return flashDecisionMade_ || stopping_;
            });
            snapshot_.fastbootFlashAwaitingConfirmation = false;
            if (!decided) {
                snapshot_.error = AdbServiceOperationError::InvalidArgument;
                lock.unlock();
                append(erasing ? "Erase confirmation expired. No erase command was sent.\n"
                               : "Flash confirmation expired. No partition data was sent.\n", true);
                return true;
            }
            if (stopping_) { return false; }
            if (!flashConfirmed_) {
                snapshot_.error = AdbServiceOperationError::InvalidArgument;
                lock.unlock();
                append(erasing ? "Erase cancelled. No erase command was sent.\n"
                               : "Flash cancelled. No partition data was sent.\n");
                return true;
            }
        }
        if (!erasing && !sourceUnchanged()) {
            return invalid("Image changed while awaiting confirmation. No partition data was sent.");
        }

        const auto totalDeadline = Clock::now() + timeouts.total;
        for (const auto& target : plan) {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                snapshot_.fastbootCommandDelivery = FastbootCommandDelivery::NotStarted;
            }
            if (!erasing) {
                std::uint64_t sent = 0;
                const auto beforeFlashFailure = [&](std::string_view stage, bool reusable) {
                    append(stage, true); append(" stopped after ", true); append(std::to_string(sent), true);
                    append("/", true); append(std::to_string(length), true); append(" image bytes for ", true);
                    append(target.name, true); append(". No flash command was sent for this partition.\n", true);
                    return reusable;
                };
                char downloadCommand[18]{};
                const int commandLength = std::snprintf(downloadCommand, sizeof(downloadCommand), "download:%08x",
                    static_cast<unsigned>(length));
                if (commandLength != 17) { return fail(AdbServiceOperationError::InvalidArgument); }
                append("[*] Sending "); append(std::to_string(length)); append(" bytes to bootloader RAM...\n");
                if (!writeExact(std::string_view(downloadCommand, 17), totalDeadline)) {
                    return beforeFlashFailure("Download command", false);
                }
                append("[i] Waiting for bootloader DATA response...\n");
                if (!readDownloadReady(length, totalDeadline, timeouts.dataIdle, &remoteFailure)) {
                    return beforeFlashFailure("Waiting for DATA", remoteFailure);
                }
                append("[i] Bootloader accepted download; sending image data...\n");
                std::array<std::uint8_t, 64 * 1024> buffer{};
                std::uint64_t offset = 0;
                while (offset < length) {
                    if (Clock::now() >= totalDeadline) {
                        return beforeFlashFailure("Sending image data", fail(AdbServiceOperationError::Timeout, AdbIoStatus::Timeout));
                    }
                    const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(buffer.size(), length - offset));
                    std::size_t readCount = 0;
                    while (readCount < count) {
                        const auto result = pread(source.get(), buffer.data() + readCount, count - readCount,
                            static_cast<off_t>(offset + readCount));
                        if (result < 0 && errno == EINTR) { continue; }
                        if (result <= 0) {
                            return beforeFlashFailure("Reading image data", fail(AdbServiceOperationError::SourceIo));
                        }
                        readCount += static_cast<std::size_t>(result);
                    }
                    std::size_t actual = 0;
                    transport_.setDeadline(std::min(totalDeadline, Clock::now() + timeouts.dataIdle));
                    const auto io = transport_.write(buffer.data(), count, &actual);
                    if (actual > count) { return fail(AdbServiceOperationError::ProtocolFailure); }
                    sent += actual;
                    {
                        std::lock_guard<std::mutex> lock(mutex_);
                        snapshot_.transferBytes += actual;
                    }
                    if (io != AdbIoStatus::Ok || actual != count) {
                        return beforeFlashFailure("Sending image data", fail(AdbServiceOperationError::StreamFailure, io));
                    }
                    offset += count;
                }
                value.clear();
                remoteFailure = false;
                append("[i] Sent "); append(std::to_string(sent)); append("/"); append(std::to_string(length));
                append(" bytes; waiting for download OKAY...\n");
                if (!finalResponse(totalDeadline, &value, &remoteFailure, nullptr, timeouts.dataIdle)) {
                    return beforeFlashFailure("Waiting for download OKAY", remoteFailure);
                }
                append("[*] Sending image to bootloader RAM... OKAY\n");
                if (!sourceUnchanged()) {
                    append("Image changed during transfer; the partition was not flashed.\n", true);
                    return fail(AdbServiceOperationError::SourceIo);
                }
                {
                    std::unique_lock<std::mutex> lock(mutex_);
                    flashDecisionMade_ = false;
                    flashConfirmed_ = false;
                    snapshot_.fastbootFlashCommitReady = true;
                    ++snapshot_.fastbootFlashCommitSequence;
                    changed_.notify_all();
                    const bool decided = changed_.wait_for(lock, std::chrono::seconds(30), [this] {
                        return flashDecisionMade_ || stopping_;
                    });
                    snapshot_.fastbootFlashCommitReady = false;
                    if (stopping_) { return false; }
                    if (!decided || !flashConfirmed_) {
                        snapshot_.error = AdbServiceOperationError::ProviderIo;
                        lock.unlock();
                        append("Image provider validation failed before the partition write. The partition was not flashed.\n", true);
                        return true;
                    }
                }
            }
            // Do not start a partition write with less than its full response window remaining.
            if (Clock::now() + std::chrono::seconds(10) + timeouts.flashIdle > totalDeadline) {
                return invalid(erasing ? "Not enough total timeout remains for the erase response. No erase command was sent for the current partition."
                                       : "Not enough total timeout remains for the flash response. No flash command was sent for the current partition.");
            }
            append(erasing ? "[*] Erasing " : "[*] Flashing "); append(target.name); append("...\n");
            const std::string partitionCommand = (erasing ? "erase:" : "flash:") + target.name;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                snapshot_.fastbootCommandDelivery = FastbootCommandDelivery::MayHaveBeenSent;
            }
            if (!writeExact(partitionCommand, totalDeadline)) { return false; }
            {
                std::lock_guard<std::mutex> lock(mutex_);
                snapshot_.fastbootCommandDelivery = FastbootCommandDelivery::Sent;
            }
            value.clear();
            remoteFailure = false;
            if (!finalResponse(totalDeadline, &value, &remoteFailure, nullptr, timeouts.flashIdle)) { return remoteFailure; }
            {
                std::lock_guard<std::mutex> lock(mutex_);
                snapshot_.fastbootCommandDelivery = FastbootCommandDelivery::OkayReceived;
            }
            append(erasing ? "[*] Erasing " : "[*] Flashing "); append(target.name); append("... OKAY\n");
        }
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
