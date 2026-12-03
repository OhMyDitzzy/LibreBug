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

#include <array>
#include <cstdint>

namespace librebug::test {

// Independently specified wire bytes, checked against AOSP shell_protocol.h and
// daemon/shell_service.cpp at ce023afef190b0cea7f8939e9dd5ee3ee79b137b.
// No upstream source is copied into this fixture.
inline constexpr std::array<std::uint8_t, 22> kShellV2Transcript{
    1, 3, 0, 0, 0, 'o', 'u', 't',
    2, 3, 0, 0, 0, 'e', 'r', 'r',
    3, 1, 0, 0, 0, 7,
};
inline constexpr std::array<std::uint8_t, 5> kShellV2CloseStdin{4, 0, 0, 0, 0};
inline constexpr std::array<std::uint8_t, 6> kShellV2Interrupt{0, 1, 0, 0, 0, 3};
inline constexpr std::array<std::uint8_t, 6> kShellV2PtyEof{0, 1, 0, 0, 0, 4};
inline constexpr std::array<std::uint8_t, 15> kShellV2InitialSize{
    5, 10, 0, 0, 0, '2', '4', 'x', '8', '0', ',', '0', 'x', '0', 0,
};

}
