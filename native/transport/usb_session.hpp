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

#include "core/unique_fd.hpp"
#include "transport/fastboot_operation.hpp"
#include "transport/adb_usb_transport.hpp"
#include "transport/adb_handshake_worker.hpp"
#include "transport/adb_service_operation.hpp"
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

struct libusb_config_descriptor;

namespace librebug {

struct UsbInterfaceSpec {
    int number;
    int alternate;
    int endpointIn;
    int endpointOut;
    int protocol;
    bool valid() const noexcept;
};

int validateUsbInterface(const libusb_config_descriptor& config, const UsbInterfaceSpec& spec) noexcept;

// The backend seam lets lifetime tests inject failures without touching real USB devices.
class UsbBackend {
public:
    virtual ~UsbBackend() = default;
    virtual int initialize(void** context) noexcept = 0;
    virtual int wrap(void* context, int fd, void** handle) noexcept = 0;
    virtual int validate(void* handle, const UsbInterfaceSpec& spec) noexcept = 0;
    virtual int bulkOutPacketSize(void* handle, const UsbInterfaceSpec& spec,
                                  std::uint16_t* size) noexcept = 0;
    virtual std::unique_ptr<AdbUsbTransport> createBulkTransport(
        void* context, void* handle, const UsbInterfaceSpec& spec,
        std::uint16_t maxPacketSize) noexcept = 0;
    virtual int claim(void* handle, int number) noexcept = 0;
    virtual int setAlternate(void* handle, int number, int alternate) noexcept = 0;
    virtual void release(void* handle, int number) noexcept = 0;
    virtual void close(void* handle) noexcept = 0;
    virtual void exit(void* context) noexcept = 0;
};

UsbBackend& systemUsbBackend() noexcept;

class UsbSession final {
public:
    explicit UsbSession(UsbBackend& backend) noexcept : backend_(backend) {}
    ~UsbSession();
    UsbSession(const UsbSession&) = delete;
    UsbSession& operator=(const UsbSession&) = delete;
    int open(int borrowedFd, const UsbInterfaceSpec& spec) noexcept;
    int startAdbHandshake(std::unique_ptr<AdbHostIdentity> identity) noexcept;
    void cancelAdbHandshake() noexcept;
    AdbHandshakeWorkerSnapshot adbHandshakeSnapshot() const noexcept;
    int startFastbootGetvar(std::string variable) noexcept;
    int startFastbootReboot(FastbootRebootTarget target) noexcept;
    int startFastbootDownload(int borrowedFd, FastbootTransferTimeouts timeouts = {}) noexcept;
    int startFastbootFlash(int borrowedFd, std::string partition, FastbootSlotPolicy slotPolicy,
                           FastbootTransferTimeouts timeouts = {}) noexcept;
    int startFastbootErase(std::string partition, FastbootSlotPolicy slotPolicy,
                          FastbootTransferTimeouts timeouts = {}) noexcept;
    int confirmFastbootFlash(bool approve) noexcept;
    int startAdbShell(std::string command) noexcept;
    int writeAdbShellInput(std::vector<std::uint8_t> data) noexcept;
    int resizeAdbShell(int rows, int columns) noexcept;
    int startAdbReboot(AdbRebootTarget target) noexcept;
    int startAdbSync(AdbOperationKind kind, int borrowedFd, std::string remotePath) noexcept;
    void cancelAdbOperation() noexcept;
    AdbServiceOperationSnapshot adbOperationSnapshot() const;
    AdbChannelSubmission submitAdbChannel(AdbChannelCommand command) noexcept;
    std::optional<AdbChannelCompletion> takeAdbChannelCompletion() noexcept;
    std::optional<AdbChannelSnapshot> adbChannelSnapshot(std::uint32_t id) const noexcept;
private:
    UsbBackend& backend_;
    UniqueFd fd_;
    void* context_ = nullptr;
    void* handle_ = nullptr;
    std::unique_ptr<AdbUsbTransport> bulkTransport_;
    std::unique_ptr<AdbHandshakeWorker> adbHandshakeWorker_;
    std::unique_ptr<AdbServiceOperation> adbServiceOperation_;
    std::unique_ptr<FastbootOperation> fastbootOperation_;
    int interface_ = -1;
    int protocol_ = 0;
    bool claimed_ = false;
    bool rawChannelOwner_ = false;
};

class UsbSessionRegistry final {
public:
    explicit UsbSessionRegistry(UsbBackend& backend) noexcept : backend_(backend) {}
    std::int64_t open(int borrowedFd, const UsbInterfaceSpec& spec, std::int64_t generation);
    int close(std::int64_t id, std::int64_t generation) noexcept;
    int startAdbHandshake(std::int64_t id, std::int64_t generation,
                          std::unique_ptr<AdbHostIdentity> identity) noexcept;
    int cancelAdbHandshake(std::int64_t id, std::int64_t generation) noexcept;
    AdbHandshakeWorkerSnapshot adbHandshakeSnapshot(std::int64_t id,
                                                     std::int64_t generation) const noexcept;
    int startFastbootGetvar(std::int64_t id, std::int64_t generation, std::string variable) noexcept;
    int startFastbootReboot(std::int64_t id, std::int64_t generation, FastbootRebootTarget target) noexcept;
    int startFastbootDownload(std::int64_t id, std::int64_t generation, int borrowedFd,
                              FastbootTransferTimeouts timeouts = {}) noexcept;
    int startFastbootFlash(std::int64_t id, std::int64_t generation, int borrowedFd,
                           std::string partition, FastbootSlotPolicy slotPolicy,
                           FastbootTransferTimeouts timeouts = {}) noexcept;
    int startFastbootErase(std::int64_t id, std::int64_t generation, std::string partition,
                          FastbootSlotPolicy slotPolicy, FastbootTransferTimeouts timeouts = {}) noexcept;
    int confirmFastbootFlash(std::int64_t id, std::int64_t generation, bool approve) noexcept;
    int startAdbShell(std::int64_t id, std::int64_t generation, std::string command) noexcept;
    int writeAdbShellInput(std::int64_t id, std::int64_t generation, std::vector<std::uint8_t> data) noexcept;
    int resizeAdbShell(std::int64_t id, std::int64_t generation, int rows, int columns) noexcept;
    int startAdbReboot(std::int64_t id, std::int64_t generation, AdbRebootTarget target) noexcept;
    int startAdbSync(std::int64_t id, std::int64_t generation, AdbOperationKind kind,
                     int borrowedFd, std::string remotePath) noexcept;
    int cancelAdbOperation(std::int64_t id, std::int64_t generation) noexcept;
    AdbServiceOperationSnapshot adbOperationSnapshot(std::int64_t id,
                                                std::int64_t generation) const;
    AdbChannelSubmission submitAdbChannel(std::int64_t id, std::int64_t generation,
                                         AdbChannelCommand command) noexcept;
    std::optional<AdbChannelCompletion> takeAdbChannelCompletion(std::int64_t id,
                                                               std::int64_t generation) noexcept;
    std::optional<AdbChannelSnapshot> adbChannelSnapshot(std::int64_t id, std::int64_t generation,
                                                        std::uint32_t channelId) const noexcept;
private:
    UsbBackend& backend_;
    mutable std::mutex mutex_;
    bool changing_ = false;
    std::int64_t nextId_ = 1;
    std::int64_t id_ = 0;
    std::int64_t generation_ = 0;
    std::unique_ptr<UsbSession> session_;
};

UsbSessionRegistry& usbSessions();

}
