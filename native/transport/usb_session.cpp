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

#include "transport/usb_session.hpp"
#include "protocol/fastboot.hpp"

#include <libusb.h>
#include <algorithm>
#include <limits>
#include <new>
#include <utility>

namespace librebug {

bool UsbInterfaceSpec::valid() const noexcept {
    return number >= 0 && number <= 255 && alternate >= 0 && alternate <= 255 &&
        (protocol == 1 || protocol == 3) && endpointIn >= 0x81 && endpointIn <= 0x8f &&
        endpointOut >= 1 && endpointOut <= 15;
}

int validateUsbInterface(const libusb_config_descriptor& config, const UsbInterfaceSpec& spec) noexcept {
    if (!spec.valid()) { return LIBUSB_ERROR_INVALID_PARAM; }
    for (int i = 0; i < config.bNumInterfaces; ++i) {
        const auto& interface = config.interface[i];
        for (int a = 0; a < interface.num_altsetting; ++a) {
            const auto& alt = interface.altsetting[a];
            if (alt.bInterfaceNumber != spec.number || alt.bAlternateSetting != spec.alternate ||
                alt.bInterfaceClass != 0xff || alt.bInterfaceSubClass != 0x42 ||
                alt.bInterfaceProtocol != spec.protocol) { continue; }
            int input = 0, output = 0;
            bool matchesIn = false, matchesOut = false;
            for (int e = 0; e < alt.bNumEndpoints; ++e) {
                const auto& endpoint = alt.endpoint[e];
                if ((endpoint.bmAttributes & LIBUSB_TRANSFER_TYPE_MASK) != LIBUSB_TRANSFER_TYPE_BULK) {
                    continue;
                }
                if (endpoint.bEndpointAddress & LIBUSB_ENDPOINT_IN) { ++input; }
                else { ++output; }
                matchesIn |= endpoint.bEndpointAddress == spec.endpointIn && endpoint.wMaxPacketSize > 0;
                matchesOut |= endpoint.bEndpointAddress == spec.endpointOut && endpoint.wMaxPacketSize > 0;
            }
            return input == 1 && output == 1 && matchesIn && matchesOut
                ? LIBUSB_SUCCESS : LIBUSB_ERROR_INVALID_PARAM;
        }
    }
    return LIBUSB_ERROR_NOT_FOUND;
}

namespace {

class LibusbBackend final : public UsbBackend {
public:
    int initialize(void** context) noexcept override {
        libusb_context* value = nullptr;
        const libusb_init_option options[] = {{LIBUSB_OPTION_NO_DEVICE_DISCOVERY, {0}}};
        const int result = libusb_init_context(&value, options, 1);
        *context = value;
        return result;
    }
    int wrap(void* context, int fd, void** handle) noexcept override {
        libusb_device_handle* value = nullptr;
        const int result = libusb_wrap_sys_device(static_cast<libusb_context*>(context), fd, &value);
        *handle = value;
        return result;
    }
    int validate(void* handle, const UsbInterfaceSpec& spec) noexcept override {
        libusb_config_descriptor* config = nullptr;
        const int result = libusb_get_active_config_descriptor(
            libusb_get_device(static_cast<libusb_device_handle*>(handle)), &config);
        if (result != LIBUSB_SUCCESS) { return result; }
        std::unique_ptr<libusb_config_descriptor, decltype(&libusb_free_config_descriptor)>
            owned(config, libusb_free_config_descriptor);
        return validateUsbInterface(*config, spec);
    }
    int bulkOutPacketSize(void* handle, const UsbInterfaceSpec& spec,
                          std::uint16_t* size) noexcept override {
        if (size == nullptr) { return LIBUSB_ERROR_INVALID_PARAM; }
        libusb_config_descriptor* config = nullptr;
        const int result = libusb_get_active_config_descriptor(
            libusb_get_device(static_cast<libusb_device_handle*>(handle)), &config);
        if (result != LIBUSB_SUCCESS) { return result; }
        std::unique_ptr<libusb_config_descriptor, decltype(&libusb_free_config_descriptor)>
            owned(config, libusb_free_config_descriptor);
        for (int i = 0; i < config->bNumInterfaces; ++i) {
            const auto& interface = config->interface[i];
            for (int a = 0; a < interface.num_altsetting; ++a) {
                const auto& alt = interface.altsetting[a];
                if (alt.bInterfaceNumber != spec.number || alt.bAlternateSetting != spec.alternate) {
                    continue;
                }
                for (int e = 0; e < alt.bNumEndpoints; ++e) {
                    const auto& endpoint = alt.endpoint[e];
                    if (endpoint.bEndpointAddress == spec.endpointOut &&
                        (endpoint.bmAttributes & LIBUSB_TRANSFER_TYPE_MASK) == LIBUSB_TRANSFER_TYPE_BULK &&
                        endpoint.wMaxPacketSize > 0) {
                        *size = endpoint.wMaxPacketSize;
                        return LIBUSB_SUCCESS;
                    }
                }
            }
        }
        return LIBUSB_ERROR_NOT_FOUND;
    }
    std::unique_ptr<AdbUsbTransport> createBulkTransport(
        void* context, void* handle, const UsbInterfaceSpec& spec,
        std::uint16_t maxPacketSize) noexcept override {
        auto* transport = new (std::nothrow) AdbUsbTransport(
            context, handle, spec.endpointIn, spec.endpointOut, maxPacketSize, spec.protocol == 3
                ? UsbBulkWriteMode::FastbootCommand : UsbBulkWriteMode::AdbStream);
        return std::unique_ptr<AdbUsbTransport>(transport);
    }
    int claim(void* handle, int number) noexcept override {
        return libusb_claim_interface(static_cast<libusb_device_handle*>(handle), number);
    }
    int setAlternate(void* handle, int number, int alternate) noexcept override {
        return libusb_set_interface_alt_setting(static_cast<libusb_device_handle*>(handle), number, alternate);
    }
    void release(void* handle, int number) noexcept override {
        libusb_release_interface(static_cast<libusb_device_handle*>(handle), number);
    }
    void close(void* handle) noexcept override { libusb_close(static_cast<libusb_device_handle*>(handle)); }
    void exit(void* context) noexcept override { libusb_exit(static_cast<libusb_context*>(context)); }
};

}

UsbBackend& systemUsbBackend() noexcept {
    static LibusbBackend backend;
    return backend;
}

UsbSession::~UsbSession() {
    cancelAdbHandshake();
    fastbootOperation_.reset();
    if (adbServiceOperation_ != nullptr) {
        adbServiceOperation_->cancel();
        adbServiceOperation_->join();
        adbServiceOperation_.reset();
    }
    if (adbHandshakeWorker_ != nullptr) {
        adbHandshakeWorker_->cancel();
        adbHandshakeWorker_->join();
        adbHandshakeWorker_.reset();
    }
    if (bulkTransport_ != nullptr) { bulkTransport_->close(); }
    bulkTransport_.reset();
    if (claimed_) { backend_.release(handle_, interface_); }
    if (handle_ != nullptr) { backend_.close(handle_); }
    fd_.reset();
    if (context_ != nullptr) { backend_.exit(context_); }
}

int UsbSession::open(int borrowedFd, const UsbInterfaceSpec& spec) noexcept {
    if (!spec.valid() || borrowedFd < 0 || fd_.get() >= 0) { return LIBUSB_ERROR_INVALID_PARAM; }
    protocol_ = spec.protocol;
    fd_ = UniqueFd::duplicate(borrowedFd);
    if (fd_.get() < 0) { return LIBUSB_ERROR_IO; }
    int result = backend_.initialize(&context_);
    if (result != LIBUSB_SUCCESS) { return result; }
    result = backend_.wrap(context_, fd_.get(), &handle_);
    if (result != LIBUSB_SUCCESS) { return result; }
    result = backend_.validate(handle_, spec);
    if (result != LIBUSB_SUCCESS) { return result; }
    result = backend_.claim(handle_, spec.number);
    if (result != LIBUSB_SUCCESS) { return result; }
    interface_ = spec.number;
    claimed_ = true;
    // Configuration starts interfaces at alternate zero; avoid sending a redundant control request.
    result = spec.alternate == 0 ? LIBUSB_SUCCESS
                                 : backend_.setAlternate(handle_, spec.number, spec.alternate);
    if (result != LIBUSB_SUCCESS) { return result; }

    std::uint16_t packetSize = 0;
    result = backend_.bulkOutPacketSize(handle_, spec, &packetSize);
    if (result != LIBUSB_SUCCESS) { return result; }
    if (packetSize == 0) { return LIBUSB_ERROR_INVALID_PARAM; }
    bulkTransport_ = backend_.createBulkTransport(context_, handle_, spec, packetSize);
    if (bulkTransport_ == nullptr) { return LIBUSB_ERROR_NO_MEM; }
    return bulkTransport_->start() ? LIBUSB_SUCCESS : LIBUSB_ERROR_OTHER;
}

int UsbSession::startAdbHandshake(std::unique_ptr<AdbHostIdentity> identity) noexcept {
    if (identity == nullptr) { return LIBUSB_ERROR_INVALID_PARAM; }
    if (protocol_ != 1 || bulkTransport_ == nullptr) { return LIBUSB_ERROR_NOT_SUPPORTED; }
    if (adbHandshakeWorker_ != nullptr) { return LIBUSB_ERROR_BUSY; }
    try {
        auto worker = std::make_unique<AdbHandshakeWorker>(*bulkTransport_, std::move(identity),
            std::chrono::seconds(30), std::chrono::minutes(5), true);
        if (!worker->start()) { return LIBUSB_ERROR_NO_MEM; }
        adbHandshakeWorker_ = std::move(worker);
        return LIBUSB_SUCCESS;
    } catch (...) {
        return LIBUSB_ERROR_NO_MEM;
    }
}

void UsbSession::cancelAdbHandshake() noexcept {
    if (adbServiceOperation_ != nullptr) { adbServiceOperation_->cancel(); }
    if (adbHandshakeWorker_ != nullptr) { adbHandshakeWorker_->cancel(); }
}

AdbHandshakeWorkerSnapshot UsbSession::adbHandshakeSnapshot() const noexcept {
    return adbHandshakeWorker_ == nullptr ? AdbHandshakeWorkerSnapshot{}
                                          : adbHandshakeWorker_->snapshot();
}

int UsbSession::startFastbootGetvar(std::string variable) noexcept {
    if (!validFastbootVariable(variable)) { return LIBUSB_ERROR_INVALID_PARAM; }
    if (protocol_ != 3 || bulkTransport_ == nullptr) { return LIBUSB_ERROR_NOT_SUPPORTED; }
    try {
        if (fastbootOperation_ == nullptr) {
            fastbootOperation_ = std::make_unique<FastbootOperation>(*bulkTransport_);
        }
        return fastbootOperation_->submit(std::move(variable)) ? LIBUSB_SUCCESS : LIBUSB_ERROR_BUSY;
    } catch (...) { return LIBUSB_ERROR_NO_MEM; }
}

int UsbSession::startFastbootReboot(FastbootRebootTarget target) noexcept {
    if (protocol_ != 3 || bulkTransport_ == nullptr) { return LIBUSB_ERROR_NOT_SUPPORTED; }
    try {
        std::string command;
        if (!fastbootRebootCommand(target, &command)) { return LIBUSB_ERROR_INVALID_PARAM; }
        if (fastbootOperation_ == nullptr) {
            fastbootOperation_ = std::make_unique<FastbootOperation>(*bulkTransport_);
        }
        return fastbootOperation_->submitReboot(target) ? LIBUSB_SUCCESS : LIBUSB_ERROR_BUSY;
    } catch (...) { return LIBUSB_ERROR_NO_MEM; }
}

int UsbSession::startFastbootDownload(int borrowedFd, FastbootTransferTimeouts timeouts) noexcept {
    if (borrowedFd < 0 || !timeouts.valid()) { return LIBUSB_ERROR_INVALID_PARAM; }
    if (protocol_ != 3 || bulkTransport_ == nullptr) { return LIBUSB_ERROR_NOT_SUPPORTED; }
    std::uint64_t length = 0;
    if (!fastbootDownloadFileLength(borrowedFd, &length)) { return LIBUSB_ERROR_INVALID_PARAM; }
    auto source = UniqueFd::duplicate(borrowedFd);
    if (source.get() < 0) { return LIBUSB_ERROR_IO; }
    try {
        if (fastbootOperation_ == nullptr) {
            fastbootOperation_ = std::make_unique<FastbootOperation>(*bulkTransport_);
        }
        return fastbootOperation_->submitDownload(std::move(source), timeouts) ? LIBUSB_SUCCESS : LIBUSB_ERROR_BUSY;
    } catch (...) { return LIBUSB_ERROR_NO_MEM; }
}

int UsbSession::startFastbootFlash(int borrowedFd, std::string partition,
                                   FastbootSlotPolicy slotPolicy, FastbootTransferTimeouts timeouts) noexcept {
    if (borrowedFd < 0 || !timeouts.valid() || !validFastbootPartition(partition)) { return LIBUSB_ERROR_INVALID_PARAM; }
    if (protocol_ != 3 || bulkTransport_ == nullptr) { return LIBUSB_ERROR_NOT_SUPPORTED; }
    auto source = UniqueFd::duplicate(borrowedFd);
    if (source.get() < 0) { return LIBUSB_ERROR_IO; }
    try {
        if (fastbootOperation_ == nullptr) {
            fastbootOperation_ = std::make_unique<FastbootOperation>(*bulkTransport_);
        }
        return fastbootOperation_->submitFlash(std::move(source), std::move(partition), slotPolicy, timeouts)
            ? LIBUSB_SUCCESS : LIBUSB_ERROR_BUSY;
    } catch (...) { return LIBUSB_ERROR_NO_MEM; }
}

int UsbSession::startFastbootErase(std::string partition, FastbootSlotPolicy slotPolicy,
                                   FastbootTransferTimeouts timeouts) noexcept {
    if (!validFastbootPartition(partition) || !timeouts.valid() ||
        (slotPolicy != FastbootSlotPolicy::Current && slotPolicy != FastbootSlotPolicy::All)) {
        return LIBUSB_ERROR_INVALID_PARAM;
    }
    if (protocol_ != 3 || bulkTransport_ == nullptr) { return LIBUSB_ERROR_NOT_SUPPORTED; }
    try {
        if (fastbootOperation_ == nullptr) {
            fastbootOperation_ = std::make_unique<FastbootOperation>(*bulkTransport_);
        }
        return fastbootOperation_->submitErase(std::move(partition), slotPolicy, timeouts)
            ? LIBUSB_SUCCESS : LIBUSB_ERROR_BUSY;
    } catch (...) { return LIBUSB_ERROR_NO_MEM; }
}

int UsbSession::confirmFastbootFlash(bool approve) noexcept {
    return fastbootOperation_ != nullptr && fastbootOperation_->confirmFlash(approve)
        ? LIBUSB_SUCCESS : LIBUSB_ERROR_BUSY;
}

int UsbSession::startAdbShell(std::string command) noexcept {
    if (protocol_ != 1 || adbHandshakeWorker_ == nullptr) { return LIBUSB_ERROR_NOT_SUPPORTED; }
    const auto handshake = adbHandshakeWorker_->snapshot();
    if (handshake.status != AdbHandshakeWorkerStatus::Ready || rawChannelOwner_) { return LIBUSB_ERROR_BUSY; }
    if (command.empty() && !handshake.peerSupportsShellV2) { return LIBUSB_ERROR_NOT_SUPPORTED; }
    std::string service;
    const auto serviceError = makeAdbShellService(handshake.peerSupportsShellV2, command, &service);
    if (serviceError == AdbShellServiceError::AllocationFailure) { return LIBUSB_ERROR_NO_MEM; }
    if (serviceError == AdbShellServiceError::ServiceTooLong) { return LIBUSB_ERROR_INVALID_PARAM; }
    if (serviceError != AdbShellServiceError::None) { return LIBUSB_ERROR_INVALID_PARAM; }
    if (adbServiceOperation_ != nullptr) {
        return adbServiceOperation_->submit(std::move(command)) ? LIBUSB_SUCCESS : LIBUSB_ERROR_BUSY;
    }
    try {
        auto operation = std::make_unique<AdbServiceOperation>(
            *adbHandshakeWorker_, std::move(command), handshake.peerSupportsShellV2);
        if (!operation->start()) { return LIBUSB_ERROR_INVALID_PARAM; }
        adbServiceOperation_ = std::move(operation);
        return LIBUSB_SUCCESS;
    } catch (...) {
        return LIBUSB_ERROR_NO_MEM;
    }
}

int UsbSession::writeAdbShellInput(std::vector<std::uint8_t> data) noexcept {
    if (data.empty() || data.size() > 4096) { return LIBUSB_ERROR_INVALID_PARAM; }
    return adbServiceOperation_ && adbServiceOperation_->writeShellInput(std::move(data))
        ? LIBUSB_SUCCESS : LIBUSB_ERROR_BUSY;
}

int UsbSession::resizeAdbShell(int rows, int columns) noexcept {
    if (rows < 1 || rows > 512 || columns < 1 || columns > 512) { return LIBUSB_ERROR_INVALID_PARAM; }
    return adbServiceOperation_ && adbServiceOperation_->resizeShell(rows, columns)
        ? LIBUSB_SUCCESS : LIBUSB_ERROR_BUSY;
}

int UsbSession::startAdbReboot(AdbRebootTarget target) noexcept {
    if (adbRebootService(target) == nullptr) { return LIBUSB_ERROR_INVALID_PARAM; }
    if (protocol_ != 1 || adbHandshakeWorker_ == nullptr) { return LIBUSB_ERROR_NOT_SUPPORTED; }
    const auto handshake = adbHandshakeWorker_->snapshot();
    if (handshake.status != AdbHandshakeWorkerStatus::Ready || rawChannelOwner_) { return LIBUSB_ERROR_BUSY; }
    if (adbServiceOperation_ != nullptr) {
        return adbServiceOperation_->submit(target) ? LIBUSB_SUCCESS : LIBUSB_ERROR_BUSY;
    }
    try {
        auto operation = std::make_unique<AdbServiceOperation>(
            *adbHandshakeWorker_, target, std::chrono::minutes(5), handshake.peerSupportsShellV2);
        if (!operation->start()) { return LIBUSB_ERROR_INVALID_PARAM; }
        adbServiceOperation_ = std::move(operation);
        return LIBUSB_SUCCESS;
    } catch (...) { return LIBUSB_ERROR_NO_MEM; }
}

int UsbSession::startAdbSync(AdbOperationKind kind, int borrowedFd, std::string remotePath) noexcept {
    if ((kind != AdbOperationKind::SyncPush && kind != AdbOperationKind::SyncPull) ||
        borrowedFd < 0 || remotePath.empty() || remotePath.size() > 1018 ||
        std::any_of(remotePath.begin(), remotePath.end(), [](unsigned char c) {
            return c < 0x20 || c == 0x7f || c == ',';
        })) { return LIBUSB_ERROR_INVALID_PARAM; }
    if (protocol_ != 1 || adbHandshakeWorker_ == nullptr) { return LIBUSB_ERROR_NOT_SUPPORTED; }
    const auto handshake = adbHandshakeWorker_->snapshot();
    if (handshake.status != AdbHandshakeWorkerStatus::Ready || rawChannelOwner_) { return LIBUSB_ERROR_BUSY; }
    auto ownedFd = UniqueFd::duplicate(borrowedFd);
    if (ownedFd.get() < 0) { return LIBUSB_ERROR_IO; }
    if (adbServiceOperation_ != nullptr) {
        return adbServiceOperation_->submit(kind, std::move(ownedFd), std::move(remotePath))
            ? LIBUSB_SUCCESS : LIBUSB_ERROR_BUSY;
    }
    try {
        auto operation = std::make_unique<AdbServiceOperation>(*adbHandshakeWorker_, kind,
            std::move(ownedFd), std::move(remotePath), handshake.peerSupportsShellV2);
        if (!operation->start()) { return LIBUSB_ERROR_INVALID_PARAM; }
        adbServiceOperation_ = std::move(operation);
        return LIBUSB_SUCCESS;
    } catch (...) { return LIBUSB_ERROR_NO_MEM; }
}

void UsbSession::cancelAdbOperation() noexcept {
    if (fastbootOperation_ != nullptr) { fastbootOperation_->cancel(); }
    if (adbServiceOperation_ != nullptr) { adbServiceOperation_->cancel(); }
}

AdbServiceOperationSnapshot UsbSession::adbOperationSnapshot() const {
    if (fastbootOperation_ != nullptr) { return fastbootOperation_->snapshot(); }
    return adbServiceOperation_ == nullptr ? AdbServiceOperationSnapshot{}
                                         : adbServiceOperation_->snapshot();
}

AdbChannelSubmission UsbSession::submitAdbChannel(AdbChannelCommand command) noexcept {
    if (adbServiceOperation_) { return {AdbChannelError::InvalidState, 0}; }
    if (adbHandshakeWorker_) {
        const auto submission = adbHandshakeWorker_->submitChannel(std::move(command));
        if (submission.error == AdbChannelError::None) { rawChannelOwner_ = true; }
        return submission;
    }
    AdbChannelSubmission result;
    result.error = AdbChannelError::NotReady;
    return result;
}
std::optional<AdbChannelCompletion> UsbSession::takeAdbChannelCompletion() noexcept {
    if (adbServiceOperation_) { return std::nullopt; }
    return adbHandshakeWorker_ ? adbHandshakeWorker_->takeChannelCompletion() : std::nullopt;
}
std::optional<AdbChannelSnapshot> UsbSession::adbChannelSnapshot(std::uint32_t id) const noexcept {
    return adbHandshakeWorker_ ? adbHandshakeWorker_->channelSnapshot(id) : std::nullopt;
}

std::int64_t UsbSessionRegistry::open(int fd, const UsbInterfaceSpec& spec, std::int64_t generation) {
    if (!spec.valid() || fd < 0 || generation <= 0) { return LIBUSB_ERROR_INVALID_PARAM; }
    auto session = std::make_unique<UsbSession>(backend_);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (changing_ || session_) { return LIBUSB_ERROR_BUSY; }
        if (nextId_ == std::numeric_limits<std::int64_t>::max()) { return LIBUSB_ERROR_OVERFLOW; }
        changing_ = true;
    }
    const int result = session->open(fd, spec);
    if (result != LIBUSB_SUCCESS) { session.reset(); }
    std::lock_guard<std::mutex> lock(mutex_);
    changing_ = false;
    if (result != LIBUSB_SUCCESS) { return result; }
    id_ = nextId_++;
    generation_ = generation;
    session_ = std::move(session);
    return id_;
}

int UsbSessionRegistry::close(std::int64_t id, std::int64_t generation) noexcept {
    std::unique_ptr<UsbSession> removed;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!session_ || id != id_ || generation != generation_) { return LIBUSB_ERROR_NOT_FOUND; }
        removed = std::move(session_);
        changing_ = true;
    }
    // Driver cleanup may block, so registry readers must not hold its mutex while closing.
    removed.reset();
    std::lock_guard<std::mutex> lock(mutex_);
    changing_ = false;
    return LIBUSB_SUCCESS;
}

int UsbSessionRegistry::startAdbHandshake(
    std::int64_t id, std::int64_t generation,
    std::unique_ptr<AdbHostIdentity> identity) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (changing_) { return LIBUSB_ERROR_BUSY; }
    if (!session_ || id != id_ || generation != generation_) { return LIBUSB_ERROR_NOT_FOUND; }
    return session_->startAdbHandshake(std::move(identity));
}

int UsbSessionRegistry::cancelAdbHandshake(std::int64_t id,
                                           std::int64_t generation) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (changing_) { return LIBUSB_ERROR_BUSY; }
    if (!session_ || id != id_ || generation != generation_) { return LIBUSB_ERROR_NOT_FOUND; }
    session_->cancelAdbHandshake();
    return LIBUSB_SUCCESS;
}

AdbHandshakeWorkerSnapshot UsbSessionRegistry::adbHandshakeSnapshot(
    std::int64_t id, std::int64_t generation) const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (changing_ || !session_ || id != id_ || generation != generation_) {
        AdbHandshakeWorkerSnapshot invalid;
        invalid.status = AdbHandshakeWorkerStatus::Failed;
        return invalid;
    }
    return session_->adbHandshakeSnapshot();
}

int UsbSessionRegistry::startFastbootGetvar(std::int64_t id, std::int64_t generation,
                                           std::string variable) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (changing_ || !session_ || id != id_ || generation != generation_) { return LIBUSB_ERROR_NOT_FOUND; }
    return session_->startFastbootGetvar(std::move(variable));
}

int UsbSessionRegistry::startFastbootReboot(std::int64_t id, std::int64_t generation,
                                            FastbootRebootTarget target) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (changing_) { return LIBUSB_ERROR_BUSY; }
    if (!session_ || id != id_ || generation != generation_) { return LIBUSB_ERROR_NOT_FOUND; }
    return session_->startFastbootReboot(target);
}

int UsbSessionRegistry::startFastbootDownload(std::int64_t id, std::int64_t generation,
                                             int borrowedFd, FastbootTransferTimeouts timeouts) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (changing_) { return LIBUSB_ERROR_BUSY; }
    if (!session_ || id != id_ || generation != generation_) { return LIBUSB_ERROR_NOT_FOUND; }
    return session_->startFastbootDownload(borrowedFd, timeouts);
}

int UsbSessionRegistry::startFastbootFlash(std::int64_t id, std::int64_t generation,
                                           int borrowedFd, std::string partition,
                                           FastbootSlotPolicy slotPolicy, FastbootTransferTimeouts timeouts) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (changing_) { return LIBUSB_ERROR_BUSY; }
    if (!session_ || id != id_ || generation != generation_) { return LIBUSB_ERROR_NOT_FOUND; }
    return session_->startFastbootFlash(borrowedFd, std::move(partition), slotPolicy, timeouts);
}

int UsbSessionRegistry::startFastbootErase(std::int64_t id, std::int64_t generation,
    std::string partition, FastbootSlotPolicy slotPolicy, FastbootTransferTimeouts timeouts) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (changing_) { return LIBUSB_ERROR_BUSY; }
    if (!session_ || id != id_ || generation != generation_) { return LIBUSB_ERROR_NOT_FOUND; }
    return session_->startFastbootErase(std::move(partition), slotPolicy, timeouts);
}

int UsbSessionRegistry::confirmFastbootFlash(std::int64_t id, std::int64_t generation,
                                             bool approve) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (changing_) { return LIBUSB_ERROR_BUSY; }
    if (!session_ || id != id_ || generation != generation_) { return LIBUSB_ERROR_NOT_FOUND; }
    return session_->confirmFastbootFlash(approve);
}

int UsbSessionRegistry::startAdbShell(std::int64_t id, std::int64_t generation,
                                      std::string command) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (changing_) { return LIBUSB_ERROR_BUSY; }
    if (!session_ || id != id_ || generation != generation_) { return LIBUSB_ERROR_NOT_FOUND; }
    return session_->startAdbShell(std::move(command));
}

int UsbSessionRegistry::writeAdbShellInput(std::int64_t id, std::int64_t generation,
                                          std::vector<std::uint8_t> data) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (changing_) { return LIBUSB_ERROR_BUSY; }
    if (!session_ || id != id_ || generation != generation_) { return LIBUSB_ERROR_NOT_FOUND; }
    return session_->writeAdbShellInput(std::move(data));
}

int UsbSessionRegistry::resizeAdbShell(std::int64_t id, std::int64_t generation,
                                      int rows, int columns) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (changing_) { return LIBUSB_ERROR_BUSY; }
    if (!session_ || id != id_ || generation != generation_) { return LIBUSB_ERROR_NOT_FOUND; }
    return session_->resizeAdbShell(rows, columns);
}

int UsbSessionRegistry::startAdbReboot(std::int64_t id, std::int64_t generation,
                                       AdbRebootTarget target) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (changing_) { return LIBUSB_ERROR_BUSY; }
    if (!session_ || id != id_ || generation != generation_) { return LIBUSB_ERROR_NOT_FOUND; }
    return session_->startAdbReboot(target);
}

int UsbSessionRegistry::startAdbSync(std::int64_t id, std::int64_t generation,
                                     AdbOperationKind kind, int borrowedFd,
                                     std::string remotePath) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (changing_) { return LIBUSB_ERROR_BUSY; }
    if (!session_ || id != id_ || generation != generation_) { return LIBUSB_ERROR_NOT_FOUND; }
    return session_->startAdbSync(kind, borrowedFd, std::move(remotePath));
}

int UsbSessionRegistry::cancelAdbOperation(std::int64_t id,
                                       std::int64_t generation) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (changing_) { return LIBUSB_ERROR_BUSY; }
    if (!session_ || id != id_ || generation != generation_) { return LIBUSB_ERROR_NOT_FOUND; }
    session_->cancelAdbOperation();
    return LIBUSB_SUCCESS;
}

AdbServiceOperationSnapshot UsbSessionRegistry::adbOperationSnapshot(
    std::int64_t id, std::int64_t generation) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (changing_ || !session_ || id != id_ || generation != generation_) {
        AdbServiceOperationSnapshot invalid;
        invalid.status = AdbServiceOperationStatus::Failed;
        invalid.error = AdbServiceOperationError::ChannelFailure;
        return invalid;
    }
    return session_->adbOperationSnapshot();
}

AdbChannelSubmission UsbSessionRegistry::submitAdbChannel(std::int64_t id, std::int64_t generation,
                                                        AdbChannelCommand command) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!changing_ && session_ && id == id_ && generation == generation_) {
        return session_->submitAdbChannel(std::move(command));
    }
    AdbChannelSubmission result;
    result.error = AdbChannelError::NotReady;
    return result;
}
std::optional<AdbChannelCompletion> UsbSessionRegistry::takeAdbChannelCompletion(
    std::int64_t id, std::int64_t generation) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return !changing_ && session_ && id == id_ && generation == generation_
        ? session_->takeAdbChannelCompletion() : std::nullopt;
}
std::optional<AdbChannelSnapshot> UsbSessionRegistry::adbChannelSnapshot(
    std::int64_t id, std::int64_t generation, std::uint32_t channelId) const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return !changing_ && session_ && id == id_ && generation == generation_
        ? session_->adbChannelSnapshot(channelId) : std::nullopt;
}

UsbSessionRegistry& usbSessions() {
    static UsbSessionRegistry registry(systemUsbBackend());
    return registry;
}

}
