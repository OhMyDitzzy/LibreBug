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

import org.junit.Assert.*
import org.junit.Test

class UsbAttachmentRegistryTest {
    @Test fun duplicateAttachKeepsTheCurrentEpoch() {
        val registry = UsbAttachmentRegistry()
        val initial = registry.observe("/dev/bus/usb/001/004")
        assertEquals(UsbAttachmentRegistry.Attachment(initial, isNew = false),
            registry.attached("/dev/bus/usb/001/004"))
        assertEquals(initial, registry.observe("/dev/bus/usb/001/004"))
    }

    @Test fun detachAndReattachCreatesANewEpoch() {
        val registry = UsbAttachmentRegistry()
        val first = registry.observe("device")
        assertTrue(registry.detached("device"))
        val reattached = registry.attached("device")
        assertTrue(reattached.isNew)
        assertTrue(reattached.epoch > first)
    }

    @Test fun refreshRemovesStaleNamesWithoutChangingOtherEpochs() {
        val registry = UsbAttachmentRegistry()
        registry.observe("old")
        val current = registry.observe("current")
        registry.retainPresent(setOf("current"))
        assertEquals(UsbAttachmentRegistry.Attachment(current, false), registry.attached("current"))
        assertTrue(registry.attached("old").isNew)
    }
}
