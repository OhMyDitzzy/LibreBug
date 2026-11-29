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

class UsbInterfaceSelectorTest {
    private val input = EndpointDescriptor(0x83, 2, 512)
    private val output = EndpointDescriptor(4, 2, 512)
    private val descriptor = InterfaceDescriptor(7, 2, 0xff, 0x42, 1, listOf(output, input))

    @Test fun preservesInterfaceNumberAlternateAndEndpointDirections() {
        assertEquals(UsbInterfaceSpec(7, 2, 0x83, 4, UsbProtocol.ADB), UsbInterfaceSelector.select(descriptor))
        assertEquals(UsbProtocol.FASTBOOT, UsbInterfaceSelector.select(descriptor.copy(protocol = 3))?.protocol)
    }

    @Test fun ignoresUnrelatedInterfacesOnCompositeDevices() {
        val faces = listOf(descriptor.copy(number = 0, deviceClass = 6), descriptor,
            descriptor.copy(number = 9, protocol = 3))
        assertEquals(listOf(7, 9), faces.mapNotNull(UsbInterfaceSelector::select).map { it.number })
    }

    @Test fun rejectsMalformedAndAmbiguousEndpoints() {
        val invalid = listOf(emptyList(), listOf(input), listOf(output), listOf(input, input),
            listOf(input, output, input.copy(address = 0x85)),
            listOf(input.copy(address = 0x80), output), listOf(input, output.copy(address = 0)),
            listOf(input.copy(packetSize = 0), output), listOf(input.copy(type = 3), output))
        invalid.forEach { assertNull(it.toString(), UsbInterfaceSelector.select(descriptor.copy(endpoints = it))) }
    }

    @Test fun rejectsUnsupportedClassSubclassProtocolAndIdentifiers() {
        listOf(descriptor.copy(deviceClass = 6), descriptor.copy(subclass = 1),
            descriptor.copy(protocol = 2), descriptor.copy(number = -1), descriptor.copy(number = 256),
            descriptor.copy(alternate = -1), descriptor.copy(alternate = 256)).forEach {
            assertNull(it.toString(), UsbInterfaceSelector.select(it))
        }
    }
}
