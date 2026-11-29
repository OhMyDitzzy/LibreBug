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

#include <array>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <iostream>
#include <string>
#include <unistd.h>

namespace {

int openFdCount() {
    DIR* directory = opendir("/proc/self/fd");
    if (directory == nullptr) {
        return -1;
    }
    int count = 0;
    while (const dirent* entry = readdir(directory)) {
        if (entry->d_name[0] != '.') {
            ++count;
        }
    }
    closedir(directory);
    return count;
}

bool checkLargeFileOffsets() {
    const char* temp = std::getenv("TMPDIR");
    std::string path = std::string(temp == nullptr ? "/tmp" : temp) + "/librebug-offset-XXXXXX";
    const int fd = mkstemp(path.data());
    if (fd < 0) {
        std::cerr << "Cannot create offset test file: " << std::strerror(errno) << '\n';
        return false;
    }
    unlink(path.c_str());
    // A sparse file exercises offsets beyond 4 GiB without allocating a full image.
    constexpr off_t offset = (off_t{1} << 32) + 123;
    const std::array<unsigned char, 4> marker{0x12, 0x34, 0x56, 0x78};
    std::array<unsigned char, 4> actual{};
    const bool valid = pwrite(fd, marker.data(), marker.size(), offset) == 4 &&
                       pread(fd, actual.data(), actual.size(), offset) == 4 &&
                       marker == actual && lseek(fd, 0, SEEK_END) == offset + 4;
    close(fd);
    return valid;
}

}

int main() {
    // Initialize process-wide state before measuring FD usage across context lifetimes.
    if (librebug::checkUsbRuntime() != 0) {
        std::cerr << "Cannot initialize libusb without device discovery\n";
        return 1;
    }
    const int before = openFdCount();
    for (int i = 0; i < 1000; ++i) {
        if (librebug::checkUsbRuntime() != 0) {
            std::cerr << "Repeated libusb initialization failed\n";
            return 1;
        }
    }
    if (before < 0 || before != openFdCount()) {
        std::cerr << "USB runtime context leaked file descriptors\n";
        return 1;
    }
    if (!checkLargeFileOffsets()) {
        std::cerr << "64-bit file offsets failed beyond 4 GiB\n";
        return 1;
    }
    char version[32];
    librebug::usbLibraryVersion(version, sizeof(version));
    std::cout << "Runtime passed: libusb " << version
              << ", 1000 context lifetimes, and offsets beyond 4 GiB\n";
    return 0;
}
