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
#include "transport/adb_service_operation.hpp"
#include "fixtures/adb_shell_known_answer.hpp"
#include "fixtures/adb_reboot_known_answer.hpp"
#include "transport/usb_session.hpp"

#include <libusb.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <fcntl.h>
#include <iostream>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <unistd.h>

namespace {

#define CHECK(condition) do { if (!(condition)) { \
    std::cerr << "Check failed at " << __LINE__ << ": " #condition "\n"; std::abort(); \
} } while (false)

using namespace librebug;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

template<class Predicate> void waitUntil(Predicate predicate) {
    const auto limit = Clock::now() + 2s;
    while (!predicate() && Clock::now() < limit) { std::this_thread::sleep_for(1ms); }
    CHECK(predicate());
}
AdbPacket peer(AdbCommand command, std::uint32_t remote, std::uint32_t local,
               std::vector<std::uint8_t> data = {}) {
    AdbPacket packet;
    packet.header.command = command;
    packet.header.arg0 = remote;
    packet.header.arg1 = local;
    packet.header.dataLength = static_cast<std::uint32_t>(data.size());
    packet.payload = std::move(data);
    return packet;
}
class UnusedIdentity final : public AdbHostIdentity {
public:
    AdbIdentityResult signToken(const std::uint8_t*, std::size_t,
                                std::vector<std::uint8_t>*) noexcept override { return AdbIdentityResult::Failure; }
    bool publicKey(std::vector<std::uint8_t>*) noexcept override { return false; }
};

// This fake drives the actual USB adapter and framing, including concurrent IN/OUT.
class Pipe final {
public:
    struct Lane {
        AdbBulkTransferBackend::Completion callback = nullptr;
        void* context = nullptr;
        std::uint8_t* buffer = nullptr;
        std::size_t length = 0;
        bool active = false;
        bool cancelled = false;
    };
    std::mutex mutex;
    std::condition_variable changed;
    std::array<Lane, 2> lanes{};
    std::vector<std::uint8_t> input, output;
    std::size_t inputOffset = 0, writeSubmissions = 0;
    std::optional<std::pair<AdbIoStatus, std::size_t>> readFailure, writeFailure;
    bool interrupted = false, holdWrites = false, closed = false, handleClosed = false;
    std::vector<AdbPacket> packetsLocked() const {
        std::vector<AdbPacket> packets;
        std::size_t offset = 0;
        while (output.size() - offset >= kAdbHeaderSize) {
            AdbPacket packet;
            // This capture spans pre-negotiation CNXN/AUTH and negotiated channel
            // frames. Accept either header form here, then check any legacy sum.
            CHECK(decodeAdbHeader(output.data() + offset, kAdbHeaderSize, true, kAdbMaxPayload,
                                   &packet.header) == AdbPacketError::None);
            if (output.size() - offset - kAdbHeaderSize < packet.header.dataLength) { break; }
            offset += kAdbHeaderSize;
            packet.payload.assign(output.begin() + offset, output.begin() + offset + packet.header.dataLength);
            CHECK(validateAdbPayload(packet.header, packet.payload.data(), packet.payload.size(),
                                       true, true) == AdbPacketError::None);
            offset += packet.header.dataLength;
            packets.push_back(std::move(packet));
        }
        return packets;
    }
    std::vector<AdbPacket> packets() { std::lock_guard<std::mutex> lock(mutex); return packetsLocked(); }
    void waitPackets(std::size_t count) {
        std::unique_lock<std::mutex> lock(mutex);
        CHECK(changed.wait_for(lock, 2s, [&] { return packetsLocked().size() >= count; }));
    }
    void waitActive(bool write) {
        std::unique_lock<std::mutex> lock(mutex);
        CHECK(changed.wait_for(lock, 2s, [&] { return lanes[write ? 1 : 0].active; }));
    }
    void inject(const AdbPacket& packet, bool checksum = false) {
        std::vector<std::uint8_t> encoded;
        CHECK(encodeAdbPacket(packet, checksum, &encoded) == AdbPacketError::None);
        injectBytes(encoded);
    }
    void injectBytes(const std::vector<std::uint8_t>& bytes) {
        std::lock_guard<std::mutex> lock(mutex);
        input.insert(input.end(), bytes.begin(), bytes.end());
        changed.notify_all();
    }
};
class PipeBackend final : public AdbBulkTransferBackend {
public:
    explicit PipeBackend(std::shared_ptr<Pipe> pipe) : pipe_(std::move(pipe)) {}
    bool start() noexcept override { return true; }
    int submit(bool write, std::uint8_t* buffer, std::size_t length, unsigned int,
                Completion callback, void* context) noexcept override {
        std::lock_guard<std::mutex> lock(pipe_->mutex);
        auto& lane = pipe_->lanes[write ? 1 : 0];
        CHECK(!lane.active && !pipe_->closed);
        lane.callback = callback;
        lane.context = context;
        lane.buffer = buffer;
        lane.length = length;
        lane.active = true;
        if (write) { ++pipe_->writeSubmissions; }
        pipe_->changed.notify_all();
        return 0;
    }
    int cancel() noexcept override {
        std::lock_guard<std::mutex> lock(pipe_->mutex);
        for (auto& lane : pipe_->lanes) { if (lane.active) { lane.cancelled = true; } }
        pipe_->changed.notify_all();
        return 0;
    }
    int poll(std::chrono::milliseconds timeout) noexcept override {
        Completion callback = nullptr;
        void* context = nullptr;
        AdbIoStatus status = AdbIoStatus::Ok;
        std::size_t actual = 0;
        {
            std::unique_lock<std::mutex> lock(pipe_->mutex);
            const auto ready = [&](bool write) {
                const auto& lane = pipe_->lanes[write ? 1 : 0];
                return lane.active && (lane.cancelled ||
                    (write ? (!pipe_->holdWrites || pipe_->writeFailure.has_value()) :
                     (pipe_->inputOffset < pipe_->input.size() || pipe_->readFailure.has_value())));
            };
            pipe_->changed.wait_for(lock, timeout, [&] { return pipe_->interrupted || ready(false) || ready(true); });
            pipe_->interrupted = false;
            for (std::size_t i = 0; i < pipe_->lanes.size(); ++i) {
                if (!ready(i == 1)) { continue; }
                auto& lane = pipe_->lanes[i];
                auto& failure = i == 1 ? pipe_->writeFailure : pipe_->readFailure;
                if (lane.cancelled) { status = AdbIoStatus::Cancelled; }
                else {
                    actual = std::min(lane.length, std::size_t{7});
                    if (i == 0) { actual = std::min(actual, pipe_->input.size() - pipe_->inputOffset); }
                    if (failure) { status = failure->first; actual = std::min(actual, failure->second); failure.reset(); }
                    if (i == 1 && actual != 0) { pipe_->output.insert(pipe_->output.end(), lane.buffer, lane.buffer + actual); }
                    if (i == 0 && actual != 0) {
                        std::copy_n(pipe_->input.data() + pipe_->inputOffset, actual, lane.buffer);
                        pipe_->inputOffset += actual;
                    }
                }
                callback = lane.callback;
                context = lane.context;
                lane = Pipe::Lane{};
                pipe_->changed.notify_all();
                break;
            }
        }
        if (callback) { callback(context, status, actual); }
        return 0;
    }
    void interrupt() noexcept override {
        std::lock_guard<std::mutex> lock(pipe_->mutex);
        pipe_->interrupted = true;
        pipe_->changed.notify_all();
    }
    void close() noexcept override {
        std::lock_guard<std::mutex> lock(pipe_->mutex);
        CHECK(!pipe_->lanes[0].active && !pipe_->lanes[1].active && !pipe_->closed);
        pipe_->closed = true;
    }
private:
    std::shared_ptr<Pipe> pipe_;
};
AdbChannelCommand command(AdbChannelCommandType type, std::uint32_t id = 0) {
    AdbChannelCommand result;
    result.type = type;
    result.localId = id;
    if (type == AdbChannelCommandType::Open) { result.service = "test:"; }
    return result;
}
class Fixture final {
public:
    std::shared_ptr<Pipe> pipe = std::make_shared<Pipe>();
    AdbUsbTransport transport;
    AdbHandshakeWorker worker;
    explicit Fixture(std::chrono::milliseconds timeout = 1s,
                     std::uint32_t version = kAdbProtocolVersion, std::uint32_t payload = 64,
                     bool shellV2 = false)
        : transport(std::make_unique<PipeBackend>(pipe), 0x81, 2, 64),
          worker(transport, std::make_unique<UnusedIdentity>(), timeout, 1s, true) {
        std::vector<std::uint8_t> banner{'d', 'e', 'v', 'i', 'c', 'e', ':', ':'};
        if (shellV2) {
            const std::string features{"features=shell_v2"};
            banner.insert(banner.end(), features.begin(), features.end());
        }
        pipe->inject(peer(AdbCommand::Connect, version, payload, std::move(banner)));
        CHECK(worker.start());
        waitUntil([&] { return worker.snapshot().status != AdbHandshakeWorkerStatus::Running; });
        CHECK(worker.snapshot().status == AdbHandshakeWorkerStatus::Ready);
        CHECK(worker.snapshot().negotiatedVersion == version);
        CHECK(worker.snapshot().negotiatedPayloadLimit == payload);
        pipe->waitActive(false);
    }
    ~Fixture() {
        worker.cancel();
        worker.join();
        transport.close();
        CHECK(pipe->closed);
    }
    AdbChannelCompletion complete(AdbChannelCommand request) {
        const auto submitted = worker.submitChannel(std::move(request));
        CHECK(submitted.error == AdbChannelError::None && submitted.requestId != 0);
        std::optional<AdbChannelCompletion> result;
        waitUntil([&] { if (!result) { result = worker.takeChannelCompletion(); } return result.has_value(); });
        CHECK(result->requestId == submitted.requestId);
        return std::move(*result);
    }
    std::uint32_t open(std::uint32_t remote = 90) {
        const auto result = complete(command(AdbChannelCommandType::Open));
        CHECK(result.error == AdbChannelError::None && result.streamError == AdbStreamError::None);
        pipe->inject(peer(AdbCommand::Okay, remote, result.localId));
        waitUntil([&] {
            auto state = worker.channelSnapshot(result.localId);
            return state && state->state == AdbChannelState::Open;
        });
        return result.localId;
    }
};

std::vector<std::uint8_t> shellFrame(std::uint8_t id,
                                     std::vector<std::uint8_t> payload) {
    const auto length = static_cast<std::uint32_t>(payload.size());
    std::vector<std::uint8_t> frame{
        id, static_cast<std::uint8_t>(length), static_cast<std::uint8_t>(length >> 8),
        static_cast<std::uint8_t>(length >> 16), static_cast<std::uint8_t>(length >> 24)};
    frame.insert(frame.end(), payload.begin(), payload.end());
    return frame;
}

void testShellV2OperationAndBoundedOutput() {
    Fixture fixture(2s, kAdbProtocolVersion, 64, true);
    CHECK(fixture.worker.snapshot().peerSupportsShellV2);
    AdbServiceOperation operation(fixture.worker, "id", true, 4s, 2);
    CHECK(operation.start());
    fixture.pipe->waitPackets(2);
    auto packets = fixture.pipe->packets();
    CHECK(packets[1].header.command == AdbCommand::Open);
    CHECK(packets[1].payload == std::vector<std::uint8_t>({
        's','h','e','l','l',',','v','2',',','r','a','w',':','i','d',0}));
    const auto localId = packets[1].header.arg0;
    fixture.pipe->inject(peer(AdbCommand::Okay, 90, localId));
    waitUntil([&] { return fixture.worker.channelSnapshot(localId)->state == AdbChannelState::Open; });

    auto frames = shellFrame(1, {'o', 'u', 't'});
    auto stderrFrame = shellFrame(2, {'b', 'a', 'd'});
    auto exitFrame = shellFrame(3, {7});
    frames.insert(frames.end(), stderrFrame.begin(), stderrFrame.end());
    frames.insert(frames.end(), exitFrame.begin(), exitFrame.end());
    fixture.pipe->inject(peer(AdbCommand::Write, 90, localId, std::move(frames)));
    waitUntil([&] { return operation.snapshot().exitCodeKnown; });
    fixture.pipe->inject(peer(AdbCommand::Close, 90, localId));
    waitUntil([&] { return operation.snapshot().status == AdbServiceOperationStatus::Complete; });
    const auto result = operation.snapshot();
    CHECK(result.shellV2 && result.exitCodeKnown && result.exitCode == 7);
    CHECK(result.stdoutBytes == std::vector<std::uint8_t>({'o', 'u'}));
    CHECK(result.stderrBytes == std::vector<std::uint8_t>({'b', 'a'}));
    CHECK(result.outputTruncated);
    operation.join();
}

void testLegacyShellStatusAndCancellation() {
    Fixture fixture(2s, kAdbProtocolVersion, 64, false);
    CHECK(!fixture.worker.snapshot().peerSupportsShellV2);
    AdbServiceOperation operation(fixture.worker, "id", false, 4s, 64);
    CHECK(operation.start());
    fixture.pipe->waitPackets(2);
    auto packets = fixture.pipe->packets();
    CHECK(packets[1].payload == std::vector<std::uint8_t>({'s','h','e','l','l',':','i','d',0}));
    const auto localId = packets[1].header.arg0;
    fixture.pipe->inject(peer(AdbCommand::Okay, 91, localId));
    waitUntil([&] { return fixture.worker.channelSnapshot(localId)->state == AdbChannelState::Open; });
    fixture.pipe->inject(peer(AdbCommand::Write, 91, localId, {'o','k','\n'}));
    waitUntil([&] { return operation.snapshot().stdoutBytes.size() == 3; });
    fixture.pipe->inject(peer(AdbCommand::Close, 91, localId));
    waitUntil([&] { return operation.snapshot().status == AdbServiceOperationStatus::Complete; });
    auto result = operation.snapshot();
    CHECK(!result.shellV2 && !result.exitCodeKnown);
    CHECK(result.stdoutBytes == std::vector<std::uint8_t>({'o','k','\n'}));
    operation.join();

    Fixture cancelFixture(2s, kAdbProtocolVersion, 64, true);
    AdbServiceOperation cancelled(cancelFixture.worker, "id", true, 4s, 64);
    CHECK(cancelled.start());
    cancelFixture.pipe->waitPackets(2);
    const auto cancelOpen = cancelFixture.pipe->packets()[1];
    const auto cancelId = cancelOpen.header.arg0;
    cancelFixture.pipe->inject(peer(AdbCommand::Okay, 92, cancelId));
    waitUntil([&] { return cancelFixture.worker.channelSnapshot(cancelId)->state == AdbChannelState::Open; });
    cancelled.cancel();
    waitUntil([&] {
        const auto captured = cancelFixture.pipe->packets();
        return std::any_of(captured.begin(), captured.end(), [cancelId](const AdbPacket& packet) {
            return packet.header.command == AdbCommand::Close && packet.header.arg0 == cancelId;
        });
    });
    cancelFixture.pipe->inject(peer(AdbCommand::Close, 92, cancelId));
    waitUntil([&] { return cancelled.snapshot().status == AdbServiceOperationStatus::Cancelled; });
    cancelled.join();
}

std::vector<std::uint8_t> littleEndianFrame(const char* id, const std::uint8_t* data, std::size_t size) {
    std::vector<std::uint8_t> frame(id, id + 4);
    const auto length = static_cast<std::uint32_t>(size);
    for (unsigned int i = 0; i < 4; ++i) frame.push_back(static_cast<std::uint8_t>(length >> (i * 8)));
    if (size != 0) frame.insert(frame.end(), data, data + size);
    return frame;
}

void acknowledgeHostWrites(Fixture& fixture, std::size_t* cursor) {
    const auto packets = fixture.pipe->packets();
    while (*cursor < packets.size()) {
        const auto& packet = packets[(*cursor)++];
        if (packet.header.command == AdbCommand::Write) {
            fixture.pipe->inject(peer(AdbCommand::Okay, packet.header.arg1, packet.header.arg0));
        }
    }
}

void testSyncPushAndPullProtocolCompletion() {
    {
        Fixture fixture(2s, kAdbProtocolVersion, 64, true);
        char name[] = "/tmp/librebug-sync-push-XXXXXX";
        UniqueFd source(::mkstemp(name));
        CHECK(source.get() >= 0);
        CHECK(::unlink(name) == 0);
        const std::array<std::uint8_t, 3> bytes{'a', 'b', 'c'};
        CHECK(::write(source.get(), bytes.data(), bytes.size()) == static_cast<ssize_t>(bytes.size()));
        auto operationFd = UniqueFd::duplicate(source.get());
        AdbServiceOperation operation(fixture.worker, AdbOperationKind::SyncPush,
            std::move(operationFd), "/data/local/tmp/x", true, 4s);
        CHECK(operation.start());
        fixture.pipe->waitPackets(2);
        auto open = fixture.pipe->packets().back();
        CHECK(open.header.command == AdbCommand::Open && open.payload == std::vector<std::uint8_t>({'s','y','n','c',':',0}));
        const auto local = open.header.arg0;
        fixture.pipe->inject(peer(AdbCommand::Okay, 90, local));
        std::size_t cursor = 2;
        bool responseSent = false;
        waitUntil([&] {
            acknowledgeHostWrites(fixture, &cursor);
            const auto packets = fixture.pipe->packets();
            std::vector<std::uint8_t> wire;
            for (const auto& packet : packets) if (packet.header.command == AdbCommand::Write)
                wire.insert(wire.end(), packet.payload.begin(), packet.payload.end());
            const std::vector<std::uint8_t> send{
                'S','E','N','D',23,0,0,0,'/','d','a','t','a','/','l','o','c','a','l','/','t','m','p','/','x',',','3','3','1','8','8',
                'D','A','T','A',3,0,0,0,'a','b','c', 'D','O','N','E',0,0,0,0};
            if (!responseSent && wire.size() >= send.size() &&
                std::equal(send.begin(), send.end(), wire.begin())) {
                CHECK(operation.snapshot().status == AdbServiceOperationStatus::Running);
                const std::vector<std::uint8_t> okay{'O','K','A','Y',0,0,0,0};
                fixture.pipe->inject(peer(AdbCommand::Write, 90, local, okay));
                fixture.pipe->inject(peer(AdbCommand::Close, 90, local));
                responseSent = true;
            }
            return operation.snapshot().status != AdbServiceOperationStatus::Running;
        });
        CHECK(responseSent);
        const auto result = operation.snapshot();
        CHECK(result.status == AdbServiceOperationStatus::Complete && result.kind == AdbOperationKind::SyncPush);
        CHECK(result.transferBytes == bytes.size() && result.transferLengthKnown && result.transferLength == bytes.size());
        operation.join();
    }
    {
        Fixture fixture(2s, kAdbProtocolVersion, 64, true);
        char name[] = "/tmp/librebug-sync-pull-XXXXXX";
        UniqueFd sink(::mkstemp(name));
        CHECK(sink.get() >= 0);
        CHECK(::unlink(name) == 0);
        auto operationFd = UniqueFd::duplicate(sink.get());
        AdbServiceOperation operation(fixture.worker, AdbOperationKind::SyncPull,
            std::move(operationFd), "/sdcard/x", true, 4s);
        CHECK(operation.start());
        fixture.pipe->waitPackets(2);
        const auto open = fixture.pipe->packets().back();
        const auto local = open.header.arg0;
        CHECK(open.payload == std::vector<std::uint8_t>({'s','y','n','c',':',0}));
        fixture.pipe->inject(peer(AdbCommand::Okay, 90, local));
        fixture.pipe->waitPackets(3);
        const auto request = fixture.pipe->packets().back();
        CHECK(request.header.command == AdbCommand::Write);
        const std::vector<std::uint8_t> pullRequest{
            'R','E','C','V', static_cast<std::uint8_t>(std::strlen("/sdcard/x")),0,0,0,
            '/','s','d','c','a','r','d','/','x'};
        CHECK(request.payload == pullRequest);
        fixture.pipe->inject(peer(AdbCommand::Okay, 90, local));
        const std::array<std::uint8_t, 3> bytes{'x', 'y', 'z'};
        auto response = littleEndianFrame("DATA", bytes.data(), bytes.size());
        const std::vector<std::uint8_t> done{'D','O','N','E',4,0,0,0};
        response.insert(response.end(), done.begin(), done.end());
        fixture.pipe->inject(peer(AdbCommand::Write, 90, local, response));
        fixture.pipe->inject(peer(AdbCommand::Close, 90, local));
        waitUntil([&] { return operation.snapshot().status != AdbServiceOperationStatus::Running; });
        const auto result = operation.snapshot();
        CHECK(result.status == AdbServiceOperationStatus::Complete && result.kind == AdbOperationKind::SyncPull);
        CHECK(result.transferBytes == bytes.size() && result.transferLengthKnown && result.transferLength == bytes.size());
        std::array<std::uint8_t, 3> actual{};
        CHECK(::pread(sink.get(), actual.data(), actual.size(), 0) == static_cast<ssize_t>(actual.size()));
        CHECK(actual == bytes);
        operation.join();
    }
}

UniqueFd syncTemporaryFile() {
    char name[] = "/tmp/librebug-sync-test-XXXXXX";
    UniqueFd file(::mkstemp(name));
    CHECK(file.get() >= 0 && ::unlink(name) == 0);
    return file;
}

std::uint32_t acceptSyncOpen(Fixture& fixture) {
    fixture.pipe->waitPackets(2);
    const auto packet = fixture.pipe->packets().back();
    CHECK(packet.header.command == AdbCommand::Open);
    CHECK(packet.payload == std::vector<std::uint8_t>({'s','y','n','c',':',0}));
    fixture.pipe->inject(peer(AdbCommand::Okay, 90, packet.header.arg0));
    fixture.pipe->waitPackets(3);
    const auto request = fixture.pipe->packets().back();
    CHECK(request.header.command == AdbCommand::Write);
    fixture.pipe->inject(peer(AdbCommand::Okay, 90, packet.header.arg0));
    return packet.header.arg0;
}

void injectSyncChunk(Fixture& fixture, std::uint32_t local, std::vector<std::uint8_t> bytes) {
    const auto okayCount = [&] {
        const auto packets = fixture.pipe->packets();
        return std::count_if(packets.begin(), packets.end(), [&](const auto& packet) {
            return packet.header.command == AdbCommand::Okay && packet.header.arg0 == local;
        });
    };
    const auto before = okayCount();
    fixture.pipe->inject(peer(AdbCommand::Write, 90, local, std::move(bytes)));
    waitUntil([&] { return okayCount() > before; });
}

void testSyncLargeFragmentedPullAndMissingFinalStatus() {
    Fixture fixture(5s, kAdbProtocolVersion, 4096);
    auto file = syncTemporaryFile();
    AdbServiceOperation operation(fixture.worker, AdbOperationKind::SyncPull,
        UniqueFd::duplicate(file.get()), "/sdcard/x", false, 10s);
    CHECK(operation.start());
    const auto local = acceptSyncOpen(fixture);
    std::vector<std::uint8_t> data(65536);
    for (std::size_t i = 0; i < data.size(); ++i) data[i] = static_cast<std::uint8_t>(i * 13);
    const auto wire = littleEndianFrame("DATA", data.data(), data.size());
    injectSyncChunk(fixture, local, {wire.begin(), wire.begin() + 3});
    for (std::size_t offset = 3; offset < wire.size(); offset += 4096) {
        const auto end = std::min(offset + 4096, wire.size());
        injectSyncChunk(fixture, local, {wire.begin() + offset, wire.begin() + end});
    }
    waitUntil([&] { return operation.snapshot().transferBytes == data.size(); });
    CHECK(operation.snapshot().status == AdbServiceOperationStatus::Running);
    injectSyncChunk(fixture, local, {'D','O','N','E',0,0,0,0});
    fixture.pipe->inject(peer(AdbCommand::Close, 90, local));
    waitUntil([&] { return operation.snapshot().status != AdbServiceOperationStatus::Running; });
    CHECK(operation.snapshot().status == AdbServiceOperationStatus::Complete);
    std::vector<std::uint8_t> actual(data.size());
    CHECK(::pread(file.get(), actual.data(), actual.size(), 0) == static_cast<ssize_t>(actual.size()));
    CHECK(actual == data);
    operation.join();
}

void testSyncRejectsFailureMalformedAndTruncatedResponses() {
    const std::vector<std::vector<std::uint8_t>> responses{
        {'F','A','I','L',6,0,0,0,'d','e','n','i','e','d'},
        {'D','A','T','A',1,0,1,0}, // 65537 exceeds the sync limit.
        {'D','A','T','A',3,0,0,0,'x'},
        {'D','A','T','A',1,0,0,0,'x'}, // EOF is insufficient without DONE.
        {'N','O','P','E',0,0,0,0},
        {'D','O','N','E',0,0,0,0,'x'},
    };
    for (std::size_t i = 0; i < responses.size(); ++i) {
        Fixture fixture;
        auto file = syncTemporaryFile();
        AdbServiceOperation operation(fixture.worker, AdbOperationKind::SyncPull,
            UniqueFd::duplicate(file.get()), "/sdcard/x", false, 1s);
        CHECK(operation.start());
        const auto local = acceptSyncOpen(fixture);
        fixture.pipe->inject(peer(AdbCommand::Write, 90, local, responses[i]));
        fixture.pipe->inject(peer(AdbCommand::Close, 90, local));
        waitUntil([&] { return operation.snapshot().status != AdbServiceOperationStatus::Running; });
        const auto result = operation.snapshot();
        CHECK(result.status == AdbServiceOperationStatus::Failed);
        if (i == 0) {
            CHECK(result.error == AdbServiceOperationError::RemoteFailure);
            CHECK(std::string(result.stderrBytes.begin(), result.stderrBytes.end()) == "denied");
        }
        operation.join();
    }
}

void testSyncPipeCancellationDeadlineAndBrokenSink() {
    for (int scenario = 0; scenario < 4; ++scenario) {
        Fixture fixture(2s);
        int descriptors[2];
        CHECK(::pipe(descriptors) == 0);
        UniqueFd reader(descriptors[0]), writer(descriptors[1]);
        const bool push = scenario == 0 || scenario == 1;
        const int borrowed = push ? reader.get() : writer.get();
        const int flags = ::fcntl(borrowed, F_GETFL);
        if (scenario == 2) {
            CHECK(::fcntl(writer.get(), F_SETFL, O_NONBLOCK) == 0);
            std::array<std::uint8_t, 4096> fill{};
            while (::write(writer.get(), fill.data(), fill.size()) > 0) { }
            CHECK(::fcntl(writer.get(), F_SETFL, flags) == 0);
        }
        if (scenario == 3) reader.reset();
        auto owned = UniqueFd::duplicate(borrowed);
        const auto nativeFd = owned.get();
        AdbServiceOperation operation(fixture.worker, push ? AdbOperationKind::SyncPush : AdbOperationKind::SyncPull,
            std::move(owned), "/sdcard/x", false, scenario == 1 ? 100ms : 1s);
        CHECK(operation.start());
        const auto local = acceptSyncOpen(fixture);
        if (!push) injectSyncChunk(fixture, local, {'D','A','T','A',1,0,0,0,'x'});
        if (scenario == 0 || scenario == 2) operation.cancel();
        waitUntil([&] {
            const auto packets = fixture.pipe->packets();
            return std::any_of(packets.begin(), packets.end(), [&](const auto& packet) {
                return packet.header.command == AdbCommand::Close && packet.header.arg0 == local;
            });
        });
        fixture.pipe->inject(peer(AdbCommand::Close, 90, local));
        waitUntil([&] { return operation.snapshot().status != AdbServiceOperationStatus::Running; });
        const auto result = operation.snapshot();
        CHECK(result.status == (scenario == 0 || scenario == 2 ? AdbServiceOperationStatus::Cancelled : AdbServiceOperationStatus::Failed));
        if (scenario == 1) CHECK(result.error == AdbServiceOperationError::Timeout);
        if (scenario == 3) CHECK(result.error == AdbServiceOperationError::SinkIo);
        CHECK(::fcntl(nativeFd, F_GETFD) == -1 && errno == EBADF);
        CHECK(::fcntl(borrowed, F_GETFL) == flags);
        operation.join();
    }
}

void testSyncEmptyPushFinalFailureDetachAndDispatcherReuse() {
    for (int outcome = 0; outcome < 4; ++outcome) {
        Fixture fixture(2s);
        auto file = syncTemporaryFile();
        AdbServiceOperation operation(fixture.worker, AdbOperationKind::SyncPush,
            UniqueFd::duplicate(file.get()), "/sdcard/x", false, 1s);
        CHECK(operation.start());
        fixture.pipe->waitPackets(2);
        const auto local = fixture.pipe->packets().back().header.arg0;
        // Hold OPEN's ACK to prove SEND cannot race service acceptance.
        std::this_thread::sleep_for(20ms);
        CHECK(fixture.pipe->packets().size() == 2);
        CHECK(operation.snapshot().status == AdbServiceOperationStatus::Running);
        if (outcome == 2) fixture.pipe->inject(peer(AdbCommand::Close, 0, local));
        else {
            fixture.pipe->inject(peer(AdbCommand::Okay, 90, local));
            std::size_t cursor = 2;
            waitUntil([&] {
                acknowledgeHostWrites(fixture, &cursor);
                const auto packets = fixture.pipe->packets();
                return std::any_of(packets.begin(), packets.end(), [](const auto& packet) {
                    return packet.header.command == AdbCommand::Write &&
                        packet.payload == std::vector<std::uint8_t>({'D','O','N','E',0,0,0,0});
                });
            });
            CHECK(operation.snapshot().status == AdbServiceOperationStatus::Running);
            if (outcome == 3) {
                std::lock_guard<std::mutex> lock(fixture.pipe->mutex);
                fixture.pipe->readFailure = std::make_pair(AdbIoStatus::Detached, std::size_t{0});
                fixture.pipe->changed.notify_all();
            } else {
                fixture.pipe->inject(peer(AdbCommand::Write, 90, local, outcome == 0
                    ? std::vector<std::uint8_t>{'O','K','A','Y',0,0,0,0}
                    : std::vector<std::uint8_t>{'F','A','I','L',6,0,0,0,'d','e','n','i','e','d'}));
                fixture.pipe->inject(peer(AdbCommand::Close, 90, local));
            }
        }
        waitUntil([&] { return operation.snapshot().status != AdbServiceOperationStatus::Running; });
        CHECK(operation.snapshot().status == (outcome == 0 ? AdbServiceOperationStatus::Complete : AdbServiceOperationStatus::Failed));
        CHECK(operation.snapshot().transferBytes == 0);
        if (outcome == 1) CHECK(operation.snapshot().error == AdbServiceOperationError::RemoteFailure);
        if (outcome == 0) {
            auto before = fixture.pipe->packets().size();
            CHECK(operation.submit(std::string{"id"}));
            fixture.pipe->waitPackets(before + 1);
            auto id = fixture.pipe->packets().back().header.arg0;
            fixture.pipe->inject(peer(AdbCommand::Okay, 91, id));
            fixture.pipe->inject(peer(AdbCommand::Write, 91, id, {'x'}));
            fixture.pipe->inject(peer(AdbCommand::Close, 91, id));
            waitUntil([&] { return operation.snapshot().status != AdbServiceOperationStatus::Running; });
            CHECK(operation.snapshot().status == AdbServiceOperationStatus::Complete);
            CHECK(operation.snapshot().kind == AdbOperationKind::Shell);
            before = fixture.pipe->packets().size();
            CHECK(operation.submit(AdbOperationKind::SyncPull, UniqueFd::duplicate(file.get()), "/sdcard/x"));
            fixture.pipe->waitPackets(before + 1);
            id = fixture.pipe->packets().back().header.arg0;
            fixture.pipe->inject(peer(AdbCommand::Okay, 92, id));
            fixture.pipe->waitPackets(before + 2);
            fixture.pipe->inject(peer(AdbCommand::Okay, 92, id));
            fixture.pipe->inject(peer(AdbCommand::Write, 92, id, {'D','O','N','E',0,0,0,0}));
            fixture.pipe->inject(peer(AdbCommand::Close, 92, id));
            waitUntil([&] { return operation.snapshot().status != AdbServiceOperationStatus::Running; });
            CHECK(operation.snapshot().status == AdbServiceOperationStatus::Complete);
            CHECK(operation.snapshot().kind == AdbOperationKind::SyncPull);
            CHECK(operation.snapshot().stdoutBytes.empty());
        }
        operation.join();
    }
}

void testSyncLargeSourceLengthAndEarlyTruncation() {
    Fixture fixture(2s);
    auto source = syncTemporaryFile();
    constexpr std::uint64_t length = (std::uint64_t{5} << 30) + 13;
    CHECK(::ftruncate(source.get(), static_cast<off_t>(length)) == 0);
    AdbServiceOperation operation(fixture.worker, AdbOperationKind::SyncPush,
        UniqueFd::duplicate(source.get()), "/sdcard/x", false, 1s);
    CHECK(operation.start());
    fixture.pipe->waitPackets(2);
    const auto local = fixture.pipe->packets().back().header.arg0;
    CHECK(operation.snapshot().transferLengthKnown && operation.snapshot().transferLength == length);
    CHECK(::ftruncate(source.get(), 0) == 0);
    fixture.pipe->inject(peer(AdbCommand::Okay, 90, local));
    fixture.pipe->waitPackets(3);
    fixture.pipe->inject(peer(AdbCommand::Okay, 90, local));
    waitUntil([&] { return operation.snapshot().error == AdbServiceOperationError::SourceIo; });
    fixture.pipe->inject(peer(AdbCommand::Close, 90, local));
    waitUntil([&] { return operation.snapshot().status != AdbServiceOperationStatus::Running; });
    CHECK(operation.snapshot().status == AdbServiceOperationStatus::Failed);
    CHECK(operation.snapshot().transferBytes == 0);
    operation.join();
}

void waitForLocalClose(Fixture& fixture, std::uint32_t localId) {
    waitUntil([&] {
        const auto packets = fixture.pipe->packets();
        return std::any_of(packets.begin(), packets.end(), [localId](const AdbPacket& packet) {
            return packet.header.command == AdbCommand::Close && packet.header.arg0 == localId;
        });
    });
}

std::uint32_t waitForShellOpen(Fixture& fixture, std::uint32_t previous = 0) {
    std::uint32_t id = 0;
    waitUntil([&] {
        for (const auto& packet : fixture.pipe->packets()) {
            if (packet.header.command == AdbCommand::Open && packet.header.arg0 > previous) {
                id = packet.header.arg0;
                const std::string service(packet.payload.begin(), packet.payload.end() - 1);
                CHECK(service == "shell,v2,TERM=dumb,pty:");
            }
        }
        return id != 0;
    });
    return id;
}

AdbPacket waitForShellWrite(Fixture& fixture, std::uint32_t id, std::size_t index) {
    std::optional<AdbPacket> found;
    waitUntil([&] {
        std::size_t count = 0;
        for (const auto& packet : fixture.pipe->packets()) {
            if (packet.header.command == AdbCommand::Write && packet.header.arg0 == id && count++ == index) {
                found = packet;
                return true;
            }
        }
        return false;
    });
    return *found;
}

void expectShellInput(Fixture& fixture, std::uint32_t id, std::size_t& writeIndex,
                      const std::vector<std::uint8_t>& expected) {
    std::vector<std::uint8_t> received;
    while (received.size() < expected.size()) {
        const auto packet = waitForShellWrite(fixture, id, writeIndex++);
        CHECK(!packet.payload.empty() && packet.payload.size() <= 64);
        received.insert(received.end(), packet.payload.begin(), packet.payload.end());
        fixture.pipe->inject(peer(AdbCommand::Okay, 90, id));
    }
    CHECK(received == expected);
}

void sendShellOutput(Fixture& fixture, std::uint32_t id, const std::vector<std::uint8_t>& frame) {
    const auto ackCount = [&] {
        const auto packets = fixture.pipe->packets();
        return std::count_if(packets.begin(), packets.end(), [id](const AdbPacket& packet) {
            return packet.header.command == AdbCommand::Okay && packet.header.arg0 == id;
        });
    };
    for (std::size_t offset = 0; offset < frame.size();) {
        const auto count = std::min<std::size_t>(64, frame.size() - offset);
        const auto before = ackCount();
        fixture.pipe->inject(peer(AdbCommand::Write, 90, id,
            std::vector<std::uint8_t>(frame.begin() + offset, frame.begin() + offset + count)));
        waitUntil([&] { return ackCount() > before; });
        offset += count;
    }
}

void testInteractiveShellDuplexTailExitAndReuse() {
    Fixture fixture(2s, kAdbProtocolVersion, 64, true);
    AdbServiceOperation operation(fixture.worker, "", true, 300ms, 16);
    CHECK(operation.start());
    auto id = waitForShellOpen(fixture);
    fixture.pipe->inject(peer(AdbCommand::Okay, 90, id));
    std::size_t writeIndex = 0;
    expectShellInput(fixture, id, writeIndex, {test::kShellV2InitialSize.begin(), test::kShellV2InitialSize.end()});
    waitUntil([&] { return !fixture.worker.channelSnapshot(id)->writePending; });
    std::this_thread::sleep_for(400ms);
    CHECK(operation.snapshot().status == AdbServiceOperationStatus::Running);
    CHECK(!operation.snapshot().exitCodeKnown);
    const auto idlePackets = fixture.pipe->packets();
    CHECK(std::count_if(idlePackets.begin(), idlePackets.end(), [id](const AdbPacket& packet) {
        return packet.header.command == AdbCommand::Write && packet.header.arg0 == id;
    }) == 1);
    CHECK(operation.writeShellInput({'c','d',' ','/','s','d','c','a','r','d','\n'}));
    expectShellInput(fixture, id, writeIndex, {0,11,0,0,0,'c','d',' ','/','s','d','c','a','r','d','\n'});
    CHECK(operation.writeShellInput({'p','w','d','\n'}));
    expectShellInput(fixture, id, writeIndex, {0,4,0,0,0,'p','w','d','\n'});
    sendShellOutput(fixture, id, shellFrame(1, std::vector<std::uint8_t>(100, 'x')));
    waitUntil([&] { return operation.snapshot().outputTruncated; });
    CHECK(operation.snapshot().stdoutBytes == std::vector<std::uint8_t>(16, 'x'));
    CHECK(operation.writeShellInput({3}));
    sendShellOutput(fixture, id, shellFrame(1, {'l','o','g','\n'}));
    expectShellInput(fixture, id, writeIndex, {test::kShellV2Interrupt.begin(), test::kShellV2Interrupt.end()});
    sendShellOutput(fixture, id, shellFrame(1, {'p','r','o','m','p','t','$',' '}));
    waitUntil([&] {
        const auto output = operation.snapshot().stdoutBytes;
        return output == std::vector<std::uint8_t>({'x','x','x','x','l','o','g','\n','p','r','o','m','p','t','$',' '});
    });
    CHECK(operation.snapshot().status == AdbServiceOperationStatus::Running);
    const auto activePackets = fixture.pipe->packets();
    CHECK(std::count_if(activePackets.begin(), activePackets.end(), [](const AdbPacket& packet) {
        return packet.header.command == AdbCommand::Open;
    }) == 1);
    CHECK(operation.writeShellInput({4}));
    expectShellInput(fixture, id, writeIndex, {test::kShellV2PtyEof.begin(), test::kShellV2PtyEof.end()});
    sendShellOutput(fixture, id, shellFrame(3, {7}));
    waitUntil([&] { return operation.snapshot().exitCodeKnown; });
    CHECK(!operation.writeShellInput({3}));
    fixture.pipe->inject(peer(AdbCommand::Close, 90, id));
    waitUntil([&] { return operation.snapshot().status == AdbServiceOperationStatus::Complete; });
    CHECK(operation.snapshot().exitCode == 7);
    CHECK(operation.submit("id"));
    CHECK(!operation.writeShellInput({3}));
    CHECK(!operation.resizeShell(20, 80));
    std::uint32_t nextId = 0;
    waitUntil([&] {
        for (const auto& packet : fixture.pipe->packets())
            if (packet.header.command == AdbCommand::Open && packet.header.arg0 > id) nextId = packet.header.arg0;
        return nextId != 0;
    });
    fixture.pipe->inject(peer(AdbCommand::Okay, 90, nextId));
    writeIndex = 0;
    expectShellInput(fixture, nextId, writeIndex, {test::kShellV2CloseStdin.begin(), test::kShellV2CloseStdin.end()});
    sendShellOutput(fixture, nextId, shellFrame(3, {0}));
    fixture.pipe->inject(peer(AdbCommand::Close, 90, nextId));
    waitUntil([&] { return operation.snapshot().status == AdbServiceOperationStatus::Complete; });
    CHECK(!operation.snapshot().outputTruncated && operation.snapshot().stdoutBytes.empty());
    operation.join();
}

void testInteractiveShellQueueBoundsResizeAndCancelWithoutReplay() {
    for (const bool large : {false, true}) {
        Fixture fixture(2s, kAdbProtocolVersion, 64, true);
        AdbServiceOperation operation(fixture.worker, "", true, 1s, 16);
        CHECK(operation.start());
        auto id = waitForShellOpen(fixture);
        const auto bytes = std::vector<std::uint8_t>(large ? 4096 : 1, 'a');
        const int count = large ? 3 : 32;
        for (int i = 0; i < count; ++i) CHECK(operation.writeShellInput(bytes));
        CHECK(!operation.writeShellInput(bytes));
        CHECK(!operation.writeShellInput({}));
        CHECK(!operation.writeShellInput(std::vector<std::uint8_t>(4097, 'x')));
        CHECK(!operation.resizeShell(0, 80));
        CHECK(!operation.resizeShell(24, 513));
        for (int rows = 1; rows <= 99; ++rows) CHECK(operation.resizeShell(rows, 120));
        fixture.pipe->inject(peer(AdbCommand::Okay, 90, id));
        std::size_t writeIndex = 0;
        expectShellInput(fixture, id, writeIndex, {test::kShellV2InitialSize.begin(), test::kShellV2InitialSize.end()});
        expectShellInput(fixture, id, writeIndex, {5,11,0,0,0,'9','9','x','1','2','0',',','0','x','0',0});
        for (int i = 0; i < count; ++i) expectShellInput(fixture, id, writeIndex, shellFrame(0, bytes));
        CHECK(operation.writeShellInput({'s','t','a','l','e'}));
        operation.cancel();
        CHECK(!operation.writeShellInput({3}));
        waitForLocalClose(fixture, id);
        fixture.pipe->inject(peer(AdbCommand::Close, 90, id));
        waitUntil([&] { return operation.snapshot().status == AdbServiceOperationStatus::Cancelled; });
        CHECK(operation.submit(""));
        id = waitForShellOpen(fixture, id);
        fixture.pipe->inject(peer(AdbCommand::Okay, 90, id));
        writeIndex = 0;
        expectShellInput(fixture, id, writeIndex, {test::kShellV2InitialSize.begin(), test::kShellV2InitialSize.end()});
        CHECK(operation.writeShellInput({'i','d','\n'}));
        expectShellInput(fixture, id, writeIndex, {0,3,0,0,0,'i','d','\n'});
        sendShellOutput(fixture, id, shellFrame(3, {0}));
        fixture.pipe->inject(peer(AdbCommand::Close, 90, id));
        waitUntil([&] { return operation.snapshot().status == AdbServiceOperationStatus::Complete; });
        operation.join();
    }
}

void testInteractiveShellMissingAckDetachAndLegacyRejection() {
    for (const bool detached : {false, true}) {
        Fixture fixture(2s, kAdbProtocolVersion, 64, true);
        AdbServiceOperation operation(fixture.worker, "", true, 300ms);
        CHECK(operation.start());
        const auto id = waitForShellOpen(fixture);
        fixture.pipe->inject(peer(AdbCommand::Okay, 90, id));
        const auto write = waitForShellWrite(fixture, id, 0);
        CHECK(write.payload.front() == 5);
        if (detached) {
            std::lock_guard<std::mutex> lock(fixture.pipe->mutex);
            fixture.pipe->readFailure = std::make_pair(AdbIoStatus::Detached, std::size_t{0});
            fixture.pipe->changed.notify_all();
        } else {
            waitForLocalClose(fixture, id);
            fixture.pipe->inject(peer(AdbCommand::Close, 90, id));
        }
        waitUntil([&] { return operation.snapshot().status == AdbServiceOperationStatus::Failed; });
        CHECK(operation.snapshot().error == (detached ? AdbServiceOperationError::StreamFailure : AdbServiceOperationError::Timeout));
        CHECK(!operation.writeShellInput({3}));
        operation.join();
    }
    Fixture legacy(2s);
    AdbServiceOperation unsupported(legacy.worker, "", false);
    CHECK(!unsupported.start());
    CHECK(unsupported.snapshot().error == AdbServiceOperationError::InvalidArgument);
}

void testShellTerminalFramesAndFailures() {
    // Final output can be queued before the service worker observes OPEN's OKAY.
    for (const bool v2 : {false, true}) {
        Fixture fixture(2s, kAdbProtocolVersion, 64, v2);
        AdbServiceOperation operation(fixture.worker, "id", v2, 1s, 64);
        CHECK(operation.start());
        fixture.pipe->waitPackets(2);
        const auto id = fixture.pipe->packets()[1].header.arg0;
        fixture.pipe->inject(peer(AdbCommand::Okay, 90, id));
        auto data = v2 ? shellFrame(3, {0}) : std::vector<std::uint8_t>{'x'};
        fixture.pipe->inject(peer(AdbCommand::Write, 90, id, std::move(data)));
        fixture.pipe->inject(peer(AdbCommand::Close, 90, id));
        waitUntil([&] { return operation.snapshot().status != AdbServiceOperationStatus::Running; });
        CHECK(operation.snapshot().status == AdbServiceOperationStatus::Complete);
        CHECK(operation.snapshot().exitCodeKnown == v2);
        operation.join();
    }
    for (const bool malformed : {false, true}) {
        Fixture fixture(2s, kAdbProtocolVersion, 64, true);
        AdbServiceOperation operation(fixture.worker, "id", true, 1s, 64);
        CHECK(operation.start());
        fixture.pipe->waitPackets(2);
        const auto id = fixture.pipe->packets()[1].header.arg0;
        fixture.pipe->inject(peer(AdbCommand::Okay, 90, id));
        fixture.pipe->inject(peer(AdbCommand::Write, 90, id,
            malformed ? std::vector<std::uint8_t>{9, 0, 0, 0, 0} : shellFrame(1, {'x'})));
        fixture.pipe->inject(peer(AdbCommand::Close, 90, id));
        waitUntil([&] { return operation.snapshot().status != AdbServiceOperationStatus::Running; });
        const auto result = operation.snapshot();
        CHECK(result.status == AdbServiceOperationStatus::Failed);
        CHECK(result.decoderError == (malformed ? AdbShellDecoderError::InvalidPacketId
                                               : AdbShellDecoderError::MissingExitCode));
        operation.join();
    }
    Fixture rejectedFixture(2s);
    AdbServiceOperation rejected(rejectedFixture.worker, "id", false, 1s);
    CHECK(rejected.start());
    rejectedFixture.pipe->waitPackets(2);
    const auto rejectedId = rejectedFixture.pipe->packets()[1].header.arg0;
    rejectedFixture.pipe->inject(peer(AdbCommand::Close, 0, rejectedId));
    waitUntil([&] { return rejected.snapshot().status != AdbServiceOperationStatus::Running; });
    CHECK(rejected.snapshot().status == AdbServiceOperationStatus::Failed);
    rejected.join();
}

void testShellEofFragmentationAndReuse() {
    Fixture fixture(2s, kAdbProtocolVersion, 64, true);
    AdbServiceOperation operation(fixture.worker, "cat", true, 1s, 64);
    CHECK(operation.start());
    std::uint32_t previousId = 0;
    for (int iteration = 0; iteration < 12; ++iteration) {
        if (iteration != 0) { CHECK(operation.submit("cat")); }
        CHECK(!operation.submit("must not overlap"));
        std::uint32_t id = 0;
        waitUntil([&] {
            for (const auto& packet : fixture.pipe->packets()) {
                if (packet.header.command == AdbCommand::Open && packet.header.arg0 > previousId) {
                    id = packet.header.arg0;
                }
            }
            return id != 0;
        });
        CHECK(id > previousId);
        previousId = id;
        fixture.pipe->inject(peer(AdbCommand::Okay, 90, id));
        waitUntil([&] {
            for (const auto& packet : fixture.pipe->packets()) {
                if (packet.header.command == AdbCommand::Write && packet.header.arg0 == id) {
                    CHECK(packet.payload == std::vector<std::uint8_t>(test::kShellV2CloseStdin.begin(),
                                                                      test::kShellV2CloseStdin.end()));
                    return true;
                }
            }
            return false;
        });
        fixture.pipe->inject(peer(AdbCommand::Okay, 90, id));
        auto data = shellFrame(1, {'a', 0, 'b'});
        const auto exit = shellFrame(3, {static_cast<std::uint8_t>(iteration)});
        data.insert(data.end(), exit.begin(), exit.end());
        for (const auto byte : data) {
            const auto count = fixture.pipe->packets().size();
            fixture.pipe->inject(peer(AdbCommand::Write, 90, id, {byte}));
            waitUntil([&] {
                const auto packets = fixture.pipe->packets();
                return std::count_if(packets.begin() + static_cast<std::ptrdiff_t>(count),
                    packets.end(), [id](const AdbPacket& packet) {
                        return packet.header.command == AdbCommand::Okay && packet.header.arg0 == id;
                    }) != 0;
            });
        }
        fixture.pipe->inject(peer(AdbCommand::Close, 90, id));
        waitUntil([&] { return operation.snapshot().status != AdbServiceOperationStatus::Running; });
        const auto result = operation.snapshot();
        CHECK(result.status == AdbServiceOperationStatus::Complete);
        CHECK(result.exitCodeKnown && result.exitCode == iteration);
        CHECK(result.stdoutBytes == std::vector<std::uint8_t>({'a', 0, 'b'}));
        CHECK(result.stderrBytes.empty());
        CHECK(!fixture.worker.channelSnapshot(id));
    }
    operation.join();
}

void testShellTimeoutDetachAndCancelledFrameWrite() {
    {
        Fixture fixture(2s, kAdbProtocolVersion, 64, true);
        AdbServiceOperation operation(fixture.worker, "sleep 60", true, 100ms);
        CHECK(operation.start());
        fixture.pipe->waitPackets(2);
        const auto id = fixture.pipe->packets()[1].header.arg0;
        fixture.pipe->inject(peer(AdbCommand::Okay, 90, id));
        waitForLocalClose(fixture, id);
        fixture.pipe->inject(peer(AdbCommand::Close, 90, id));
        waitUntil([&] { return operation.snapshot().status != AdbServiceOperationStatus::Running; });
        CHECK(operation.snapshot().status == AdbServiceOperationStatus::Failed);
        CHECK(operation.snapshot().error == AdbServiceOperationError::Timeout);
        operation.join();
    }
    {
        Fixture fixture(2s, kAdbProtocolVersion, 64, true);
        AdbServiceOperation operation(fixture.worker, "id", true, 1s);
        CHECK(operation.start());
        fixture.pipe->waitPackets(2);
        const auto id = fixture.pipe->packets()[1].header.arg0;
        fixture.pipe->inject(peer(AdbCommand::Okay, 90, id));
        fixture.pipe->inject(peer(AdbCommand::Write, 90, id, shellFrame(3, {0})));
        waitUntil([&] { return operation.snapshot().exitCodeKnown; });
        CHECK(operation.snapshot().status == AdbServiceOperationStatus::Running);
        {
            std::lock_guard<std::mutex> lock(fixture.pipe->mutex);
            fixture.pipe->readFailure = std::make_pair(AdbIoStatus::Detached, std::size_t{0});
            fixture.pipe->changed.notify_all();
        }
        waitUntil([&] { return operation.snapshot().status != AdbServiceOperationStatus::Running; });
        CHECK(operation.snapshot().status == AdbServiceOperationStatus::Failed);
        CHECK(operation.snapshot().streamError == AdbStreamError::Detached);
        operation.join();
    }
    {
        Fixture fixture(2s, kAdbProtocolVersion, 64, true);
        { std::lock_guard<std::mutex> lock(fixture.pipe->mutex); fixture.pipe->holdWrites = true; }
        AdbServiceOperation operation(fixture.worker, "id", true, 1s);
        CHECK(operation.start());
        fixture.pipe->waitActive(true);
        operation.cancel();
        waitUntil([&] { return operation.snapshot().status != AdbServiceOperationStatus::Running; });
        CHECK(operation.snapshot().status == AdbServiceOperationStatus::Cancelled);
        CHECK(fixture.worker.snapshot().status == AdbHandshakeWorkerStatus::Cancelled);
        operation.join();
    }
}

void testShellCancellationDuringOpen() {
    Fixture fixture(2s, kAdbProtocolVersion, 64, true);
    AdbServiceOperation operation(fixture.worker, "id", true, 1s);
    CHECK(operation.start());
    fixture.pipe->waitPackets(2);
    const auto id = fixture.pipe->packets()[1].header.arg0;
    operation.cancel();
    waitUntil([&] {
        const auto view = fixture.worker.channelSnapshot(id);
        return view && view->state == AdbChannelState::Closing;
    });
    fixture.pipe->inject(peer(AdbCommand::Okay, 90, id));
    waitForLocalClose(fixture, id);
    fixture.pipe->inject(peer(AdbCommand::Close, 90, id));
    waitUntil([&] { return operation.snapshot().status != AdbServiceOperationStatus::Running; });
    CHECK(operation.snapshot().status == AdbServiceOperationStatus::Cancelled);
    CHECK(!fixture.worker.channelSnapshot(id));
    CHECK(fixture.worker.snapshot().status == AdbHandshakeWorkerStatus::Ready);
    operation.join();
}

void testCaptureChecksumModesAndPartialFrames() {
    const std::vector<std::uint8_t> connect{
        'C', 'N', 'X', 'N', 1, 0, 0, 1, 64, 0, 0, 0,
        6, 0, 0, 0, 0x32, 0x02, 0, 0, 0xbc, 0xb1, 0xa7, 0xb1,
        'h', 'o', 's', 't', ':', ':',
    };
    const std::vector<std::uint8_t> modernOpen{
        'O', 'P', 'E', 'N', 1, 0, 0, 0, 0, 0, 0, 0,
        6, 0, 0, 0, 0, 0, 0, 0, 0xb0, 0xaf, 0xba, 0xb1,
        't', 'e', 's', 't', ':', 0,
    };
    AdbPacketHeader header;
    // Production skip-checksum validation must still reject a legacy header.
    CHECK(decodeAdbHeader(connect.data(), kAdbHeaderSize, false, kAdbMaxPayload, &header) ==
          AdbPacketError::InvalidChecksum);
    for (const bool legacy : {false, true}) {
        auto opened = modernOpen;
        if (legacy) { opened[16] = 0xfa; opened[17] = 0x01; }
        auto wire = connect;
        wire.insert(wire.end(), opened.begin(), opened.end());
        Pipe pipe;
        for (std::size_t length = 0; length <= wire.size(); ++length) {
            pipe.output.assign(wire.begin(), wire.begin() + length);
            const auto captured = pipe.packets();
            const std::size_t expected = length < connect.size() ? 0 : (length < wire.size() ? 1 : 2);
            CHECK(captured.size() == expected);
            if (!captured.empty()) {
                CHECK(captured[0].header.command == AdbCommand::Connect);
                CHECK(captured[0].header.dataCheck == 0x232);
                CHECK(captured[0].payload == std::vector<std::uint8_t>({'h', 'o', 's', 't', ':', ':'}));
            }
            if (captured.size() == 2) {
                CHECK(captured[1].header.command == AdbCommand::Open);
                CHECK(captured[1].header.dataCheck == (legacy ? 0x1faU : 0U));
                CHECK(captured[1].payload == std::vector<std::uint8_t>({'t', 'e', 's', 't', ':', 0}));
            }
        }
    }
}

void testHandshakeAndCommandsWhileReadWaits() {
    Fixture fixture;
    CHECK(fixture.pipe->packets().size() == 1);
    const auto id = fixture.open();
    fixture.pipe->waitActive(false);
    auto outgoing = command(AdbChannelCommandType::Write, id);
    outgoing.data = {'a', 0, 'b'};
    const auto sent = fixture.complete(outgoing);
    CHECK(sent.error == AdbChannelError::None && sent.streamError == AdbStreamError::None);
    CHECK(fixture.worker.channelSnapshot(id)->writePending);
    const auto blocked = fixture.complete(outgoing);
    CHECK(blocked.error == AdbChannelError::WouldBlock);
    fixture.pipe->inject(peer(AdbCommand::Okay, 90, id));
    waitUntil([&] { return !fixture.worker.channelSnapshot(id)->writePending; });
    auto packets = fixture.pipe->packets();
    CHECK(packets.size() == 3 && packets[1].header.command == AdbCommand::Open);
    CHECK(packets[1].payload == std::vector<std::uint8_t>({'t','e','s','t',':',0}));
    CHECK(packets[2].header.command == AdbCommand::Write && packets[2].payload == outgoing.data);
    CHECK(packets[0].header.command == AdbCommand::Connect && packets[0].header.dataCheck != 0);
    CHECK(packets[1].header.dataCheck == 0 && packets[2].header.dataCheck == 0);
    fixture.pipe->inject(peer(AdbCommand::Write, 90, id, {'x', 0, 'y'}));
    waitUntil([&] { return fixture.worker.channelSnapshot(id)->readPending; });
    CHECK(fixture.pipe->packets().size() == 3);
    const auto read = fixture.complete(command(AdbChannelCommandType::Read, id));
    CHECK(read.error == AdbChannelError::None && read.streamError == AdbStreamError::None);
    CHECK(read.data == std::vector<std::uint8_t>({'x', 0, 'y'}));
    fixture.pipe->waitPackets(4);
    CHECK(fixture.pipe->packets()[3].header.command == AdbCommand::Okay);
    fixture.pipe->inject(peer(AdbCommand::Close, 90, id));
    waitUntil([&] { return fixture.worker.channelSnapshot(id)->state == AdbChannelState::Closed; });
    fixture.pipe->waitPackets(5);
    CHECK(fixture.pipe->packets()[4].header.command == AdbCommand::Close);
    CHECK(fixture.complete(command(AdbChannelCommandType::Release, id)).error == AdbChannelError::None);
    CHECK(!fixture.worker.channelSnapshot(id));
}

void testLegacyChecksumAndCorruptFrame() {
    Fixture fixture(1s, kAdbMinimumProtocolVersion, 32);
    const auto result = fixture.complete(command(AdbChannelCommandType::Open));
    CHECK(result.error == AdbChannelError::None);
    fixture.pipe->waitPackets(2);
    const auto opened = fixture.pipe->packets()[1];
    CHECK(opened.header.dataCheck == adbPayloadChecksum(opened.payload.data(), opened.payload.size()));
    CHECK(opened.header.dataCheck != 0);
    fixture.pipe->inject(peer(AdbCommand::Okay, 90, result.localId), true);
    waitUntil([&] { return fixture.worker.channelSnapshot(result.localId)->state == AdbChannelState::Open; });
    std::vector<std::uint8_t> encoded;
    CHECK(encodeAdbPacket(peer(AdbCommand::Write, 90, result.localId, {'x'}), true, &encoded) == AdbPacketError::None);
    encoded[16] ^= 1;
    fixture.pipe->injectBytes(encoded);
    waitUntil([&] { return fixture.worker.snapshot().status == AdbHandshakeWorkerStatus::Failed; });
    fixture.worker.join();
    CHECK(fixture.worker.snapshot().streamError == AdbStreamError::InvalidPacketChecksum);
    CHECK(fixture.pipe->packets().size() == 2);
}

void testQueueBoundsAndCompletionCredit() {
    Fixture fixture(1s, kAdbProtocolVersion, kAdbMaxPayload);
    for (std::size_t i = 0; i < kAdbChannelRequestLimit; ++i) {
        const auto submitted = fixture.worker.submitChannel(command(AdbChannelCommandType::Close, 999));
        CHECK(submitted.error == AdbChannelError::None && submitted.requestId != 0);
    }
    CHECK(fixture.worker.submitChannel(command(AdbChannelCommandType::Close, 999)).error == AdbChannelError::WouldBlock);
    for (std::size_t i = 0; i < kAdbChannelRequestLimit; ++i) {
        std::optional<AdbChannelCompletion> result;
        waitUntil([&] { if (!result) { result = fixture.worker.takeChannelCompletion(); } return result.has_value(); });
        CHECK(result->error == AdbChannelError::UnknownChannel);
    }
    CHECK(fixture.worker.submitChannel(command(AdbChannelCommandType::Read, 999)).error == AdbChannelError::None);
    CHECK(fixture.worker.submitChannel(command(AdbChannelCommandType::Read, 999)).error == AdbChannelError::WouldBlock);
    std::optional<AdbChannelCompletion> read;
    waitUntil([&] { if (!read) { read = fixture.worker.takeChannelCompletion(); } return read.has_value(); });
    CHECK(read->error == AdbChannelError::UnknownChannel);
    CHECK(fixture.complete(command(AdbChannelCommandType::Read, 999)).error == AdbChannelError::UnknownChannel);
    auto invalid = command(AdbChannelCommandType::Close, 1);
    invalid.data = {1};
    CHECK(fixture.worker.submitChannel(std::move(invalid)).error == AdbChannelError::InvalidArgument);
    CHECK(fixture.pipe->packets().size() == 1);
}

void testOpenWriteAndCloseDeadlines() {
    for (const auto stage : {AdbChannelCommandType::Open, AdbChannelCommandType::Write, AdbChannelCommandType::Close}) {
        Fixture fixture(500ms);
        std::uint32_t id = 0;
        if (stage == AdbChannelCommandType::Open) {
            id = fixture.complete(command(stage)).localId;
        } else {
            id = fixture.open();
            auto request = command(stage, id);
            if (stage == AdbChannelCommandType::Write) { request.data = {'x'}; }
            CHECK(fixture.complete(std::move(request)).streamError == AdbStreamError::None);
        }
        waitUntil([&] { return fixture.worker.snapshot().status == AdbHandshakeWorkerStatus::Failed; });
        fixture.worker.join();
        CHECK(fixture.worker.snapshot().streamError == AdbStreamError::Timeout);
        CHECK(fixture.worker.channelSnapshot(id)->state == AdbChannelState::Closed);
    }
}

void testFinalDataAndCancelledOpening() {
    Fixture fixture;
    const auto id = fixture.open();
    fixture.pipe->inject(peer(AdbCommand::Write, 90, id, {'e', 'n', 'd'}));
    fixture.pipe->inject(peer(AdbCommand::Close, 90, id));
    waitUntil([&] { return fixture.worker.channelSnapshot(id)->state == AdbChannelState::Closed; });
    const auto beforeRead = fixture.pipe->packets().size();
    const auto read = fixture.complete(command(AdbChannelCommandType::Read, id));
    CHECK(read.data == std::vector<std::uint8_t>({'e', 'n', 'd'}));
    CHECK(fixture.pipe->packets().size() == beforeRead);
    const auto pending = fixture.complete(command(AdbChannelCommandType::Open)).localId;
    const auto beforeClose = fixture.pipe->packets().size();
    CHECK(fixture.complete(command(AdbChannelCommandType::Close, pending)).error == AdbChannelError::None);
    CHECK(fixture.pipe->packets().size() == beforeClose);
    fixture.pipe->inject(peer(AdbCommand::Okay, 91, pending));
    fixture.pipe->waitPackets(beforeClose + 1);
    const auto closed = fixture.pipe->packets().back();
    CHECK(closed.header.command == AdbCommand::Close && closed.header.arg0 == pending && closed.header.arg1 == 91);
    fixture.pipe->inject(peer(AdbCommand::Close, 91, pending));
    waitUntil([&] { return fixture.worker.channelSnapshot(pending)->state == AdbChannelState::Closed; });
}

void testCancelAndFailureWhileWriteWaits() {
    {
        Fixture fixture;
        { std::lock_guard<std::mutex> lock(fixture.pipe->mutex); fixture.pipe->holdWrites = true; }
        const auto submitted = fixture.worker.submitChannel(command(AdbChannelCommandType::Open));
        CHECK(submitted.error == AdbChannelError::None);
        fixture.pipe->waitActive(true);
        fixture.worker.cancel();
        fixture.worker.join();
        CHECK(fixture.worker.snapshot().status == AdbHandshakeWorkerStatus::Cancelled);
        const auto result = fixture.worker.takeChannelCompletion();
        CHECK(result && result->requestId == submitted.requestId && result->streamError == AdbStreamError::Cancelled);
    }
    {
        Fixture fixture;
        std::size_t writes;
        {
            std::lock_guard<std::mutex> lock(fixture.pipe->mutex);
            writes = fixture.pipe->writeSubmissions;
            fixture.pipe->writeFailure = std::make_pair(AdbIoStatus::Timeout, std::size_t{1});
        }
        const auto result = fixture.complete(command(AdbChannelCommandType::Open));
        CHECK(result.streamError == AdbStreamError::Timeout);
        fixture.worker.join();
        CHECK(fixture.worker.snapshot().status == AdbHandshakeWorkerStatus::Failed);
        std::lock_guard<std::mutex> lock(fixture.pipe->mutex);
        CHECK(fixture.pipe->writeSubmissions == writes + 1);
    }
}

void testDetachAndIndependentChannelBackpressure() {
    Fixture fixture;
    const auto first = fixture.open(90), second = fixture.open(91);
    fixture.pipe->inject(peer(AdbCommand::Write, 90, first, {'a'}));
    fixture.pipe->inject(peer(AdbCommand::Write, 91, second, {'b'}));
    waitUntil([&] { return fixture.worker.channelSnapshot(first)->readPending && fixture.worker.channelSnapshot(second)->readPending; });
    CHECK(fixture.complete(command(AdbChannelCommandType::Read, second)).data == std::vector<std::uint8_t>({'b'}));
    CHECK(fixture.worker.channelSnapshot(first)->readPending && !fixture.worker.channelSnapshot(second)->readPending);
    {
        std::lock_guard<std::mutex> lock(fixture.pipe->mutex);
        fixture.pipe->readFailure = std::make_pair(AdbIoStatus::Detached, std::size_t{0});
        fixture.pipe->changed.notify_all();
    }
    waitUntil([&] { return fixture.worker.snapshot().status == AdbHandshakeWorkerStatus::Failed; });
    fixture.worker.join();
    CHECK(fixture.worker.snapshot().streamError == AdbStreamError::Detached);
    CHECK(!fixture.worker.channelSnapshot(first)->readPending);
}

class SessionBackend final : public UsbBackend {
public:
    std::shared_ptr<Pipe> pipe = std::make_shared<Pipe>();
    int initialize(void** context) noexcept override { *context = this; return 0; }
    int wrap(void*, int, void** handle) noexcept override { *handle = this; return 0; }
    int validate(void*, const UsbInterfaceSpec&) noexcept override { return 0; }
    int bulkOutPacketSize(void*, const UsbInterfaceSpec&, std::uint16_t* size) noexcept override { *size = 64; return 0; }
    std::unique_ptr<AdbUsbTransport> createBulkTransport(void*, void*, const UsbInterfaceSpec&, std::uint16_t size) noexcept override {
        return std::make_unique<AdbUsbTransport>(std::make_unique<PipeBackend>(pipe), 0x81, 2, size);
    }
    int claim(void*, int) noexcept override { return 0; }
    int setAlternate(void*, int, int) noexcept override { return 0; }
    void release(void*, int) noexcept override { CHECK(pipe->closed); }
    void close(void*) noexcept override { CHECK(pipe->closed); pipe->handleClosed = true; }
    void exit(void*) noexcept override { CHECK(pipe->handleClosed); }
};
void testRegistryGenerationAndTeardown() {
    SessionBackend backend;
    UsbSessionRegistry registry(backend);
    UniqueFd borrowed(::open("/dev/null", O_RDONLY | O_CLOEXEC));
    CHECK(borrowed.get() >= 0);
    CHECK(registry.submitAdbChannel(1, 1, command(AdbChannelCommandType::Open)).error == AdbChannelError::NotReady);
    const auto id = registry.open(borrowed.get(), {0, 0, 0x81, 2, 1}, 7);
    CHECK(id > 0);
    CHECK(registry.submitAdbChannel(id, 7, command(AdbChannelCommandType::Open)).error == AdbChannelError::NotReady);
    backend.pipe->inject(peer(AdbCommand::Connect, kAdbProtocolVersion, 64, {'d','e','v','i','c','e',':',':'}));
    CHECK(registry.startAdbHandshake(id, 7, std::make_unique<UnusedIdentity>()) == 0);
    waitUntil([&] { return registry.adbHandshakeSnapshot(id, 7).status == AdbHandshakeWorkerStatus::Ready; });
    CHECK(registry.submitAdbChannel(id, 6, command(AdbChannelCommandType::Open)).error == AdbChannelError::NotReady);
    CHECK(registry.cancelAdbHandshake(id, 6) == LIBUSB_ERROR_NOT_FOUND);
    CHECK(!registry.takeAdbChannelCompletion(id, 6));
    const auto submitted = registry.submitAdbChannel(id, 7, command(AdbChannelCommandType::Open));
    CHECK(submitted.error == AdbChannelError::None);
    CHECK(registry.startAdbReboot(id, 7, AdbRebootTarget::Normal) == LIBUSB_ERROR_BUSY);
    CHECK(registry.startAdbShell(id, 7, "id") == LIBUSB_ERROR_BUSY);
    std::optional<AdbChannelCompletion> result;
    waitUntil([&] { if (!result) { result = registry.takeAdbChannelCompletion(id, 7); } return result.has_value(); });
    CHECK(result->requestId == submitted.requestId && result->error == AdbChannelError::None);
    CHECK(!registry.adbChannelSnapshot(id, 6, result->localId));
    CHECK(registry.adbChannelSnapshot(id, 7, result->localId));
    CHECK(registry.close(id, 6) == LIBUSB_ERROR_NOT_FOUND);
    backend.pipe->waitActive(false);
    CHECK(registry.close(id, 7) == 0);
    CHECK(backend.pipe->closed && backend.pipe->handleClosed);
    CHECK(fcntl(borrowed.get(), F_GETFD) >= 0);
    CHECK(registry.submitAdbChannel(id, 7, command(AdbChannelCommandType::Open)).error == AdbChannelError::NotReady);
    const auto oldPipe = backend.pipe;
    backend.pipe = std::make_shared<Pipe>();
    const auto newer = registry.open(borrowed.get(), {0, 0, 0x81, 2, 1}, 8);
    CHECK(newer > id);
    backend.pipe->inject(peer(AdbCommand::Connect, kAdbProtocolVersion, 64, {'d','e','v','i','c','e',':',':'}));
    CHECK(registry.startAdbHandshake(newer, 8, std::make_unique<UnusedIdentity>()) == 0);
    waitUntil([&] { return registry.adbHandshakeSnapshot(newer, 8).status == AdbHandshakeWorkerStatus::Ready; });
    CHECK(registry.submitAdbChannel(id, 7, command(AdbChannelCommandType::Close, 1)).error == AdbChannelError::NotReady);
    CHECK(registry.cancelAdbHandshake(id, 7) == LIBUSB_ERROR_NOT_FOUND);
    CHECK(registry.adbHandshakeSnapshot(newer, 8).status == AdbHandshakeWorkerStatus::Ready);
    CHECK(registry.close(newer, 8) == 0);
    CHECK(oldPipe->closed && backend.pipe->closed);
}

void testRebootTargetsAndSerialReuse() {
    Fixture fixture(1s, kAdbProtocolVersion, 64, true);
    AdbServiceOperation operation(fixture.worker, AdbRebootTarget::Normal, 1s, true);
    const std::vector<std::vector<std::uint8_t>> bodies{
        {std::begin(test::kRebootNormal), std::end(test::kRebootNormal)},
        {std::begin(test::kRebootBootloader), std::end(test::kRebootBootloader)},
        {std::begin(test::kRebootRecovery), std::end(test::kRebootRecovery)},
    };
    CHECK(adbRebootService(static_cast<AdbRebootTarget>(-1)) == nullptr);
    CHECK(adbRebootService(static_cast<AdbRebootTarget>(3)) == nullptr);
    CHECK(operation.start());
    for (int target = 0; target < 3; ++target) {
        if (target != 0) { CHECK(operation.submit(static_cast<AdbRebootTarget>(target))); }
        fixture.pipe->waitPackets(2 + 2 * target);
        const auto opened = fixture.pipe->packets().back();
        CHECK(opened.header.command == AdbCommand::Open && opened.payload == bodies[target]);
        CHECK(!operation.submit(std::string{"id"}));
        fixture.pipe->inject(peer(AdbCommand::Okay, 90, opened.header.arg0));
        fixture.pipe->inject(peer(AdbCommand::Close, 90, opened.header.arg0));
        waitUntil([&] { return operation.snapshot().status != AdbServiceOperationStatus::Running; });
        const auto result = operation.snapshot();
        CHECK(result.status == AdbServiceOperationStatus::Complete);
        CHECK(result.kind == AdbOperationKind::Reboot && !result.exitCodeKnown);
        CHECK(result.rebootDelivery == AdbRebootDelivery::ServiceAccepted);
        CHECK(result.rebootObservation == AdbRebootObservation::PeerClosed);
        CHECK(!fixture.worker.channelSnapshot(opened.header.arg0));
    }
    CHECK(!operation.submit(static_cast<AdbRebootTarget>(3)));
    const auto before = fixture.pipe->packets().size();
    CHECK(operation.submit(std::string{"id"}));
    fixture.pipe->waitPackets(before + 1);
    const auto opened = fixture.pipe->packets().back();
    const std::string expected = "shell,v2,raw:id";
    auto shellBody = std::vector<std::uint8_t>(expected.begin(), expected.end());
    shellBody.push_back(0);
    CHECK(opened.payload == shellBody);
    fixture.pipe->inject(peer(AdbCommand::Okay, 91, opened.header.arg0));
    fixture.pipe->waitPackets(before + 2);
    fixture.pipe->inject(peer(AdbCommand::Write, 91, opened.header.arg0, shellFrame(3, {0})));
    fixture.pipe->inject(peer(AdbCommand::Close, 91, opened.header.arg0));
    waitUntil([&] { return operation.snapshot().status != AdbServiceOperationStatus::Running; });
    CHECK(operation.snapshot().status == AdbServiceOperationStatus::Complete);
    CHECK(operation.snapshot().kind == AdbOperationKind::Shell && operation.snapshot().exitCodeKnown);
    CHECK(operation.snapshot().rebootDelivery == AdbRebootDelivery::NotStarted);
    const auto beforeReboot = fixture.pipe->packets().size();
    CHECK(operation.submit(AdbRebootTarget::Recovery));
    fixture.pipe->waitPackets(beforeReboot + 1);
    const auto rebooted = fixture.pipe->packets().back();
    CHECK(rebooted.payload == bodies[2]);
    fixture.pipe->inject(peer(AdbCommand::Okay, 92, rebooted.header.arg0));
    fixture.pipe->inject(peer(AdbCommand::Close, 92, rebooted.header.arg0));
    waitUntil([&] { return operation.snapshot().status != AdbServiceOperationStatus::Running; });
    CHECK(operation.snapshot().status == AdbServiceOperationStatus::Complete);
    CHECK(operation.snapshot().kind == AdbOperationKind::Reboot && !operation.snapshot().exitCodeKnown);
    CHECK(operation.snapshot().stdoutBytes.empty() && operation.snapshot().stderrBytes.empty());
}

void testRebootRejectionDiagnosticsAndDetach() {
    for (int scenario = 0; scenario < 6; ++scenario) {
        Fixture fixture;
        AdbServiceOperation operation(fixture.worker, AdbRebootTarget::Recovery, 1s);
        CHECK(operation.start());
        fixture.pipe->waitPackets(2);
        const auto local = fixture.pipe->packets().back().header.arg0;
        if (scenario < 2) {
            // A CLSE with a nonzero remote ID is still a rejection, never an ACK.
            fixture.pipe->inject(peer(AdbCommand::Close, scenario == 0 ? 0 : 90, local));
        } else if (scenario != 4) {
            fixture.pipe->inject(peer(AdbCommand::Okay, 90, local));
            waitUntil([&] { return operation.snapshot().rebootDelivery == AdbRebootDelivery::ServiceAccepted; });
        }
        if (scenario == 2) {
            fixture.pipe->inject(peer(AdbCommand::Write, 90, local, {'f','a','i','l','e','d','\n'}));
            fixture.pipe->inject(peer(AdbCommand::Close, 90, local));
        } else if (scenario >= 3) {
            std::lock_guard<std::mutex> lock(fixture.pipe->mutex);
            fixture.pipe->readFailure = std::make_pair(
                scenario == 5 ? AdbIoStatus::Error : AdbIoStatus::Detached, std::size_t{0});
            fixture.pipe->changed.notify_all();
        }
        waitUntil([&] { return operation.snapshot().status != AdbServiceOperationStatus::Running; });
        const auto result = operation.snapshot();
        CHECK(!result.exitCodeKnown);
        CHECK(result.status == (scenario == 3 ? AdbServiceOperationStatus::Complete : AdbServiceOperationStatus::Failed));
        CHECK(result.rebootObservation == (scenario == 3 ? AdbRebootObservation::ExpectedDisconnect : AdbRebootObservation::None));
        if (scenario < 2 || scenario == 4) { CHECK(result.rebootDelivery == AdbRebootDelivery::Sent); }
        if (scenario == 2) {
            CHECK(result.error == AdbServiceOperationError::ServiceResponse);
            CHECK(result.stdoutBytes == std::vector<std::uint8_t>({'f','a','i','l','e','d','\n'}));
        }
        const auto packets = fixture.pipe->packets();
        CHECK(std::count_if(packets.begin(), packets.end(), [](const auto& packet) {
            return packet.header.command == AdbCommand::Open;
        }) == 1);
    }
}

void testRebootCancellationTimeoutAndPartialWrite() {
    {
        Fixture fixture;
        AdbServiceOperation invalid(fixture.worker, static_cast<AdbRebootTarget>(3));
        CHECK(!invalid.start());
        CHECK(invalid.snapshot().error == AdbServiceOperationError::InvalidArgument);
        CHECK(fixture.pipe->packets().size() == 1);
    }
    {
        Fixture fixture;
        AdbServiceOperation operation(fixture.worker, AdbRebootTarget::Normal);
        operation.cancel();
        CHECK(operation.start());
        waitUntil([&] { return operation.snapshot().status == AdbServiceOperationStatus::Cancelled; });
        CHECK(operation.snapshot().rebootDelivery == AdbRebootDelivery::NotStarted);
        CHECK(fixture.pipe->packets().size() == 1);
    }
    for (const bool accept : {false, true}) {
        for (const bool cancel : {false, true}) {
            Fixture fixture(1s);
            AdbServiceOperation operation(fixture.worker, AdbRebootTarget::Bootloader, cancel ? 1s : 100ms);
            CHECK(operation.start());
            fixture.pipe->waitPackets(2);
            const auto local = fixture.pipe->packets().back().header.arg0;
            waitUntil([&] { return operation.snapshot().rebootDelivery == AdbRebootDelivery::Sent; });
            if (accept) {
                fixture.pipe->inject(peer(AdbCommand::Okay, 90, local));
                waitUntil([&] { return operation.snapshot().rebootDelivery == AdbRebootDelivery::ServiceAccepted; });
            }
            if (cancel) { operation.cancel(); }
            waitUntil([&] { return operation.snapshot().status != AdbServiceOperationStatus::Running; });
            const auto result = operation.snapshot();
            CHECK(result.status == (cancel ? AdbServiceOperationStatus::Cancelled : AdbServiceOperationStatus::Failed));
            CHECK(result.rebootDelivery == (accept ? AdbRebootDelivery::ServiceAccepted : AdbRebootDelivery::Sent));
            CHECK(result.rebootObservation == AdbRebootObservation::None);
            if (!cancel) { CHECK(result.error == AdbServiceOperationError::Timeout); }
            CHECK(fixture.pipe->packets().size() == 2);
        }
    }
    for (const bool cancel : {false, true}) {
        Fixture fixture;
        std::size_t before;
        {
            std::lock_guard<std::mutex> lock(fixture.pipe->mutex);
            before = fixture.pipe->writeSubmissions;
            fixture.pipe->holdWrites = cancel;
            if (!cancel) { fixture.pipe->writeFailure = std::make_pair(AdbIoStatus::Timeout, std::size_t{1}); }
        }
        AdbServiceOperation operation(fixture.worker, AdbRebootTarget::Normal, 1s);
        CHECK(operation.start());
        if (cancel) { fixture.pipe->waitActive(true); operation.cancel(); }
        waitUntil([&] { return operation.snapshot().status != AdbServiceOperationStatus::Running; });
        CHECK(operation.snapshot().status == (cancel ? AdbServiceOperationStatus::Cancelled : AdbServiceOperationStatus::Failed));
        CHECK(operation.snapshot().rebootDelivery == AdbRebootDelivery::MayHaveBeenSent);
        CHECK(fixture.pipe->packets().size() == 1);
        std::lock_guard<std::mutex> lock(fixture.pipe->mutex);
        CHECK(fixture.pipe->writeSubmissions == before + 1);
    }
}

void testRegistryRebootGenerationAndActiveTeardown() {
    SessionBackend backend;
    UsbSessionRegistry registry(backend);
    UniqueFd borrowed(::open("/dev/null", O_RDONLY | O_CLOEXEC));
    const auto id = registry.open(borrowed.get(), {0, 0, 0x81, 2, 1}, 12);
    CHECK(id > 0);
    CHECK(registry.startAdbReboot(id, 11, AdbRebootTarget::Normal) == LIBUSB_ERROR_NOT_FOUND);
    backend.pipe->inject(peer(AdbCommand::Connect, kAdbProtocolVersion, 64, {'d','e','v','i','c','e',':',':'}));
    CHECK(registry.startAdbHandshake(id, 12, std::make_unique<UnusedIdentity>()) == 0);
    waitUntil([&] { return registry.adbHandshakeSnapshot(id, 12).status == AdbHandshakeWorkerStatus::Ready; });
    CHECK(registry.startAdbReboot(id, 12, static_cast<AdbRebootTarget>(3)) == LIBUSB_ERROR_INVALID_PARAM);
    CHECK(registry.startAdbReboot(id, 12, AdbRebootTarget::Normal) == 0);
    backend.pipe->waitPackets(2);
    CHECK(registry.startAdbShell(id, 12, "id") == LIBUSB_ERROR_BUSY);
    CHECK(registry.startAdbReboot(id, 12, AdbRebootTarget::Recovery) == LIBUSB_ERROR_BUSY);
    CHECK(registry.cancelAdbOperation(id, 11) == LIBUSB_ERROR_NOT_FOUND);
    CHECK(registry.adbOperationSnapshot(id, 11).status == AdbServiceOperationStatus::Failed);
    CHECK(registry.submitAdbChannel(id, 12, command(AdbChannelCommandType::Open)).error == AdbChannelError::InvalidState);
    CHECK(!registry.takeAdbChannelCompletion(id, 12));
    CHECK(registry.close(id, 12) == 0);
    CHECK(backend.pipe->closed && backend.pipe->handleClosed);
    CHECK(fcntl(borrowed.get(), F_GETFD) >= 0);
}

void testRegistryInteractiveShellSessionGuardsAndLegacySupport() {
    for (const bool v2 : {false, true}) {
        SessionBackend backend;
        UsbSessionRegistry registry(backend);
        UniqueFd borrowed(::open("/dev/null", O_RDONLY | O_CLOEXEC));
        const auto id = registry.open(borrowed.get(), {0, 0, 0x81, 2, 1}, 14);
        CHECK(id > 0);
        const std::string banner = v2 ? "device::features=shell_v2" : "device::";
        backend.pipe->inject(peer(AdbCommand::Connect, kAdbProtocolVersion, 64,
            std::vector<std::uint8_t>(banner.begin(), banner.end())));
        CHECK(registry.startAdbHandshake(id, 14, std::make_unique<UnusedIdentity>()) == 0);
        waitUntil([&] { return registry.adbHandshakeSnapshot(id, 14).status == AdbHandshakeWorkerStatus::Ready; });
        CHECK(registry.startAdbShell(id, 13, "") == LIBUSB_ERROR_NOT_FOUND);
        CHECK(registry.startAdbShell(id, 14, "") == (v2 ? LIBUSB_SUCCESS : LIBUSB_ERROR_NOT_SUPPORTED));
        CHECK(registry.writeAdbShellInput(id, 13, {3}) == LIBUSB_ERROR_NOT_FOUND);
        CHECK(registry.resizeAdbShell(id, 13, 20, 80) == LIBUSB_ERROR_NOT_FOUND);
        if (v2) {
            CHECK(registry.writeAdbShellInput(id, 14, {3}) == 0);
            CHECK(registry.resizeAdbShell(id, 14, 20, 80) == 0);
            CHECK(registry.writeAdbShellInput(id, 14, {}) == LIBUSB_ERROR_INVALID_PARAM);
            CHECK(registry.resizeAdbShell(id, 14, 20, 513) == LIBUSB_ERROR_INVALID_PARAM);
        } else {
            CHECK(registry.startAdbShell(id, 14, "id") == 0);
            CHECK(registry.writeAdbShellInput(id, 14, {3}) == LIBUSB_ERROR_BUSY);
        }
        CHECK(registry.close(id, 14) == 0);
        CHECK(registry.writeAdbShellInput(id, 14, {3}) == LIBUSB_ERROR_NOT_FOUND);
        CHECK(registry.resizeAdbShell(id, 14, 20, 80) == LIBUSB_ERROR_NOT_FOUND);
        CHECK(fcntl(borrowed.get(), F_GETFD) >= 0);
    }
}

void testRegistryShellGenerationAndActiveTeardown() {
    SessionBackend backend;
    UsbSessionRegistry registry(backend);
    UniqueFd borrowed(::open("/dev/null", O_RDONLY | O_CLOEXEC));
    CHECK(borrowed.get() >= 0);
    const auto id = registry.open(borrowed.get(), {0, 0, 0x81, 2, 1}, 9);
    CHECK(id > 0);
    CHECK(registry.startAdbShell(id, 8, "id") == LIBUSB_ERROR_NOT_FOUND);
    const std::string banner = "device::features=shell_v2";
    backend.pipe->inject(peer(AdbCommand::Connect, kAdbProtocolVersion, 64,
        std::vector<std::uint8_t>(banner.begin(), banner.end())));
    CHECK(registry.startAdbHandshake(id, 9, std::make_unique<UnusedIdentity>()) == 0);
    waitUntil([&] { return registry.adbHandshakeSnapshot(id, 9).status == AdbHandshakeWorkerStatus::Ready; });
    CHECK(registry.adbHandshakeSnapshot(id, 9).peerSupportsShellV2);
    CHECK(registry.startAdbShell(id, 9, std::string("bad\0command", 11)) == LIBUSB_ERROR_INVALID_PARAM);
    CHECK(registry.startAdbShell(id, 9, "id") == 0);
    backend.pipe->waitPackets(2);
    CHECK(registry.startAdbShell(id, 9, "id") == LIBUSB_ERROR_BUSY);
    CHECK(registry.writeAdbShellInput(id, 8, {3}) == LIBUSB_ERROR_NOT_FOUND);
    CHECK(registry.resizeAdbShell(id, 8, 24, 80) == LIBUSB_ERROR_NOT_FOUND);
    CHECK(registry.writeAdbShellInput(id, 9, {3}) == LIBUSB_ERROR_BUSY);
    CHECK(registry.resizeAdbShell(id, 9, 24, 80) == LIBUSB_ERROR_BUSY);
    CHECK(registry.cancelAdbOperation(id, 8) == LIBUSB_ERROR_NOT_FOUND);
    CHECK(registry.adbOperationSnapshot(id, 8).status == AdbServiceOperationStatus::Failed);
    CHECK(registry.adbOperationSnapshot(id, 9).status == AdbServiceOperationStatus::Running);
    CHECK(registry.close(id, 9) == 0);
    CHECK(backend.pipe->closed && backend.pipe->handleClosed);
    CHECK(fcntl(borrowed.get(), F_GETFD) >= 0);
    CHECK(registry.cancelAdbOperation(id, 9) == LIBUSB_ERROR_NOT_FOUND);
}

}

int main() {
    std::cout << "Running interactive shell duplex, queue, resize, exit, cancel and detach tests" << std::endl;
    testInteractiveShellDuplexTailExitAndReuse();
    testInteractiveShellQueueBoundsResizeAndCancelWithoutReplay();
    testInteractiveShellMissingAckDetachAndLegacyRejection();
    testRegistryInteractiveShellSessionGuardsAndLegacySupport();
    std::cout << "Running sync fragmentation, final status, failure, pipe, and large-length tests" << std::endl;
    testSyncLargeFragmentedPullAndMissingFinalStatus();
    testSyncRejectsFailureMalformedAndTruncatedResponses();
    testSyncPipeCancellationDeadlineAndBrokenSink();
    testSyncLargeSourceLengthAndEarlyTruncation();
    testSyncEmptyPushFinalFailureDetachAndDispatcherReuse();
    std::cout << "Running testSyncPushAndPullProtocolCompletion" << std::endl;
    testSyncPushAndPullProtocolCompletion();
    std::cout << "Running testRebootTargetsAndSerialReuse" << std::endl;
    testRebootTargetsAndSerialReuse();
    std::cout << "Running testRebootRejectionDiagnosticsAndDetach" << std::endl;
    testRebootRejectionDiagnosticsAndDetach();
    std::cout << "Running testRebootCancellationTimeoutAndPartialWrite" << std::endl;
    testRebootCancellationTimeoutAndPartialWrite();
    std::cout << "Running testRegistryRebootGenerationAndActiveTeardown" << std::endl;
    testRegistryRebootGenerationAndActiveTeardown();
    std::cout << "Running testRegistryShellGenerationAndActiveTeardown" << std::endl;
    testRegistryShellGenerationAndActiveTeardown();
    std::cout << "Running testShellCancellationDuringOpen" << std::endl;
    testShellCancellationDuringOpen();
    std::cout << "Running testShellTerminalFramesAndFailures" << std::endl;
    testShellTerminalFramesAndFailures();
    std::cout << "Running testShellEofFragmentationAndReuse" << std::endl;
    testShellEofFragmentationAndReuse();
    std::cout << "Running testShellTimeoutDetachAndCancelledFrameWrite" << std::endl;
    testShellTimeoutDetachAndCancelledFrameWrite();
    std::cout << "Running testShellV2OperationAndBoundedOutput" << std::endl;
    testShellV2OperationAndBoundedOutput();
    std::cout << "Running testLegacyShellStatusAndCancellation" << std::endl;
    testLegacyShellStatusAndCancellation();
    std::cout << "Running testCaptureChecksumModesAndPartialFrames" << std::endl;
    testCaptureChecksumModesAndPartialFrames();
    std::cout << "Running testHandshakeAndCommandsWhileReadWaits" << std::endl;
    testHandshakeAndCommandsWhileReadWaits();
    std::cout << "Running testLegacyChecksumAndCorruptFrame" << std::endl;
    testLegacyChecksumAndCorruptFrame();
    std::cout << "Running testQueueBoundsAndCompletionCredit" << std::endl;
    testQueueBoundsAndCompletionCredit();
    std::cout << "Running testOpenWriteAndCloseDeadlines" << std::endl;
    testOpenWriteAndCloseDeadlines();
    std::cout << "Running testFinalDataAndCancelledOpening" << std::endl;
    testFinalDataAndCancelledOpening();
    std::cout << "Running testCancelAndFailureWhileWriteWaits" << std::endl;
    testCancelAndFailureWhileWriteWaits();
    std::cout << "Running testDetachAndIndependentChannelBackpressure" << std::endl;
    testDetachAndIndependentChannelBackpressure();
    std::cout << "Running testRegistryGenerationAndTeardown" << std::endl;
    testRegistryGenerationAndTeardown();
    std::cout << "ADB channel worker passed: handshake integration, duplex commands, backpressure, bounds, deadlines, cancel/detach and generation teardown\n";
}
