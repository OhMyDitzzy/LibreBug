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

#include "protocol/adb_rsa_identity.hpp"
#include "fixtures/adb_auth_known_answer.hpp"

#include <openssl/base64.h>
#include <openssl/bn.h>
#include <openssl/crypto.h>
#include <openssl/nid.h>
#include <openssl/rsa.h>
#include <openssl/sha.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <iterator>
#include <memory>
#include <vector>

namespace {

#include "fixtures/aosp_android_pubkey.inc"

#define CHECK(condition) do { if (!(condition)) { \
    std::cerr << "Check failed at " << __LINE__ << ": " #condition "\n"; std::abort(); \
} } while (false)

using librebug::AdbIdentityResult;
using librebug::AdbRsaIdentity;

void testAospPublicKeyKnownAnswer() {
    std::array<std::uint8_t, 256> modulusBytes{};
    std::reverse_copy(kAospAndroidPublicKey + 8, kAospAndroidPublicKey + 264,
                       modulusBytes.begin());
    BIGNUM* modulus = BN_bin2bn(modulusBytes.data(), modulusBytes.size(), nullptr);
    BIGNUM* exponent = BN_new();
    std::unique_ptr<RSA, decltype(&RSA_free)> publicKey(RSA_new(), RSA_free);
    CHECK(modulus != nullptr && exponent != nullptr && publicKey != nullptr);
    CHECK(BN_set_word(exponent, 65537) == 1);
    CHECK(RSA_set0_key(publicKey.get(), modulus, exponent, nullptr) == 1);

    std::array<std::uint8_t, librebug::kAdbAndroidPublicKeySize> actual{};
    CHECK(librebug::encodeAdbAndroidPublicKey(publicKey.get(), &actual));
    CHECK(std::equal(actual.begin(), actual.end(), std::begin(kAospAndroidPublicKey)));
    CHECK(!librebug::encodeAdbAndroidPublicKey(nullptr, &actual));
    CHECK(!librebug::encodeAdbAndroidPublicKey(publicKey.get(), nullptr));
    std::unique_ptr<RSA, decltype(&RSA_free)> emptyKey(RSA_new(), RSA_free);
    CHECK(emptyKey != nullptr);
    CHECK(!librebug::encodeAdbAndroidPublicKey(emptyKey.get(), &actual));
    CHECK(BN_set_word(exponent, 3) == 1);
    CHECK(!librebug::encodeAdbAndroidPublicKey(publicKey.get(), &actual));
}

void testRawTokenKnownAnswer() {
    using namespace librebug::test;
    auto identity = AdbRsaIdentity::importPkcs8(kAuthPkcs8, sizeof(kAuthPkcs8));
    CHECK(identity != nullptr);
    std::vector<std::uint8_t> actual;
    CHECK(identity->signToken(kAuthToken, sizeof(kAuthToken), &actual) == AdbIdentityResult::Success);
    CHECK(actual.size() == sizeof(kAuthSignature));
    CHECK(std::equal(actual.begin(), actual.end(), std::begin(kAuthSignature)));

    std::array<std::uint8_t, SHA_DIGEST_LENGTH> rehashedToken{};
    CHECK(SHA1(kAuthToken, sizeof(kAuthToken), rehashedToken.data()) != nullptr);
    std::vector<std::uint8_t> rehashedSignature;
    CHECK(identity->signToken(rehashedToken.data(), rehashedToken.size(), &rehashedSignature) ==
          AdbIdentityResult::Success);
    CHECK(rehashedSignature != actual);

    std::vector<std::uint8_t> publicKey;
    CHECK(identity->publicKey(&publicKey));
    constexpr char comment[] = " librebug@android";
    constexpr std::size_t base64Length = 4 * ((librebug::kAdbAndroidPublicKeySize + 2) / 3);
    CHECK(publicKey.size() == base64Length + sizeof(comment));
    CHECK(std::equal(std::begin(comment), std::end(comment), publicKey.begin() + base64Length));
    CHECK(std::find(publicKey.begin(), publicKey.end() - 1, 0) == publicKey.end() - 1);

    auto trailingData = std::vector<std::uint8_t>(std::begin(kAuthPkcs8), std::end(kAuthPkcs8));
    trailingData.push_back(0);
    CHECK(AdbRsaIdentity::importPkcs8(trailingData.data(), trailingData.size()) == nullptr);
}

std::uint32_t readLe32(const std::uint8_t* data) noexcept {
    return static_cast<std::uint32_t>(data[0]) |
        (static_cast<std::uint32_t>(data[1]) << 8) |
        (static_cast<std::uint32_t>(data[2]) << 16) |
        (static_cast<std::uint32_t>(data[3]) << 24);
}

void testSignatureAndPkcs8RoundTrip() {
    auto identity = AdbRsaIdentity::generate();
    CHECK(identity != nullptr);

    constexpr std::array<std::uint8_t, 20> token{
        0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99,
        0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff, 0x10, 0x20, 0x30, 0x40
    };
    std::vector<std::uint8_t> signature;
    CHECK(identity->signToken(token.data(), token.size(), &signature) == AdbIdentityResult::Success);
    CHECK(signature.size() == librebug::kAdbAuthSignatureSize);
    CHECK(identity->signToken(token.data(), token.size() - 1, &signature) == AdbIdentityResult::Failure);
    CHECK(signature.empty());
    CHECK(identity->signToken(token.data(), token.size(), &signature) == AdbIdentityResult::Success);

    std::vector<std::uint8_t> plaintextPkcs8;
    CHECK(identity->exportPkcs8(&plaintextPkcs8));
    CHECK(!plaintextPkcs8.empty());
    auto imported = AdbRsaIdentity::importPkcs8(plaintextPkcs8.data(), plaintextPkcs8.size());
    CHECK(imported != nullptr);
    std::vector<std::uint8_t> importedSignature;
    CHECK(imported->signToken(token.data(), token.size(), &importedSignature) == AdbIdentityResult::Success);
    CHECK(importedSignature == signature);
    CHECK(AdbRsaIdentity::importPkcs8(plaintextPkcs8.data(), plaintextPkcs8.size() - 1) == nullptr);
    OPENSSL_cleanse(plaintextPkcs8.data(), plaintextPkcs8.size());
    plaintextPkcs8.clear();
}

void testAndroidPublicKeyEncoding() {
    auto identity = AdbRsaIdentity::generate();
    CHECK(identity != nullptr);
    std::vector<std::uint8_t> publicKey;
    CHECK(identity->publicKey(&publicKey));
    CHECK(!publicKey.empty() && publicKey.back() == 0);

    const auto separator = std::find(publicKey.begin(), publicKey.end(), static_cast<std::uint8_t>(' '));
    CHECK(separator != publicKey.end());
    const auto base64Length = static_cast<std::size_t>(separator - publicKey.begin());
    std::array<std::uint8_t, 528> decoded{};
    std::size_t decodedSize = 0;
    CHECK(EVP_DecodeBase64(decoded.data(), &decodedSize, decoded.size(),
                           publicKey.data(), base64Length) == 1);
    CHECK(decodedSize == 524);
    CHECK(readLe32(decoded.data()) == 64);
    CHECK(readLe32(decoded.data() + 520) == 65537);
    const auto n0inv = readLe32(decoded.data() + 4);
    const auto leastSignificantWord = readLe32(decoded.data() + 8);
    CHECK(static_cast<std::uint32_t>(static_cast<std::uint64_t>(n0inv) *
                                     leastSignificantWord) == 0xffffffffU);

    std::array<std::uint8_t, 256> modulusBigEndian{};
    for (std::size_t index = 0; index < modulusBigEndian.size(); ++index) {
        modulusBigEndian[index] = decoded[8 + modulusBigEndian.size() - index - 1];
    }
    BIGNUM* modulus = BN_bin2bn(modulusBigEndian.data(), modulusBigEndian.size(), nullptr);
    BIGNUM* exponent = BN_new();
    BIGNUM* power = BN_new();
    BIGNUM* rr = BN_new();
    BN_CTX* context = BN_CTX_new();
    CHECK(modulus != nullptr && exponent != nullptr && power != nullptr && rr != nullptr && context != nullptr);
    CHECK(BN_set_word(exponent, 65537) == 1);
    CHECK(BN_one(power) == 1 && BN_lshift(power, power, 4096) == 1);
    CHECK(BN_nnmod(rr, power, modulus, context) == 1);
    std::array<std::uint8_t, 256> rrBigEndian{};
    CHECK(BN_bn2bin_padded(rrBigEndian.data(), rrBigEndian.size(), rr) == 1);
    for (std::size_t index = 0; index < rrBigEndian.size(); ++index) {
        CHECK(decoded[264 + index] == rrBigEndian[rrBigEndian.size() - index - 1]);
    }

    RSA* publicRsa = RSA_new();
    CHECK(publicRsa != nullptr);
    CHECK(RSA_set0_key(publicRsa, modulus, exponent, nullptr) == 1);
    modulus = nullptr;
    exponent = nullptr;
    constexpr std::array<std::uint8_t, 20> token{
        0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99,
        0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff, 0x10, 0x20, 0x30, 0x40
    };
    std::vector<std::uint8_t> signature;
    CHECK(identity->signToken(token.data(), token.size(), &signature) == AdbIdentityResult::Success);
    CHECK(RSA_verify(NID_sha1, token.data(), token.size(), signature.data(), signature.size(), publicRsa) == 1);
    RSA_free(publicRsa);
    BN_free(modulus);
    BN_free(exponent);
    BN_free(power);
    BN_free(rr);
    BN_CTX_free(context);
}

}

int main() {
    testAospPublicKeyKnownAnswer();
    testRawTokenKnownAnswer();
    testSignatureAndPkcs8RoundTrip();
    testAndroidPublicKeyEncoding();
    std::cout << "ADB RSA identity passed: AOSP public key and OpenSSL raw-token known answers, PKCS#8\n";
}
