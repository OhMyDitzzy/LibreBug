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

#include "core/native_runtime.hpp"
#include "protocol/adb_rsa_identity.hpp"
#include "protocol/adb_shell.hpp"
#include "transport/usb_session.hpp"

#include <libusb.h>
#include <algorithm>
#include <cstdio>
#include <limits>
#include <new>
#include <string>
#include <utility>
#include <vector>

#include <jni.h>

namespace {

void wipe(std::vector<std::uint8_t>* bytes) noexcept {
    if (bytes == nullptr) { return; }
    volatile std::uint8_t* data = bytes->data();
    for (std::size_t i = 0; i < bytes->size(); ++i) { data[i] = 0; }
    bytes->clear();
}

void putLittleEndian32(std::uint8_t* output, std::uint32_t value) noexcept {
    output[0] = static_cast<std::uint8_t>(value);
    output[1] = static_cast<std::uint8_t>(value >> 8);
    output[2] = static_cast<std::uint8_t>(value >> 16);
    output[3] = static_cast<std::uint8_t>(value >> 24);
}

void putLittleEndian64(std::uint8_t* output, std::uint64_t value) noexcept {
    for (unsigned int i = 0; i < 8; ++i) output[i] = static_cast<std::uint8_t>(value >> (i * 8));
}

bool utf16ToUtf8(JNIEnv* env, jstring value, std::string* output) {
    if (env == nullptr || value == nullptr || output == nullptr) return false;
    const jsize length = env->GetStringLength(value);
    if (env->ExceptionCheck() || length > 1018) return false;
    const jchar* chars = env->GetStringChars(value, nullptr);
    if (chars == nullptr) return false;
    bool valid = true;
    try {
        output->clear();
        output->reserve(static_cast<std::size_t>(length) * 3);
        for (jsize i = 0; i < length; ++i) {
            std::uint32_t codepoint = chars[i];
            if (codepoint >= 0xd800 && codepoint <= 0xdbff) {
                if (i + 1 >= length || chars[i + 1] < 0xdc00 || chars[i + 1] > 0xdfff) { valid = false; break; }
                codepoint = 0x10000 + ((codepoint - 0xd800) << 10) + (chars[++i] - 0xdc00);
            } else if (codepoint >= 0xdc00 && codepoint <= 0xdfff) { valid = false; break; }
            if (codepoint <= 0x7f) output->push_back(static_cast<char>(codepoint));
            else if (codepoint <= 0x7ff) {
                output->push_back(static_cast<char>(0xc0 | (codepoint >> 6)));
                output->push_back(static_cast<char>(0x80 | (codepoint & 0x3f)));
            } else if (codepoint <= 0xffff) {
                output->push_back(static_cast<char>(0xe0 | (codepoint >> 12)));
                output->push_back(static_cast<char>(0x80 | ((codepoint >> 6) & 0x3f)));
                output->push_back(static_cast<char>(0x80 | (codepoint & 0x3f)));
            } else {
                output->push_back(static_cast<char>(0xf0 | (codepoint >> 18)));
                output->push_back(static_cast<char>(0x80 | ((codepoint >> 12) & 0x3f)));
                output->push_back(static_cast<char>(0x80 | ((codepoint >> 6) & 0x3f)));
                output->push_back(static_cast<char>(0x80 | (codepoint & 0x3f)));
            }
        }
    } catch (...) {
        env->ReleaseStringChars(value, chars);
        throw;
    }
    env->ReleaseStringChars(value, chars);
    return valid && !env->ExceptionCheck();
}

jlong openSession(JNIEnv*, jobject, jint fd, jint number, jint alternate,
                  jint input, jint output, jint protocol, jlong generation) noexcept {
    try {
        return librebug::usbSessions().open(fd, {number, alternate, input, output, protocol}, generation);
    } catch (const std::bad_alloc&) {
        return LIBUSB_ERROR_NO_MEM;
    } catch (...) {
        return LIBUSB_ERROR_OTHER;
    }
}

jint closeSession(JNIEnv*, jobject, jlong id, jlong generation) noexcept {
    try { return librebug::usbSessions().close(id, generation); }
    catch (...) { return LIBUSB_ERROR_OTHER; }
}

jbyteArray generateAdbIdentity(JNIEnv* env, jobject) noexcept {
    try {
        auto identity = librebug::AdbRsaIdentity::generate();
        if (identity == nullptr) { return nullptr; }
        std::vector<std::uint8_t> pkcs8;
        if (!identity->exportPkcs8(&pkcs8) ||
            pkcs8.size() > static_cast<std::size_t>(std::numeric_limits<jsize>::max())) {
            wipe(&pkcs8);
            return nullptr;
        }
        auto result = env->NewByteArray(static_cast<jsize>(pkcs8.size()));
        if (result != nullptr) {
            env->SetByteArrayRegion(result, 0, static_cast<jsize>(pkcs8.size()),
                                    reinterpret_cast<const jbyte*>(pkcs8.data()));
            if (env->ExceptionCheck()) { result = nullptr; }
        }
        wipe(&pkcs8);
        return result;
    } catch (...) {
        return nullptr;
    }
}

jint startAdbHandshake(JNIEnv* env, jobject, jlong id, jlong generation,
                       jbyteArray encodedIdentity) noexcept {
    if (encodedIdentity == nullptr) { return LIBUSB_ERROR_INVALID_PARAM; }
    const jsize length = env->GetArrayLength(encodedIdentity);
    if (env->ExceptionCheck()) { return LIBUSB_ERROR_INVALID_PARAM; }
    if (length <= 0 || length > 16384) { return LIBUSB_ERROR_INVALID_PARAM; }
    try {
        std::vector<std::uint8_t> pkcs8(static_cast<std::size_t>(length));
        env->GetByteArrayRegion(encodedIdentity, 0, length,
                                reinterpret_cast<jbyte*>(pkcs8.data()));
        if (env->ExceptionCheck()) {
            wipe(&pkcs8);
            return LIBUSB_ERROR_INVALID_PARAM;
        }
        auto identity = librebug::AdbRsaIdentity::importPkcs8(pkcs8.data(), pkcs8.size());
        wipe(&pkcs8);
        if (identity == nullptr) { return LIBUSB_ERROR_INVALID_PARAM; }
        return librebug::usbSessions().startAdbHandshake(id, generation, std::move(identity));
    } catch (const std::bad_alloc&) {
        return LIBUSB_ERROR_NO_MEM;
    } catch (...) {
        return LIBUSB_ERROR_OTHER;
    }
}

jint cancelAdbHandshake(JNIEnv*, jobject, jlong id, jlong generation) noexcept {
    try { return librebug::usbSessions().cancelAdbHandshake(id, generation); }
    catch (...) { return LIBUSB_ERROR_OTHER; }
}

jint adbHandshakeStatus(JNIEnv*, jobject, jlong id, jlong generation) noexcept {
    try {
        return static_cast<jint>(librebug::usbSessions().adbHandshakeSnapshot(id, generation).status);
    } catch (...) {
        return static_cast<jint>(librebug::AdbHandshakeWorkerStatus::Failed);
    }
}

jint startAdbShell(JNIEnv* env, jobject, jlong id, jlong generation,
                   jbyteArray encodedCommand) noexcept {
    if (encodedCommand == nullptr) { return LIBUSB_ERROR_INVALID_PARAM; }
    const jsize length = env->GetArrayLength(encodedCommand);
    if (env->ExceptionCheck()) { return LIBUSB_ERROR_INVALID_PARAM; }
    if (length < 0 || static_cast<std::size_t>(length) > librebug::kAdbServiceNameLimit) {
        return LIBUSB_ERROR_INVALID_PARAM;
    }
    try {
        if (length == 0) return librebug::usbSessions().startAdbShell(id, generation, {});
        std::vector<std::uint8_t> commandBytes(static_cast<std::size_t>(length));
        env->GetByteArrayRegion(encodedCommand, 0, length,
                                reinterpret_cast<jbyte*>(commandBytes.data()));
        if (env->ExceptionCheck()) { return LIBUSB_ERROR_INVALID_PARAM; }
        std::string command(reinterpret_cast<const char*>(commandBytes.data()), commandBytes.size());
        return librebug::usbSessions().startAdbShell(id, generation, std::move(command));
    } catch (const std::bad_alloc&) {
        return LIBUSB_ERROR_NO_MEM;
    } catch (...) {
        return LIBUSB_ERROR_OTHER;
    }
}

jint writeAdbShellInput(JNIEnv* env, jobject, jlong id, jlong generation, jbyteArray data) noexcept {
    if (data == nullptr) { return LIBUSB_ERROR_INVALID_PARAM; }
    const auto length = env->GetArrayLength(data);
    if (env->ExceptionCheck() || length <= 0 || length > 4096) { return LIBUSB_ERROR_INVALID_PARAM; }
    try {
        std::vector<std::uint8_t> bytes(static_cast<std::size_t>(length));
        env->GetByteArrayRegion(data, 0, length, reinterpret_cast<jbyte*>(bytes.data()));
        if (env->ExceptionCheck()) { return LIBUSB_ERROR_INVALID_PARAM; }
        return librebug::usbSessions().writeAdbShellInput(id, generation, std::move(bytes));
    } catch (...) { return LIBUSB_ERROR_OTHER; }
}

jint resizeAdbShell(JNIEnv*, jobject, jlong id, jlong generation, jint rows, jint columns) noexcept {
    if (rows < 1 || rows > 512 || columns < 1 || columns > 512) { return LIBUSB_ERROR_INVALID_PARAM; }
    return librebug::usbSessions().resizeAdbShell(id, generation, rows, columns);
}

jint startAdbReboot(JNIEnv*, jobject, jlong id, jlong generation, jint target) noexcept {
    const auto mode = static_cast<librebug::AdbRebootTarget>(target);
    if (librebug::adbRebootService(mode) == nullptr) { return LIBUSB_ERROR_INVALID_PARAM; }
    try { return librebug::usbSessions().startAdbReboot(id, generation, mode); }
    catch (...) { return LIBUSB_ERROR_OTHER; }
}

jint startAdbSync(JNIEnv* env, jobject, jlong id, jlong generation, jint kind,
                  jint fd, jstring remotePath) noexcept {
    if (fd < 0 || remotePath == nullptr || (kind != static_cast<jint>(librebug::AdbOperationKind::SyncPush) &&
        kind != static_cast<jint>(librebug::AdbOperationKind::SyncPull))) return LIBUSB_ERROR_INVALID_PARAM;
    try {
        std::string path;
        if (!utf16ToUtf8(env, remotePath, &path) || path.empty() || path.size() > 1018)
            return LIBUSB_ERROR_INVALID_PARAM;
        return librebug::usbSessions().startAdbSync(id, generation,
            static_cast<librebug::AdbOperationKind>(kind), fd, std::move(path));
    } catch (...) { return LIBUSB_ERROR_OTHER; }
}

jint startFastbootGetvar(JNIEnv* env, jobject, jlong id, jlong generation, jbyteArray variable) noexcept {
    if (variable == nullptr) { return LIBUSB_ERROR_INVALID_PARAM; }
    const auto length = env->GetArrayLength(variable);
    if (length < 1 || length > 57) { return LIBUSB_ERROR_INVALID_PARAM; }
    try {
        std::string name(static_cast<std::size_t>(length), '\0');
        env->GetByteArrayRegion(variable, 0, length, reinterpret_cast<jbyte*>(name.data()));
        if (env->ExceptionCheck()) { return LIBUSB_ERROR_NO_MEM; }
        return librebug::usbSessions().startFastbootGetvar(id, generation, std::move(name));
    } catch (...) { return LIBUSB_ERROR_NO_MEM; }
}

jint startFastbootReboot(JNIEnv*, jobject, jlong id, jlong generation, jint target) noexcept {
    if (target < 0 || target > static_cast<jint>(librebug::FastbootRebootTarget::Fastbootd)) {
        return LIBUSB_ERROR_INVALID_PARAM;
    }
    try {
        return librebug::usbSessions().startFastbootReboot(id, generation,
            static_cast<librebug::FastbootRebootTarget>(target));
    } catch (...) { return LIBUSB_ERROR_OTHER; }
}

jint startFastbootDownload(JNIEnv*, jobject, jlong id, jlong generation, jint fd,
                           jint dataSeconds, jint flashSeconds, jint totalSeconds) noexcept {
    const librebug::FastbootTransferTimeouts timeouts{std::chrono::seconds(dataSeconds),
        std::chrono::seconds(flashSeconds), std::chrono::seconds(totalSeconds)};
    if (fd < 0 || !timeouts.valid()) { return LIBUSB_ERROR_INVALID_PARAM; }
    try { return librebug::usbSessions().startFastbootDownload(id, generation, fd, timeouts); }
    catch (...) { return LIBUSB_ERROR_OTHER; }
}

jint startFastbootFlash(JNIEnv* env, jobject, jlong id, jlong generation, jint fd,
                        jstring partition, jint slotPolicy, jint dataSeconds,
                        jint flashSeconds, jint totalSeconds) noexcept {
    const librebug::FastbootTransferTimeouts timeouts{std::chrono::seconds(dataSeconds),
        std::chrono::seconds(flashSeconds), std::chrono::seconds(totalSeconds)};
    if (fd < 0 || slotPolicy < 0 || slotPolicy > static_cast<jint>(librebug::FastbootSlotPolicy::All) ||
        partition == nullptr || !timeouts.valid()) { return LIBUSB_ERROR_INVALID_PARAM; }
    try {
        std::string name;
        if (!utf16ToUtf8(env, partition, &name) || !librebug::validFastbootPartition(name)) {
            return LIBUSB_ERROR_INVALID_PARAM;
        }
        return librebug::usbSessions().startFastbootFlash(id, generation, fd, std::move(name),
            static_cast<librebug::FastbootSlotPolicy>(slotPolicy), timeouts);
    } catch (...) { return LIBUSB_ERROR_OTHER; }
}

jint startFastbootErase(JNIEnv* env, jobject, jlong id, jlong generation,
    jstring partition, jint slotPolicy, jint dataSeconds, jint flashSeconds, jint totalSeconds) noexcept {
    const librebug::FastbootTransferTimeouts timeouts{std::chrono::seconds(dataSeconds),
        std::chrono::seconds(flashSeconds), std::chrono::seconds(totalSeconds)};
    if (partition == nullptr || !timeouts.valid() || slotPolicy < 0 ||
        slotPolicy > static_cast<jint>(librebug::FastbootSlotPolicy::All)) { return LIBUSB_ERROR_INVALID_PARAM; }
    try {
        std::string name;
        if (!utf16ToUtf8(env, partition, &name) || !librebug::validFastbootPartition(name)) {
            return LIBUSB_ERROR_INVALID_PARAM;
        }
        return librebug::usbSessions().startFastbootErase(id, generation, std::move(name),
            static_cast<librebug::FastbootSlotPolicy>(slotPolicy), timeouts);
    } catch (...) { return LIBUSB_ERROR_OTHER; }
}

jint confirmFastbootFlash(JNIEnv*, jobject, jlong id, jlong generation, jboolean approve) noexcept {
    try { return librebug::usbSessions().confirmFastbootFlash(id, generation, approve == JNI_TRUE); }
    catch (...) { return LIBUSB_ERROR_OTHER; }
}

jint cancelAdbOperation(JNIEnv*, jobject, jlong id, jlong generation) noexcept {
    try { return librebug::usbSessions().cancelAdbOperation(id, generation); }
    catch (...) { return LIBUSB_ERROR_OTHER; }
}

jbyteArray adbOperationSnapshot(JNIEnv* env, jobject, jlong id, jlong generation) noexcept {
    try {
        const auto snapshot = librebug::usbSessions().adbOperationSnapshot(id, generation);
        constexpr std::size_t headerSize = 80;
        const auto outputSize = snapshot.stdoutBytes.size() + snapshot.stderrBytes.size();
        if (outputSize > static_cast<std::size_t>(std::numeric_limits<jsize>::max()) - headerSize) {
            return nullptr;
        }
        std::vector<std::uint8_t> encoded(headerSize + outputSize, 0);
        putLittleEndian32(encoded.data(), static_cast<std::uint32_t>(snapshot.status));
        putLittleEndian32(encoded.data() + 4, static_cast<std::uint32_t>(snapshot.error));
        putLittleEndian32(encoded.data() + 8, static_cast<std::uint32_t>(snapshot.channelError));
        putLittleEndian32(encoded.data() + 12, static_cast<std::uint32_t>(snapshot.streamError));
        putLittleEndian32(encoded.data() + 16, static_cast<std::uint32_t>(snapshot.decoderError));
        putLittleEndian32(encoded.data() + 20, snapshot.shellV2 ? 1U : 0U);
        const bool partitionWrite = snapshot.kind == librebug::AdbOperationKind::FastbootFlash ||
            snapshot.kind == librebug::AdbOperationKind::FastbootErase;
        putLittleEndian32(encoded.data() + 24, partitionWrite
            ? snapshot.fastbootFlashCommitSequence : snapshot.exitCodeKnown ? 1U : 0U);
        putLittleEndian32(encoded.data() + 28, partitionWrite ? 0U : snapshot.exitCode);
        putLittleEndian32(encoded.data() + 32, snapshot.outputTruncated ? 1U : 0U);
        putLittleEndian32(encoded.data() + 36, static_cast<std::uint32_t>(snapshot.stdoutBytes.size()));
        putLittleEndian32(encoded.data() + 40, static_cast<std::uint32_t>(snapshot.stderrBytes.size()));
        putLittleEndian32(encoded.data() + 44, static_cast<std::uint32_t>(snapshot.kind));
        if (snapshot.kind == librebug::AdbOperationKind::FastbootReboot || partitionWrite) {
            putLittleEndian32(encoded.data() + 48, static_cast<std::uint32_t>(snapshot.fastbootRebootTarget));
            putLittleEndian32(encoded.data() + 52, static_cast<std::uint32_t>(snapshot.fastbootCommandDelivery));
            putLittleEndian32(encoded.data() + 56, partitionWrite
                ? snapshot.fastbootFlashCommitReady ? 2U : snapshot.fastbootFlashAwaitingConfirmation ? 1U : 0U
                : 0U);
        } else {
            putLittleEndian32(encoded.data() + 48, static_cast<std::uint32_t>(snapshot.rebootTarget));
            putLittleEndian32(encoded.data() + 52, static_cast<std::uint32_t>(snapshot.rebootDelivery));
            putLittleEndian32(encoded.data() + 56, static_cast<std::uint32_t>(snapshot.rebootObservation));
        }
        putLittleEndian64(encoded.data() + 60, snapshot.transferBytes);
        putLittleEndian64(encoded.data() + 68, snapshot.transferLength);
        putLittleEndian32(encoded.data() + 76, snapshot.transferLengthKnown ? 1U : 0U);
        std::copy(snapshot.stdoutBytes.begin(), snapshot.stdoutBytes.end(), encoded.begin() + headerSize);
        std::copy(snapshot.stderrBytes.begin(), snapshot.stderrBytes.end(),
                  encoded.begin() + headerSize + snapshot.stdoutBytes.size());
        auto result = env->NewByteArray(static_cast<jsize>(encoded.size()));
        if (result == nullptr) { return nullptr; }
        env->SetByteArrayRegion(result, 0, static_cast<jsize>(encoded.size()),
                                reinterpret_cast<const jbyte*>(encoded.data()));
        return env->ExceptionCheck() ? nullptr : result;
    } catch (...) {
        return nullptr;
    }
}

const char* handshakeErrorName(librebug::AdbHandshakeError error) noexcept {
    switch (error) {
        case librebug::AdbHandshakeError::None: return "none";
        case librebug::AdbHandshakeError::InvalidArgument: return "invalid_argument";
        case librebug::AdbHandshakeError::InvalidState: return "invalid_state";
        case librebug::AdbHandshakeError::InvalidMessage: return "invalid_message";
        case librebug::AdbHandshakeError::UnsupportedPeerVersion: return "unsupported_peer_version";
        case librebug::AdbHandshakeError::InvalidPeerPayloadLimit: return "invalid_peer_payload_limit";
        case librebug::AdbHandshakeError::InvalidPeerBannerEncoding: return "invalid_peer_banner_encoding";
        case librebug::AdbHandshakeError::InvalidPeerBannerType: return "invalid_peer_banner_type";
        case librebug::AdbHandshakeError::IdentityFailure: return "identity_failure";
    }
    return "unknown";
}

const char* streamErrorName(librebug::AdbStreamError error) noexcept {
    switch (error) {
        case librebug::AdbStreamError::None: return "none";
        case librebug::AdbStreamError::InvalidArgument: return "invalid_argument";
        case librebug::AdbStreamError::AllocationFailure: return "allocation_failure";
        case librebug::AdbStreamError::EndOfStream: return "end_of_stream";
        case librebug::AdbStreamError::TruncatedHeader: return "truncated_header";
        case librebug::AdbStreamError::TruncatedPayload: return "truncated_payload";
        case librebug::AdbStreamError::Detached: return "detached";
        case librebug::AdbStreamError::Timeout: return "timeout";
        case librebug::AdbStreamError::Cancelled: return "cancelled";
        case librebug::AdbStreamError::TransportError: return "transport_error";
        case librebug::AdbStreamError::PayloadTooLarge: return "payload_too_large";
        case librebug::AdbStreamError::InvalidPacketArgument: return "invalid_packet_argument";
        case librebug::AdbStreamError::InvalidPacketHeader: return "invalid_packet_header";
        case librebug::AdbStreamError::UnknownPacketCommand: return "unknown_packet_command";
        case librebug::AdbStreamError::InvalidPacketMagic: return "invalid_packet_magic";
        case librebug::AdbStreamError::InvalidPacketChecksum: return "invalid_packet_checksum";
        case librebug::AdbStreamError::PacketLengthMismatch: return "packet_length_mismatch";
        case librebug::AdbStreamError::PacketError: return "packet_error";
    }
    return "unknown";
}

jstring adbHandshakeFailureDetails(JNIEnv* env, jobject, jlong id,
                                   jlong generation) noexcept {
    try {
        const auto snapshot = librebug::usbSessions().adbHandshakeSnapshot(id, generation);
        if (snapshot.status != librebug::AdbHandshakeWorkerStatus::Failed) {
            return env->NewStringUTF("not_failed");
        }
        if (snapshot.handshakeError == librebug::AdbHandshakeError::None &&
            snapshot.streamError == librebug::AdbStreamError::None) {
            return env->NewStringUTF("failure_details=unavailable");
        }
        char details[96];
        const int length = std::snprintf(details, sizeof(details), "handshake=%s stream=%s",
            handshakeErrorName(snapshot.handshakeError), streamErrorName(snapshot.streamError));
        if (length < 0 || static_cast<std::size_t>(length) >= sizeof(details)) {
            return env->NewStringUTF("failure_details=unavailable");
        }
        return env->NewStringUTF(details);
    } catch (...) {
        return env->NewStringUTF("failure_details=unavailable");
    }
}

jint checkRuntime(JNIEnv*, jobject) noexcept {
    return librebug::checkUsbRuntime();
}

jstring usbVersion(JNIEnv* env, jobject) noexcept {
    char version[32];
    librebug::usbLibraryVersion(version, sizeof(version));
    return env->NewStringUTF(version);
}

}

extern "C" JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM* vm, void*) {
    JNIEnv* env = nullptr;
    if (vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK) {
        return JNI_ERR;
    }
    jclass bridge = env->FindClass("com/ditzzy/librebug/nativebridge/NativeBridge");
    if (bridge == nullptr) {
        return JNI_ERR;
    }
    const JNINativeMethod methods[] = {
        {"nativeOpenSession", "(IIIIIIJ)J", reinterpret_cast<void*>(openSession)},
        {"nativeCloseSession", "(JJ)I", reinterpret_cast<void*>(closeSession)},
        {"nativeGenerateAdbIdentity", "()[B", reinterpret_cast<void*>(generateAdbIdentity)},
        {"nativeStartAdbHandshake", "(JJ[B)I", reinterpret_cast<void*>(startAdbHandshake)},
        {"nativeCancelAdbHandshake", "(JJ)I", reinterpret_cast<void*>(cancelAdbHandshake)},
        {"nativeAdbHandshakeStatus", "(JJ)I", reinterpret_cast<void*>(adbHandshakeStatus)},
        {"nativeAdbHandshakeFailureDetails", "(JJ)Ljava/lang/String;", reinterpret_cast<void*>(adbHandshakeFailureDetails)},
        {"nativeStartAdbShell", "(JJ[B)I", reinterpret_cast<void*>(startAdbShell)},
        {"nativeWriteAdbShellInput", "(JJ[B)I", reinterpret_cast<void*>(writeAdbShellInput)},
        {"nativeResizeAdbShell", "(JJII)I", reinterpret_cast<void*>(resizeAdbShell)},
        {"nativeStartAdbReboot", "(JJI)I", reinterpret_cast<void*>(startAdbReboot)},
        {"nativeStartAdbSync", "(JJIILjava/lang/String;)I", reinterpret_cast<void*>(startAdbSync)},
        {"nativeStartFastbootGetvar", "(JJ[B)I", reinterpret_cast<void*>(startFastbootGetvar)},
        {"nativeStartFastbootReboot", "(JJI)I", reinterpret_cast<void*>(startFastbootReboot)},
        {"nativeStartFastbootDownload", "(JJIIII)I", reinterpret_cast<void*>(startFastbootDownload)},
        {"nativeStartFastbootFlash", "(JJILjava/lang/String;IIII)I", reinterpret_cast<void*>(startFastbootFlash)},
        {"nativeStartFastbootErase", "(JJLjava/lang/String;IIII)I", reinterpret_cast<void*>(startFastbootErase)},
        {"nativeConfirmFastbootFlash", "(JJZ)I", reinterpret_cast<void*>(confirmFastbootFlash)},
        {"nativeCancelAdbOperation", "(JJ)I", reinterpret_cast<void*>(cancelAdbOperation)},
        {"nativeAdbOperationSnapshot", "(JJ)[B", reinterpret_cast<void*>(adbOperationSnapshot)},
        {"nativeCheckRuntime", "()I", reinterpret_cast<void*>(checkRuntime)},
        {"nativeUsbVersion", "()Ljava/lang/String;", reinterpret_cast<void*>(usbVersion)},
    };
    const jint result = env->RegisterNatives(bridge, methods, static_cast<jint>(sizeof(methods) / sizeof(methods[0])));
    env->DeleteLocalRef(bridge);
    return result == JNI_OK ? JNI_VERSION_1_6 : JNI_ERR;
}
