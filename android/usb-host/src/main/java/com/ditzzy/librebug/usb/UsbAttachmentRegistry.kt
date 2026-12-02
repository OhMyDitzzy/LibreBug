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

package com.ditzzy.librebug.usb

internal class UsbAttachmentRegistry {
    private var nextEpoch = 0L
    private val epochs = mutableMapOf<String, Long>()

    fun observe(deviceName: String): Long = epochs.getOrPut(deviceName, ::newEpoch)

    fun attached(deviceName: String): Attachment {
        val existing = epochs[deviceName]
        if (existing != null) return Attachment(existing, isNew = false)
        return Attachment(newEpoch().also { epochs[deviceName] = it }, isNew = true)
    }

    fun detached(deviceName: String): Boolean = epochs.remove(deviceName) != null

    fun retainPresent(deviceNames: Set<String>) {
        epochs.keys.retainAll(deviceNames)
    }

    private fun newEpoch(): Long = ++nextEpoch

    data class Attachment(val epoch: Long, val isNew: Boolean)
}
