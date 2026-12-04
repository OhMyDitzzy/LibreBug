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

package com.ditzzy.librebug.nativebridge

// Seconds at the Kotlin/JNI boundary; native code uses monotonic deadlines.
data class FastbootTimeouts(
    val dataSeconds: Int = 120,
    val flashSeconds: Int = 900,
    val totalSeconds: Int = 7200,
) {
    fun isValid(): Boolean = dataSeconds in 1..3600 && flashSeconds in 1..7200 &&
        totalSeconds in 1..86400 && totalSeconds >= dataSeconds && totalSeconds >= flashSeconds
}
