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
        if (transfer_ != nullptr || completion == nullptr ||
            length > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
            return LIBUSB_ERROR_INVALID_PARAM;
        }
        transfer_ = libusb_alloc_transfer(0);
        if (transfer_ == nullptr) { return LIBUSB_ERROR_NO_MEM; }
        completion_ = completion;
        completionContext_ = completionContext;
        libusb_fill_bulk_transfer(transfer_, handle_, write ? endpointOut_ : endpointIn_, buffer,
                                  static_cast<int>(length), &LibusbBulkTransferBackend::completed,
                                  this, timeoutMs);
        const int result = libusb_submit_transfer(transfer_);
        if (result != LIBUSB_SUCCESS) {
            libusb_free_transfer(transfer_);
            transfer_ = nullptr;
            completion_ = nullptr;
            completionContext_ = nullptr;
        }
        return result;
    }

    int cancel() noexcept override {
        return transfer_ == nullptr ? LIBUSB_ERROR_NOT_FOUND : libusb_cancel_transfer(transfer_);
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

    // Each transfer is freed by its terminal callback before the pump is joined.
    void close() noexcept override {}

private:
    static void LIBUSB_CALL completed(libusb_transfer* transfer) noexcept {
        auto* self = static_cast<LibusbBulkTransferBackend*>(transfer->user_data);
        const auto actual = transfer->actual_length < 0
            ? std::size_t{0} : static_cast<std::size_t>(transfer->actual_length);
        const auto status = actual <= static_cast<std::size_t>(transfer->length)
            ? mapTransferStatus(transfer->status) : AdbIoStatus::Error;
        const auto callback = self->completion_;
        void* context = self->completionContext_;
        self->transfer_ = nullptr;
        self->completion_ = nullptr;
        self->completionContext_ = nullptr;
        libusb_free_transfer(transfer);
        if (callback != nullptr) { callback(context, status, actual); }
    }

    libusb_context* context_;
    libusb_device_handle* handle_;
    unsigned char endpointIn_;
    unsigned char endpointOut_;
    libusb_transfer* transfer_ = nullptr;
    Completion completion_ = nullptr;
    void* completionContext_ = nullptr;
};

unsigned int timeoutMilliseconds(std::chrono::steady_clock::time_point deadline) noexcept {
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
         std::uint16_t maxPacketSize) noexcept
        : backend_(std::move(backend)), endpointIn_(endpointIn), endpointOut_(endpointOut),
          maxPacketSize_(maxPacketSize), deadline_(Clock::now() + std::chrono::seconds(30)) {}

    ~Impl() { close(); }

    bool start() noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopping_ || cancelRequested_ || terminalStatus_ != AdbIoStatus::Ok) { return false; }
        if (started_) { return true; }
        if (backend_ == nullptr || maxPacketSize_ == 0 ||
            endpointIn_ < 0x81 || endpointIn_ > 0x8f ||
            endpointOut_ < 1 || endpointOut_ > 15 || !backend_->start()) {
            return false;
        }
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

    AdbIoStatus read(std::uint8_t* destination, std::size_t requested,
                     std::size_t* actualLength) noexcept {
        if (actualLength == nullptr) { return AdbIoStatus::Error; }
        *actualLength = 0;
        if (requested != 0 && destination == nullptr) { return AdbIoStatus::Error; }
        std::unique_lock<std::mutex> operation(operationMutex_, std::try_to_lock);
        if (!operation.owns_lock()) { return AdbIoStatus::Error; }
        if (!start()) { return unavailableStatus(); }
        return transfer(false, destination, requested, actualLength);
    }

    AdbIoStatus write(std::uint8_t* source, std::size_t requested,
                      std::size_t* actualLength) noexcept {
        if (actualLength == nullptr) { return AdbIoStatus::Error; }
        *actualLength = 0;
        if (requested != 0 && source == nullptr) { return AdbIoStatus::Error; }
        std::unique_lock<std::mutex> operation(operationMutex_, std::try_to_lock);
        if (!operation.owns_lock()) { return AdbIoStatus::Error; }
        if (!start()) { return unavailableStatus(); }
        if (requested == 0) { return transfer(true, source, 0, actualLength); }

        std::size_t offset = 0;
        std::size_t lastTransferLength = 0;
        while (offset < requested) {
            std::size_t actual = 0;
            lastTransferLength = requested - offset;
            const auto status = transfer(true, source + offset, lastTransferLength, &actual);
            if (actual > requested - offset) { return AdbIoStatus::Error; }
            offset += actual;
            *actualLength = offset;
            if (status != AdbIoStatus::Ok) { return status; }
            if (actual == 0) { return AdbIoStatus::Error; }
        }

        // A short write has already ended its USB transfer. The final suffix,
        // rather than the original buffer, determines whether a ZLP is needed.
        if (lastTransferLength % maxPacketSize_ == 0) {
            std::size_t ignored = 0;
            const auto status = transfer(true, nullptr, 0, &ignored, true);
            if (status != AdbIoStatus::Ok) { return status; }
        }
        return AdbIoStatus::Ok;
    }

    void cancel() noexcept {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            cancelRequested_ = true;
            changed_.notify_all();
        }
        if (backend_ != nullptr) { backend_->interrupt(); }
    }

    void setDeadline(Clock::time_point deadline) noexcept {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            deadline_ = deadline;
            if (requestReady_ || pending_) {
                request_.deadline = std::min(request_.deadline, deadline);
            }
        }
        if (backend_ != nullptr) { backend_->interrupt(); }
    }

    void close() noexcept {
        bool join = false;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            if (closed_) { return; }
            if (stopping_) {
                changed_.wait(lock, [this] { return closed_; });
                return;
            }
            stopping_ = true;
            cancelRequested_ = true;
            changed_.notify_all();
            join = started_;
        }
        if (backend_ != nullptr) { backend_->interrupt(); }
        if (join && eventThread_.joinable() && eventThread_.get_id() != std::this_thread::get_id()) {
            eventThread_.join();
        }
        // A terminal callback wakes the worker, but the worker still needs to
        // consume its result before the session can destroy this adapter.
        std::lock_guard<std::mutex> operation(operationMutex_);
        if (backend_ != nullptr) { backend_->close(); }
        std::lock_guard<std::mutex> lock(mutex_);
        started_ = false;
        closed_ = true;
        changed_.notify_all();
    }

private:
    AdbIoStatus unavailableStatus() noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        if (terminalStatus_ != AdbIoStatus::Ok) { return terminalStatus_; }
        return stopping_ || cancelRequested_ ? AdbIoStatus::Cancelled : AdbIoStatus::Error;
    }

    struct Request {
        bool write = false;
        std::uint8_t* buffer = nullptr;
        std::size_t requested = 0;
        std::size_t actual = 0;
        AdbIoStatus status = AdbIoStatus::Error;
        Clock::time_point deadline{};
        bool done = false;
    };

    AdbIoStatus transfer(bool write, std::uint8_t* buffer, std::size_t requested,
                         std::size_t* actualLength, bool sendZeroLength = false) noexcept {
        if (actualLength == nullptr) { return AdbIoStatus::Error; }
        *actualLength = 0;
        if ((requested != 0 && buffer == nullptr) ||
            requested > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
            return AdbIoStatus::Error;
        }
        std::unique_lock<std::mutex> lock(mutex_);
        if (terminalStatus_ != AdbIoStatus::Ok) { return terminalStatus_; }
        if (stopping_ || cancelRequested_) { return AdbIoStatus::Cancelled; }
        if (!started_) { return AdbIoStatus::Error; }
        if (requested == 0 && !sendZeroLength) { return AdbIoStatus::Ok; }
        if (requestReady_ || pending_) { return AdbIoStatus::Error; }
        if (Clock::now() >= deadline_) {
            terminalStatus_ = AdbIoStatus::Timeout;
            return terminalStatus_;
        }

        request_ = Request{};
        request_.write = write;
        request_.buffer = buffer;
        request_.requested = requested;
        request_.deadline = std::min(deadline_, Clock::now() + std::chrono::seconds(30));
        requestReady_ = true;
        changed_.notify_all();
        backend_->interrupt();

        // The submitted transfer borrows this buffer until the event callback
        // is terminal, including when cancellation races with caller teardown.
        changed_.wait(lock, [this] { return request_.done; });
        *actualLength = request_.actual;
        return request_.status;
    }

    static void completion(void* context, AdbIoStatus status, std::size_t actual) noexcept {
        static_cast<Impl*>(context)->complete(status, actual);
    }

    void complete(AdbIoStatus status, std::size_t actual) noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!pending_) { return; }
        request_.actual = actual <= request_.requested ? actual : 0;
        request_.status = actual <= request_.requested ? status : AdbIoStatus::Error;
        if (failed_) { request_.status = AdbIoStatus::Error; }
        if (request_.status == AdbIoStatus::Ok && request_.requested != 0 && actual == 0) {
            request_.status = AdbIoStatus::Error;
        }
        if (timeoutIssued_ && (request_.status == AdbIoStatus::Cancelled ||
                              request_.status == AdbIoStatus::Ok)) {
            request_.status = AdbIoStatus::Timeout;
        }
        if (request_.status != AdbIoStatus::Ok) { terminalStatus_ = request_.status; }
        request_.done = true;
        pending_ = false;
        cancelIssued_ = false;
        timeoutIssued_ = false;
        changed_.notify_all();
    }

    void finishWithoutTransfer(AdbIoStatus status) noexcept {
        terminalStatus_ = status;
        request_.status = status;
        request_.actual = 0;
        request_.done = true;
        requestReady_ = false;
        changed_.notify_all();
    }

    void run() noexcept {
        for (;;) {
            {
                std::unique_lock<std::mutex> lock(mutex_);
                changed_.wait_for(lock, std::chrono::milliseconds(10), [this] {
                    return requestReady_ || stopping_ || cancelRequested_;
                });
                if (requestReady_ && !pending_) {
                    requestReady_ = false;
                    if (stopping_ || cancelRequested_) {
                        finishWithoutTransfer(AdbIoStatus::Cancelled);
                    } else if (Clock::now() >= request_.deadline) {
                        finishWithoutTransfer(AdbIoStatus::Timeout);
                    } else {
                        const unsigned int timeout = timeoutMilliseconds(request_.deadline);
                        const int result = backend_->submit(request_.write, request_.buffer,
                            request_.requested, timeout, &completion, this);
                        if (result == 0) {
                            pending_ = true;
                        } else {
                            finishWithoutTransfer(result == LIBUSB_ERROR_NO_DEVICE
                                ? AdbIoStatus::Detached : AdbIoStatus::Error);
                        }
                    }
                }
                if (pending_ && !cancelIssued_ &&
                    (stopping_ || cancelRequested_ || Clock::now() >= request_.deadline)) {
                    if (!stopping_ && !cancelRequested_ && Clock::now() >= request_.deadline) {
                        timeoutIssued_ = true;
                    }
                    backend_->cancel();
                    cancelIssued_ = true;
                }
                if ((stopping_ || cancelRequested_) && !pending_ && !requestReady_) { break; }
            }

            const int result = backend_->poll(std::chrono::milliseconds(10));
            if (result != 0 && result != LIBUSB_ERROR_INTERRUPTED) {
                std::lock_guard<std::mutex> lock(mutex_);
                failed_ = true;
                terminalStatus_ = AdbIoStatus::Error;
                cancelRequested_ = true;
                if (pending_ && !cancelIssued_) {
                    backend_->cancel();
                    cancelIssued_ = true;
                } else if (!pending_ && requestReady_) {
                    finishWithoutTransfer(AdbIoStatus::Error);
                }
                changed_.notify_all();
            }
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (requestReady_) { finishWithoutTransfer(AdbIoStatus::Cancelled); }
    }

    std::unique_ptr<AdbBulkTransferBackend> backend_;
    int endpointIn_;
    int endpointOut_;
    std::uint16_t maxPacketSize_;
    std::mutex operationMutex_;
    std::mutex mutex_;
    std::condition_variable changed_;
    std::thread eventThread_;
    Request request_;
    Clock::time_point deadline_;
    AdbIoStatus terminalStatus_ = AdbIoStatus::Ok;
    bool started_ = false;
    bool stopping_ = false;
    bool failed_ = false;
    bool requestReady_ = false;
    bool pending_ = false;
    bool cancelRequested_ = false;
    bool cancelIssued_ = false;
    bool timeoutIssued_ = false;
    bool closed_ = false;
};

AdbUsbTransport::AdbUsbTransport(void* context, void* handle, int endpointIn,
                                 int endpointOut, std::uint16_t maxPacketSize) noexcept {
    try {
        auto backend = std::make_unique<LibusbBulkTransferBackend>(
            static_cast<libusb_context*>(context), static_cast<libusb_device_handle*>(handle),
            static_cast<unsigned char>(endpointIn), static_cast<unsigned char>(endpointOut));
        impl_ = std::make_unique<Impl>(std::move(backend), endpointIn, endpointOut, maxPacketSize);
    } catch (...) {
        impl_.reset();
    }
}

AdbUsbTransport::AdbUsbTransport(std::unique_ptr<AdbBulkTransferBackend> backend,
                                 int endpointIn, int endpointOut,
                                 std::uint16_t maxPacketSize) noexcept {
    try { impl_ = std::make_unique<Impl>(std::move(backend), endpointIn, endpointOut, maxPacketSize); }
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

void AdbUsbTransport::close() noexcept { if (impl_ != nullptr) { impl_->close(); } }

}
