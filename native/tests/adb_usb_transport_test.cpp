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
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace {

#define CHECK(condition) do { if (!(condition)) { \
    std::cerr << "Check failed at " << __LINE__ << ": " #condition "\n"; std::abort(); \
} } while (false)

using Clock = std::chrono::steady_clock;
using librebug::AdbBulkTransferBackend;
using librebug::AdbIoStatus;
using librebug::AdbUsbTransport;

class FakeBackend final : public AdbBulkTransferBackend {
public:
    struct Submission { bool write; std::uint8_t* buffer; std::size_t length; unsigned int timeoutMs; };
    bool startOk = true;
    bool completeOnCancel = true;
    int submitResult = 0;
    bool start() noexcept override { return startOk; }
    int submit(bool write, std::uint8_t* buffer, std::size_t length, unsigned int timeoutMs,
               Completion completion, void* context) noexcept override {
        std::lock_guard<std::mutex> lock(mutex_);
        CHECK(!closed_);
        auto& lane = lanes_[write ? 1 : 0];
        if (lane.active || completion == nullptr) { return LIBUSB_ERROR_BUSY; }
        submissions_.push_back({write, buffer, length, timeoutMs});
        changed_.notify_all();
        if (submitResult != 0) { return submitResult; }
        lane.active = true;
        lane.completion = completion;
        lane.context = context;
        return 0;
    }
    int cancel() noexcept override {
        std::lock_guard<std::mutex> lock(mutex_);
        ++cancellations_;
        changed_.notify_all();
        bool found = false;
        for (auto& lane : lanes_) {
            if (!lane.active) { continue; }
            found = true;
            if (completeOnCancel && !lane.queued) {
                lane.status = AdbIoStatus::Cancelled;
                lane.length = 0;
                lane.queued = true;
            }
        }
        return found ? 0 : LIBUSB_ERROR_NOT_FOUND;
    }
    int poll(std::chrono::milliseconds timeout) noexcept override {
        Completion callback = nullptr;
        void* context = nullptr;
        AdbIoStatus status = AdbIoStatus::Error;
        std::size_t length = 0;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            changed_.wait_for(lock, timeout, [this] {
                return lanes_[0].queued || lanes_[1].queued || interrupted_ || pollFailure_;
            });
            interrupted_ = false;
            if (pollFailure_) { pollFailure_ = false; return LIBUSB_ERROR_IO; }
            for (auto& lane : lanes_) {
                if (!lane.queued) { continue; }
                callback = lane.completion;
                context = lane.context;
                status = lane.status;
                length = lane.length;
                lane = Lane{};
                break;
            }
        }
        if (callback) { callback(context, status, length); }
        return 0;
    }
    void interrupt() noexcept override {
        std::lock_guard<std::mutex> lock(mutex_);
        interrupted_ = true;
        changed_.notify_all();
    }
    void close() noexcept override {
        std::lock_guard<std::mutex> lock(mutex_);
        CHECK(!lanes_[0].active && !lanes_[1].active && !closed_);
        closed_ = true;
        changed_.notify_all();
    }
    bool waitForSubmissions(std::size_t count) {
        std::unique_lock<std::mutex> lock(mutex_);
        return changed_.wait_for(lock, std::chrono::seconds(2), [&] { return submissions_.size() >= count; });
    }
    bool waitForCancellation() {
        std::unique_lock<std::mutex> lock(mutex_);
        return changed_.wait_for(lock, std::chrono::seconds(2), [&] { return cancellations_ > 0; });
    }
    Submission submission(std::size_t index) {
        std::lock_guard<std::mutex> lock(mutex_);
        CHECK(index < submissions_.size());
        return submissions_[index];
    }
    std::size_t submissionCount() { std::lock_guard<std::mutex> lock(mutex_); return submissions_.size(); }
    void complete(AdbIoStatus status, std::size_t length) {
        std::lock_guard<std::mutex> lock(mutex_);
        CHECK(lanes_[0].active != lanes_[1].active);
        queue(lanes_[1].active ? lanes_[1] : lanes_[0], status, length);
    }
    void complete(bool write, AdbIoStatus status, std::size_t length) {
        std::lock_guard<std::mutex> lock(mutex_);
        queue(lanes_[write ? 1 : 0], status, length);
    }
    void failPoll() { std::lock_guard<std::mutex> lock(mutex_); pollFailure_ = true; changed_.notify_all(); }
    bool closed() { std::lock_guard<std::mutex> lock(mutex_); return closed_; }
private:
    struct Lane {
        Completion completion = nullptr;
        void* context = nullptr;
        AdbIoStatus status = AdbIoStatus::Error;
        std::size_t length = 0;
        bool active = false;
        bool queued = false;
    };
    void queue(Lane& lane, AdbIoStatus status, std::size_t length) {
        CHECK(lane.active && !lane.queued);
        lane.status = status;
        lane.length = length;
        lane.queued = true;
        changed_.notify_all();
    }
    std::mutex mutex_;
    std::condition_variable changed_;
    std::vector<Submission> submissions_;
    std::array<Lane, 2> lanes_{};
    int cancellations_ = 0;
    bool interrupted_ = false;
    bool pollFailure_ = false;
    bool closed_ = false;
};

void checkFastbootCommandMessage(bool partial) {
    auto backend = std::make_unique<FakeBackend>();
    auto* observed = backend.get();
    AdbUsbTransport transport(std::move(backend), 0x81, 0x02, 64,
        librebug::UsbBulkWriteMode::FastbootCommand);
    std::array<std::uint8_t, 64> command{};
    std::size_t actual = 0;
    AdbIoStatus result = AdbIoStatus::Error;
    std::thread writer([&] { result = transport.write(command.data(), command.size(), &actual); });
    CHECK(observed->waitForSubmissions(1));
    CHECK(observed->submission(0).write && observed->submission(0).length == command.size());
    observed->complete(AdbIoStatus::Ok, partial ? 32 : 64);
    writer.join();
    CHECK(result == (partial ? AdbIoStatus::Error : AdbIoStatus::Ok));
    CHECK(actual == (partial ? 32 : 64));
    CHECK(observed->submissionCount() == 1); // No suffix retry or ZLP at a 64-byte boundary.
    transport.close();
    CHECK(observed->closed());
}

void checkWriteSuffixAndZlp(std::uint16_t packetSize, std::size_t size,
                            std::size_t firstLength, bool expectZlp) {
    auto backend = std::make_unique<FakeBackend>();
    auto* observed = backend.get();
    AdbUsbTransport transport(std::move(backend), 0x81, 0x02, packetSize);
    CHECK(transport.start() && transport.start());
    const std::vector<std::uint8_t> data(size, 0xab);
    AdbIoStatus status = AdbIoStatus::Error;
    std::size_t actual = 0;
    std::thread writer([&] { status = transport.write(data.data(), data.size(), &actual); });
    CHECK(observed->waitForSubmissions(1));
    auto first = observed->submission(0);
    CHECK(first.write && first.buffer == data.data() && first.length == size && first.timeoutMs > 0);
    observed->complete(AdbIoStatus::Ok, firstLength);
    CHECK(observed->waitForSubmissions(2));
    auto second = observed->submission(1);
    CHECK(second.write && second.buffer == data.data() + firstLength);
    CHECK(second.length == size - firstLength);
    observed->complete(AdbIoStatus::Ok, second.length);
    if (expectZlp) {
        CHECK(observed->waitForSubmissions(3));
        const auto zlp = observed->submission(2);
        CHECK(zlp.write && zlp.buffer == nullptr && zlp.length == 0);
        observed->complete(AdbIoStatus::Ok, 0);
    }
    writer.join();
    CHECK(status == AdbIoStatus::Ok && actual == data.size());
    CHECK(observed->submissionCount() == (expectZlp ? 3u : 2u));
    transport.close();
    CHECK(observed->closed());
}

void checkReadShortAndOverlappingCall() {
    auto backend = std::make_unique<FakeBackend>();
    auto* observed = backend.get();
    AdbUsbTransport transport(std::move(backend), 0x81, 0x02, 64);
    std::uint8_t bytes[8]{};
    AdbIoStatus status = AdbIoStatus::Error;
    std::size_t actual = 0;
    std::thread reader([&] { status = transport.read(bytes, sizeof(bytes), &actual); });
    CHECK(observed->waitForSubmissions(1));
    CHECK(!observed->submission(0).write && observed->submission(0).length == sizeof(bytes));
    std::size_t overlapping = 99;
    CHECK(transport.read(bytes, sizeof(bytes), &overlapping) == AdbIoStatus::Error);
    CHECK(overlapping == 0 && observed->submissionCount() == 1);
    observed->complete(AdbIoStatus::Ok, 3);
    reader.join();
    CHECK(status == AdbIoStatus::Ok && actual == 3);

    std::thread next([&] { status = transport.read(bytes, sizeof(bytes), &actual); });
    CHECK(observed->waitForSubmissions(2));
    observed->complete(AdbIoStatus::Ok, 1);
    next.join();
    CHECK(status == AdbIoStatus::Ok && actual == 1);
}

void checkTerminalStatusesAreNotRetried() {
    for (const auto failure : {AdbIoStatus::Error, AdbIoStatus::Detached,
                              AdbIoStatus::Timeout, AdbIoStatus::Cancelled}) {
        for (const std::size_t terminalLength : {std::size_t{2}, std::size_t{5}}) {
            auto backend = std::make_unique<FakeBackend>();
            auto* observed = backend.get();
            AdbUsbTransport transport(std::move(backend), 0x81, 0x02, 8);
            std::uint8_t bytes[8]{};
            AdbIoStatus status = AdbIoStatus::Ok;
            std::size_t actual = 0;
            std::thread writer([&] { status = transport.write(bytes, sizeof(bytes), &actual); });
            CHECK(observed->waitForSubmissions(1));
            observed->complete(AdbIoStatus::Ok, 3);
            CHECK(observed->waitForSubmissions(2));
            observed->complete(failure, terminalLength);
            writer.join();
            CHECK(status == failure && actual == 3 + terminalLength);
            CHECK(observed->submissionCount() == 2);
            actual = 99;
            CHECK(transport.read(bytes, sizeof(bytes), &actual) == failure);
            CHECK(actual == 0 && observed->submissionCount() == 2);
        }
    }
    for (const auto length : {std::size_t{0}, std::size_t{9}}) {
        for (const bool write : {false, true}) {
            auto backend = std::make_unique<FakeBackend>();
            auto* observed = backend.get();
            AdbUsbTransport transport(std::move(backend), 0x81, 0x02, 64);
            std::uint8_t bytes[8]{};
            AdbIoStatus status = AdbIoStatus::Ok;
            std::size_t actual = 99;
            std::thread worker([&] {
                status = write ? transport.write(bytes, sizeof(bytes), &actual)
                               : transport.read(bytes, sizeof(bytes), &actual);
            });
            CHECK(observed->waitForSubmissions(1));
            observed->complete(AdbIoStatus::Ok, length);
            worker.join();
            CHECK(status == AdbIoStatus::Error && actual == 0);
            CHECK(observed->submissionCount() == 1);
        }
    }
}

void checkDeadlineAndCancellation() {
    {
        auto backend = std::make_unique<FakeBackend>();
        auto* observed = backend.get();
        AdbUsbTransport transport(std::move(backend), 0x81, 0x02, 64);
        transport.setDeadline(Clock::now() - std::chrono::seconds(1));
        std::uint8_t bytes[4]{};
        std::size_t actual = 99;
        CHECK(transport.read(bytes, sizeof(bytes), &actual) == AdbIoStatus::Timeout);
        CHECK(actual == 0 && observed->submissionCount() == 0);
    }
    for (const bool shortenDeadline : {false, true}) {
        auto backend = std::make_unique<FakeBackend>();
        auto* observed = backend.get();
        AdbUsbTransport transport(std::move(backend), 0x81, 0x02, 64);
        transport.setDeadline(Clock::now() + std::chrono::seconds(5));
        std::uint8_t bytes[4]{};
        AdbIoStatus status = AdbIoStatus::Ok;
        std::size_t actual = 0;
        std::thread reader([&] { status = transport.read(bytes, sizeof(bytes), &actual); });
        CHECK(observed->waitForSubmissions(1));
        if (shortenDeadline) {
            transport.setDeadline(Clock::now() - std::chrono::seconds(1));
        } else {
            transport.cancel();
        }
        reader.join();
        const auto expected = shortenDeadline ? AdbIoStatus::Timeout : AdbIoStatus::Cancelled;
        CHECK(status == expected && actual == 0);
        CHECK(transport.read(bytes, sizeof(bytes), &actual) == expected);
        CHECK(observed->submissionCount() == 1);
    }
    {
        auto backend = std::make_unique<FakeBackend>();
        auto* observed = backend.get();
        AdbUsbTransport transport(std::move(backend), 0x81, 0x02, 64);
        transport.cancel();
        std::uint8_t bytes[4]{};
        std::size_t actual = 99;
        CHECK(!transport.start());
        CHECK(transport.read(bytes, sizeof(bytes), &actual) == AdbIoStatus::Cancelled);
        CHECK(actual == 0 && observed->submissionCount() == 0);
    }
}

void checkCloseWaitsForTerminalCallback() {
    auto backend = std::make_unique<FakeBackend>();
    auto* observed = backend.get();
    backend->completeOnCancel = false;
    AdbUsbTransport transport(std::move(backend), 0x81, 0x02, 64);
    std::uint8_t bytes[4]{};
    AdbIoStatus status = AdbIoStatus::Ok;
    std::size_t actual = 0;
    std::thread reader([&] { status = transport.read(bytes, sizeof(bytes), &actual); });
    CHECK(observed->waitForSubmissions(1));
    std::thread firstClose([&] { transport.close(); });
    std::thread secondClose([&] { transport.close(); });
    CHECK(observed->waitForCancellation());
    CHECK(!observed->closed());
    observed->complete(AdbIoStatus::Cancelled, 2);
    firstClose.join();
    secondClose.join();
    reader.join();
    CHECK(status == AdbIoStatus::Cancelled && actual == 2 && observed->closed());
    CHECK(!transport.start());
    CHECK(transport.read(bytes, sizeof(bytes), &actual) == AdbIoStatus::Cancelled);
    CHECK(actual == 0 && observed->submissionCount() == 1);
    transport.close();
}

void checkBackendFailures() {
    for (const int submissionError : {LIBUSB_ERROR_IO, LIBUSB_ERROR_NO_DEVICE}) {
        auto backend = std::make_unique<FakeBackend>();
        auto* observed = backend.get();
        backend->submitResult = submissionError;
        AdbUsbTransport transport(std::move(backend), 0x81, 0x02, 64);
        std::uint8_t bytes[4]{};
        std::size_t actual = 99;
        const auto expected = submissionError == LIBUSB_ERROR_NO_DEVICE
            ? AdbIoStatus::Detached : AdbIoStatus::Error;
        CHECK(transport.read(bytes, sizeof(bytes), &actual) == expected);
        CHECK(actual == 0 && observed->submissionCount() == 1);
        CHECK(transport.read(bytes, sizeof(bytes), &actual) == expected);
        CHECK(observed->submissionCount() == 1);
    }
    {
        auto backend = std::make_unique<FakeBackend>();
        auto* observed = backend.get();
        AdbUsbTransport transport(std::move(backend), 0x81, 0x02, 64);
        std::uint8_t bytes[4]{};
        AdbIoStatus status = AdbIoStatus::Ok;
        std::size_t actual = 99;
        std::thread reader([&] { status = transport.read(bytes, sizeof(bytes), &actual); });
        CHECK(observed->waitForSubmissions(1));
        observed->failPoll();
        reader.join();
        CHECK(status == AdbIoStatus::Error && actual == 0);
        transport.close();
        CHECK(observed->closed());
    }
    {
        auto backend = std::make_unique<FakeBackend>();
        backend->startOk = false;
        AdbUsbTransport transport(std::move(backend), 0x81, 0x02, 64);
        CHECK(!transport.start());
        std::uint8_t byte{};
        std::size_t actual = 99;
        CHECK(transport.read(&byte, 1, &actual) == AdbIoStatus::Error && actual == 0);
    }
}

void checkPacketBoundariesAndZlpFailure() {
    for (const std::uint16_t packetSize : {64, 512, 1024}) {
        auto backend = std::make_unique<FakeBackend>();
        auto* observed = backend.get();
        AdbUsbTransport transport(std::move(backend), 0x81, 0x02, packetSize);
        librebug::AdbPacket packet;
        packet.header.command = librebug::AdbCommand::Auth;
        packet.header.arg0 = 3;
        packet.payload.assign(packetSize, 0x45);
        packet.header.dataLength = packetSize;
        std::vector<std::uint8_t> expected;
        CHECK(librebug::encodeAdbPacket(packet, true, &expected) == librebug::AdbPacketError::None);
        librebug::AdbStreamError status = librebug::AdbStreamError::None;
        std::thread writer([&] { status = librebug::writeAdbPacket(transport, packet, true); });
        CHECK(observed->waitForSubmissions(1));
        const auto header = observed->submission(0);
        CHECK(header.write && header.length == librebug::kAdbHeaderSize);
        CHECK(std::equal(expected.begin(), expected.begin() + librebug::kAdbHeaderSize, header.buffer));
        observed->complete(AdbIoStatus::Ok, header.length);
        CHECK(observed->waitForSubmissions(2));
        const auto payload = observed->submission(1);
        CHECK(payload.write && payload.length == packetSize);
        CHECK(std::equal(packet.payload.begin(), packet.payload.end(), payload.buffer));
        observed->complete(AdbIoStatus::Ok, payload.length);
        CHECK(observed->waitForSubmissions(3));
        CHECK(observed->submission(2).write && observed->submission(2).length == 0);
        observed->complete(AdbIoStatus::Timeout, 0);
        writer.join();
        CHECK(status == librebug::AdbStreamError::Timeout && observed->submissionCount() == 3);
    }
    {
        auto backend = std::make_unique<FakeBackend>();
        auto* observed = backend.get();
        AdbUsbTransport transport(std::move(backend), 0x81, 0x02, 64);
        std::uint8_t bytes[64]{};
        AdbIoStatus status = AdbIoStatus::Ok;
        std::size_t actual = 0;
        std::thread writer([&] { status = transport.write(bytes, sizeof(bytes), &actual); });
        CHECK(observed->waitForSubmissions(1));
        observed->complete(AdbIoStatus::Ok, sizeof(bytes));
        CHECK(observed->waitForSubmissions(2));
        observed->complete(AdbIoStatus::Cancelled, 0);
        writer.join();
        CHECK(status == AdbIoStatus::Cancelled && actual == sizeof(bytes));
    }
}

void checkDuplexAndIndependentDeadlines() {
    auto backend = std::make_unique<FakeBackend>();
    auto* observed = backend.get();
    AdbUsbTransport transport(std::move(backend), 0x81, 0x02, 64);
    CHECK(transport.supportsConcurrentReadWrite());
    transport.setReadDeadline(Clock::time_point::max());
    std::uint8_t incoming[4]{}, outgoing[4]{};
    AdbIoStatus readStatus = AdbIoStatus::Error, writeStatus = AdbIoStatus::Error;
    std::size_t readCount = 0, writeCount = 0;
    std::thread reader([&] { readStatus = transport.read(incoming, sizeof(incoming), &readCount); });
    CHECK(observed->waitForSubmissions(1));
    CHECK(observed->submission(0).timeoutMs == 0);
    transport.setWriteDeadline(Clock::now() + std::chrono::seconds(1));
    std::thread writer([&] { writeStatus = transport.write(outgoing, sizeof(outgoing), &writeCount); });
    CHECK(observed->waitForSubmissions(2));
    CHECK(observed->submission(1).write && observed->submission(1).timeoutMs > 0);
    std::size_t overlap = 99;
    CHECK(transport.write(outgoing, sizeof(outgoing), &overlap) == AdbIoStatus::Error && overlap == 0);
    observed->complete(true, AdbIoStatus::Ok, sizeof(outgoing));
    writer.join();
    CHECK(writeStatus == AdbIoStatus::Ok && writeCount == sizeof(outgoing));
    transport.setWriteDeadline(Clock::now() - std::chrono::seconds(1));
    observed->complete(false, AdbIoStatus::Ok, sizeof(incoming));
    reader.join();
    CHECK(readStatus == AdbIoStatus::Ok && readCount == sizeof(incoming));
}

void checkDuplexFailureCancelsOtherLane() {
    for (const auto failure : {AdbIoStatus::Detached, AdbIoStatus::Timeout, AdbIoStatus::Error}) {
        auto backend = std::make_unique<FakeBackend>();
        auto* observed = backend.get();
        AdbUsbTransport transport(std::move(backend), 0x81, 0x02, 64);
        std::uint8_t incoming[4]{}, outgoing[4]{};
        AdbIoStatus readStatus = AdbIoStatus::Ok, writeStatus = AdbIoStatus::Ok;
        std::size_t readCount = 0, writeCount = 0;
        std::thread reader([&] { readStatus = transport.read(incoming, sizeof(incoming), &readCount); });
        CHECK(observed->waitForSubmissions(1));
        std::thread writer([&] { writeStatus = transport.write(outgoing, sizeof(outgoing), &writeCount); });
        CHECK(observed->waitForSubmissions(2));
        observed->complete(true, failure, 2);
        writer.join();
        CHECK(observed->waitForCancellation());
        reader.join();
        CHECK(readStatus == failure && writeStatus == failure && readCount == 0 && writeCount == 2);
        CHECK(observed->submissionCount() == 2);
    }
}

void checkDuplexCloseWaitsForBothCallbacks() {
    auto backend = std::make_unique<FakeBackend>();
    auto* observed = backend.get();
    backend->completeOnCancel = false;
    AdbUsbTransport transport(std::move(backend), 0x81, 0x02, 64);
    std::uint8_t incoming[4]{}, outgoing[4]{};
    AdbIoStatus readStatus = AdbIoStatus::Ok, writeStatus = AdbIoStatus::Ok;
    std::size_t readCount = 0, writeCount = 0;
    std::thread reader([&] { readStatus = transport.read(incoming, sizeof(incoming), &readCount); });
    CHECK(observed->waitForSubmissions(1));
    std::thread writer([&] { writeStatus = transport.write(outgoing, sizeof(outgoing), &writeCount); });
    CHECK(observed->waitForSubmissions(2));
    std::thread closer([&] { transport.close(); });
    CHECK(observed->waitForCancellation());
    observed->complete(true, AdbIoStatus::Cancelled, 2);
    writer.join();
    CHECK(!observed->closed());
    observed->complete(false, AdbIoStatus::Cancelled, 1);
    reader.join();
    closer.join();
    CHECK(observed->closed() && readCount == 1 && writeCount == 2);
    CHECK(readStatus == AdbIoStatus::Cancelled && writeStatus == AdbIoStatus::Cancelled);
}

}

int main() {
    checkFastbootCommandMessage(false);
    checkFastbootCommandMessage(true);
    for (const std::uint16_t packetSize : {64, 512, 1024}) {
        checkWriteSuffixAndZlp(packetSize, packetSize * 2, packetSize, true);
        checkWriteSuffixAndZlp(packetSize, packetSize * 2, 3, false);
        checkWriteSuffixAndZlp(packetSize, packetSize * 2 - 1, packetSize - 1, true);
    }
    checkReadShortAndOverlappingCall();
    checkTerminalStatusesAreNotRetried();
    checkDeadlineAndCancellation();
    checkCloseWaitsForTerminalCallback();
    checkBackendFailures();
    checkPacketBoundariesAndZlpFailure();
    checkDuplexAndIndependentDeadlines();
    checkDuplexFailureCancelsOtherLane();
    checkDuplexCloseWaitsForBothCallbacks();
    std::cout << "ADB USB transport passed: partial I/O, terminal status, suffix ZLP, duplex, independent deadlines, cancel, close and framing\n";
}
