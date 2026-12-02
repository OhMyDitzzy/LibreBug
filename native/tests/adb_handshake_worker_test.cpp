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

#include "transport/adb_handshake_worker.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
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

using namespace std::chrono_literals;
using librebug::AdbAuthType;
using librebug::AdbByteTransport;
using librebug::AdbCommand;
using librebug::AdbHandshakeWorker;
using librebug::AdbHandshakeWorkerSnapshot;
using librebug::AdbHandshakeWorkerStatus;
using librebug::AdbIdentityResult;
using librebug::AdbIoStatus;
using librebug::AdbPacket;

class TestIdentity final : public librebug::AdbHostIdentity {
public:
    AdbIdentityResult signToken(const std::uint8_t* token, std::size_t size,
                                std::vector<std::uint8_t>* signature) noexcept override {
        ++signCalls;
        if (token == nullptr || size != librebug::kAdbAuthTokenSize || signature == nullptr) {
            return AdbIdentityResult::Failure;
        }
        signature->assign(librebug::kAdbAuthSignatureSize, 0x5a);
        return AdbIdentityResult::Success;
    }

    bool publicKey(std::vector<std::uint8_t>* key) noexcept override {
        ++publicKeyCalls;
        if (key == nullptr) { return false; }
        *key = {'a', 'd', 'b', ' ', 'h', 'o', 's', 't', 0};
        return true;
    }

    int signCalls = 0;
    int publicKeyCalls = 0;
};

class FakeTransport final : public AdbByteTransport {
public:
    AdbIoStatus read(std::uint8_t* destination, std::size_t requested,
                     std::size_t* actualLength) noexcept override {
        if (destination == nullptr || actualLength == nullptr || requested == 0) {
            return AdbIoStatus::Error;
        }
        std::unique_lock<std::mutex> lock(mutex_);
        readEntered_ = true;
        changed_.notify_all();
        while (inputOffset_ == input_.size() && !cancelled_) {
            if (eofWhenEmpty_) { *actualLength = 0; return AdbIoStatus::Eof; }
            if (deadline_ == std::chrono::steady_clock::time_point{}) {
                changed_.wait(lock);
            } else if (changed_.wait_until(lock, deadline_) == std::cv_status::timeout &&
                       inputOffset_ == input_.size()) {
                *actualLength = 0;
                return AdbIoStatus::Timeout;
            }
        }
        if (cancelled_) { *actualLength = 0; return AdbIoStatus::Cancelled; }
        const auto count = std::min({requested, static_cast<std::size_t>(5), input_.size() - inputOffset_});
        std::copy_n(input_.data() + inputOffset_, count, destination);
        inputOffset_ += count;
        *actualLength = count;
        return AdbIoStatus::Ok;
    }

    AdbIoStatus write(const std::uint8_t* source, std::size_t requested,
                      std::size_t* actualLength) noexcept override {
        if ((requested != 0 && source == nullptr) || actualLength == nullptr) {
            return AdbIoStatus::Error;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        const auto count = std::min(requested, static_cast<std::size_t>(7));
        output_.insert(output_.end(), source, source + count);
        *actualLength = count;
        return AdbIoStatus::Ok;
    }

    void cancel() noexcept override {
        std::lock_guard<std::mutex> lock(mutex_);
        cancelled_ = true;
        changed_.notify_all();
    }

    void setDeadline(std::chrono::steady_clock::time_point deadline) noexcept override {
        std::lock_guard<std::mutex> lock(mutex_);
        deadline_ = deadline;
        changed_.notify_all();
    }

    void setInput(std::vector<std::uint8_t> input, bool eofWhenEmpty = true) {
        std::lock_guard<std::mutex> lock(mutex_);
        input_ = std::move(input);
        eofWhenEmpty_ = eofWhenEmpty;
    }

    bool waitForRead(std::chrono::milliseconds timeout) {
        std::unique_lock<std::mutex> lock(mutex_);
        return changed_.wait_for(lock, timeout, [&] { return readEntered_; });
    }

    std::vector<std::uint8_t> output() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return output_;
    }

private:
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    std::vector<std::uint8_t> input_;
    std::vector<std::uint8_t> output_;
    std::size_t inputOffset_ = 0;
    std::chrono::steady_clock::time_point deadline_{};
    bool readEntered_ = false;
    bool eofWhenEmpty_ = true;
    bool cancelled_ = false;
};

AdbPacket peerConnect(std::size_t bannerSize = 13) {
    AdbPacket packet;
    packet.header.command = AdbCommand::Connect;
    packet.header.arg0 = librebug::kAdbProtocolVersion;
    packet.header.arg1 = 65536;
    constexpr std::uint8_t prefix[]{'d', 'e', 'v', 'i', 'c', 'e', ':', ':', 't', 'e', 's', 't'};
    packet.payload.assign(bannerSize, 'x');
    std::copy_n(prefix, std::min(bannerSize, sizeof(prefix)), packet.payload.begin());
    if (!packet.payload.empty()) { packet.payload.back() = 0; }
    packet.header.dataLength = static_cast<std::uint32_t>(packet.payload.size());
    return packet;
}

AdbPacket authToken() {
    AdbPacket packet;
    packet.header.command = AdbCommand::Auth;
    packet.header.arg0 = static_cast<std::uint32_t>(AdbAuthType::Token);
    packet.payload.assign(librebug::kAdbAuthTokenSize, 0x31);
    packet.header.dataLength = static_cast<std::uint32_t>(packet.payload.size());
    return packet;
}

void appendPacket(std::vector<std::uint8_t>* bytes, const AdbPacket& packet,
                  bool checksumEnabled = true) {
    std::vector<std::uint8_t> encoded;
    CHECK(librebug::encodeAdbPacket(packet, checksumEnabled, &encoded) ==
          librebug::AdbPacketError::None);
    bytes->insert(bytes->end(), encoded.begin(), encoded.end());
}

std::vector<AdbPacket> decodePackets(const std::vector<std::uint8_t>& bytes) {
    std::vector<AdbPacket> packets;
    std::size_t offset = 0;
    while (offset < bytes.size()) {
        CHECK(bytes.size() - offset >= librebug::kAdbHeaderSize);
        AdbPacket packet;
        CHECK(librebug::decodeAdbHeader(bytes.data() + offset, librebug::kAdbHeaderSize,
              true, librebug::kAdbMaxPayload, &packet.header) == librebug::AdbPacketError::None);
        offset += librebug::kAdbHeaderSize;
        CHECK(bytes.size() - offset >= packet.header.dataLength);
        packet.payload.assign(bytes.begin() + static_cast<std::ptrdiff_t>(offset),
                              bytes.begin() + static_cast<std::ptrdiff_t>(offset + packet.header.dataLength));
        CHECK(librebug::validateAdbPayload(packet.header, packet.payload.data(),
              packet.payload.size(), true) == librebug::AdbPacketError::None);
        offset += packet.header.dataLength;
        packets.push_back(std::move(packet));
    }
    return packets;
}

AdbHandshakeWorkerSnapshot waitForCompletion(AdbHandshakeWorker& worker) {
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (std::chrono::steady_clock::now() < deadline) {
        const auto state = worker.snapshot();
        if (state.status == AdbHandshakeWorkerStatus::Ready ||
            state.status == AdbHandshakeWorkerStatus::Failed ||
            state.status == AdbHandshakeWorkerStatus::Cancelled) {
            return state;
        }
        std::this_thread::sleep_for(1ms);
    }
    std::abort();
}

AdbHandshakeWorkerSnapshot waitForAuthorizationPending(AdbHandshakeWorker& worker) {
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (std::chrono::steady_clock::now() < deadline) {
        const auto state = worker.snapshot();
        if (state.status == AdbHandshakeWorkerStatus::AwaitingAuthorization) { return state; }
        if (state.status == AdbHandshakeWorkerStatus::Failed ||
            state.status == AdbHandshakeWorkerStatus::Cancelled ||
            state.status == AdbHandshakeWorkerStatus::Ready) { return state; }
        std::this_thread::sleep_for(1ms);
    }
    std::abort();
}

void testSignatureHandshake() {
    FakeTransport transport;
    std::vector<std::uint8_t> input;
    appendPacket(&input, authToken());
    appendPacket(&input, peerConnect());
    transport.setInput(std::move(input));
    auto identity = std::make_unique<TestIdentity>();
    auto* observedIdentity = identity.get();
    AdbHandshakeWorker worker(transport, std::move(identity));
    CHECK(worker.start());
    const auto state = waitForCompletion(worker);
    worker.join();
    CHECK(state.status == AdbHandshakeWorkerStatus::Ready);
    CHECK(state.handshakeState == librebug::AdbHandshakeState::Ready);
    CHECK(observedIdentity->signCalls == 1 && observedIdentity->publicKeyCalls == 0);
    const auto outbound = decodePackets(transport.output());
    CHECK(outbound.size() == 2);
    CHECK(outbound[0].header.command == AdbCommand::Connect);
    CHECK(outbound[1].header.command == AdbCommand::Auth);
    CHECK(outbound[1].header.arg0 == static_cast<std::uint32_t>(AdbAuthType::Signature));
}

void testHandshakeAcceptsZeroChecksumBeforeVersionNegotiation() {
    FakeTransport transport;
    std::vector<std::uint8_t> input;
    appendPacket(&input, authToken(), false);
    appendPacket(&input, peerConnect(), false);
    transport.setInput(std::move(input));
    auto identity = std::make_unique<TestIdentity>();
    auto* observedIdentity = identity.get();
    AdbHandshakeWorker worker(transport, std::move(identity));
    CHECK(worker.start());
    const auto state = waitForCompletion(worker);
    worker.join();
    CHECK(state.status == AdbHandshakeWorkerStatus::Ready);
    CHECK(observedIdentity->signCalls == 1 && observedIdentity->publicKeyCalls == 0);
}

void testPublicKeySentOnceAndReadyAfterConnect() {
    FakeTransport transport;
    std::vector<std::uint8_t> input;
    appendPacket(&input, authToken());
    appendPacket(&input, authToken());
    appendPacket(&input, peerConnect());
    transport.setInput(std::move(input));
    auto identity = std::make_unique<TestIdentity>();
    auto* observedIdentity = identity.get();
    AdbHandshakeWorker worker(transport, std::move(identity));
    CHECK(worker.start());
    const auto state = waitForCompletion(worker);
    worker.join();
    CHECK(state.status == AdbHandshakeWorkerStatus::Ready);
    CHECK(observedIdentity->signCalls == 1 && observedIdentity->publicKeyCalls == 1);
    const auto outbound = decodePackets(transport.output());
    CHECK(outbound.size() == 3);
    CHECK(outbound[2].header.command == AdbCommand::Auth);
    CHECK(outbound[2].header.arg0 == static_cast<std::uint32_t>(AdbAuthType::PublicKey));
    CHECK(outbound[2].payload.back() == 0);
}

void testPreConnectLimitAndTimeout() {
    FakeTransport oversized;
    std::vector<std::uint8_t> largeInput;
    appendPacket(&largeInput, peerConnect(librebug::kAdbPreConnectPayloadLimit + 1));
    oversized.setInput(std::move(largeInput));
    AdbHandshakeWorker tooLarge(oversized, std::make_unique<TestIdentity>());
    CHECK(tooLarge.start());
    const auto oversizedState = waitForCompletion(tooLarge);
    tooLarge.join();
    CHECK(oversizedState.status == AdbHandshakeWorkerStatus::Failed);
    CHECK(oversizedState.streamError == librebug::AdbStreamError::PayloadTooLarge);

    FakeTransport silent;
    silent.setInput({}, false);
    AdbHandshakeWorker timeout(silent, std::make_unique<TestIdentity>(), 30ms);
    CHECK(timeout.start());
    const auto timeoutState = waitForCompletion(timeout);
    timeout.join();
    CHECK(timeoutState.status == AdbHandshakeWorkerStatus::Failed);
    CHECK(timeoutState.streamError == librebug::AdbStreamError::Timeout);
}

void testAuthorizationPendingAfterDeadline() {
    FakeTransport transport;
    std::vector<std::uint8_t> input;
    appendPacket(&input, authToken());
    appendPacket(&input, authToken());
    transport.setInput(std::move(input), false);
    auto identity = std::make_unique<TestIdentity>();
    auto* observedIdentity = identity.get();
    AdbHandshakeWorker worker(transport, std::move(identity), 1s, 60ms);
    CHECK(worker.start());
    const auto pending = waitForAuthorizationPending(worker);
    CHECK(pending.status == AdbHandshakeWorkerStatus::AwaitingAuthorization);
    worker.join();
    const auto state = worker.snapshot();
    CHECK(state.status == AdbHandshakeWorkerStatus::Failed);
    CHECK(state.handshakeState == librebug::AdbHandshakeState::AwaitingAuthorization);
    CHECK(state.streamError == librebug::AdbStreamError::Timeout);
    CHECK(observedIdentity->publicKeyCalls == 1);
}

void testCancelWhileAwaitingAuthorization() {
    FakeTransport transport;
    std::vector<std::uint8_t> input;
    appendPacket(&input, authToken());
    appendPacket(&input, authToken());
    transport.setInput(std::move(input), false);
    AdbHandshakeWorker worker(transport, std::make_unique<TestIdentity>(), 5s);
    CHECK(worker.start());
    const auto pending = waitForAuthorizationPending(worker);
    CHECK(pending.status == AdbHandshakeWorkerStatus::AwaitingAuthorization);
    CHECK(transport.waitForRead(1s));
    worker.cancel();
    const auto state = waitForCompletion(worker);
    worker.join();
    CHECK(state.status == AdbHandshakeWorkerStatus::Cancelled);
    CHECK(state.handshakeState == librebug::AdbHandshakeState::AwaitingAuthorization);
    CHECK(state.streamError == librebug::AdbStreamError::Cancelled);
}

}

int main() {
    testSignatureHandshake();
    testHandshakeAcceptsZeroChecksumBeforeVersionNegotiation();
    testPublicKeySentOnceAndReadyAfterConnect();
    testPreConnectLimitAndTimeout();
    testAuthorizationPendingAfterDeadline();
    testCancelWhileAwaitingAuthorization();
    std::cout << "ADB handshake worker tests passed: transcript, auth pending, bounds, timeout and cancel\n";
}
