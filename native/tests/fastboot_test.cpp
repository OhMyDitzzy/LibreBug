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

#include "protocol/fastboot.hpp"
#include "transport/fastboot_operation.hpp"
#include "fixtures/fastboot_known_answer.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <iostream>
#include <limits>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {
#define CHECK(condition) do { if (!(condition)) { \
    std::cerr << "Check failed at " << __LINE__ << ": " #condition "\n"; std::abort(); \
} } while (false)

using namespace librebug;
using Clock = std::chrono::steady_clock;

bool parse(std::string_view packet, FastbootResponse* response) {
    return parseFastbootResponse(reinterpret_cast<const std::uint8_t*>(packet.data()), packet.size(), response);
}
std::string output(const std::vector<std::uint8_t>& bytes) { return {bytes.begin(), bytes.end()}; }

UniqueFd imageFile(std::string_view bytes) {
    char path[] = "/tmp/librebug-fastboot-image-XXXXXX";
    const int fd = mkstemp(path);
    CHECK(fd >= 0);
    CHECK(unlink(path) == 0);
    std::size_t offset = 0;
    while (offset < bytes.size()) {
        const auto count = ::write(fd, bytes.data() + offset, bytes.size() - offset);
        CHECK(count > 0);
        offset += static_cast<std::size_t>(count);
    }
    CHECK(lseek(fd, 0, SEEK_SET) == 0);
    return UniqueFd(fd);
}

class ScriptTransport final : public AdbByteTransport {
public:
    std::deque<std::string> replies;
    AdbIoStatus readStatus = AdbIoStatus::Ok;
    AdbIoStatus writeStatus = AdbIoStatus::Ok;
    bool shortWrite = false;
    bool waitUntilDeadline = false;
    int waitReadCall = -1;
    int failReadCall = -1;
    AdbIoStatus readStatusAt = AdbIoStatus::Detached;
    int failWriteCall = -1;
    std::size_t failedWriteLength = 0;
    std::vector<std::chrono::milliseconds> minimumReadTimeouts;
    std::vector<std::chrono::milliseconds> maximumReadTimeouts;
    std::vector<std::chrono::milliseconds> minimumWriteTimeouts;
    bool repeatInfo = false;
    bool lateReply = false;
    void setDeadline(Clock::time_point deadline) noexcept override { deadline_ = deadline; }
    AdbIoStatus write(const std::uint8_t* data, std::size_t size, std::size_t* actual) noexcept override {
        std::lock_guard<std::mutex> lock(mutex_);
        writes_.emplace_back(reinterpret_cast<const char*>(data), size);
        const auto call = writeCount_++;
        if (static_cast<std::size_t>(call) < minimumWriteTimeouts.size() &&
            deadline_ - Clock::now() < minimumWriteTimeouts[call]) {
            *actual = 0;
            return AdbIoStatus::Timeout;
        }
        if (static_cast<int>(call) == failWriteCall) {
            CHECK(failedWriteLength <= size);
            *actual = failedWriteLength;
            return AdbIoStatus::Timeout;
        }
        *actual = shortWrite || static_cast<int>(call) == shortWriteCall_ ? size - 1 : size;
        return writeStatus;
    }
    AdbIoStatus read(std::uint8_t* data, std::size_t size, std::size_t* actual) noexcept override {
        std::unique_lock<std::mutex> lock(mutex_);
        CHECK(size == 256);
        const auto call = readCount_++;
        reading_ = true;
        changed_.notify_all();
        if (static_cast<std::size_t>(call) < minimumReadTimeouts.size() &&
            deadline_ - Clock::now() < minimumReadTimeouts[call]) {
            *actual = 0;
            return AdbIoStatus::Timeout;
        }
        if (static_cast<std::size_t>(call) < maximumReadTimeouts.size() && maximumReadTimeouts[call].count() > 0 &&
            deadline_ - Clock::now() > maximumReadTimeouts[call]) {
            *actual = 0;
            return AdbIoStatus::Error;
        }
        if (waitUntilDeadline || static_cast<int>(call) == waitReadCall) {
            changed_.wait_until(lock, deadline_, [this] { return cancelled_; });
            *actual = 0;
            return cancelled_ ? AdbIoStatus::Cancelled : AdbIoStatus::Timeout;
        }
        if (cancelled_) { *actual = 0; return AdbIoStatus::Cancelled; }
        if (static_cast<int>(call) == failReadCall) { *actual = 0; return readStatusAt; }
        if (readStatus != AdbIoStatus::Ok) { *actual = 0; return readStatus; }
        if (lateReply) {
            changed_.wait_until(lock, deadline_ + std::chrono::milliseconds(5), [this] { return cancelled_; });
        }
        std::string reply;
        if (repeatInfo) { reply = "INFOstill waiting"; }
        else {
            CHECK(!replies.empty());
            reply = std::move(replies.front());
            replies.pop_front();
        }
        *actual = reply.size();
        std::memcpy(data, reply.data(), std::min(size, reply.size()));
        return AdbIoStatus::Ok;
    }
    void cancel() noexcept override {
        std::lock_guard<std::mutex> lock(mutex_);
        cancelled_ = true;
        changed_.notify_all();
    }
    bool waitReading() {
        std::unique_lock<std::mutex> lock(mutex_);
        return changed_.wait_for(lock, std::chrono::seconds(2), [this] { return reading_; });
    }
    bool waitReadingCall(int call) {
        std::unique_lock<std::mutex> lock(mutex_);
        return changed_.wait_for(lock, std::chrono::seconds(2), [this, call] { return readCount_ > call; });
    }
    std::vector<std::string> writes() { std::lock_guard<std::mutex> lock(mutex_); return writes_; }
    bool cancelled() { std::lock_guard<std::mutex> lock(mutex_); return cancelled_; }
    void shortWriteOnCall(int call) { std::lock_guard<std::mutex> lock(mutex_); shortWriteCall_ = call; }
private:
    std::mutex mutex_;
    std::condition_variable changed_;
    std::vector<std::string> writes_;
    int writeCount_ = 0;
    int readCount_ = 0;
    int shortWriteCall_ = -1;
    Clock::time_point deadline_;
    bool reading_ = false;
    bool cancelled_ = false;
};

AdbServiceOperationSnapshot terminal(FastbootOperation& operation) {
    const auto deadline = Clock::now() + std::chrono::seconds(3);
    for (;;) {
        const auto result = operation.snapshot();
        if (result.status != AdbServiceOperationStatus::Running) { return result; }
        CHECK(Clock::now() < deadline);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

AdbServiceOperationSnapshot waitForFlashConfirmation(FastbootOperation& operation, bool commitReady = false,
                                                       std::uint32_t afterSequence = 0) {
    const auto deadline = Clock::now() + std::chrono::seconds(3);
    for (;;) {
        const auto result = operation.snapshot();
        if (result.status == AdbServiceOperationStatus::Running &&
            (commitReady ? result.fastbootFlashCommitReady && result.fastbootFlashCommitSequence > afterSequence
                         : result.fastbootFlashAwaitingConfirmation)) {
            return result;
        }
        CHECK(Clock::now() < deadline);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

void checkParser() {
    FastbootResponse result;
    CHECK(parse(fastboot_fixture::VersionReply, &result));
    CHECK(result.status == FastbootStatus::Okay && result.payload == "0.4");
    CHECK(parse(fastboot_fixture::MissingReply, &result));
    CHECK(result.status == FastbootStatus::Fail && result.payload == "Unknown variable");
    CHECK(parse(fastboot_fixture::Info, &result) && result.status == FastbootStatus::Info);
    CHECK(parse(std::string_view(fastboot_fixture::Text, sizeof(fastboot_fixture::Text) - 1), &result));
    CHECK(result.status == FastbootStatus::Text && result.payload == "working...");
    CHECK(parse(fastboot_fixture::Data, &result));
    CHECK(result.status == FastbootStatus::Data && result.dataLength == 0x1234);
    CHECK(parse("DATAffffffff", &result) && result.dataLength == 0xffffffffU);
    CHECK(parse("DATAABcd0123", &result) && result.dataLength == 0xabcd0123U);
    CHECK(parse("DATA00000000", &result) && result.dataLength == 0);
    CHECK(parse("OKAY", &result) && result.payload.empty());
    CHECK(parse("INFO" + std::string(252, 'x'), &result) && result.payload.size() == 252);
    for (const auto invalid : {"", "OKA", "okay", "????foo", "DATA0000000", "DATA000000000", "DATA-0000001", "DATA0000000g"}) {
        CHECK(!parse(invalid, &result));
    }
    CHECK(!parse("OKAY" + std::string(253, 'x'), &result));
    CHECK(!parseFastbootResponse(nullptr, 4, &result));
    CHECK(!parseFastbootResponse(reinterpret_cast<const std::uint8_t*>("OKAY"), 4, nullptr));
    for (const auto valid : {"all", "product", "partition-size:boot_a", "has-slot:boot", "OEM.test_1"}) {
        CHECK(validFastbootVariable(valid));
    }
    CHECK(validFastbootVariable(std::string(57, 'a')));
    for (const auto invalid : {"", "bad name", "x\n", "x;reboot", "x/boot", "-a", "é"}) { CHECK(!validFastbootVariable(invalid)); }
    CHECK(!validFastbootVariable(std::string(58, 'a')));
    std::uint64_t limit = 0;
    CHECK(parseFastbootMaxDownloadSize("0x1000", &limit) && limit == 4096);
    CHECK(parseFastbootMaxDownloadSize("  4096\r\n", &limit) && limit == 4096);
    CHECK(parseFastbootMaxDownloadSize("0XFFFFFFFF", &limit) && limit == 0xffffffffULL);
    for (const auto invalid : {"", "0", "0x0", "-1", "+1", "1k", "0xg", "0x10000000000000000"}) {
        CHECK(!parseFastbootMaxDownloadSize(invalid, &limit));
    }
    CHECK(!parseFastbootMaxDownloadSize("10", nullptr));
    CHECK(parseFastbootPartitionSize("4000000", &limit) && limit == 67108864ULL);
    CHECK(parseFastbootPartitionSize("0x4000000", &limit) && limit == 67108864ULL);
    CHECK(parseFastbootPartitionSize("  0X4000000\r\n", &limit) && limit == 67108864ULL);
    CHECK(parseFastbootPartitionSize("10", &limit) && limit == 16);
    CHECK(parseFastbootPartitionSize("aBcDeF", &limit) && limit == 0xabcdefULL);
    CHECK(parseFastbootPartitionSize("ffffffffffffffff", &limit) &&
        limit == std::numeric_limits<std::uint64_t>::max());
    for (const auto invalid : {"", " \t\r\n", "0", "0000", "0x0", "0x", "-1", "+1", "1k", "0xg",
                               "4 000000", "10000000000000000", "0x10000000000000000"}) {
        limit = 123;
        CHECK(!parseFastbootPartitionSize(invalid, &limit));
        CHECK(limit == 123);
    }
    CHECK(!parseFastbootPartitionSize("10", nullptr));
    for (const auto valid : {"boot", "system_a", "super", "vendor_boot_b"}) {
        CHECK(validFastbootPartition(valid));
    }
    for (const auto invalid : {"", "-boot", "_boot", "boot_", "system/a", "boot;reboot", "é"}) {
        CHECK(!validFastbootPartition(invalid));
    }
    std::vector<std::string> targets;
    CHECK(resolveFastbootPartitionTargets("boot", FastbootSlotPolicy::Current,
        FastbootSlotSupport::Yes, "a", &targets));
    CHECK(targets == std::vector<std::string>{"boot_a"});
    CHECK(resolveFastbootPartitionTargets("boot", FastbootSlotPolicy::Current,
        FastbootSlotSupport::Yes, "b", &targets));
    CHECK(targets == std::vector<std::string>{"boot_b"});
    CHECK(resolveFastbootPartitionTargets("system", FastbootSlotPolicy::All,
        FastbootSlotSupport::Yes, "", &targets));
    CHECK(targets == (std::vector<std::string>{"system_a", "system_b"}));
    CHECK(resolveFastbootPartitionTargets("userdata", FastbootSlotPolicy::Current,
        FastbootSlotSupport::No, "", &targets));
    CHECK(targets == std::vector<std::string>{"userdata"});
    CHECK(resolveFastbootPartitionTargets("boot_b", FastbootSlotPolicy::Current,
        FastbootSlotSupport::Unknown, "", &targets));
    CHECK(targets == std::vector<std::string>{"boot_b"});
    CHECK(!resolveFastbootPartitionTargets("boot_b", FastbootSlotPolicy::All,
        FastbootSlotSupport::Yes, "", &targets));
    CHECK(!resolveFastbootPartitionTargets("boot", FastbootSlotPolicy::Current,
        FastbootSlotSupport::Unknown, "", &targets));
    CHECK(!resolveFastbootPartitionTargets("userdata", FastbootSlotPolicy::All,
        FastbootSlotSupport::No, "", &targets));
    CHECK(!resolveFastbootPartitionTargets("boot", FastbootSlotPolicy::Current,
        FastbootSlotSupport::Yes, "c", &targets));
    CHECK(!resolveFastbootPartitionTargets("boot", FastbootSlotPolicy::Current,
        FastbootSlotSupport::Yes, "a", nullptr));
}
void checkGetvarTranscriptReuseAndUnknown() {
    ScriptTransport transport;
    transport.replies = {std::string(fastboot_fixture::Info), std::string(fastboot_fixture::Text, sizeof(fastboot_fixture::Text) - 1),
        "TEXTdone\n", std::string(fastboot_fixture::VersionReply), std::string(fastboot_fixture::MissingReply), "OKAY"};
    FastbootOperation operation(transport);
    CHECK(operation.submit("version"));
    auto result = terminal(operation);
    CHECK(result.kind == AdbOperationKind::FastbootGetvar && !result.exitCodeKnown && !result.shellV2);
    CHECK(result.status == AdbServiceOperationStatus::Complete && result.error == AdbServiceOperationError::None);
    CHECK(output(result.stdoutBytes) == "(bootloader) product: test-device\nworking...done\n\nOKAY 0.4\n");
    CHECK(result.stderrBytes.empty());
    CHECK(operation.submit("missing"));
    result = terminal(operation);
    CHECK(result.status == AdbServiceOperationStatus::Failed && result.error == AdbServiceOperationError::RemoteFailure);
    CHECK(output(result.stderrBytes) == "FAIL Unknown variable\n" && result.stdoutBytes.empty());
    CHECK(!transport.cancelled());
    CHECK(operation.submit("empty"));
    result = terminal(operation);
    CHECK(result.status == AdbServiceOperationStatus::Complete && output(result.stdoutBytes) == "\nOKAY\n");
    const auto writes = transport.writes();
    CHECK(writes.size() == 3 && writes[0] == std::string(fastboot_fixture::VersionCommand) && writes[1] == "getvar:missing" && writes[2] == "getvar:empty");
}
void checkProtocolFailureClosesTransaction() {
    for (const auto& invalid : {std::string("INF"), std::string("WHATreply"), std::string("DATA00000001"),
        std::string("OKAY") + std::string(253, 'x'), std::string()}) {
        ScriptTransport transport;
        transport.replies = {invalid, "OKAYstale"};
        FastbootOperation operation(transport);
        CHECK(operation.submit("all"));
        const auto result = terminal(operation);
        CHECK(result.status == AdbServiceOperationStatus::Failed && result.error == AdbServiceOperationError::ProtocolFailure);
        CHECK(transport.cancelled() && !operation.submit("product"));
        CHECK(transport.writes().size() == 1);
        CHECK(output(result.stdoutBytes).find("OKAY") == std::string::npos);
    }
}
void checkShortWriteAndIoFailures() {
    for (const auto io : {AdbIoStatus::Ok, AdbIoStatus::Detached, AdbIoStatus::Timeout, AdbIoStatus::Error}) {
        ScriptTransport transport;
        transport.shortWrite = true;
        transport.writeStatus = io;
        FastbootOperation operation(transport);
        CHECK(operation.submit("product"));
        CHECK(terminal(operation).status == AdbServiceOperationStatus::Failed);
        CHECK(transport.writes().size() == 1 && transport.cancelled());
        CHECK(!operation.submit("product"));
    }
    for (const auto io : {AdbIoStatus::Detached, AdbIoStatus::Timeout, AdbIoStatus::Eof, AdbIoStatus::Error}) {
        ScriptTransport transport;
        transport.readStatus = io;
        FastbootOperation operation(transport);
        CHECK(operation.submit("product"));
        const auto result = terminal(operation);
        CHECK(result.status == AdbServiceOperationStatus::Failed && result.error == AdbServiceOperationError::StreamFailure);
        CHECK(transport.cancelled());
    }
}
void checkCancelDeadlineAndBounds() {
    {
        ScriptTransport transport;
        transport.waitUntilDeadline = true;
        FastbootOperation operation(transport);
        CHECK(!operation.submit("bad\nname") && transport.writes().empty());
        CHECK(operation.submit("product"));
        CHECK(transport.waitReading() && !operation.submit("serialno"));
        operation.cancel();
        CHECK(terminal(operation).status == AdbServiceOperationStatus::Cancelled);
        operation.join();
        CHECK(!operation.submit("product") && transport.writes().size() == 1);
    }
    {
        ScriptTransport transport;
        transport.waitUntilDeadline = true;
        FastbootOperation operation(transport, std::chrono::milliseconds(20));
        CHECK(operation.submit("product"));
        const auto result = terminal(operation);
        CHECK(result.status == AdbServiceOperationStatus::Failed && result.streamError == AdbStreamError::Timeout);
        CHECK(transport.cancelled() && !operation.submit("product"));
    }
    {
        ScriptTransport transport;
        transport.lateReply = true;
        transport.replies = {"OKAYlate"};
        FastbootOperation operation(transport, std::chrono::milliseconds(20));
        CHECK(operation.submit("product"));
        const auto result = terminal(operation);
        CHECK(result.status == AdbServiceOperationStatus::Failed && result.streamError == AdbStreamError::Timeout);
        CHECK(result.stdoutBytes.empty());
    }
    {
        ScriptTransport transport;
        transport.repeatInfo = true;
        FastbootOperation operation(transport, std::chrono::milliseconds(20));
        CHECK(operation.submit("all"));
        CHECK(terminal(operation).status == AdbServiceOperationStatus::Failed);
        CHECK(transport.cancelled()); // Repeated diagnostics cannot keep a query alive indefinitely.
    }
    {
        ScriptTransport transport;
        for (int i = 0; i < 600; ++i) { transport.replies.push_back("INFO" + std::string(252, 'x')); }
        transport.replies.push_back("OKAY");
        FastbootOperation operation(transport);
        CHECK(operation.submit("all"));
        const auto result = terminal(operation);
        CHECK(result.status == AdbServiceOperationStatus::Complete && result.outputTruncated);
        CHECK(result.stdoutBytes.size() == 65536 && transport.writes().size() == 1);
    }
}
void checkRebootCommandsAndAcknowledgement() {
    std::string command;
    CHECK(fastbootRebootCommand(FastbootRebootTarget::System, &command) && command == fastboot_fixture::RebootSystemCommand);
    CHECK(fastbootRebootCommand(FastbootRebootTarget::Bootloader, &command) && command == fastboot_fixture::RebootBootloaderCommand);
    CHECK(fastbootRebootCommand(FastbootRebootTarget::Fastbootd, &command) && command == fastboot_fixture::RebootFastbootdCommand);
    CHECK(!fastbootRebootCommand(static_cast<FastbootRebootTarget>(99), &command));
    CHECK(!fastbootRebootCommand(FastbootRebootTarget::System, nullptr));

    for (const auto target : {FastbootRebootTarget::System, FastbootRebootTarget::Bootloader,
                              FastbootRebootTarget::Fastbootd}) {
        ScriptTransport transport;
        transport.replies = {std::string(fastboot_fixture::RebootOkayReply)};
        FastbootOperation operation(transport);
        CHECK(operation.submitReboot(target));
        const auto result = terminal(operation);
        CHECK(result.kind == AdbOperationKind::FastbootReboot);
        CHECK(result.fastbootRebootTarget == target);
        CHECK(result.fastbootCommandDelivery == FastbootCommandDelivery::OkayReceived);
        CHECK(result.status == AdbServiceOperationStatus::Complete && result.error == AdbServiceOperationError::None);
        const auto rebootOutput = output(result.stdoutBytes);
        CHECK(rebootOutput.size() >= 5 && rebootOutput.compare(rebootOutput.size() - 5, 5, "OKAY\n") == 0);
        std::string expected;
        CHECK(fastbootRebootCommand(target, &expected));
        CHECK(transport.writes() == std::vector<std::string>{expected});
        CHECK(transport.cancelled() && !operation.submit("product"));
    }

    {
        ScriptTransport transport;
        transport.replies = {"FAILunsupported"};
        FastbootOperation operation(transport);
        CHECK(operation.submitReboot(FastbootRebootTarget::Fastbootd));
        const auto result = terminal(operation);
        CHECK(result.status == AdbServiceOperationStatus::Failed &&
            result.error == AdbServiceOperationError::RemoteFailure);
        CHECK(result.fastbootCommandDelivery == FastbootCommandDelivery::Sent);
        CHECK(output(result.stderrBytes) == "FAIL unsupported\n");
        CHECK(!transport.cancelled() && operation.submit("product"));
        transport.replies = {"OKAYvalue"};
        CHECK(terminal(operation).status == AdbServiceOperationStatus::Complete);
    }

    {
        ScriptTransport transport;
        transport.readStatus = AdbIoStatus::Detached;
        FastbootOperation operation(transport);
        CHECK(operation.submitReboot(FastbootRebootTarget::Bootloader));
        const auto result = terminal(operation);
        CHECK(result.status == AdbServiceOperationStatus::Failed && result.streamError == AdbStreamError::Detached);
        CHECK(result.fastbootCommandDelivery == FastbootCommandDelivery::Sent);
        CHECK(transport.writes() == std::vector<std::string>{std::string(fastboot_fixture::RebootBootloaderCommand)});
        CHECK(transport.cancelled());
    }

    {
        ScriptTransport transport;
        transport.shortWrite = true;
        FastbootOperation operation(transport);
        CHECK(operation.submitReboot(FastbootRebootTarget::System));
        const auto result = terminal(operation);
        CHECK(result.status == AdbServiceOperationStatus::Failed);
        CHECK(result.fastbootCommandDelivery == FastbootCommandDelivery::MayHaveBeenSent);
        CHECK(transport.writes() == std::vector<std::string>{std::string(fastboot_fixture::RebootSystemCommand)});
        CHECK(transport.cancelled());
    }

    {
        ScriptTransport transport;
        transport.waitUntilDeadline = true;
        FastbootOperation operation(transport);
        CHECK(operation.submitReboot(FastbootRebootTarget::System));
        CHECK(transport.waitReading());
        operation.cancel();
        const auto result = terminal(operation);
        CHECK(result.status == AdbServiceOperationStatus::Cancelled);
        CHECK(result.fastbootCommandDelivery == FastbootCommandDelivery::Sent);
        CHECK(transport.writes().size() == 1);
        operation.join();
    }
}

void checkFastbootDownloadStreamsAndKeepsItsSession() {
    {
        ScriptTransport transport;
        transport.replies = {"INFOcapacity", std::string(fastboot_fixture::MaxDownloadSizeReply),
            "INFOpreparing", "TEXTallocating\n", std::string(fastboot_fixture::DownloadDataFiveBytes), "INFOwriting",
            std::string(fastboot_fixture::DownloadOkayReply)};
        auto source = imageFile("image");
        const int sourceFd = source.get();
        FastbootOperation operation(transport);
        CHECK(operation.submitDownload(std::move(source)));
        const auto result = terminal(operation);
        CHECK(result.kind == AdbOperationKind::FastbootDownload);
        CHECK(result.status == AdbServiceOperationStatus::Complete && result.error == AdbServiceOperationError::None);
        CHECK(result.transferLengthKnown && result.transferLength == 5 && result.transferBytes == 5);
        const auto writes = transport.writes();
        CHECK(writes.size() == 3);
        CHECK(writes[0] == std::string(fastboot_fixture::MaxDownloadSizeCommand));
        CHECK(writes[1] == fastboot_fixture::DownloadCommandFiveBytes);
        CHECK(writes[2] == "image");
        CHECK(output(result.stdoutBytes).find("capacity") != std::string::npos);
        CHECK(output(result.stdoutBytes).find("writing") != std::string::npos);
        CHECK(output(result.stdoutBytes).find("OKAY\n") == std::string::npos);
        CHECK(!transport.cancelled() && fcntl(sourceFd, F_GETFD) == -1);

        transport.replies = {"OKAYnext"};
        CHECK(operation.submit("product"));
        CHECK(terminal(operation).status == AdbServiceOperationStatus::Complete);
    }

    {
        ScriptTransport transport;
        transport.replies = {std::string(fastboot_fixture::DownloadLimitTooSmallReply)};
        FastbootOperation operation(transport);
        CHECK(operation.submitDownload(imageFile("image")));
        const auto result = terminal(operation);
        CHECK(result.status == AdbServiceOperationStatus::Failed &&
            result.error == AdbServiceOperationError::InvalidArgument);
        CHECK(result.transferBytes == 0 && result.transferLength == 5);
        CHECK(transport.writes() == std::vector<std::string>{std::string(fastboot_fixture::MaxDownloadSizeCommand)});
        CHECK(!transport.cancelled());
    }

    {
        ScriptTransport transport;
        transport.replies = {std::string(fastboot_fixture::MaxDownloadSizeReply), "DATA00000004"};
        FastbootOperation operation(transport);
        CHECK(operation.submitDownload(imageFile("image")));
        const auto result = terminal(operation);
        CHECK(result.status == AdbServiceOperationStatus::Failed &&
            result.error == AdbServiceOperationError::ProtocolFailure);
        CHECK(transport.writes().size() == 2 && transport.cancelled());
    }

    {
        ScriptTransport transport;
        transport.replies = {std::string(fastboot_fixture::MaxDownloadSizeReply),
            std::string(fastboot_fixture::DownloadDataFiveBytes)};
        transport.shortWriteOnCall(2);
        FastbootOperation operation(transport);
        CHECK(operation.submitDownload(imageFile("image")));
        const auto result = terminal(operation);
        CHECK(result.status == AdbServiceOperationStatus::Failed && result.transferBytes == 4);
        CHECK(transport.writes().size() == 3 && transport.cancelled());
    }

    {
        ScriptTransport transport;
        transport.replies = {std::string(fastboot_fixture::MaxDownloadSizeReply),
            std::string(fastboot_fixture::DownloadDataFiveBytes)};
        transport.failReadCall = 2;
        FastbootOperation operation(transport);
        CHECK(operation.submitDownload(imageFile("image")));
        const auto result = terminal(operation);
        CHECK(result.status == AdbServiceOperationStatus::Failed && result.streamError == AdbStreamError::Detached);
        CHECK(result.transferBytes == 5 && transport.writes().size() == 3 && transport.cancelled());
    }

    {
        ScriptTransport transport;
        transport.replies = {std::string(fastboot_fixture::MaxDownloadSizeReply),
            std::string(fastboot_fixture::DownloadDataFiveBytes)};
        transport.waitReadCall = 2;
        FastbootOperation operation(transport);
        CHECK(operation.submitDownload(imageFile("image")));
        CHECK(transport.waitReadingCall(2));
        operation.cancel();
        const auto result = terminal(operation);
        CHECK(result.status == AdbServiceOperationStatus::Cancelled && result.transferBytes == 5);
        CHECK(transport.writes().size() == 3);
        operation.join();
    }

    {
        int pipeFds[2]{};
        CHECK(pipe(pipeFds) == 0);
        UniqueFd source(pipeFds[0]);
        UniqueFd sink(pipeFds[1]);
        CHECK(sink.get() >= 0);
        std::uint64_t length = 0;
        CHECK(!fastbootDownloadFileLength(source.get(), &length));
        ScriptTransport transport;
        FastbootOperation operation(transport);
        CHECK(!operation.submitDownload(std::move(source)));
        CHECK(transport.writes().empty());
    }
}

void checkFastbootDownloadSourceBounds() {
    std::uint64_t length = 0;
    auto empty = imageFile("");
    CHECK(!fastbootDownloadFileLength(empty.get(), &length));

    auto oversized = imageFile("x");
    const auto tooLarge = static_cast<off_t>(std::numeric_limits<std::uint32_t>::max()) + 1;
    CHECK(ftruncate(oversized.get(), tooLarge) == 0);
    CHECK(!fastbootDownloadFileLength(oversized.get(), &length));
    ScriptTransport transport;
    FastbootOperation operation(transport);
    CHECK(!operation.submitDownload(std::move(oversized)));
    CHECK(transport.writes().empty());
}

void checkFastbootRawFlashPreflightAndConfirmation() {
    {
        ScriptTransport transport;
        transport.replies = {"OKAY0x100", "OKAYyes", "OKAYa", "FAILGetVar Variable Not found",
            "OKAY0x100", "DATA00000005", "OKAY", "OKAY"};
        FastbootOperation operation(transport);
        CHECK(operation.submitFlash(imageFile("image"), "vendor_boot", FastbootSlotPolicy::Current));
        const auto plan = waitForFlashConfirmation(operation);
        CHECK(plan.transferLengthKnown && plan.transferLength == 5 && plan.transferBytes == 0);
        CHECK(output(plan.stdoutBytes).find("treating vendor_boot_a as a physical boot partition") != std::string::npos);
        CHECK(plan.stderrBytes.empty());
        CHECK(operation.confirmFlash(true));
        waitForFlashConfirmation(operation, true);
        CHECK(operation.confirmFlash(true));
        const auto result = terminal(operation);
        CHECK(result.status == AdbServiceOperationStatus::Complete && result.error == AdbServiceOperationError::None);
        CHECK(transport.writes() == (std::vector<std::string>{"getvar:max-download-size", "getvar:has-slot:vendor_boot",
            "getvar:current-slot", "getvar:is-logical:vendor_boot_a", "getvar:partition-size:vendor_boot_a",
            "download:00000005", "image", "flash:vendor_boot_a"}));
    }

    {
        ScriptTransport transport;
        transport.replies = {"OKAY0x100", "OKAYyes", "OKAYa", "FAILGetVar Variable Not found"};
        FastbootOperation operation(transport);
        CHECK(operation.submitFlash(imageFile("image"), "system", FastbootSlotPolicy::Current));
        const auto result = terminal(operation);
        CHECK(result.status == AdbServiceOperationStatus::Failed &&
            result.error == AdbServiceOperationError::InvalidArgument);
        CHECK(output(result.stderrBytes).find("unclassified partition") != std::string::npos);
        CHECK(transport.writes() == (std::vector<std::string>{"getvar:max-download-size", "getvar:has-slot:system",
            "getvar:current-slot", "getvar:is-logical:system_a"}));
        CHECK(!transport.cancelled());
    }

    {
        ScriptTransport transport;
        transport.replies = {"OKAY0x100", "OKAYyes", "OKAYa", "OKAYno", "OKAY0x100",
            "DATA00000005", "OKAY", "INFOwriting", "OKAY", "OKAYnext"};
        FastbootOperation operation(transport);
        CHECK(operation.submitFlash(imageFile("image"), "boot", FastbootSlotPolicy::Current));
        const auto plan = waitForFlashConfirmation(operation);
        CHECK(plan.kind == AdbOperationKind::FastbootFlash);
        CHECK(plan.transferLengthKnown && plan.transferLength == 5 && plan.transferBytes == 0);
        CHECK(output(plan.stdoutBytes).find("boot_a") != std::string::npos);
        CHECK(transport.writes().size() == 5);
        CHECK(operation.confirmFlash(true));
        const auto staged = waitForFlashConfirmation(operation, true);
        CHECK(staged.transferBytes == 5 && staged.transferLength == 5);
        CHECK(operation.confirmFlash(true));
        const auto result = terminal(operation);
        CHECK(result.status == AdbServiceOperationStatus::Complete && result.error == AdbServiceOperationError::None);
        CHECK(result.fastbootCommandDelivery == FastbootCommandDelivery::OkayReceived);
        CHECK(result.transferBytes == 5 && result.transferLength == 5);
        const auto writes = transport.writes();
        CHECK(writes == (std::vector<std::string>{"getvar:max-download-size", "getvar:has-slot:boot",
            "getvar:current-slot", "getvar:is-logical:boot_a", "getvar:partition-size:boot_a",
            "download:00000005", "image", "flash:boot_a"}));
        CHECK(output(result.stdoutBytes).find("[*] Flashing boot_a... OKAY") != std::string::npos);
        CHECK(!transport.cancelled());
        CHECK(operation.submit("product"));
        CHECK(terminal(operation).status == AdbServiceOperationStatus::Complete);
    }

    {
        ScriptTransport transport;
        transport.replies = {"OKAY0x100", "OKAYyes", "OKAYyes", "OKAYyes", "OKAYyes",
            "OKAY0x100", "OKAY0x100", "DATA00000005", "OKAY", "OKAY",
            "DATA00000005", "OKAY", "OKAY"};
        FastbootOperation operation(transport);
        CHECK(operation.submitFlash(imageFile("image"), "system", FastbootSlotPolicy::All));
        const auto plan = waitForFlashConfirmation(operation);
        CHECK(output(plan.stdoutBytes).find("system_a") != std::string::npos);
        CHECK(output(plan.stdoutBytes).find("system_b") != std::string::npos);
        CHECK(operation.confirmFlash(true));
        const auto stagedFirst = waitForFlashConfirmation(operation, true);
        CHECK(operation.confirmFlash(true));
        waitForFlashConfirmation(operation, true, stagedFirst.fastbootFlashCommitSequence);
        CHECK(operation.confirmFlash(true));
        const auto result = terminal(operation);
        CHECK(result.status == AdbServiceOperationStatus::Complete);
        CHECK(result.transferLength == 10 && result.transferBytes == 10);
        const auto writes = transport.writes();
        CHECK(writes == (std::vector<std::string>{"getvar:max-download-size", "getvar:has-slot:system",
            "getvar:is-logical:system_a", "getvar:is-logical:system_b", "getvar:is-userspace",
            "getvar:partition-size:system_a", "getvar:partition-size:system_b",
            "download:00000005", "image", "flash:system_a", "download:00000005", "image", "flash:system_b"}));
    }

    {
        ScriptTransport transport;
        transport.replies = {"OKAY0x100", "OKAYyes", "OKAYa", "OKAYyes", "OKAYno"};
        FastbootOperation operation(transport);
        CHECK(operation.submitFlash(imageFile("image"), "system", FastbootSlotPolicy::Current));
        const auto result = terminal(operation);
        CHECK(result.status == AdbServiceOperationStatus::Failed &&
            result.error == AdbServiceOperationError::InvalidArgument);
        CHECK(output(result.stderrBytes).find("fastbootd") != std::string::npos);
        CHECK(transport.writes() == (std::vector<std::string>{"getvar:max-download-size",
            "getvar:has-slot:system", "getvar:current-slot", "getvar:is-logical:system_a",
            "getvar:is-userspace"}));
        CHECK(!transport.cancelled());
    }

    {
        ScriptTransport transport;
        transport.replies = {"OKAY0x100", "OKAYno", "OKAYno", "OKAY0x100"};
        FastbootOperation operation(transport);
        CHECK(operation.submitFlash(imageFile("image"), "userdata", FastbootSlotPolicy::Current));
        waitForFlashConfirmation(operation);
        CHECK(operation.confirmFlash(false));
        const auto result = terminal(operation);
        CHECK(result.status == AdbServiceOperationStatus::Cancelled &&
            result.error == AdbServiceOperationError::InvalidArgument);
        const auto writes = transport.writes();
        CHECK(writes == (std::vector<std::string>{"getvar:max-download-size", "getvar:has-slot:userdata",
            "getvar:is-logical:userdata", "getvar:partition-size:userdata"}));
        CHECK(!transport.cancelled());
    }

    {
        ScriptTransport transport;
        transport.replies = {"OKAY0x100", "OKAYno", "OKAYno", "OKAY0x100",
            "DATA00000005", "OKAY"};
        FastbootOperation operation(transport);
        CHECK(operation.submitFlash(imageFile("image"), "userdata", FastbootSlotPolicy::Current));
        waitForFlashConfirmation(operation);
        CHECK(operation.confirmFlash(true));
        waitForFlashConfirmation(operation, true);
        CHECK(operation.confirmFlash(false));
        const auto result = terminal(operation);
        CHECK(result.status == AdbServiceOperationStatus::Failed &&
            result.error == AdbServiceOperationError::ProviderIo);
        const auto writes = transport.writes();
        CHECK(writes == (std::vector<std::string>{"getvar:max-download-size", "getvar:has-slot:userdata",
            "getvar:is-logical:userdata", "getvar:partition-size:userdata", "download:00000005", "image"}));
        CHECK(!transport.cancelled());
    }

    {
        ScriptTransport transport;
        FastbootOperation operation(transport);
        const std::string sparse("\x3a\xff\x26\xed", 4);
        CHECK(operation.submitFlash(imageFile(sparse), "boot", FastbootSlotPolicy::Current));
        const auto result = terminal(operation);
        CHECK(result.error == AdbServiceOperationError::InvalidArgument);
        CHECK(transport.writes().empty() && !transport.cancelled());
    }

    {
        ScriptTransport transport;
        FastbootOperation operation(transport);
        CHECK(operation.submitFlash(imageFile("image"), "super", FastbootSlotPolicy::Current));
        const auto result = terminal(operation);
        CHECK(result.error == AdbServiceOperationError::InvalidArgument);
        CHECK(transport.writes().empty() && !transport.cancelled());
    }

    {
        ScriptTransport transport;
        FastbootOperation operation(transport);
        CHECK(operation.submitFlash(imageFile("image"), "SUPER_A", FastbootSlotPolicy::Current));
        const auto result = terminal(operation);
        CHECK(result.error == AdbServiceOperationError::InvalidArgument);
        CHECK(transport.writes().empty() && !transport.cancelled());
    }
}

void checkFastbootPartitionSizePreflight() {
    for (const std::uint64_t length : {67108864ULL, 67108865ULL}) {
        ScriptTransport transport;
        transport.replies = {"OKAY0x8000000", "OKAYyes", "OKAYa", "FAILGetVar Variable Not found",
            "OKAY4000000"};
        auto source = imageFile("image");
        CHECK(ftruncate(source.get(), static_cast<off_t>(length)) == 0);
        FastbootOperation operation(transport);
        CHECK(operation.submitFlash(std::move(source), "vendor_boot", FastbootSlotPolicy::Current));
        if (length == 67108864ULL) {
            const auto plan = waitForFlashConfirmation(operation);
            CHECK(plan.transferLengthKnown && plan.transferLength == length && plan.transferBytes == 0);
            CHECK(plan.stderrBytes.empty());
            CHECK(output(plan.stdoutBytes).find("vendor_boot_a · 67108864 bytes · physical") != std::string::npos);
            CHECK(operation.confirmFlash(false));
        }
        const auto result = terminal(operation);
        CHECK(result.status == (length == 67108864ULL
            ? AdbServiceOperationStatus::Cancelled : AdbServiceOperationStatus::Failed));
        CHECK(result.error == AdbServiceOperationError::InvalidArgument);
        if (length > 67108864ULL) {
            CHECK(output(result.stderrBytes).find("image: 67108865 bytes; partition: 67108864 bytes") != std::string::npos);
        }
        CHECK(result.transferBytes == 0);
        CHECK(result.fastbootCommandDelivery == FastbootCommandDelivery::NotStarted);
        CHECK(transport.writes() == (std::vector<std::string>{"getvar:max-download-size", "getvar:has-slot:vendor_boot",
            "getvar:current-slot", "getvar:is-logical:vendor_boot_a", "getvar:partition-size:vendor_boot_a"}));
        CHECK(!transport.cancelled());
    }

    {
        ScriptTransport transport;
        transport.replies = {"OKAY0x8000000", "OKAYyes", "OKAYa", "OKAYno", "OKAY10000000000000000"};
        FastbootOperation operation(transport);
        CHECK(operation.submitFlash(imageFile("image"), "vendor_boot", FastbootSlotPolicy::Current));
        const auto result = terminal(operation);
        CHECK(result.status == AdbServiceOperationStatus::Failed &&
            result.error == AdbServiceOperationError::InvalidArgument);
        CHECK(output(result.stderrBytes).find("valid partition size") != std::string::npos);
        CHECK(result.transferBytes == 0 && !result.fastbootFlashAwaitingConfirmation);
        CHECK(transport.writes() == (std::vector<std::string>{"getvar:max-download-size", "getvar:has-slot:vendor_boot",
            "getvar:current-slot", "getvar:is-logical:vendor_boot_a", "getvar:partition-size:vendor_boot_a"}));
        CHECK(!transport.cancelled());
    }
}

void checkFastbootFlashTransferTimeouts() {
    {
        ScriptTransport transport;
        transport.replies = {"OKAY0x20000", "OKAYyes", "OKAYa", "OKAYno", "OKAY0x20000",
            "INFOpreparing", "TEXTallocating\n", "DATA00010005", "OKAY", "INFOwriting", "OKAY"};
        // Model slow phone hosts and bootloaders without sleeping in CI.
        transport.minimumReadTimeouts.resize(11);
        for (std::size_t call = 5; call <= 8; ++call) {
            transport.minimumReadTimeouts[call] = std::chrono::seconds(90);
        }
        transport.minimumReadTimeouts[9] = std::chrono::minutes(5);
        transport.minimumReadTimeouts[10] = std::chrono::minutes(5);
        transport.minimumWriteTimeouts.resize(8);
        transport.minimumWriteTimeouts[6] = std::chrono::seconds(90);
        transport.minimumWriteTimeouts[7] = std::chrono::seconds(90);
        const std::string image(65541, 'x');
        FastbootOperation operation(transport);
        CHECK(operation.submitFlash(imageFile(image), "vendor_boot", FastbootSlotPolicy::Current));
        waitForFlashConfirmation(operation);
        CHECK(operation.confirmFlash(true));
        waitForFlashConfirmation(operation, true);
        CHECK(operation.confirmFlash(true));
        const auto result = terminal(operation);
        CHECK(result.status == AdbServiceOperationStatus::Complete && result.error == AdbServiceOperationError::None);
        CHECK(result.transferBytes == image.size() && result.fastbootCommandDelivery == FastbootCommandDelivery::OkayReceived);
        CHECK(result.stderrBytes.empty());
        CHECK(output(result.stdoutBytes).find("Sent 65541/65541 bytes; waiting for download OKAY") != std::string::npos);
        CHECK(transport.writes() == (std::vector<std::string>{"getvar:max-download-size", "getvar:has-slot:vendor_boot",
            "getvar:current-slot", "getvar:is-logical:vendor_boot_a", "getvar:partition-size:vendor_boot_a",
            "download:00010005", image.substr(0, 65536), image.substr(65536), "flash:vendor_boot_a"}));
    }

    for (const int failReadCall : {5, 6, 7}) {
        ScriptTransport transport;
        transport.replies = {"OKAY0x100", "OKAYyes", "OKAYa", "OKAYno", "OKAY0x100", "DATA00000005", "OKAY", "OKAY"};
        transport.failReadCall = failReadCall;
        transport.readStatusAt = AdbIoStatus::Timeout;
        FastbootOperation operation(transport);
        CHECK(operation.submitFlash(imageFile("image"), "vendor_boot", FastbootSlotPolicy::Current));
        waitForFlashConfirmation(operation);
        CHECK(operation.confirmFlash(true));
        if (failReadCall == 7) {
            waitForFlashConfirmation(operation, true);
            CHECK(operation.confirmFlash(true));
        }
        const auto result = terminal(operation);
        CHECK(result.status == AdbServiceOperationStatus::Failed && result.streamError == AdbStreamError::Timeout);
        CHECK(result.transferBytes == (failReadCall == 5 ? 0ULL : 5ULL));
        CHECK(result.fastbootCommandDelivery == (failReadCall == 7
            ? FastbootCommandDelivery::Sent : FastbootCommandDelivery::NotStarted));
        const auto writes = transport.writes();
        CHECK(writes.size() == static_cast<std::size_t>(failReadCall + 1));
        if (failReadCall < 7) {
            const auto diagnostic = output(result.stderrBytes);
            CHECK(diagnostic.find(failReadCall == 5 ? "Waiting for DATA stopped after 0/5" :
                "Waiting for download OKAY stopped after 5/5") != std::string::npos);
            CHECK(diagnostic.find("No flash command was sent for this partition") != std::string::npos);
        } else {
            CHECK(writes.back() == "flash:vendor_boot_a");
            CHECK(output(result.stdoutBytes).find("Flashing vendor_boot_a... OKAY") == std::string::npos);
        }
        CHECK(transport.cancelled() && !operation.submitReboot(FastbootRebootTarget::System));
        CHECK(transport.writes() == writes);
    }

    {
        ScriptTransport transport;
        transport.replies = {"OKAY0x100", "OKAYyes", "OKAYa", "OKAYno", "OKAY0x100", "DATA00000005"};
        transport.failWriteCall = 6;
        transport.failedWriteLength = 2;
        FastbootOperation operation(transport);
        CHECK(operation.submitFlash(imageFile("image"), "vendor_boot", FastbootSlotPolicy::Current));
        waitForFlashConfirmation(operation);
        CHECK(operation.confirmFlash(true));
        const auto result = terminal(operation);
        CHECK(result.status == AdbServiceOperationStatus::Failed && result.streamError == AdbStreamError::Timeout);
        CHECK(result.transferBytes == 2 && result.fastbootCommandDelivery == FastbootCommandDelivery::NotStarted);
        CHECK(output(result.stderrBytes).find("Sending image data stopped after 2/5") != std::string::npos);
        CHECK(transport.writes().size() == 7 && transport.cancelled());
        CHECK(!operation.submitReboot(FastbootRebootTarget::System));
        CHECK(transport.writes().size() == 7);
    }

    {
        ScriptTransport transport;
        transport.replies = {"OKAY0x100", "OKAYyes", "OKAYa", "OKAYno", "OKAY0x100", "FAILdownload rejected"};
        FastbootOperation operation(transport);
        CHECK(operation.submitFlash(imageFile("image"), "vendor_boot", FastbootSlotPolicy::Current));
        waitForFlashConfirmation(operation);
        CHECK(operation.confirmFlash(true));
        const auto result = terminal(operation);
        CHECK(result.status == AdbServiceOperationStatus::Failed && result.error == AdbServiceOperationError::RemoteFailure);
        CHECK(result.transferBytes == 0 && result.fastbootCommandDelivery == FastbootCommandDelivery::NotStarted);
        CHECK(output(result.stderrBytes).find("FAIL download rejected") != std::string::npos);
        CHECK(transport.writes().size() == 6 && !transport.cancelled());
    }
}

void checkFastbootErasePlansAndCompletion() {
    for (const auto partition : {"cache", "metadata", "super"}) {
        ScriptTransport transport;
        transport.replies = {"OKAYno", "FAILunknown variable", "OKAY100"};
        FastbootOperation operation(transport);
        CHECK(operation.submitErase(partition, FastbootSlotPolicy::Current));
        waitForFlashConfirmation(operation);
        CHECK(operation.confirmFlash(false));
        CHECK(terminal(operation).status == AdbServiceOperationStatus::Cancelled);
        CHECK(transport.writes().size() == 3 && !transport.cancelled());
    }
    {
        ScriptTransport transport;
        transport.replies = {"OKAYno", "OKAY100", "OKAY", "OKAYnext"};
        transport.minimumReadTimeouts.resize(4);
        transport.minimumReadTimeouts[2] = std::chrono::minutes(20);
        transport.maximumReadTimeouts.resize(4);
        transport.maximumReadTimeouts[3] = std::chrono::seconds(15);
        FastbootOperation operation(transport);
        FastbootTransferTimeouts custom{std::chrono::minutes(2), std::chrono::minutes(30), std::chrono::hours(4)};
        CHECK(operation.submitErase("boot_a", FastbootSlotPolicy::Current, custom));
        custom = {};
        const auto plan = waitForFlashConfirmation(operation);
        CHECK(output(plan.stdoutBytes).find("Timeouts: erase 1800s, total 14400s") != std::string::npos);
        CHECK(operation.confirmFlash(true));
        CHECK(terminal(operation).status == AdbServiceOperationStatus::Complete);
        CHECK(operation.submit("product"));
        CHECK(terminal(operation).status == AdbServiceOperationStatus::Complete);
    }
    {
        ScriptTransport transport;
        transport.replies = {"OKAYno", "FAILGetVar Variable Not found", "OKAY400000000",
            "INFOerasing", "TEXTstill erasing\n", "OKAY", "OKAYnext"};
        transport.minimumReadTimeouts.resize(7);
        for (int call = 3; call <= 5; ++call) {
            transport.minimumReadTimeouts[call] = std::chrono::minutes(10);
        }
        FastbootOperation operation(transport);
        CHECK(!operation.confirmFlash(true));
        CHECK(operation.submitErase("userdata", FastbootSlotPolicy::Current));
        const auto plan = waitForFlashConfirmation(operation);
        CHECK(plan.kind == AdbOperationKind::FastbootErase);
        CHECK(!plan.transferLengthKnown && plan.transferBytes == 0);
        CHECK(output(plan.stdoutBytes).find("17179869184 bytes") != std::string::npos);
        CHECK(output(plan.stdoutBytes).find("does not format") != std::string::npos);
        CHECK(!plan.fastbootFlashCommitReady && plan.fastbootFlashCommitSequence == 0);
        CHECK(transport.writes() == (std::vector<std::string>{"getvar:has-slot:userdata",
            "getvar:is-logical:userdata", "getvar:partition-size:userdata"}));
        CHECK(!operation.submitErase("cache", FastbootSlotPolicy::Current));
        CHECK(operation.confirmFlash(true));
        CHECK(!operation.confirmFlash(true));
        const auto result = terminal(operation);
        CHECK(result.status == AdbServiceOperationStatus::Complete);
        CHECK(result.fastbootCommandDelivery == FastbootCommandDelivery::OkayReceived);
        CHECK(output(result.stdoutBytes).find("[*] Erasing userdata... OKAY") != std::string::npos);
        CHECK(transport.writes().back() == "erase:userdata" && !transport.cancelled());
        CHECK(operation.submit("product"));
        CHECK(terminal(operation).status == AdbServiceOperationStatus::Complete);
    }
    {
        ScriptTransport transport;
        transport.replies = {"OKAYyes", "OKAYb", "OKAYno", "OKAY100", "OKAY"};
        FastbootOperation operation(transport);
        CHECK(operation.submitErase("boot", FastbootSlotPolicy::Current));
        waitForFlashConfirmation(operation);
        CHECK(operation.confirmFlash(true));
        CHECK(terminal(operation).status == AdbServiceOperationStatus::Complete);
        CHECK(transport.writes() == (std::vector<std::string>{"getvar:has-slot:boot", "getvar:current-slot",
            "getvar:is-logical:boot_b", "getvar:partition-size:boot_b", "erase:boot_b"}));
    }
    {
        ScriptTransport transport;
        transport.replies = {"OKAYno", "OKAY100", "OKAY"};
        FastbootOperation operation(transport);
        CHECK(operation.submitErase("boot_a", FastbootSlotPolicy::Current));
        waitForFlashConfirmation(operation);
        CHECK(operation.confirmFlash(true));
        CHECK(terminal(operation).status == AdbServiceOperationStatus::Complete);
        CHECK(transport.writes() == (std::vector<std::string>{"getvar:is-logical:boot_a",
            "getvar:partition-size:boot_a", "erase:boot_a"}));
    }
    for (const bool secondFails : {false, true}) {
        ScriptTransport transport;
        transport.replies = {"OKAYyes", "OKAYno", "OKAYno", "OKAY100", "OKAY100", "OKAY",
            secondFails ? "FAILwrite protected" : "OKAY"};
        FastbootOperation operation(transport);
        CHECK(operation.submitErase("boot", FastbootSlotPolicy::All));
        const auto plan = waitForFlashConfirmation(operation);
        CHECK(output(plan.stdoutBytes).find("boot_a") != std::string::npos);
        CHECK(output(plan.stdoutBytes).find("boot_b") != std::string::npos);
        CHECK(transport.writes().size() == 5);
        CHECK(operation.confirmFlash(true));
        const auto result = terminal(operation);
        CHECK(result.status == (secondFails ? AdbServiceOperationStatus::Failed : AdbServiceOperationStatus::Complete));
        CHECK(transport.writes() == (std::vector<std::string>{"getvar:has-slot:boot", "getvar:is-logical:boot_a",
            "getvar:is-logical:boot_b", "getvar:partition-size:boot_a", "getvar:partition-size:boot_b",
            "erase:boot_a", "erase:boot_b"}));
        CHECK(output(result.stdoutBytes).find("Erasing boot_a... OKAY") != std::string::npos);
        CHECK((output(result.stdoutBytes).find("Erasing boot_b... OKAY") != std::string::npos) == !secondFails);
        if (secondFails) { CHECK(result.error == AdbServiceOperationError::RemoteFailure); }
        CHECK(!transport.cancelled());
    }
    for (const bool userspace : {false, true}) {
        ScriptTransport transport;
        transport.replies = {"OKAYyes", userspace ? "OKAYyes" : "OKAYno", "OKAY100", "OKAY"};
        FastbootOperation operation(transport);
        CHECK(operation.submitErase("system_a", FastbootSlotPolicy::Current));
        if (userspace) {
            waitForFlashConfirmation(operation);
            CHECK(operation.confirmFlash(true));
            CHECK(terminal(operation).status == AdbServiceOperationStatus::Complete);
            CHECK(transport.writes().back() == "erase:system_a");
        } else {
            const auto result = terminal(operation);
            CHECK(result.status == AdbServiceOperationStatus::Failed);
            CHECK(output(result.stderrBytes).find("fastbootd") != std::string::npos);
            CHECK(transport.writes().size() == 2 && !transport.cancelled());
        }
    }
    {
        ScriptTransport transport;
        transport.replies = {"FAILunknown variable"};
        FastbootOperation operation(transport);
        CHECK(operation.submitErase("system_a", FastbootSlotPolicy::Current));
        const auto result = terminal(operation);
        CHECK(result.error == AdbServiceOperationError::InvalidArgument);
        CHECK(output(result.stderrBytes).find("unclassified") != std::string::npos);
        CHECK(transport.writes().size() == 1 && !transport.cancelled());
    }
    for (const auto size : {"OKAY0", "OKAY10000000000000000", "OKAYinvalid"}) {
        ScriptTransport transport;
        transport.replies = {"OKAYno", size};
        FastbootOperation operation(transport);
        CHECK(operation.submitErase("boot_a", FastbootSlotPolicy::Current));
        const auto result = terminal(operation);
        CHECK(result.error == AdbServiceOperationError::InvalidArgument);
        CHECK(transport.writes().size() == 2 && !transport.cancelled());
    }
}

void checkFastbootEraseCancellationAndLostResponses() {
    {
        ScriptTransport transport;
        transport.replies = {"OKAYyes", "OKAYa"};
        FastbootOperation operation(transport);
        CHECK(operation.submitErase(std::string(57, 'x'), FastbootSlotPolicy::Current));
        CHECK(terminal(operation).error == AdbServiceOperationError::InvalidArgument);
        CHECK(transport.writes().size() == 2);
    }
    {
        ScriptTransport transport;
        FastbootOperation operation(transport);
        CHECK(!operation.submitErase("bad/name", FastbootSlotPolicy::Current));
        CHECK(!operation.submitErase("boot", static_cast<FastbootSlotPolicy>(99)));
        CHECK(operation.submitErase("boot_a", FastbootSlotPolicy::All));
        CHECK(terminal(operation).error == AdbServiceOperationError::InvalidArgument);
        CHECK(transport.writes().empty());
    }
    {
        ScriptTransport transport;
        transport.replies = {"OKAYno", "OKAY100", "OKAYnext"};
        FastbootOperation operation(transport);
        CHECK(operation.submitErase("boot_a", FastbootSlotPolicy::Current));
        waitForFlashConfirmation(operation);
        CHECK(operation.confirmFlash(false));
        const auto result = terminal(operation);
        CHECK(result.status == AdbServiceOperationStatus::Cancelled);
        CHECK(result.fastbootCommandDelivery == FastbootCommandDelivery::NotStarted);
        CHECK(transport.writes().size() == 2 && !transport.cancelled());
        CHECK(operation.submit("product"));
        CHECK(terminal(operation).status == AdbServiceOperationStatus::Complete);
    }
    {
        ScriptTransport transport;
        transport.replies = {"OKAYno", "OKAY100"};
        FastbootOperation operation(transport);
        CHECK(operation.submitErase("boot_a", FastbootSlotPolicy::Current));
        waitForFlashConfirmation(operation);
        operation.cancel();
        operation.join();
        CHECK(operation.snapshot().status == AdbServiceOperationStatus::Cancelled);
        CHECK(transport.writes().size() == 2);
    }
    for (const auto response : {"FAILlocked", "DATA00000001", "broken"}) {
        ScriptTransport transport;
        transport.replies = {"OKAYyes", "OKAYno", "OKAYno", "OKAY100", "OKAY100", response};
        FastbootOperation operation(transport);
        CHECK(operation.submitErase("boot", FastbootSlotPolicy::All));
        waitForFlashConfirmation(operation);
        CHECK(operation.confirmFlash(true));
        const auto result = terminal(operation);
        CHECK(result.status == AdbServiceOperationStatus::Failed);
        CHECK(transport.writes().size() == 6 && transport.writes().back() == "erase:boot_a");
        CHECK(output(result.stdoutBytes).find("Erasing boot_a... OKAY") == std::string::npos);
        CHECK(transport.cancelled() == (std::string_view(response) != "FAILlocked"));
    }
    for (const auto status : {AdbIoStatus::Timeout, AdbIoStatus::Detached}) {
        ScriptTransport transport;
        transport.replies = {"OKAYyes", "OKAYno", "OKAYno", "OKAY100", "OKAY100"};
        transport.failReadCall = 5;
        transport.readStatusAt = status;
        FastbootOperation operation(transport);
        CHECK(operation.submitErase("boot", FastbootSlotPolicy::All));
        waitForFlashConfirmation(operation);
        CHECK(operation.confirmFlash(true));
        const auto result = terminal(operation);
        CHECK(result.status == AdbServiceOperationStatus::Failed);
        CHECK(result.fastbootCommandDelivery == FastbootCommandDelivery::Sent);
        CHECK(result.streamError == (status == AdbIoStatus::Timeout ? AdbStreamError::Timeout : AdbStreamError::Detached));
        CHECK(transport.writes().size() == 6 && transport.writes().back() == "erase:boot_a");
        CHECK(transport.cancelled() && !operation.submitErase("boot", FastbootSlotPolicy::All));
    }
    {
        ScriptTransport transport;
        transport.replies = {"OKAYno", "OKAY100"};
        transport.failWriteCall = 2;
        transport.failedWriteLength = 4;
        FastbootOperation operation(transport);
        CHECK(operation.submitErase("boot_a", FastbootSlotPolicy::Current));
        waitForFlashConfirmation(operation);
        CHECK(operation.confirmFlash(true));
        const auto result = terminal(operation);
        CHECK(result.fastbootCommandDelivery == FastbootCommandDelivery::MayHaveBeenSent);
        CHECK(result.status == AdbServiceOperationStatus::Failed && transport.cancelled());
    }
    {
        ScriptTransport transport;
        transport.replies = {"OKAYno", "OKAY100"};
        transport.waitReadCall = 2;
        FastbootOperation operation(transport);
        CHECK(operation.submitErase("boot_a", FastbootSlotPolicy::Current));
        waitForFlashConfirmation(operation);
        CHECK(operation.confirmFlash(true));
        CHECK(transport.waitReadingCall(2));
        operation.cancel();
        operation.join();
        CHECK(operation.snapshot().status == AdbServiceOperationStatus::Cancelled);
        CHECK(operation.snapshot().fastbootCommandDelivery == FastbootCommandDelivery::Sent);
        CHECK(transport.writes().size() == 3);
    }
    {
        ScriptTransport transport;
        transport.replies = {"OKAYno", "OKAY100"};
        FastbootOperation operation(transport);
        CHECK(operation.submitErase("boot_a", FastbootSlotPolicy::Current,
            {std::chrono::seconds(1), std::chrono::seconds(10), std::chrono::seconds(10)}));
        waitForFlashConfirmation(operation);
        CHECK(operation.confirmFlash(true));
        const auto result = terminal(operation);
        CHECK(result.error == AdbServiceOperationError::InvalidArgument && transport.writes().size() == 2);
        CHECK(result.fastbootCommandDelivery == FastbootCommandDelivery::NotStarted);
    }
}

void checkFastbootConfigurableTimeouts() {
    using namespace std::chrono;
    CHECK(FastbootTransferTimeouts{}.valid());
    for (const auto invalid : {
        FastbootTransferTimeouts{milliseconds(0), minutes(15), hours(2)},
        FastbootTransferTimeouts{seconds(-1), minutes(15), hours(2)},
        FastbootTransferTimeouts{hours(1) + seconds(1), minutes(15), hours(2)},
        FastbootTransferTimeouts{minutes(2), milliseconds(0), hours(2)},
        FastbootTransferTimeouts{minutes(2), hours(2) + seconds(1), hours(3)},
        FastbootTransferTimeouts{minutes(2), minutes(15), minutes(10)},
        FastbootTransferTimeouts{hours(1), minutes(15), minutes(30)},
        FastbootTransferTimeouts{minutes(2), minutes(15), hours(24) + seconds(1)}}) {
        CHECK(!invalid.valid());
        ScriptTransport transport;
        FastbootOperation operation(transport);
        CHECK(!operation.submitDownload(imageFile("image"), invalid));
        CHECK(!operation.submitFlash(imageFile("image"), "boot", FastbootSlotPolicy::Current, invalid));
        CHECK(!operation.submitErase("boot", FastbootSlotPolicy::Current, invalid));
        CHECK(transport.writes().empty());
    }

    {
        ScriptTransport transport;
        transport.replies = {"OKAY0x100", "OKAYyes", "OKAYa", "OKAYno", "OKAY0x100",
            "DATA00000005", "OKAY", "OKAY", "OKAY0x100", "DATA00000005", "OKAY"};
        transport.minimumReadTimeouts.resize(11);
        transport.minimumReadTimeouts[5] = minutes(4);
        transport.minimumReadTimeouts[6] = minutes(4);
        transport.minimumReadTimeouts[7] = minutes(20);
        transport.minimumReadTimeouts[9] = seconds(90);
        transport.minimumReadTimeouts[10] = seconds(90);
        transport.maximumReadTimeouts.resize(11);
        transport.maximumReadTimeouts[9] = seconds(150);
        transport.maximumReadTimeouts[10] = seconds(150);
        transport.minimumWriteTimeouts.resize(7);
        transport.minimumWriteTimeouts[6] = minutes(4);
        FastbootOperation operation(transport);
        FastbootTransferTimeouts custom{minutes(5), minutes(30), hours(4)};
        CHECK(operation.submitFlash(imageFile("image"), "boot", FastbootSlotPolicy::Current, custom));
        custom = {}; // Changes to the caller's config cannot shorten a submitted operation.
        const auto plan = waitForFlashConfirmation(operation);
        CHECK(output(plan.stdoutBytes).find("Timeouts: data 300s, flash 1800s, total 14400s") != std::string::npos);
        CHECK(operation.confirmFlash(true));
        waitForFlashConfirmation(operation, true);
        CHECK(operation.confirmFlash(true));
        CHECK(terminal(operation).status == AdbServiceOperationStatus::Complete);
        CHECK(operation.submitDownload(imageFile("image")));
        CHECK(terminal(operation).status == AdbServiceOperationStatus::Complete);
    }

    {
        ScriptTransport transport;
        transport.replies = {"OKAY0x100", "OKAYyes", "OKAYa", "OKAYno", "OKAY0x100", "DATA00000005", "OKAY"};
        FastbootOperation operation(transport);
        CHECK(operation.submitFlash(imageFile("image"), "boot", FastbootSlotPolicy::Current,
            {seconds(1), seconds(10), seconds(10)}));
        waitForFlashConfirmation(operation);
        CHECK(operation.confirmFlash(true));
        waitForFlashConfirmation(operation, true);
        CHECK(operation.confirmFlash(true));
        const auto result = terminal(operation);
        CHECK(result.status == AdbServiceOperationStatus::Failed && result.error == AdbServiceOperationError::InvalidArgument);
        CHECK(result.fastbootCommandDelivery == FastbootCommandDelivery::NotStarted);
        CHECK(output(result.stderrBytes).find("Not enough total timeout remains") != std::string::npos);
        CHECK(transport.writes().size() == 7 && transport.writes().back() == "image");
        CHECK(!transport.cancelled());
    }
}
}

int main() {
    checkParser();
    checkGetvarTranscriptReuseAndUnknown();
    checkProtocolFailureClosesTransaction();
    checkShortWriteAndIoFailures();
    checkCancelDeadlineAndBounds();
    checkRebootCommandsAndAcknowledgement();
    checkFastbootDownloadStreamsAndKeepsItsSession();
    checkFastbootDownloadSourceBounds();
    checkFastbootRawFlashPreflightAndConfirmation();
    checkFastbootPartitionSizePreflight();
    checkFastbootFlashTransferTimeouts();
    checkFastbootErasePlansAndCompletion();
    checkFastbootEraseCancellationAndLostResponses();
    checkFastbootConfigurableTimeouts();
    std::cout << "Fastboot protocol, getvar, reboot, download, raw flash and erase tests passed\n";
}
