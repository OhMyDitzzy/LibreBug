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
#include "protocol/adb_handshake.hpp"

#include <algorithm>
#include <cstring>
#include <new>

namespace librebug {
namespace {

constexpr std::uint8_t kShellV2Stdout = 1;
constexpr std::uint8_t kShellV2Stderr = 2;
constexpr std::uint8_t kShellV2Exit = 3;
constexpr std::size_t kShellV2HeaderSize = 5;
constexpr std::size_t kFeatureKeyLength = sizeof("features=") - 1;

bool validFeatureName(std::string_view feature) noexcept {
    return !feature.empty() && std::all_of(feature.begin(), feature.end(), [](char value) {
        return (value >= 'a' && value <= 'z') || (value >= 'A' && value <= 'Z') ||
            (value >= '0' && value <= '9') || value == '_' || value == '-';
    });
}

bool validFeatureToken(const std::uint8_t* data, std::size_t size) noexcept {
    if (size == 0) { return false; }
    return std::all_of(data, data + size, [](std::uint8_t value) {
        return (value >= 'a' && value <= 'z') || (value >= 'A' && value <= 'Z') ||
            (value >= '0' && value <= '9') || value == '_' || value == '-';
    });
}

std::uint32_t readLittleEndian32(const std::uint8_t* data) noexcept {
    return static_cast<std::uint32_t>(data[0]) |
        (static_cast<std::uint32_t>(data[1]) << 8) |
        (static_cast<std::uint32_t>(data[2]) << 16) |
        (static_cast<std::uint32_t>(data[3]) << 24);
}

}

bool adbBannerAdvertisesFeature(const std::uint8_t* banner, std::size_t size,
                                std::string_view feature) noexcept {
    if (banner == nullptr || !validFeatureName(feature) || size == 0 ||
        size > kAdbPreConnectPayloadLimit) { return false; }
    if (banner[size - 1] == 0) { --size; }
    if (size == 0 || std::find(banner, banner + size, 0) != banner + size) { return false; }

    std::size_t metadata = 0;
    while (metadata + 1 < size && !(banner[metadata] == ':' && banner[metadata + 1] == ':')) {
        ++metadata;
    }
    if (metadata == 0 || metadata + 1 >= size || banner[metadata] != ':' ||
        banner[metadata + 1] != ':') { return false; }
    metadata += 2;

    bool foundFeatures = false;
    bool foundFeature = false;
    while (metadata < size) {
        const auto fieldEndIt = std::find(banner + metadata, banner + size,
                                          static_cast<std::uint8_t>(';'));
        const auto fieldEnd = static_cast<std::size_t>(fieldEndIt - banner);
        const auto fieldSize = fieldEnd - metadata;
        if (fieldSize >= kFeatureKeyLength &&
            std::memcmp(banner + metadata, "features=", kFeatureKeyLength) == 0) {
            if (foundFeatures) { return false; }
            foundFeatures = true;
            std::size_t tokenStart = metadata + kFeatureKeyLength;
            if (tokenStart == fieldEnd) { return false; }
            while (tokenStart < fieldEnd) {
                const auto tokenEndIt = std::find(banner + tokenStart, banner + fieldEnd,
                                                  static_cast<std::uint8_t>(','));
                const auto tokenEnd = static_cast<std::size_t>(tokenEndIt - banner);
                const auto tokenSize = tokenEnd - tokenStart;
                if (!validFeatureToken(banner + tokenStart, tokenSize)) { return false; }
                if (tokenSize == feature.size() &&
                    std::memcmp(banner + tokenStart, feature.data(), tokenSize) == 0) {
                    foundFeature = true;
                }
                if (tokenEnd == fieldEnd) { break; }
                tokenStart = tokenEnd + 1;
                if (tokenStart == fieldEnd) { return false; }
            }
        }
        if (fieldEnd == size) { break; }
        metadata = fieldEnd + 1;
    }
    return foundFeatures && foundFeature;
}

AdbShellProtocol selectAdbShellProtocol(bool peerSupportsShellV2) noexcept {
    return peerSupportsShellV2 ? AdbShellProtocol::V2 : AdbShellProtocol::Legacy;
}

AdbShellServiceError makeAdbShellService(bool peerSupportsShellV2, std::string_view command,
                                         std::string* service) noexcept {
    if (service == nullptr || (!peerSupportsShellV2 && command.empty()) ||
        command.find('\0') != std::string_view::npos) {
        return AdbShellServiceError::InvalidArgument;
    }
    service->clear();
    const auto protocol = selectAdbShellProtocol(peerSupportsShellV2);
    // A bare shell needs the PTY's line discipline for Ctrl-C and Ctrl-D.
    const std::string_view prefix = protocol == AdbShellProtocol::V2
        ? (command.empty() ? std::string_view("shell,v2,TERM=dumb,pty:")
                           : std::string_view("shell,v2,raw:"))
        : std::string_view("shell:");
    if (command.size() > kAdbServiceNameLimit - prefix.size()) {
        return AdbShellServiceError::ServiceTooLong;
    }
    try {
        service->reserve(prefix.size() + command.size());
        service->append(prefix.data(), prefix.size());
        service->append(command.data(), command.size());
    } catch (const std::bad_alloc&) {
        service->clear();
        return AdbShellServiceError::AllocationFailure;
    } catch (...) {
        service->clear();
        return AdbShellServiceError::AllocationFailure;
    }
    return AdbShellServiceError::None;
}

AdbShellV2Decoder::AdbShellV2Decoder(std::uint32_t maxPayload) noexcept
    : configurationValid_(maxPayload > 0 && maxPayload <= kAdbMaxPayload), maxPayload_(maxPayload) {}

AdbShellDecoderError AdbShellV2Decoder::fail(AdbShellDecoderError error) noexcept {
    if (failure_ == AdbShellDecoderError::None) { failure_ = error; }
    return failure_;
}

AdbShellDecoderError AdbShellV2Decoder::emit(AdbShellEventSink sink, void* context) noexcept {
    AdbShellEvent event;
    if (packetId_ == kShellV2Stdout) {
        event.type = AdbShellEventType::Stdout;
    } else if (packetId_ == kShellV2Stderr) {
        event.type = AdbShellEventType::Stderr;
    } else {
        event.type = AdbShellEventType::Exit;
        event.exitCode = payload_[0];
    }
    event.data = payload_.empty() ? nullptr : payload_.data();
    event.size = payload_.size();
    if (!sink(context, event)) { return fail(AdbShellDecoderError::ConsumerRejected); }
    if (packetId_ == kShellV2Exit) { exitReceived_ = true; }
    headerSize_ = 0;
    packetReady_ = false;
    expectedPayload_ = 0;
    payload_.clear();
    return AdbShellDecoderError::None;
}

AdbShellDecoderError AdbShellV2Decoder::feed(const std::uint8_t* data, std::size_t size,
                                              AdbShellEventSink sink, void* context) noexcept {
    if (failure_ != AdbShellDecoderError::None) { return failure_; }
    if (!configurationValid_ || sink == nullptr || (data == nullptr && size != 0)) {
        return fail(AdbShellDecoderError::InvalidArgument);
    }
    std::size_t offset = 0;
    while (offset < size) {
        if (exitReceived_) { return fail(AdbShellDecoderError::DataAfterExit); }
        if (!packetReady_) {
            const auto remaining = kShellV2HeaderSize - headerSize_;
            const auto count = std::min(remaining, size - offset);
            std::copy(data + offset, data + offset + count,
                      header_.begin() + static_cast<std::ptrdiff_t>(headerSize_));
            headerSize_ += count;
            offset += count;
            if (headerSize_ != kShellV2HeaderSize) { continue; }

            packetId_ = header_[0];
            if (packetId_ != kShellV2Stdout && packetId_ != kShellV2Stderr &&
                packetId_ != kShellV2Exit) {
                return fail(AdbShellDecoderError::InvalidPacketId);
            }
            expectedPayload_ = readLittleEndian32(header_.data() + 1);
            if (expectedPayload_ > maxPayload_) { return fail(AdbShellDecoderError::PayloadTooLarge); }
            if (packetId_ == kShellV2Exit && expectedPayload_ != 1) {
                return fail(AdbShellDecoderError::InvalidPayloadLength);
            }
            try {
                payload_.clear();
                payload_.reserve(expectedPayload_);
            } catch (...) {
                return fail(AdbShellDecoderError::AllocationFailure);
            }
            packetReady_ = true;
            if (expectedPayload_ == 0) {
                const auto result = emit(sink, context);
                if (result != AdbShellDecoderError::None) { return result; }
            }
            continue;
        }

        const auto remaining = static_cast<std::size_t>(expectedPayload_) - payload_.size();
        const auto count = std::min(remaining, size - offset);
        try {
            payload_.insert(payload_.end(), data + offset, data + offset + count);
        } catch (...) {
            return fail(AdbShellDecoderError::AllocationFailure);
        }
        offset += count;
        if (payload_.size() == expectedPayload_) {
            const auto result = emit(sink, context);
            if (result != AdbShellDecoderError::None) { return result; }
        }
    }
    return AdbShellDecoderError::None;
}

AdbShellDecoderError AdbShellV2Decoder::finish() const noexcept {
    if (failure_ != AdbShellDecoderError::None) { return failure_; }
    if (!configurationValid_) { return AdbShellDecoderError::InvalidArgument; }
    if (headerSize_ != 0 || packetReady_) { return AdbShellDecoderError::TruncatedPacket; }
    return exitReceived_ ? AdbShellDecoderError::None : AdbShellDecoderError::MissingExitCode;
}

}
