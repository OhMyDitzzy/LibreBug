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

#pragma once

#include "protocol/adb_handshake.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

struct rsa_st;

namespace librebug {

constexpr std::size_t kAdbAndroidPublicKeySize = 524;

// Encode Android's wire format from public RSA-2048/e=65537 components.
bool encodeAdbAndroidPublicKey(const rsa_st* key,
    std::array<std::uint8_t, kAdbAndroidPublicKeySize>* output) noexcept;

class AdbRsaIdentity final : public AdbHostIdentity {
public:
    static std::unique_ptr<AdbRsaIdentity> generate() noexcept;
    static std::unique_ptr<AdbRsaIdentity> importPkcs8(const std::uint8_t* data,
                                                       std::size_t size) noexcept;

    ~AdbRsaIdentity() override;
    AdbRsaIdentity(const AdbRsaIdentity&) = delete;
    AdbRsaIdentity& operator=(const AdbRsaIdentity&) = delete;

    AdbIdentityResult signToken(const std::uint8_t* token, std::size_t size,
                                std::vector<std::uint8_t>* signature) noexcept override;
    bool publicKey(std::vector<std::uint8_t>* nulTerminatedKey) noexcept override;
    bool exportPkcs8(std::vector<std::uint8_t>* plaintextPkcs8) const noexcept;

private:
    explicit AdbRsaIdentity(rsa_st* key) noexcept : key_(key) {}
    static std::unique_ptr<AdbRsaIdentity> adopt(rsa_st* key) noexcept;

    rsa_st* key_ = nullptr;
};

}
