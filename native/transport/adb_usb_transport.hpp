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

#include "protocol/adb_stream.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace librebug {

enum class UsbBulkWriteMode { AdbStream, FastbootCommand };

class AdbBulkTransferBackend {
public:
    using Completion = void (*)(void*, AdbIoStatus, std::size_t) noexcept;

    virtual ~AdbBulkTransferBackend() = default;
    virtual bool start() noexcept = 0;
    // Completion is delivered by poll(), never inline from submit().
    virtual int submit(bool write, std::uint8_t* buffer, std::size_t length,
                       unsigned int timeoutMs, Completion completion,
                       void* completionContext) noexcept = 0;
    virtual int cancel() noexcept = 0;
    virtual int poll(std::chrono::milliseconds timeout) noexcept = 0;
    virtual void interrupt() noexcept = 0;
    virtual void close() noexcept = 0;
};

// The adapter owns the libusb event thread, while the caller owns the protocol
// worker that waits in read/write. Only the event thread submits or cancels a
// transfer, so teardown can wait for the terminal callback before closing USB.
// FastbootCommand mode preserves one write message without suffix retries or ADB ZLPs.
// One reader and one writer may overlap; calls in the same direction fail
// without submitting I/O. Cancellation and I/O failures end both directions.
class AdbUsbTransport final : public AdbByteTransport {
public:
    AdbUsbTransport(void* context, void* handle, int endpointIn, int endpointOut,
                    std::uint16_t maxPacketSize,
                    UsbBulkWriteMode mode = UsbBulkWriteMode::AdbStream) noexcept;
    AdbUsbTransport(std::unique_ptr<AdbBulkTransferBackend> backend, int endpointIn,
                    int endpointOut, std::uint16_t maxPacketSize,
                    UsbBulkWriteMode mode = UsbBulkWriteMode::AdbStream) noexcept;
    ~AdbUsbTransport() override;
    AdbUsbTransport(const AdbUsbTransport&) = delete;
    AdbUsbTransport& operator=(const AdbUsbTransport&) = delete;

    bool start() noexcept;
    bool supportsConcurrentReadWrite() const noexcept override { return true; }
    AdbIoStatus read(std::uint8_t* destination, std::size_t requested,
                     std::size_t* actualLength) noexcept override;
    AdbIoStatus write(const std::uint8_t* source, std::size_t requested,
                      std::size_t* actualLength) noexcept override;
    void cancel() noexcept override;
    void setDeadline(std::chrono::steady_clock::time_point deadline) noexcept override;
    void setReadDeadline(std::chrono::steady_clock::time_point deadline) noexcept override;
    void setWriteDeadline(std::chrono::steady_clock::time_point deadline) noexcept override;

    // Idempotent. The caller must wait for this method before the USB handle
    // or context is released by UsbSession.
    void close() noexcept;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

}
