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

#include <libusb.h>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <dirent.h>
#include <iostream>
#include <new>
#include <thread>
#include <utility>

namespace {

#define CHECK(condition) do { if (!(condition)) { \
    std::cerr << "Check failed at " << __LINE__ << ": " #condition "\n"; std::abort(); \
} } while (false)

constexpr librebug::UsbInterfaceSpec spec{7, 2, 0x83, 4, 1};

class IdleTransferBackend final : public librebug::AdbBulkTransferBackend {
public:
    IdleTransferBackend(bool* closed, bool startOk) : closed_(closed), startOk_(startOk) {}
    bool start() noexcept override { return startOk_; }
    int submit(bool, std::uint8_t*, std::size_t, unsigned int, Completion, void*) noexcept override {
        return -1;
    }
    int cancel() noexcept override { return -1; }
    int poll(std::chrono::milliseconds) noexcept override { return 0; }
    void interrupt() noexcept override {}
    void close() noexcept override { *closed_ = true; }
private:
    bool* closed_;
    bool startOk_;
};

class TestIdentity final : public librebug::AdbHostIdentity {
public:
    librebug::AdbIdentityResult signToken(const std::uint8_t*, std::size_t,
                                           std::vector<std::uint8_t>*) noexcept override {
        return librebug::AdbIdentityResult::Failure;
    }
    bool publicKey(std::vector<std::uint8_t>*) noexcept override { return false; }
};

struct HandshakeSignal {
    std::mutex mutex;
    std::condition_variable changed;
    bool readSubmitted = false;
};

class HandshakeBlockingBackend final : public librebug::AdbBulkTransferBackend {
public:
    HandshakeBlockingBackend(HandshakeSignal* signal, bool* closed) noexcept
        : signal_(signal), closed_(closed) {}

    bool start() noexcept override { return true; }

    int submit(bool write, std::uint8_t*, std::size_t length, unsigned int,
               Completion completion, void* context) noexcept override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (pending_) { return LIBUSB_ERROR_BUSY; }
        pending_ = true;
        write_ = write;
        length_ = length;
        completion_ = completion;
        context_ = context;
        if (!write_) {
            std::lock_guard<std::mutex> signalLock(signal_->mutex);
            signal_->readSubmitted = true;
            signal_->changed.notify_all();
        }
        changed_.notify_all();
        return LIBUSB_SUCCESS;
    }

    int cancel() noexcept override {
        std::lock_guard<std::mutex> lock(mutex_);
        cancelled_ = true;
        changed_.notify_all();
        return LIBUSB_SUCCESS;
    }

    int poll(std::chrono::milliseconds timeout) noexcept override {
        Completion completion = nullptr;
        void* context = nullptr;
        std::size_t length = 0;
        librebug::AdbIoStatus status = librebug::AdbIoStatus::Ok;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            if (!(pending_ && write_)) {
                changed_.wait_for(lock, timeout, [this] {
                    return interrupted_ || (pending_ && write_) || (pending_ && cancelled_);
                });
            }
            if (pending_ && (write_ || cancelled_)) {
                completion = completion_;
                context = context_;
                length = write_ ? length_ : 0;
                status = write_ ? librebug::AdbIoStatus::Ok : librebug::AdbIoStatus::Cancelled;
                pending_ = false;
                cancelled_ = false;
                completion_ = nullptr;
                context_ = nullptr;
            }
            interrupted_ = false;
        }
        if (completion != nullptr) { completion(context, status, length); }
        return LIBUSB_SUCCESS;
    }

    void interrupt() noexcept override {
        std::lock_guard<std::mutex> lock(mutex_);
        interrupted_ = true;
        changed_.notify_all();
    }

    void close() noexcept override { *closed_ = true; }

private:
    HandshakeSignal* signal_;
    bool* closed_;
    std::mutex mutex_;
    std::condition_variable changed_;
    Completion completion_ = nullptr;
    void* context_ = nullptr;
    std::size_t length_ = 0;
    bool pending_ = false;
    bool write_ = false;
    bool cancelled_ = false;
    bool interrupted_ = false;
};

int fdCount() {
    DIR* dir = opendir("/proc/self/fd");
    CHECK(dir != nullptr);
    int count = 0;
    while (const auto* entry = readdir(dir)) { if (entry->d_name[0] != '.') { ++count; } }
    closedir(dir);
    return count;
}

class Backend final : public librebug::UsbBackend {
public:
    explicit Backend(int failure = 0, int alternate = 2) : failure_(failure), alternate_(alternate) {}
    int initialize(void** context) noexcept override {
        stage(1);
        if (failure_ == 1) { return LIBUSB_ERROR_IO; }
        *context = this;
        return 0;
    }
    int wrap(void* context, int fd, void** handle) noexcept override {
        CHECK(context == this);
        CHECK(fd != borrowed && fcntl(fd, F_GETFD) == FD_CLOEXEC);
        duplicate = fd;
        stage(2);
        if (failure_ == 2) { return LIBUSB_ERROR_IO; }
        *handle = this;
        return 0;
    }
    int validate(void* handle, const librebug::UsbInterfaceSpec& value) noexcept override {
        CHECK(handle == this && value.number == 7 && value.alternate == alternate_);
        stage(3);
        return failure_ == 3 ? LIBUSB_ERROR_INVALID_PARAM : 0;
    }
    int claim(void* handle, int number) noexcept override {
        CHECK(handle == this && number == 7);
        stage(4);
        return failure_ == 4 ? LIBUSB_ERROR_BUSY : 0;
    }
    int setAlternate(void* handle, int number, int alternate) noexcept override {
        CHECK(handle == this && number == 7 && alternate == alternate_);
        stage(5);
        return failure_ == 5 ? LIBUSB_ERROR_IO : 0;
    }
    void release(void* handle, int number) noexcept override {
        CHECK(handle == this && number == 7 && fcntl(duplicate, F_GETFD) >= 0);
        CHECK(!transportCreated || transportClosed);
        stage(7);
        if (blockRelease) {
            std::unique_lock<std::mutex> lock(gate);
            releasing = true;
            changed.notify_all();
            changed.wait(lock, [&] { return proceed; });
        }
    }
    int bulkOutPacketSize(void* handle, const librebug::UsbInterfaceSpec& value,
                          std::uint16_t* size) noexcept override {
        CHECK(handle == this && value.number == 7 && size != nullptr);
        stage(6);
        if (failure_ == 6) { return LIBUSB_ERROR_IO; }
        *size = failure_ == 9 ? 0 : 512;
        return 0;
    }
    std::unique_ptr<librebug::AdbUsbTransport> createBulkTransport(
        void*, void*, const librebug::UsbInterfaceSpec& value,
        std::uint16_t maxPacketSize) noexcept override {
        if (failure_ == 7) { return {}; }
        transportCreated = true;
        transportClosed = false;
        std::unique_ptr<librebug::AdbBulkTransferBackend> backend;
        if (blockHandshake) {
            backend.reset(new (std::nothrow) HandshakeBlockingBackend(&handshakeSignal, &transportClosed));
        } else {
            backend.reset(new (std::nothrow) IdleTransferBackend(&transportClosed, failure_ != 8));
        }
        if (backend == nullptr) { return {}; }
        auto* transport = new (std::nothrow) librebug::AdbUsbTransport(
            std::move(backend), value.endpointIn, value.endpointOut, maxPacketSize, value.protocol == 3
                ? librebug::UsbBulkWriteMode::FastbootCommand : librebug::UsbBulkWriteMode::AdbStream);
        return std::unique_ptr<librebug::AdbUsbTransport>(transport);
    }
    void close(void* handle) noexcept override {
        CHECK(handle == this && fcntl(duplicate, F_GETFD) >= 0);
        stage(8);
    }
    void exit(void* context) noexcept override {
        CHECK(context == this && (duplicate < 0 || fcntl(duplicate, F_GETFD) == -1));
        CHECK(fcntl(borrowed, F_GETFD) >= 0);
        stage(9);
    }
    void stage(int stage) noexcept { CHECK(count < calls.size()); calls[count++] = stage; }
    int borrowed = -1;
    int duplicate = -1;
    std::array<int, 10> calls{};
    std::size_t count = 0;
    bool blockRelease = false;
    bool blockHandshake = false;
    bool transportCreated = false;
    bool transportClosed = false;
    HandshakeSignal handshakeSignal;
    std::mutex gate;
    std::condition_variable changed;
    bool releasing = false;
    bool proceed = false;
private:
    int failure_;
    int alternate_;
};

void checkDescriptors() {
    libusb_endpoint_descriptor endpoints[3]{};
    endpoints[0].bEndpointAddress = 4;
    endpoints[0].bmAttributes = LIBUSB_TRANSFER_TYPE_BULK;
    endpoints[0].wMaxPacketSize = 512;
    endpoints[1] = endpoints[0];
    endpoints[1].bEndpointAddress = 0x83;
    libusb_interface_descriptor alternatives[2]{};
    auto& alt = alternatives[1];
    alt.bInterfaceNumber = 7;
    alt.bAlternateSetting = 2;
    alt.bInterfaceClass = 0xff;
    alt.bInterfaceSubClass = 0x42;
    alt.bInterfaceProtocol = 1;
    alt.bNumEndpoints = 2;
    alt.endpoint = endpoints;
    libusb_interface interfaces[2]{};
    interfaces[1].num_altsetting = 2;
    interfaces[1].altsetting = alternatives;
    libusb_config_descriptor config{};
    config.bNumInterfaces = 2;
    config.interface = interfaces;
    CHECK(librebug::validateUsbInterface(config, spec) == 0);
    auto changed = spec;
    changed.number = 1;
    CHECK(librebug::validateUsbInterface(config, changed) == LIBUSB_ERROR_NOT_FOUND);
    changed = spec;
    changed.alternate = 0;
    CHECK(librebug::validateUsbInterface(config, changed) == LIBUSB_ERROR_NOT_FOUND);
    alt.bInterfaceProtocol = 3;
    CHECK(librebug::validateUsbInterface(config, spec) == LIBUSB_ERROR_NOT_FOUND);
    changed = spec;
    changed.protocol = 3;
    CHECK(librebug::validateUsbInterface(config, changed) == 0);
    alt.bInterfaceProtocol = 1;
    alt.bInterfaceClass = 6;
    CHECK(librebug::validateUsbInterface(config, spec) == LIBUSB_ERROR_NOT_FOUND);
    alt.bInterfaceClass = 0xff;
    endpoints[1].bmAttributes = LIBUSB_TRANSFER_TYPE_INTERRUPT;
    CHECK(librebug::validateUsbInterface(config, spec) == LIBUSB_ERROR_INVALID_PARAM);
    endpoints[1].bmAttributes = LIBUSB_TRANSFER_TYPE_BULK;
    endpoints[1].wMaxPacketSize = 0;
    CHECK(librebug::validateUsbInterface(config, spec) == LIBUSB_ERROR_INVALID_PARAM);
    endpoints[1].wMaxPacketSize = 512;
    endpoints[2] = endpoints[1];
    alt.bNumEndpoints = 3;
    CHECK(librebug::validateUsbInterface(config, spec) == LIBUSB_ERROR_INVALID_PARAM);
    alt.bNumEndpoints = 1;
    CHECK(librebug::validateUsbInterface(config, spec) == LIBUSB_ERROR_INVALID_PARAM);
    changed = spec;
    changed.endpointIn = 3;
    CHECK(!changed.valid());
    changed = spec;
    changed.endpointOut = 0x84;
    CHECK(!changed.valid());
}

void checkLifetime(int borrowed) {
    const int before = fdCount();
    for (int failure = 0; failure <= 9; ++failure) {
        for (int iteration = 0; iteration < 1000; ++iteration) {
            Backend backend(failure);
            backend.borrowed = borrowed;
            librebug::UsbSessionRegistry registry(backend);
            const auto id = registry.open(borrowed, spec, 42);
            if (failure == 0) {
                CHECK(id > 0);
                CHECK(registry.open(borrowed, spec, 43) == LIBUSB_ERROR_BUSY);
                CHECK(registry.close(id, 43) == LIBUSB_ERROR_NOT_FOUND);
                CHECK(registry.close(id, 42) == 0);
                CHECK(registry.close(id, 42) == LIBUSB_ERROR_NOT_FOUND);
            } else {
                CHECK(id < 0);
            }
            // Failures before claim must never release an interface they do not own.
            std::array<int, 9> expected{1, 2, 3, 4, 5, 6, 7, 8, 9};
            std::size_t count = 9;
            if (failure > 0) {
                count = static_cast<std::size_t>(failure > 6 ? 6 : failure);
                if (failure >= 5) { expected[count++] = 7; }
                if (failure >= 3) { expected[count++] = 8; }
                if (failure >= 2) { expected[count++] = 9; }
            }
            CHECK(backend.count == count);
            for (std::size_t i = 0; i < count; ++i) { CHECK(backend.calls[i] == expected[i]); }
            CHECK(fcntl(borrowed, F_GETFD) >= 0);
            CHECK(before == fdCount());
        }
    }
    Backend backend;
    backend.borrowed = borrowed;
    librebug::UsbSessionRegistry registry(backend);
    auto invalid = spec;
    invalid.protocol = 2;
    CHECK(registry.open(borrowed, invalid, 1) == LIBUSB_ERROR_INVALID_PARAM);
    CHECK(registry.open(-1, spec, 1) == LIBUSB_ERROR_INVALID_PARAM);
    CHECK(registry.open(borrowed, spec, 0) == LIBUSB_ERROR_INVALID_PARAM);
    auto closed = librebug::UniqueFd::duplicate(borrowed);
    const int deadFd = closed.get();
    closed.reset();
    CHECK(registry.open(deadFd, spec, 1) == LIBUSB_ERROR_IO);
    CHECK(backend.count == 0);
    const auto oldId = registry.open(borrowed, spec, 1);
    CHECK(oldId > 0 && registry.close(oldId, 1) == 0);
    backend.count = 0;
    const auto newId = registry.open(borrowed, spec, 1);
    CHECK(newId > oldId);
    CHECK(registry.close(oldId, 1) == LIBUSB_ERROR_NOT_FOUND);
    CHECK(registry.close(newId, 1) == 0);
    CHECK(before == fdCount());
}

void checkConcurrentClose(int borrowed) {
    Backend backend;
    backend.borrowed = borrowed;
    backend.blockRelease = true;
    librebug::UsbSessionRegistry registry(backend);
    const auto id = registry.open(borrowed, spec, 1);
    CHECK(id > 0);
    std::thread closing([&] { CHECK(registry.close(id, 1) == 0); });
    {
        std::unique_lock<std::mutex> lock(backend.gate);
        CHECK(backend.changed.wait_for(lock, std::chrono::seconds(5), [&] { return backend.releasing; }));
    }
    CHECK(registry.open(borrowed, spec, 2) == LIBUSB_ERROR_BUSY);
    CHECK(registry.close(id, 1) == LIBUSB_ERROR_NOT_FOUND);
    {
        std::lock_guard<std::mutex> lock(backend.gate);
        backend.proceed = true;
    }
    backend.changed.notify_all();
    closing.join();
    backend.count = 0;
    const auto nextId = registry.open(borrowed, spec, 2);
    CHECK(nextId > id && registry.close(nextId, 2) == 0);
}

void checkFastbootBulkTransportAndSessionGuards(int borrowed) {
    Backend backend;
    backend.borrowed = borrowed;
    librebug::UsbSessionRegistry registry(backend);
    auto fastboot = spec;
    fastboot.protocol = 3;
    const auto id = registry.open(borrowed, fastboot, 1);
    CHECK(id > 0 && backend.transportCreated);
    CHECK(registry.startFastbootGetvar(id, 2, "product") == LIBUSB_ERROR_NOT_FOUND);
    CHECK(registry.startFastbootGetvar(id + 1, 1, "product") == LIBUSB_ERROR_NOT_FOUND);
    CHECK(registry.startFastbootDownload(id, 2, borrowed) == LIBUSB_ERROR_NOT_FOUND);
    CHECK(registry.startFastbootErase(id, 2, "userdata", librebug::FastbootSlotPolicy::Current) == LIBUSB_ERROR_NOT_FOUND);
    CHECK(registry.startFastbootErase(id + 1, 1, "userdata", librebug::FastbootSlotPolicy::Current) == LIBUSB_ERROR_NOT_FOUND);
    CHECK(registry.confirmFastbootFlash(id, 2, true) == LIBUSB_ERROR_NOT_FOUND);
    CHECK(registry.startFastbootErase(id, 1, "bad/name", librebug::FastbootSlotPolicy::Current) == LIBUSB_ERROR_INVALID_PARAM);
    CHECK(registry.startFastbootErase(id, 1, "userdata", static_cast<librebug::FastbootSlotPolicy>(99)) == LIBUSB_ERROR_INVALID_PARAM);
    CHECK(registry.startFastbootErase(id, 1, "userdata", librebug::FastbootSlotPolicy::Current,
        {std::chrono::seconds(0), std::chrono::minutes(15), std::chrono::hours(2)}) == LIBUSB_ERROR_INVALID_PARAM);
    CHECK(registry.startFastbootGetvar(id, 1, "bad name") == LIBUSB_ERROR_INVALID_PARAM);
    CHECK(registry.startFastbootReboot(id, 2, librebug::FastbootRebootTarget::System) == LIBUSB_ERROR_NOT_FOUND);
    CHECK(registry.startFastbootReboot(id, 1, static_cast<librebug::FastbootRebootTarget>(99)) == LIBUSB_ERROR_INVALID_PARAM);
    CHECK(registry.startAdbShell(id, 1, "id") == LIBUSB_ERROR_NOT_SUPPORTED);
    CHECK(registry.startFastbootGetvar(id, 1, "product") == LIBUSB_SUCCESS);
    CHECK(registry.adbOperationSnapshot(id, 1).kind == librebug::AdbOperationKind::FastbootGetvar);
    CHECK(registry.close(id, 1) == 0);
    const std::array<int, 9> expected{1, 2, 3, 4, 5, 6, 7, 8, 9};
    CHECK(backend.count == expected.size());
    for (std::size_t i = 0; i < expected.size(); ++i) { CHECK(backend.calls[i] == expected[i]); }
}

void checkSessionHandshakeWorkerLifecycle(int borrowed) {
    Backend backend;
    backend.borrowed = borrowed;
    librebug::UsbSessionRegistry registry(backend);
    const auto id = registry.open(borrowed, spec, 1);
    CHECK(id > 0);
    CHECK(registry.startFastbootGetvar(id, 1, "product") == LIBUSB_ERROR_NOT_SUPPORTED);
    CHECK(registry.startFastbootErase(id, 1, "userdata", librebug::FastbootSlotPolicy::Current) == LIBUSB_ERROR_NOT_SUPPORTED);
    CHECK(registry.startAdbHandshake(id, 1, nullptr) == LIBUSB_ERROR_INVALID_PARAM);
    CHECK(registry.startAdbHandshake(id, 1, std::make_unique<TestIdentity>()) == LIBUSB_SUCCESS);
    CHECK(registry.startAdbHandshake(id, 1, std::make_unique<TestIdentity>()) == LIBUSB_ERROR_BUSY);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    auto snapshot = registry.adbHandshakeSnapshot(id, 1);
    while (snapshot.status != librebug::AdbHandshakeWorkerStatus::Failed &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        snapshot = registry.adbHandshakeSnapshot(id, 1);
    }
    CHECK(snapshot.status == librebug::AdbHandshakeWorkerStatus::Failed);
    CHECK(snapshot.streamError == librebug::AdbStreamError::TransportError);
    CHECK(registry.close(id, 1) == LIBUSB_SUCCESS);
    CHECK(backend.transportClosed);

    Backend fastbootBackend;
    fastbootBackend.borrowed = borrowed;
    librebug::UsbSessionRegistry fastbootRegistry(fastbootBackend);
    auto fastboot = spec;
    fastboot.protocol = 3;
    const auto fastbootId = fastbootRegistry.open(borrowed, fastboot, 2);
    CHECK(fastbootId > 0);
    CHECK(fastbootRegistry.startAdbHandshake(fastbootId, 2,
          std::make_unique<TestIdentity>()) == LIBUSB_ERROR_NOT_SUPPORTED);
    CHECK(fastbootRegistry.close(fastbootId, 2) == LIBUSB_SUCCESS);
    CHECK(fastbootBackend.transportCreated && fastbootBackend.transportClosed);
}

void checkCloseCancelsBlockedHandshake(int borrowed) {
    Backend backend;
    backend.borrowed = borrowed;
    backend.blockHandshake = true;
    librebug::UsbSessionRegistry registry(backend);
    const auto id = registry.open(borrowed, spec, 1);
    CHECK(id > 0);
    CHECK(registry.startAdbHandshake(id, 1, std::make_unique<TestIdentity>()) == LIBUSB_SUCCESS);
    {
        std::unique_lock<std::mutex> lock(backend.handshakeSignal.mutex);
        CHECK(backend.handshakeSignal.changed.wait_for(lock, std::chrono::seconds(5), [&] {
            return backend.handshakeSignal.readSubmitted;
        }));
    }
    CHECK(registry.close(id, 1) == LIBUSB_SUCCESS);
    CHECK(backend.transportClosed);
    CHECK(backend.count == 9);
    const std::array<int, 9> expected{1, 2, 3, 4, 5, 6, 7, 8, 9};
    for (std::size_t i = 0; i < expected.size(); ++i) { CHECK(backend.calls[i] == expected[i]); }
}

void checkDefaultAlternateDoesNotSendRequest(int borrowed) {
    Backend backend(0, 0);
    backend.borrowed = borrowed;
    librebug::UsbSessionRegistry registry(backend);
    auto defaultAlternate = spec;
    defaultAlternate.alternate = 0;
    const auto id = registry.open(borrowed, defaultAlternate, 1);
    CHECK(id > 0);
    CHECK(registry.close(id, 1) == 0);
    const std::array<int, 8> expected{1, 2, 3, 4, 6, 7, 8, 9};
    CHECK(backend.count == expected.size());
    for (std::size_t i = 0; i < expected.size(); ++i) { CHECK(backend.calls[i] == expected[i]); }
}

}

int main() {
    int pipeFds[2];
    CHECK(pipe(pipeFds) == 0);
    librebug::UniqueFd input(pipeFds[0]), output(pipeFds[1]);
    checkDescriptors();
    checkLifetime(input.get());
    checkConcurrentClose(input.get());
    checkDefaultAlternateDoesNotSendRequest(input.get());
    checkFastbootBulkTransportAndSessionGuards(input.get());
    checkSessionHandshakeWorkerLifecycle(input.get());
    checkCloseCancelsBlockedHandshake(input.get());
    // Real libusb must reject a non-USB descriptor while leaving its owner alive.
    const int before = fdCount();
    for (int i = 0; i < 1000; ++i) {
        librebug::UsbSessionRegistry registry(librebug::systemUsbBackend());
        CHECK(registry.open(input.get(), spec, 1) < 0);
    }
    CHECK(fdCount() == before && fcntl(input.get(), F_GETFD) >= 0);
    std::cout << "USB sessions passed: descriptors, 10000 fake lifetimes, 1000 real wrap failures, concurrent close\n";
}
