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

#include <openssl/base64.h>
#include <openssl/bn.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rsa.h>
#include <openssl/x509.h>

#include <algorithm>
#include <array>
#include <limits>
#include <new>
#include <memory>

namespace librebug {
namespace {

constexpr std::size_t kRsaBytes = 256;
constexpr std::size_t kAndroidPublicKeyBytes = kAdbAndroidPublicKeySize;
constexpr std::size_t kMaximumPkcs8Bytes = 16 * 1024;
constexpr std::uint32_t kRsaExponent = 65537;

using BnPtr = std::unique_ptr<BIGNUM, decltype(&BN_free)>;
using BnContextPtr = std::unique_ptr<BN_CTX, decltype(&BN_CTX_free)>;
using EvpKeyPtr = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
using Pkcs8Ptr = std::unique_ptr<PKCS8_PRIV_KEY_INFO, decltype(&PKCS8_PRIV_KEY_INFO_free)>;

void writeLe32(std::uint8_t* output, std::uint32_t value) noexcept {
    output[0] = static_cast<std::uint8_t>(value);
    output[1] = static_cast<std::uint8_t>(value >> 8);
    output[2] = static_cast<std::uint8_t>(value >> 16);
    output[3] = static_cast<std::uint8_t>(value >> 24);
}

bool validRsaKey(const RSA* key) noexcept {
    if (key == nullptr || RSA_bits(key) != 2048) { return false; }
    const BIGNUM* modulus = nullptr;
    const BIGNUM* exponent = nullptr;
    const BIGNUM* privateExponent = nullptr;
    RSA_get0_key(key, &modulus, &exponent, &privateExponent);
    return modulus != nullptr && exponent != nullptr && privateExponent != nullptr &&
        BN_is_word(exponent, kRsaExponent) && RSA_check_key(key) == 1;
}

bool encodeAndroidPublicKey(const RSA* key,
                            std::array<std::uint8_t, kAndroidPublicKeyBytes>* output) noexcept {
    if (output == nullptr || key == nullptr) { return false; }
    const BIGNUM* modulus = nullptr;
    const BIGNUM* exponent = nullptr;
    RSA_get0_key(key, &modulus, &exponent, nullptr);
    if (modulus == nullptr || exponent == nullptr || BN_num_bits(modulus) != 2048 ||
        BN_is_negative(modulus) || !BN_is_odd(modulus) ||
        BN_is_word(exponent, kRsaExponent) != 1) { return false; }

    std::array<std::uint8_t, kRsaBytes> bigEndian{};
    if (BN_bn2bin_padded(bigEndian.data(), bigEndian.size(), modulus) != 1) { return false; }

    auto* encoded = output->data();
    writeLe32(encoded, static_cast<std::uint32_t>(kRsaBytes / sizeof(std::uint32_t)));
    for (std::size_t index = 0; index < kRsaBytes; ++index) {
        encoded[8 + index] = bigEndian[kRsaBytes - index - 1];
    }

    BnPtr modulusLow(BN_new(), BN_free);
    BnPtr twoTo32(BN_new(), BN_free);
    BnPtr rSquared(BN_new(), BN_free);
    BnPtr montgomeryRr(BN_new(), BN_free);
    BnContextPtr context(BN_CTX_new(), BN_CTX_free);
    if (!modulusLow || !twoTo32 || !rSquared || !montgomeryRr || !context) { return false; }

    const auto* littleEndianModulus = encoded + 8;
    const std::uint32_t leastSignificantWord =
        static_cast<std::uint32_t>(littleEndianModulus[0]) |
        (static_cast<std::uint32_t>(littleEndianModulus[1]) << 8) |
        (static_cast<std::uint32_t>(littleEndianModulus[2]) << 16) |
        (static_cast<std::uint32_t>(littleEndianModulus[3]) << 24);
    if (BN_set_word(modulusLow.get(), leastSignificantWord) != 1 ||
        BN_one(twoTo32.get()) != 1 || BN_lshift(twoTo32.get(), twoTo32.get(), 32) != 1) {
        return false;
    }
    BnPtr inverse(BN_mod_inverse(nullptr, modulusLow.get(), twoTo32.get(), context.get()), BN_free);
    if (!inverse) { return false; }
    const auto inverseWord = static_cast<std::uint32_t>(BN_get_word(inverse.get()));
    writeLe32(encoded + 4, 0U - inverseWord);

    if (BN_one(rSquared.get()) != 1 || BN_lshift(rSquared.get(), rSquared.get(), 4096) != 1 ||
        BN_nnmod(montgomeryRr.get(), rSquared.get(), modulus, context.get()) != 1 ||
        BN_bn2bin_padded(bigEndian.data(), bigEndian.size(), montgomeryRr.get()) != 1) {
        return false;
    }
    for (std::size_t index = 0; index < kRsaBytes; ++index) {
        encoded[8 + kRsaBytes + index] = bigEndian[kRsaBytes - index - 1];
    }
    writeLe32(encoded + 8 + 2 * kRsaBytes, kRsaExponent);
    return true;
}

void cleanse(std::vector<std::uint8_t>* data) noexcept {
    if (data == nullptr) { return; }
    if (!data->empty()) { OPENSSL_cleanse(data->data(), data->size()); }
    data->clear();
}

}

bool encodeAdbAndroidPublicKey(const rsa_st* key,
    std::array<std::uint8_t, kAdbAndroidPublicKeySize>* output) noexcept {
    return encodeAndroidPublicKey(key, output);
}

std::unique_ptr<AdbRsaIdentity> AdbRsaIdentity::adopt(rsa_st* key) noexcept {
    if (key == nullptr) { return nullptr; }
    auto* identity = new (std::nothrow) AdbRsaIdentity(key);
    if (identity == nullptr) {
        RSA_free(key);
        return nullptr;
    }
    return std::unique_ptr<AdbRsaIdentity>(identity);
}

std::unique_ptr<AdbRsaIdentity> AdbRsaIdentity::generate() noexcept {
    RSA* key = RSA_new();
    BIGNUM* exponent = BN_new();
    if (key == nullptr || exponent == nullptr || BN_set_word(exponent, kRsaExponent) != 1 ||
        RSA_generate_key_ex(key, 2048, exponent, nullptr) != 1) {
        RSA_free(key);
        BN_free(exponent);
        return nullptr;
    }
    BN_free(exponent);
    return adopt(key);
}

std::unique_ptr<AdbRsaIdentity> AdbRsaIdentity::importPkcs8(const std::uint8_t* data,
                                                           std::size_t size) noexcept {
    if (data == nullptr || size == 0 || size > kMaximumPkcs8Bytes ||
        size > static_cast<std::size_t>(std::numeric_limits<long>::max())) {
        return nullptr;
    }
    const auto* cursor = data;
    Pkcs8Ptr info(d2i_PKCS8_PRIV_KEY_INFO(nullptr, &cursor, static_cast<long>(size)),
                  PKCS8_PRIV_KEY_INFO_free);
    if (!info || cursor != data + size) { return nullptr; }
    EvpKeyPtr privateKey(EVP_PKCS82PKEY(info.get()), EVP_PKEY_free);
    if (!privateKey || EVP_PKEY_id(privateKey.get()) != EVP_PKEY_RSA) { return nullptr; }
    RSA* rsa = EVP_PKEY_get1_RSA(privateKey.get());
    if (!validRsaKey(rsa)) {
        RSA_free(rsa);
        return nullptr;
    }
    return adopt(rsa);
}

AdbRsaIdentity::~AdbRsaIdentity() {
    RSA_free(key_);
}

AdbIdentityResult AdbRsaIdentity::signToken(const std::uint8_t* token, std::size_t size,
                                            std::vector<std::uint8_t>* signature) noexcept {
    if (signature == nullptr) { return AdbIdentityResult::Failure; }
    signature->clear();
    if (key_ == nullptr || token == nullptr || size != kAdbAuthTokenSize) {
        return AdbIdentityResult::Failure;
    }
    try {
        signature->resize(kRsaBytes);
        unsigned int signatureSize = 0;
        if (RSA_sign(NID_sha1, token, static_cast<unsigned int>(size), signature->data(),
                     &signatureSize, key_) != 1 || signatureSize != kRsaBytes) {
            signature->clear();
            return AdbIdentityResult::Failure;
        }
        return AdbIdentityResult::Success;
    } catch (...) {
        signature->clear();
        return AdbIdentityResult::Failure;
    }
}

bool AdbRsaIdentity::publicKey(std::vector<std::uint8_t>* nulTerminatedKey) noexcept {
    if (nulTerminatedKey == nullptr) { return false; }
    nulTerminatedKey->clear();
    if (key_ == nullptr) { return false; }
    constexpr char kComment[] = " librebug@android";
    std::array<std::uint8_t, kAndroidPublicKeyBytes> encoded{};
    if (!encodeAdbAndroidPublicKey(key_, &encoded)) { return false; }
    constexpr std::size_t kBase64Capacity = 4 * ((kAndroidPublicKeyBytes + 2) / 3);
    try {
        std::vector<std::uint8_t> result(kBase64Capacity + sizeof(kComment), 0);
        const int base64Length = EVP_EncodeBlock(result.data(), encoded.data(),
                                                 static_cast<int>(encoded.size()));
        if (base64Length <= 0 || static_cast<std::size_t>(base64Length) > kBase64Capacity) {
            return false;
        }
        std::copy(kComment, kComment + sizeof(kComment) - 1, result.begin() + base64Length);
        const auto length = static_cast<std::size_t>(base64Length) + sizeof(kComment);
        result.resize(length);
        nulTerminatedKey->swap(result);
        return true;
    } catch (...) {
        return false;
    }
}

bool AdbRsaIdentity::exportPkcs8(std::vector<std::uint8_t>* plaintextPkcs8) const noexcept {
    if (plaintextPkcs8 == nullptr) { return false; }
    cleanse(plaintextPkcs8);
    if (key_ == nullptr) { return false; }
    EvpKeyPtr privateKey(EVP_PKEY_new(), EVP_PKEY_free);
    if (!privateKey || EVP_PKEY_set1_RSA(privateKey.get(), key_) != 1) { return false; }
    Pkcs8Ptr info(EVP_PKEY2PKCS8(privateKey.get()), PKCS8_PRIV_KEY_INFO_free);
    if (!info) { return false; }
    const int length = i2d_PKCS8_PRIV_KEY_INFO(info.get(), nullptr);
    if (length <= 0 || static_cast<std::size_t>(length) > kMaximumPkcs8Bytes) { return false; }
    try {
        plaintextPkcs8->resize(static_cast<std::size_t>(length));
        auto* cursor = plaintextPkcs8->data();
        if (i2d_PKCS8_PRIV_KEY_INFO(info.get(), &cursor) != length) {
            cleanse(plaintextPkcs8);
            return false;
        }
        return true;
    } catch (...) {
        cleanse(plaintextPkcs8);
        return false;
    }
}

}
