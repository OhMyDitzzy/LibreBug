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

#include <libusb.h>
#include <cstdio>
#include <sys/types.h>

#if defined(__ANDROID__) && __ANDROID_API__ < 24
#error "LibreBug requires Android API 24 or newer"
#endif

static_assert(sizeof(off_t) == 8, "Native file offsets must support multi-gigabyte images");

namespace librebug {

int checkUsbRuntime() noexcept {
    libusb_context* context = nullptr;
    const libusb_init_option options[] = {
        {LIBUSB_OPTION_NO_DEVICE_DISCOVERY, {0}},
    };
    // Android grants access per USB device, so the runtime probe must not enumerate them.
    const int result = libusb_init_context(&context, options, 1);
    if (result == LIBUSB_SUCCESS) {
        libusb_exit(context);
    }
    return result;
}

void usbLibraryVersion(char* buffer, unsigned int size) noexcept {
    // Read the linked library's version so diagnostics match the native binary.
    const libusb_version* version = libusb_get_version();
    std::snprintf(buffer, size, "%u.%u.%u", version->major, version->minor, version->micro);
}

}
