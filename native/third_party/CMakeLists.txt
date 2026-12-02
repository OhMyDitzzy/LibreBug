#[[
Copyright (C) 2026 OhMyDitzzy & LibreBug contributors.
SPDX-License-Identifier: GPL-3.0-or-later

This file is part of LibreBug.

LibreBug is free software: you can redistribute it and/or modify it
under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

LibreBug is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with LibreBug. If not, see <https://www.gnu.org/licenses/>.
]]

include(CheckSymbolExists)
find_package(Threads REQUIRED)

# Verify vendored files before compiling to catch changes missing from the lock manifest.
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/upstream.lock.json" upstream_lock)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/upstream.lock.json")
string(JSON source_count LENGTH "${upstream_lock}" dependencies 0 files)
math(EXPR last_source "${source_count} - 1")
foreach(index RANGE 0 ${last_source})
    string(JSON path MEMBER "${upstream_lock}" dependencies 0 files ${index})
    string(JSON expected GET "${upstream_lock}" dependencies 0 files "${path}")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/libusb/${path}")
    file(SHA256 "${CMAKE_CURRENT_SOURCE_DIR}/libusb/${path}" actual)
    if(NOT actual STREQUAL expected)
        message(FATAL_ERROR "Vendored libusb checksum mismatch: ${path}")
    endif()
endforeach()

string(JSON boringssl_archive GET "${upstream_lock}" dependencies 2 archive)
string(JSON boringssl_sha256 GET "${upstream_lock}" dependencies 2 archive_sha256)
set(boringssl_archive_path "${CMAKE_CURRENT_SOURCE_DIR}/${boringssl_archive}")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${boringssl_archive_path}")
file(SHA256 "${boringssl_archive_path}" boringssl_actual_sha256)
if(NOT boringssl_actual_sha256 STREQUAL boringssl_sha256)
    message(FATAL_ERROR "Vendored BoringSSL archive checksum mismatch")
endif()

set(boringssl_source_dir "${CMAKE_CURRENT_BINARY_DIR}/_deps/boringssl-${boringssl_sha256}")
if(NOT EXISTS "${boringssl_source_dir}/CMakeLists.txt")
    file(MAKE_DIRECTORY "${boringssl_source_dir}")
    file(ARCHIVE_EXTRACT INPUT "${boringssl_archive_path}" DESTINATION "${boringssl_source_dir}")
endif()

set(BUILD_TESTING OFF)
add_subdirectory("${boringssl_source_dir}" "${CMAKE_CURRENT_BINARY_DIR}/boringssl-build" EXCLUDE_FROM_ALL)

add_library(librebug_usb STATIC
    libusb/libusb/core.c
    libusb/libusb/descriptor.c
    libusb/libusb/hotplug.c
    libusb/libusb/io.c
    libusb/libusb/strerror.c
    libusb/libusb/sync.c
    libusb/libusb/os/linux_usbfs.c
    libusb/libusb/os/linux_netlink.c
    libusb/libusb/os/events_posix.c
    libusb/libusb/os/threads_posix.c)
target_include_directories(librebug_usb SYSTEM PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/libusb/libusb")
target_include_directories(librebug_usb PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/libusb/android")
target_link_libraries(librebug_usb PUBLIC Threads::Threads)

# Host tests on Termux also need Android's log library when linking against bionic.
check_symbol_exists(__ANDROID__ "" LIBREBUG_ANDROID_LIBC)
if(LIBREBUG_ANDROID_LIBC)
    target_link_libraries(librebug_usb PUBLIC log)
endif()
