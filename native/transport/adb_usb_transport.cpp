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

#include "transport/adb_usb_transport.hpp"

#include <libusb.h>

#include <algorithm>
#include <array>
#include <condition_variable>
#include <limits>
#include <mutex>
#include <sys/time.h>
#include <thread>
#include <utility>

namespace librebug {
namespace {

AdbIoStatus mapTransferStatus(libusb_transfer_status status) noexcept {
    switch (status) {
        case LIBUSB_TRANSFER_COMPLETED: return AdbIoStatus::Ok;
        case LIBUSB_TRANSFER_TIMED_OUT: return AdbIoStatus::Timeout;
        case LIBUSB_TRANSFER_CANCELLED: return AdbIoStatus::Cancelled;
        case LIBUSB_TRANSFER_NO_DEVICE: return AdbIoStatus::Detached;
        case LIBUSB_TRANSFER_ERROR:
        case LIBUSB_TRANSFER_STALL:
        case LIBUSB_TRANSFER_OVERFLOW: return AdbIoStatus::Error;
    }
    return AdbIoStatus::Error;
}

class LibusbBulkTransferBackend final : public AdbBulkTransferBackend {
public:
    LibusbBulkTransferBackend(libusb_context* context, libusb_device_handle* handle,
                              unsigned char endpointIn, unsigned char endpointOut) noexcept
        : context_(context), handle_(handle), endpointIn_(endpointIn), endpointOut_(endpointOut) {}
    bool start() noexcept override { return context_ != nullptr && handle_ != nullptr; }
    int submit(bool write, std::uint8_t* buffer, std::size_t length, unsigned int timeoutMs,
               Completion completion, void* completionContext) noexcept override {
        auto& slot = slots_[write ? 1 : 0];
        if (slot.transfer != nullptr || completion == nullptr ||
            length > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
            return LIBUSB_ERROR_INVALID_PARAM;
        }
        slot.transfer = libusb_alloc_transfer(0);
        if (slot.transfer == nullptr) { return LIBUSB_ERROR_NO_MEM; }
        slot.completion = completion;
        slot.context = completionContext;
        libusb_fill_bulk_transfer(slot.transfer, handle_, write ? endpointOut_ : endpointIn_, buffer,
            static_cast<int>(length), &LibusbBulkTransferBackend::completed, &slot, timeoutMs);
        const int result = libusb_submit_transfer(slot.transfer);
        if (result != LIBUSB_SUCCESS) {
            libusb_free_transfer(slot.transfer);
            slot = Slot{};
        }
        return result;
    }
    int cancel() noexcept override {
        int result = LIBUSB_ERROR_NOT_FOUND;
        for (auto& slot : slots_) {
            if (slot.transfer != nullptr) { result = libusb_cancel_transfer(slot.transfer); }
        }
        return result;
    }
    int poll(std::chrono::milliseconds timeout) noexcept override {
        timeval value{};
        value.tv_sec = static_cast<decltype(value.tv_sec)>(timeout.count() / 1000);
        value.tv_usec = static_cast<decltype(value.tv_usec)>((timeout.count() % 1000) * 1000);
        return libusb_handle_events_timeout(context_, &value);
    }
    void interrupt() noexcept override {
        if (context_ != nullptr) { libusb_interrupt_event_handler(context_); }
    }
    void close() noexcept override {}
private:
    struct Slot {
        libusb_transfer* transfer = nullptr;
        Completion completion = nullptr;
        void* context = nullptr;
    };
    static void LIBUSB_CALL completed(libusb_transfer* transfer) noexcept {
        auto* slot = static_cast<Slot*>(transfer->user_data);
        const auto actual = transfer->actual_length < 0
            ? std::size_t{0} : static_cast<std::size_t>(transfer->actual_length);
        const auto status = actual <= static_cast<std::size_t>(transfer->length)
            ? mapTransferStatus(transfer->status) : AdbIoStatus::Error;
        const auto callback = slot->completion;
        void* context = slot->context;
        *slot = Slot{};
        libusb_free_transfer(transfer);
        if (callback != nullptr) { callback(context, status, actual); }
    }
    libusb_context* context_;
    libusb_device_handle* handle_;
    unsigned char endpointIn_;
    unsigned char endpointOut_;
    std::array<Slot, 2> slots_{};
};

unsigned int timeoutMilliseconds(std::chrono::steady_clock::time_point deadline) noexcept {
    if (deadline == std::chrono::steady_clock::time_point::max()) { return 0; }
    const auto now = std::chrono::steady_clock::now();
    if (deadline <= now) { return 1; }
    const auto remaining = deadline - now;
    auto rounded = std::chrono::duration_cast<std::chrono::milliseconds>(remaining);
    if (rounded < remaining) { ++rounded; }
    return static_cast<unsigned int>(std::clamp<std::int64_t>(
        rounded.count(), 1, std::numeric_limits<unsigned int>::max()));
}

}

class AdbUsbTransport::Impl final {
public:
    using Clock = std::chrono::steady_clock;
    Impl(std::unique_ptr<AdbBulkTransferBackend> backend, int endpointIn, int endpointOut,
         std::uint16_t maxPacketSize, UsbBulkWriteMode mode) noexcept
        : backend_(std::move(backend)), endpointIn_(endpointIn), endpointOut_(endpointOut),
          maxPacketSize_(maxPacketSize), writeMode_(mode) {
        for (auto& lane : lanes_) {
            lane.owner = this;
            lane.deadline = Clock::now() + std::chrono::seconds(30);
        }
    }
    ~Impl() { close(); }
    bool start() noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopping_ || terminalStatus_ != AdbIoStatus::Ok) { return false; }
        if (started_) { return true; }
        if (backend_ == nullptr || maxPacketSize_ == 0 || endpointIn_ < 0x81 || endpointIn_ > 0x8f ||
            endpointOut_ < 1 || endpointOut_ > 15 || !backend_->start()) { return false; }
        try {
            started_ = true;
            eventThread_ = std::thread([this] { run(); });
            return true;
        } catch (...) {
            started_ = false;
            stopping_ = true;
            backend_->close();
            closed_ = true;
            changed_.notify_all();
            return false;
        }
    }
    AdbIoStatus read(std::uint8_t* destination, std::size_t requested, std::size_t* actual) noexcept {
        if (actual == nullptr) { return AdbIoStatus::Error; }
        *actual = 0;
        if (requested != 0 && destination == nullptr) { return AdbIoStatus::Error; }
        std::unique_lock<std::mutex> operation(operations_[0], std::try_to_lock);
        if (!operation.owns_lock()) { return AdbIoStatus::Error; }
        if (!start()) { return unavailableStatus(); }
        return transfer(false, destination, requested, actual);
    }
    AdbIoStatus write(std::uint8_t* source, std::size_t requested, std::size_t* actual) noexcept {
        if (actual == nullptr) { return AdbIoStatus::Error; }
        *actual = 0;
        if (requested != 0 && source == nullptr) { return AdbIoStatus::Error; }
        std::unique_lock<std::mutex> operation(operations_[1], std::try_to_lock);
        if (!operation.owns_lock()) { return AdbIoStatus::Error; }
        if (!start()) { return unavailableStatus(); }
        if (writeMode_ == UsbBulkWriteMode::FastbootCommand) {
            // A command is one USB message: no suffix retry and no ADB ZLP.
            const auto status = transfer(true, source, requested, actual);
            if (status == AdbIoStatus::Ok && *actual != requested) {
                cancel();
                return AdbIoStatus::Error;
            }
            return status;
        }
        if (requested == 0) { return transfer(true, source, 0, actual); }
        std::size_t offset = 0, lastLength = 0;
        while (offset < requested) {
            std::size_t count = 0;
            lastLength = requested - offset;
            const auto status = transfer(true, source + offset, lastLength, &count);
            if (count > requested - offset) { return AdbIoStatus::Error; }
            offset += count;
            *actual = offset;
            if (status != AdbIoStatus::Ok) { return status; }
            if (count == 0) { return AdbIoStatus::Error; }
        }
        // The completed suffix, not the original buffer, determines the ZLP.
        if (lastLength % maxPacketSize_ == 0) {
            std::size_t ignored = 0;
            const auto status = transfer(true, nullptr, 0, &ignored, true);
            if (status != AdbIoStatus::Ok) { return status; }
        }
        return AdbIoStatus::Ok;
    }
    void cancel() noexcept {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            latch(AdbIoStatus::Cancelled);
            changed_.notify_all();
        }
        if (backend_ != nullptr) { backend_->interrupt(); }
    }
    void setDeadline(Clock::time_point deadline, int direction = -1) noexcept {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (std::size_t i = 0; i < lanes_.size(); ++i) {
                if (direction >= 0 && i != static_cast<std::size_t>(direction)) { continue; }
                auto& lane = lanes_[i];
                lane.deadline = deadline;
                if (lane.ready || lane.pending) { lane.request.deadline = std::min(lane.request.deadline, deadline); }
            }
        }
        if (backend_ != nullptr) { backend_->interrupt(); }
    }
    void close() noexcept {
        bool join = false;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            if (closed_) { return; }
            if (stopping_) { changed_.wait(lock, [this] { return closed_; }); return; }
            stopping_ = true;
            latch(AdbIoStatus::Cancelled);
            changed_.notify_all();
            join = started_;
        }
        if (backend_ != nullptr) { backend_->interrupt(); }
        if (join && eventThread_.joinable()) { eventThread_.join(); }
        // Both callers must consume their terminal callbacks before USB is released.
        std::scoped_lock operations(operations_[0], operations_[1]);
        if (backend_ != nullptr) { backend_->close(); }
        std::lock_guard<std::mutex> lock(mutex_);
        started_ = false;
        closed_ = true;
        changed_.notify_all();
    }
private:
    struct Request {
        std::uint8_t* buffer = nullptr;
        std::size_t requested = 0;
        std::size_t actual = 0;
        AdbIoStatus status = AdbIoStatus::Error;
        Clock::time_point deadline{};
        bool done = false;
    };
    struct Lane {
        Impl* owner = nullptr;
        Request request;
        Clock::time_point deadline{};
        bool ready = false;
        bool pending = false;
    };
    void latch(AdbIoStatus status) noexcept {
        if (terminalStatus_ == AdbIoStatus::Ok) { terminalStatus_ = status; }
    }
    AdbIoStatus unavailableStatus() noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        return terminalStatus_ != AdbIoStatus::Ok ? terminalStatus_ : AdbIoStatus::Error;
    }
    AdbIoStatus transfer(bool write, std::uint8_t* buffer, std::size_t requested,
                         std::size_t* actual, bool zlp = false) noexcept {
        *actual = 0;
        if ((requested != 0 && buffer == nullptr) ||
            requested > static_cast<std::size_t>(std::numeric_limits<int>::max())) { return AdbIoStatus::Error; }
        std::unique_lock<std::mutex> lock(mutex_);
        if (terminalStatus_ != AdbIoStatus::Ok) { return terminalStatus_; }
        if (!started_ || stopping_) { return AdbIoStatus::Cancelled; }
        if (requested == 0 && !zlp) { return AdbIoStatus::Ok; }
        auto& lane = lanes_[write ? 1 : 0];
        if (lane.ready || lane.pending) { return AdbIoStatus::Error; }
        if (Clock::now() >= lane.deadline) {
            latch(AdbIoStatus::Timeout);
            changed_.notify_all();
            backend_->interrupt();
            return terminalStatus_;
        }
        lane.request = Request{};
        lane.request.buffer = buffer;
        lane.request.requested = requested;
        lane.request.deadline = lane.deadline;
        lane.ready = true;
        changed_.notify_all();
        backend_->interrupt();
        changed_.wait(lock, [&lane] { return lane.request.done; });
        *actual = lane.request.actual;
        return lane.request.status;
    }
    static void completion(void* context, AdbIoStatus status, std::size_t actual) noexcept {
        auto& lane = *static_cast<Lane*>(context);
        lane.owner->complete(lane, status, actual);
    }
    void complete(Lane& lane, AdbIoStatus status, std::size_t actual) noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!lane.pending) { return; }
        auto& request = lane.request;
        request.actual = actual <= request.requested ? actual : 0;
        if (actual > request.requested || (status == AdbIoStatus::Ok && request.requested != 0 && actual == 0)) {
            status = AdbIoStatus::Error;
        }
        if (status != AdbIoStatus::Ok) { latch(status); }
        request.status = terminalStatus_ != AdbIoStatus::Ok ? terminalStatus_ : status;
        request.done = true;
        lane.pending = false;
        changed_.notify_all();
    }
    void finishWithoutTransfer(Lane& lane, AdbIoStatus status) noexcept {
        latch(status);
        lane.request.status = terminalStatus_;
        lane.request.actual = 0;
        lane.request.done = true;
        lane.ready = false;
        changed_.notify_all();
    }
    void run() noexcept {
        bool cancellationIssued = false;
        for (;;) {
            {
                std::unique_lock<std::mutex> lock(mutex_);
                changed_.wait_for(lock, std::chrono::milliseconds(10), [this] {
                    return lanes_[0].ready || lanes_[1].ready || terminalStatus_ != AdbIoStatus::Ok;
                });
                for (std::size_t i = 0; i < lanes_.size(); ++i) {
                    auto& lane = lanes_[i];
                    if (lane.ready) {
                        if (terminalStatus_ != AdbIoStatus::Ok) { finishWithoutTransfer(lane, terminalStatus_); }
                        else if (Clock::now() >= lane.request.deadline) { finishWithoutTransfer(lane, AdbIoStatus::Timeout); }
                        else {
                            lane.ready = false;
                            const int result = backend_->submit(i == 1, lane.request.buffer, lane.request.requested,
                                timeoutMilliseconds(lane.request.deadline), &completion, &lane);
                            if (result == 0) { lane.pending = true; }
                            else { finishWithoutTransfer(lane, result == LIBUSB_ERROR_NO_DEVICE ? AdbIoStatus::Detached : AdbIoStatus::Error); }
                        }
                    }
                    if (lane.pending && Clock::now() >= lane.request.deadline) { latch(AdbIoStatus::Timeout); }
                }
                if (terminalStatus_ != AdbIoStatus::Ok) {
                    if (!cancellationIssued && (lanes_[0].pending || lanes_[1].pending)) {
                        backend_->cancel();
                        cancellationIssued = true;
                    }
                    if (!lanes_[0].pending && !lanes_[1].pending && !lanes_[0].ready && !lanes_[1].ready) { break; }
                }
            }
            const int result = backend_->poll(std::chrono::milliseconds(10));
            if (result != 0 && result != LIBUSB_ERROR_INTERRUPTED) {
                std::lock_guard<std::mutex> lock(mutex_);
                latch(AdbIoStatus::Error);
                changed_.notify_all();
            }
        }
    }
    std::unique_ptr<AdbBulkTransferBackend> backend_;
    int endpointIn_;
    int endpointOut_;
    std::uint16_t maxPacketSize_;
    UsbBulkWriteMode writeMode_;
    std::array<std::mutex, 2> operations_;
    std::mutex mutex_;
    std::condition_variable changed_;
    std::thread eventThread_;
    std::array<Lane, 2> lanes_{};
    AdbIoStatus terminalStatus_ = AdbIoStatus::Ok;
    bool started_ = false;
    bool stopping_ = false;
    bool closed_ = false;
};

AdbUsbTransport::AdbUsbTransport(void* context, void* handle, int endpointIn,
                                 int endpointOut, std::uint16_t maxPacketSize, UsbBulkWriteMode mode) noexcept {
    try {
        auto backend = std::make_unique<LibusbBulkTransferBackend>(
            static_cast<libusb_context*>(context), static_cast<libusb_device_handle*>(handle),
            static_cast<unsigned char>(endpointIn), static_cast<unsigned char>(endpointOut));
        impl_ = std::make_unique<Impl>(std::move(backend), endpointIn, endpointOut, maxPacketSize, mode);
    } catch (...) {
        impl_.reset();
    }
}

AdbUsbTransport::AdbUsbTransport(std::unique_ptr<AdbBulkTransferBackend> backend,
                                 int endpointIn, int endpointOut,
                                 std::uint16_t maxPacketSize, UsbBulkWriteMode mode) noexcept {
    try { impl_ = std::make_unique<Impl>(std::move(backend), endpointIn, endpointOut, maxPacketSize, mode); }
    catch (...) { impl_.reset(); }
}

AdbUsbTransport::~AdbUsbTransport() = default;

bool AdbUsbTransport::start() noexcept { return impl_ != nullptr && impl_->start(); }

AdbIoStatus AdbUsbTransport::read(std::uint8_t* destination, std::size_t requested,
                                  std::size_t* actualLength) noexcept {
    if (actualLength != nullptr) { *actualLength = 0; }
    return impl_ == nullptr ? AdbIoStatus::Error : impl_->read(destination, requested, actualLength);
}

AdbIoStatus AdbUsbTransport::write(const std::uint8_t* source, std::size_t requested,
                                   std::size_t* actualLength) noexcept {
    if (actualLength != nullptr) { *actualLength = 0; }
    return impl_ == nullptr ? AdbIoStatus::Error
        : impl_->write(const_cast<std::uint8_t*>(source), requested, actualLength);
}

void AdbUsbTransport::cancel() noexcept { if (impl_ != nullptr) { impl_->cancel(); } }

void AdbUsbTransport::setDeadline(std::chrono::steady_clock::time_point deadline) noexcept {
    if (impl_ != nullptr) { impl_->setDeadline(deadline); }
}

void AdbUsbTransport::setReadDeadline(std::chrono::steady_clock::time_point deadline) noexcept {
    if (impl_ != nullptr) { impl_->setDeadline(deadline, 0); }
}
void AdbUsbTransport::setWriteDeadline(std::chrono::steady_clock::time_point deadline) noexcept {
    if (impl_ != nullptr) { impl_->setDeadline(deadline, 1); }
}

void AdbUsbTransport::close() noexcept { if (impl_ != nullptr) { impl_->close(); } }

}
