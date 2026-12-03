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

#include "protocol/adb_stream.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <vector>

namespace {

#define CHECK(condition) do { if (!(condition)) { \
    std::cerr << "Check failed at " << __LINE__ << ": " #condition "\n"; std::abort(); \
} } while (false)

using librebug::AdbByteTransport;
using librebug::AdbCommand;
using librebug::AdbIoStatus;
using librebug::AdbPacket;
using librebug::AdbStreamError;

class FakeTransport final : public AdbByteTransport {
public:
    std::vector<std::uint8_t> input;
    std::vector<std::uint8_t> output;
    std::vector<std::size_t> readChunks;
    std::vector<std::size_t> writeChunks;
    std::vector<std::size_t> writeRequests;
    int deadlineUpdates = 0;
    AdbIoStatus readFailure = AdbIoStatus::Ok;
    AdbIoStatus writeFailure = AdbIoStatus::Ok;
    std::size_t readFailureAfter = static_cast<std::size_t>(-1);
    std::size_t writeFailureAfter = static_cast<std::size_t>(-1);

    std::size_t bytesRead() const noexcept { return readOffset; }

    void setDeadline(std::chrono::steady_clock::time_point) noexcept override {
        ++deadlineUpdates;
    }

    AdbIoStatus read(std::uint8_t* destination, std::size_t requested,
                     std::size_t* actualLength) noexcept override {
        if (actualLength == nullptr || destination == nullptr || requested == 0) {
            return AdbIoStatus::Error;
        }
        if (readOffset >= input.size()) {
            *actualLength = 0;
            return AdbIoStatus::Eof;
        }
        const auto chunk = readChunks.empty() ? requested
            : readChunks[std::min(readCalls, readChunks.size() - 1)];
        const auto count = std::min({requested, chunk, input.size() - readOffset});
        std::memcpy(destination, input.data() + readOffset, count);
        readOffset += count;
        ++readCalls;
        *actualLength = count;
        if (readOffset >= readFailureAfter) {
            return readFailure;
        }
        return AdbIoStatus::Ok;
    }

    AdbIoStatus write(const std::uint8_t* source, std::size_t requested,
                      std::size_t* actualLength) noexcept override {
        if (actualLength == nullptr || source == nullptr || requested == 0) {
            return AdbIoStatus::Error;
        }
        writeRequests.push_back(requested);
        const auto chunk = writeChunks.empty() ? requested
            : writeChunks[std::min(writeCalls, writeChunks.size() - 1)];
        const auto count = std::min(requested, chunk);
        output.insert(output.end(), source, source + count);
        writeOffset += count;
        ++writeCalls;
        *actualLength = count;
        if (writeOffset >= writeFailureAfter) {
            return writeFailure;
        }
        return AdbIoStatus::Ok;
    }

private:
    std::size_t readOffset = 0;
    std::size_t writeOffset = 0;
    std::size_t readCalls = 0;
    std::size_t writeCalls = 0;
};

AdbPacket samplePacket() {
    AdbPacket packet;
    packet.header.command = AdbCommand::Connect;
    packet.header.arg0 = 0x01000001;
    packet.header.arg1 = librebug::kAdbMaxPayload;
    packet.payload = {'h', 'o', 's', 't', ':', ':', 'L', 'i', 'b', 'r', 'e', 'B', 'u', 'g', 0};
    packet.header.dataLength = static_cast<std::uint32_t>(packet.payload.size());
    return packet;
}

void testPartialReadAndWrite() {
    const auto expected = samplePacket();
    std::vector<std::uint8_t> encoded;
    CHECK(librebug::encodeAdbPacket(expected, true, &encoded) == librebug::AdbPacketError::None);

    FakeTransport reader;
    reader.input = encoded;
    reader.readChunks = {1, 2, 3, 5, 8, 13};
    AdbPacket actual;
    CHECK(librebug::readAdbPacket(reader, true, librebug::kAdbMaxPayload, &actual) ==
          AdbStreamError::None);
    CHECK(actual.header.command == expected.header.command);
    CHECK(actual.header.arg0 == expected.header.arg0 && actual.payload == expected.payload);

    FakeTransport writer;
    writer.writeChunks = {1, 4, 2, 7, 11};
    CHECK(librebug::writeAdbPacket(writer, expected, true) == AdbStreamError::None);
    CHECK(writer.output == encoded);
}

void testTruncationAndTransportErrors() {
    std::vector<std::uint8_t> encoded;
    const auto packet = samplePacket();
    CHECK(librebug::encodeAdbPacket(packet, true, &encoded) == librebug::AdbPacketError::None);

    FakeTransport truncatedHeader;
    truncatedHeader.input.assign(encoded.begin(), encoded.begin() + 7);
    AdbPacket output;
    CHECK(librebug::readAdbPacket(truncatedHeader, true, librebug::kAdbMaxPayload, &output) ==
          AdbStreamError::TruncatedHeader);

    FakeTransport truncatedPayload;
    truncatedPayload.input.assign(encoded.begin(), encoded.end() - 1);
    CHECK(librebug::readAdbPacket(truncatedPayload, true, librebug::kAdbMaxPayload, &output) ==
          AdbStreamError::TruncatedPayload);

    FakeTransport empty;
    CHECK(librebug::readAdbPacket(empty, true, librebug::kAdbMaxPayload, &output) ==
          AdbStreamError::EndOfStream);

    FakeTransport timeout;
    timeout.input = encoded;
    timeout.readChunks = {3};
    timeout.readFailure = AdbIoStatus::Timeout;
    timeout.readFailureAfter = 3;
    CHECK(librebug::readAdbPacket(timeout, true, librebug::kAdbMaxPayload, &output) ==
          AdbStreamError::Timeout);

    FakeTransport writeTimeout;
    writeTimeout.writeChunks = {4};
    writeTimeout.writeFailure = AdbIoStatus::Timeout;
    writeTimeout.writeFailureAfter = 4;
    CHECK(librebug::writeAdbPacket(writeTimeout, packet, true) == AdbStreamError::Timeout);

    FakeTransport cancelledRead;
    cancelledRead.input = encoded;
    cancelledRead.readChunks = {2};
    cancelledRead.readFailure = AdbIoStatus::Cancelled;
    cancelledRead.readFailureAfter = 2;
    CHECK(librebug::readAdbPacket(cancelledRead, true, librebug::kAdbMaxPayload, &output) ==
          AdbStreamError::Cancelled);

    FakeTransport cancelledWrite;
    cancelledWrite.writeChunks = {2};
    cancelledWrite.writeFailure = AdbIoStatus::Cancelled;
    cancelledWrite.writeFailureAfter = 2;
    CHECK(librebug::writeAdbPacket(cancelledWrite, packet, true) == AdbStreamError::Cancelled);
}

void testPacketValidationAndBounds() {
    const auto packet = samplePacket();
    std::vector<std::uint8_t> encoded;
    CHECK(librebug::encodeAdbPacket(packet, true, &encoded) == librebug::AdbPacketError::None);
    encoded[20] ^= 1;
    FakeTransport invalid;
    invalid.input = encoded;
    AdbPacket output;
    CHECK(librebug::readAdbPacket(invalid, true, librebug::kAdbMaxPayload, &output) ==
          AdbStreamError::InvalidPacketMagic);

    std::vector<std::uint8_t> validEncoded;
    CHECK(librebug::encodeAdbPacket(packet, true, &validEncoded) == librebug::AdbPacketError::None);
    FakeTransport bounded;
    bounded.input = validEncoded;
    CHECK(librebug::readAdbPacket(bounded, true, 4, &output) == AdbStreamError::PayloadTooLarge);
    CHECK(librebug::readAdbPacket(bounded, true, 0, &output) == AdbStreamError::InvalidArgument);

    auto badChecksum = validEncoded;
    badChecksum.back() ^= 1;
    FakeTransport checksumReader;
    checksumReader.input = badChecksum;
    CHECK(librebug::readAdbPacket(checksumReader, true, librebug::kAdbMaxPayload, &output) ==
          AdbStreamError::InvalidPacketChecksum);

    std::vector<std::uint8_t> zeroChecksumFrame;
    CHECK(librebug::encodeAdbPacket(packet, false, &zeroChecksumFrame) ==
          librebug::AdbPacketError::None);
    FakeTransport zeroChecksumStrict;
    zeroChecksumStrict.input = zeroChecksumFrame;
    CHECK(librebug::readAdbPacket(zeroChecksumStrict, true, librebug::kAdbMaxPayload, &output) ==
          AdbStreamError::InvalidPacketChecksum);
    FakeTransport zeroChecksumNegotiating;
    zeroChecksumNegotiating.input = zeroChecksumFrame;
    CHECK(librebug::readAdbPacket(zeroChecksumNegotiating, true, librebug::kAdbMaxPayload,
          &output, std::chrono::seconds(30), true) == AdbStreamError::None);

    AdbPacket emptyPacket;
    emptyPacket.header.command = AdbCommand::Okay;
    emptyPacket.header.arg0 = 1;
    emptyPacket.header.arg1 = 2;
    std::vector<std::uint8_t> emptyEncoded;
    CHECK(librebug::encodeAdbPacket(emptyPacket, true, &emptyEncoded) ==
          librebug::AdbPacketError::None);
    FakeTransport emptyPayloadReader;
    emptyPayloadReader.input = emptyEncoded;
    CHECK(librebug::readAdbPacket(emptyPayloadReader, true, librebug::kAdbMaxPayload, &output) ==
          AdbStreamError::None);
    CHECK(output.header.command == AdbCommand::Okay && output.payload.empty());
}

void testFailureWithCompleteTransfer() {
    const auto packet = samplePacket();
    std::vector<std::uint8_t> encoded;
    CHECK(librebug::encodeAdbPacket(packet, true, &encoded) == librebug::AdbPacketError::None);

    struct Failure {
        AdbIoStatus status;
        AdbStreamError expected;
    };
    const Failure failures[] = {
        {AdbIoStatus::Detached, AdbStreamError::Detached},
        {AdbIoStatus::Timeout, AdbStreamError::Timeout},
        {AdbIoStatus::Cancelled, AdbStreamError::Cancelled},
        {AdbIoStatus::Error, AdbStreamError::TransportError},
        {AdbIoStatus::Eof, AdbStreamError::EndOfStream},
    };
    for (const auto& failure : failures) {
        for (const auto boundary : {librebug::kAdbHeaderSize, encoded.size()}) {
            FakeTransport reader;
            reader.input = encoded;
            reader.readFailure = failure.status;
            reader.readFailureAfter = boundary;
            AdbPacket output = packet;
            const auto expected = failure.status != AdbIoStatus::Eof ? failure.expected
                : (boundary == librebug::kAdbHeaderSize ? AdbStreamError::TruncatedHeader
                                                        : AdbStreamError::TruncatedPayload);
            CHECK(librebug::readAdbPacket(reader, true, librebug::kAdbMaxPayload, &output) == expected);
            CHECK(reader.bytesRead() == boundary);
            CHECK(output.payload.empty());
        }

        FakeTransport writer;
        writer.writeFailure = failure.status;
        writer.writeFailureAfter = encoded.size();
        CHECK(librebug::writeAdbPacket(writer, packet, true) == failure.expected);
        CHECK(writer.output == encoded);
    }
}

void testMissingPayloadAndZeroProgress() {
    const auto packet = samplePacket();
    std::vector<std::uint8_t> encoded;
    CHECK(librebug::encodeAdbPacket(packet, true, &encoded) == librebug::AdbPacketError::None);
    FakeTransport missingPayload;
    missingPayload.input.assign(encoded.begin(), encoded.begin() + librebug::kAdbHeaderSize);
    AdbPacket output;
    CHECK(librebug::readAdbPacket(missingPayload, true, librebug::kAdbMaxPayload, &output) ==
          AdbStreamError::TruncatedPayload);

    FakeTransport stalledReader;
    stalledReader.input = encoded;
    stalledReader.readChunks = {0};
    CHECK(librebug::readAdbPacket(stalledReader, true, librebug::kAdbMaxPayload, &output) ==
          AdbStreamError::TransportError);
    CHECK(stalledReader.bytesRead() == 0);

    FakeTransport stalledWriter;
    stalledWriter.writeChunks = {0};
    CHECK(librebug::writeAdbPacket(stalledWriter, packet, true) == AdbStreamError::TransportError);
    CHECK(stalledWriter.output.empty());
}

void testHeaderPayloadBoundariesAndSharedDeadline() {
    const auto packet = samplePacket();
    FakeTransport writer;
    CHECK(librebug::writeAdbPacket(writer, packet, true) == AdbStreamError::None);
    CHECK((writer.writeRequests == std::vector<std::size_t>{
        librebug::kAdbHeaderSize, packet.payload.size()}));
    CHECK(writer.deadlineUpdates == 1);

    FakeTransport failedHeader;
    failedHeader.writeFailure = AdbIoStatus::Timeout;
    failedHeader.writeFailureAfter = librebug::kAdbHeaderSize;
    CHECK(librebug::writeAdbPacket(failedHeader, packet, true) == AdbStreamError::Timeout);
    CHECK((failedHeader.writeRequests == std::vector<std::size_t>{librebug::kAdbHeaderSize}));
    CHECK(failedHeader.output.size() == librebug::kAdbHeaderSize);

    auto empty = packet;
    empty.payload.clear();
    empty.header.dataLength = 0;
    FakeTransport emptyWriter;
    CHECK(librebug::writeAdbPacket(emptyWriter, empty, true) == AdbStreamError::None);
    CHECK((emptyWriter.writeRequests == std::vector<std::size_t>{librebug::kAdbHeaderSize}));

    FakeTransport reader;
    reader.input = writer.output;
    reader.readChunks = {1};
    librebug::AdbPacket decoded;
    CHECK(librebug::readAdbPacket(reader, true, librebug::kAdbMaxPayload, &decoded) ==
          AdbStreamError::None);
    CHECK(decoded.payload == packet.payload && reader.deadlineUpdates == 1);
}

void testIdleHeaderFraming() {
    FakeTransport empty;
    AdbPacket packet;
    CHECK(librebug::readAdbPacket(empty, false, librebug::kAdbMaxPayload, &packet,
                                  std::chrono::seconds(1), false, true) == AdbStreamError::EndOfStream);
    FakeTransport truncated;
    truncated.input = {0x4f, 0x4b, 0x41};
    CHECK(librebug::readAdbPacket(truncated, false, librebug::kAdbMaxPayload, &packet,
                                  std::chrono::seconds(1), false, true) == AdbStreamError::TruncatedHeader);
    CHECK(truncated.deadlineUpdates == 2);
    FakeTransport complete;
    AdbPacket source;
    source.header.command = AdbCommand::Okay;
    source.header.arg0 = 90;
    source.header.arg1 = 1;
    CHECK(librebug::encodeAdbPacket(source, false, &complete.input) == librebug::AdbPacketError::None);
    complete.readChunks = {7};
    CHECK(librebug::readAdbPacket(complete, false, librebug::kAdbMaxPayload, &packet,
                                  std::chrono::seconds(1), false, true) == AdbStreamError::None);
    CHECK(packet.header.arg0 == 90 && packet.header.arg1 == 1 && complete.deadlineUpdates == 2);
}

}

int main() {
    testIdleHeaderFraming();
    testPartialReadAndWrite();
    testTruncationAndTransportErrors();
    testPacketValidationAndBounds();
    testFailureWithCompleteTransfer();
    testMissingPayloadAndZeroProgress();
    testHeaderPayloadBoundariesAndSharedDeadline();
    std::cout << "ADB stream passed: partial I/O, terminal errors, truncation, no progress and bounds\n";
}
