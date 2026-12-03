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

#include "protocol/adb_shell.hpp"
#include "protocol/adb_channels.hpp"
#include "fixtures/adb_shell_known_answer.hpp"

#include <cstdlib>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

namespace {

#define CHECK(condition) do { if (!(condition)) { \
    std::cerr << "Check failed at " << __LINE__ << ": " #condition "\n"; std::abort(); \
} } while (false)

using librebug::AdbShellDecoderError;
using librebug::AdbShellEvent;
using librebug::AdbShellEventType;
using librebug::AdbShellServiceError;
using librebug::AdbShellV2Decoder;

struct CapturedEvent {
    AdbShellEventType type;
    std::vector<std::uint8_t> data;
    std::uint8_t exitCode;
};

struct Capture {
    std::vector<CapturedEvent> events;
    bool accept = true;
};

bool captureEvent(void* context, const AdbShellEvent& event) noexcept {
    auto* capture = static_cast<Capture*>(context);
    if (capture == nullptr || !capture->accept) { return false; }
    try {
        CapturedEvent stored{event.type, {}, event.exitCode};
        if (event.size != 0) { stored.data.assign(event.data, event.data + event.size); }
        capture->events.push_back(std::move(stored));
        return true;
    } catch (...) {
        return false;
    }
}

void appendFrame(std::vector<std::uint8_t>* output, std::uint8_t id,
                 const std::vector<std::uint8_t>& payload) {
    const auto size = static_cast<std::uint32_t>(payload.size());
    output->push_back(id);
    output->push_back(static_cast<std::uint8_t>(size));
    output->push_back(static_cast<std::uint8_t>(size >> 8));
    output->push_back(static_cast<std::uint8_t>(size >> 16));
    output->push_back(static_cast<std::uint8_t>(size >> 24));
    output->insert(output->end(), payload.begin(), payload.end());
}

void testFeatureAndServiceSelection() {
    const std::string banner = "device::product:phone;features=stat_v2,shell_v2,cmd";
    CHECK(librebug::adbBannerAdvertisesFeature(
        reinterpret_cast<const std::uint8_t*>(banner.data()), banner.size(), "shell_v2"));
    const std::string boundary = "device::features=shell_v20";
    CHECK(!librebug::adbBannerAdvertisesFeature(
        reinterpret_cast<const std::uint8_t*>(boundary.data()), boundary.size(), "shell_v2"));
    const std::string trailingComma = "device::features=shell_v2,";
    CHECK(!librebug::adbBannerAdvertisesFeature(
        reinterpret_cast<const std::uint8_t*>(trailingComma.data()), trailingComma.size(), "shell_v2"));
    std::string embeddedNul = "device::features=shell_v2";
    embeddedNul.push_back('\0');
    embeddedNul.append(";features=other");
    CHECK(!librebug::adbBannerAdvertisesFeature(
        reinterpret_cast<const std::uint8_t*>(embeddedNul.data()), embeddedNul.size(), "shell_v2"));

    std::string service;
    CHECK(librebug::makeAdbShellService(true, "id", &service) == AdbShellServiceError::None);
    CHECK(service == "shell,v2,raw:id");
    CHECK(librebug::makeAdbShellService(false, "id", &service) == AdbShellServiceError::None);
    CHECK(service == "shell:id");
    CHECK(librebug::makeAdbShellService(true, "", &service) == AdbShellServiceError::None);
    CHECK(service == "shell,v2,TERM=dumb,pty:");
    CHECK(librebug::makeAdbShellService(false, "", &service) == AdbShellServiceError::InvalidArgument);
    const std::string nulCommand("id\0echo", 7);
    CHECK(librebug::makeAdbShellService(true, nulCommand, &service) == AdbShellServiceError::InvalidArgument);
    const std::string maximumCommand(librebug::kAdbServiceNameLimit - 13, 'x');
    CHECK(librebug::makeAdbShellService(true, maximumCommand, &service) == AdbShellServiceError::None);
    CHECK(service.size() == librebug::kAdbServiceNameLimit);
    CHECK(librebug::makeAdbShellService(true, maximumCommand + "x", &service) ==
          AdbShellServiceError::ServiceTooLong);
    const std::string longCommand(librebug::kAdbServiceNameLimit, 'x');
    CHECK(librebug::makeAdbShellService(true, longCommand, &service) == AdbShellServiceError::ServiceTooLong);
    CHECK(librebug::makeAdbShellService(true, "id", nullptr) == AdbShellServiceError::InvalidArgument);
}

void testFragmentedStdoutStderrAndExit() {
    std::vector<std::uint8_t> wire;
    appendFrame(&wire, 1, {'o', 'u', 't'});
    appendFrame(&wire, 2, {'e', 'r', 'r'});
    appendFrame(&wire, 3, {7});
    CHECK(wire == std::vector<std::uint8_t>(librebug::test::kShellV2Transcript.begin(),
                                           librebug::test::kShellV2Transcript.end()));
    AdbShellV2Decoder decoder(64);
    Capture capture;
    for (const auto byte : wire) {
        CHECK(decoder.feed(&byte, 1, captureEvent, &capture) == AdbShellDecoderError::None);
    }
    CHECK(decoder.exitReceived());
    CHECK(decoder.finish() == AdbShellDecoderError::None);
    CHECK(capture.events.size() == 3);
    CHECK(capture.events[0].type == AdbShellEventType::Stdout);
    CHECK(capture.events[0].data == std::vector<std::uint8_t>({'o', 'u', 't'}));
    CHECK(capture.events[1].type == AdbShellEventType::Stderr);
    CHECK(capture.events[1].data == std::vector<std::uint8_t>({'e', 'r', 'r'}));
    CHECK(capture.events[2].type == AdbShellEventType::Exit);
    CHECK(capture.events[2].exitCode == 7);
    CHECK(capture.events[2].data == std::vector<std::uint8_t>({7}));
}

void testMalformedAndIncompleteStreams() {
    Capture capture;
    AdbShellV2Decoder unknownId;
    const std::vector<std::uint8_t> unknown{9, 0, 0, 0, 0};
    CHECK(unknownId.feed(unknown.data(), unknown.size(), captureEvent, &capture) ==
          AdbShellDecoderError::InvalidPacketId);
    CHECK(unknownId.finish() == AdbShellDecoderError::InvalidPacketId);

    AdbShellV2Decoder oversized(8);
    const std::vector<std::uint8_t> tooLarge{1, 9, 0, 0, 0};
    CHECK(oversized.feed(tooLarge.data(), tooLarge.size(), captureEvent, &capture) ==
          AdbShellDecoderError::PayloadTooLarge);

    AdbShellV2Decoder invalidExit;
    const std::vector<std::uint8_t> badExit{3, 0, 0, 0, 0};
    CHECK(invalidExit.feed(badExit.data(), badExit.size(), captureEvent, &capture) ==
          AdbShellDecoderError::InvalidPayloadLength);

    AdbShellV2Decoder truncated;
    const std::vector<std::uint8_t> partial{1, 2, 0};
    CHECK(truncated.feed(partial.data(), partial.size(), captureEvent, &capture) ==
          AdbShellDecoderError::None);
    CHECK(truncated.finish() == AdbShellDecoderError::TruncatedPacket);

    AdbShellV2Decoder missingExit;
    std::vector<std::uint8_t> stdoutOnly;
    appendFrame(&stdoutOnly, 1, {'x'});
    CHECK(missingExit.feed(stdoutOnly.data(), stdoutOnly.size(), captureEvent, &capture) ==
          AdbShellDecoderError::None);
    CHECK(missingExit.finish() == AdbShellDecoderError::MissingExitCode);

    AdbShellV2Decoder afterExit;
    std::vector<std::uint8_t> extra;
    appendFrame(&extra, 3, {0});
    appendFrame(&extra, 1, {'x'});
    CHECK(afterExit.feed(extra.data(), extra.size(), captureEvent, &capture) ==
          AdbShellDecoderError::DataAfterExit);

    AdbShellV2Decoder rejected;
    Capture rejectCapture;
    rejectCapture.accept = false;
    std::vector<std::uint8_t> oneOutput;
    appendFrame(&oneOutput, 1, {'x'});
    CHECK(rejected.feed(oneOutput.data(), oneOutput.size(), captureEvent, &rejectCapture) ==
          AdbShellDecoderError::ConsumerRejected);

    AdbShellV2Decoder invalidConfig(0);
    CHECK(invalidConfig.feed(nullptr, 0, captureEvent, &capture) ==
          AdbShellDecoderError::InvalidArgument);
    CHECK(invalidConfig.feed(nullptr, 1, captureEvent, &capture) ==
          AdbShellDecoderError::InvalidArgument);
}

void testEverySplitAndTruncatedPrefix() {
    const auto& wire = librebug::test::kShellV2Transcript;
    for (std::size_t split = 0; split <= wire.size(); ++split) {
        AdbShellV2Decoder decoder;
        Capture capture;
        CHECK(decoder.feed(wire.data(), split, captureEvent, &capture) == AdbShellDecoderError::None);
        if (split != wire.size()) { CHECK(decoder.finish() != AdbShellDecoderError::None); }
        CHECK(decoder.feed(wire.data() + split, wire.size() - split, captureEvent, &capture) ==
              AdbShellDecoderError::None);
        CHECK(decoder.finish() == AdbShellDecoderError::None);
        CHECK(capture.events.size() == 3 && capture.events.back().exitCode == 7);
    }
    std::vector<std::uint8_t> wireLarge;
    appendFrame(&wireLarge, 1, std::vector<std::uint8_t>(65536, 0xaa));
    appendFrame(&wireLarge, 3, {255});
    AdbShellV2Decoder large;
    Capture capture;
    CHECK(large.feed(wireLarge.data(), wireLarge.size(), captureEvent, &capture) == AdbShellDecoderError::None);
    CHECK(large.finish() == AdbShellDecoderError::None);
    CHECK(capture.events[0].data.size() == 65536 && capture.events[1].exitCode == 255);
}

}

int main() {
    testEverySplitAndTruncatedPrefix();
    testFeatureAndServiceSelection();
    testFragmentedStdoutStderrAndExit();
    testMalformedAndIncompleteStreams();
    std::cout << "ADB shell tests passed: feature selection, bounded shell_v2 framing and exit status\n";
}
