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

cmake_minimum_required(VERSION 3.22.1)
project(librebug LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_C_VISIBILITY_PRESET hidden)
set(CMAKE_CXX_VISIBILITY_PRESET hidden)
set(CMAKE_VISIBILITY_INLINES_HIDDEN ON)

option(LIBREBUG_BUILD_JNI "Build the Android JNI entry point" ${ANDROID})
option(LIBREBUG_BUILD_TESTS "Build native runtime tests" OFF)

# Vendor code also needs 64-bit offsets when it reads image files.
add_compile_definitions(_FILE_OFFSET_BITS=64)
add_subdirectory(third_party)

add_library(librebug_core STATIC
    core/native_runtime.cpp
    protocol/adb_channels.cpp
    protocol/adb_handshake.cpp
    protocol/adb_packet.cpp
    protocol/adb_rsa_identity.cpp
    protocol/adb_shell.cpp
    protocol/adb_stream.cpp
    protocol/fastboot.cpp
    transport/adb_channel_worker.cpp
    transport/adb_handshake_worker.cpp
    transport/adb_service_operation.cpp
    transport/adb_usb_transport.cpp
    transport/fastboot_getvar_operation.cpp
    transport/usb_session.cpp)
target_include_directories(librebug_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(librebug_core PUBLIC librebug_usb crypto)
target_compile_options(librebug_core PRIVATE -Wall -Wextra -Wpedantic -Werror)

if(LIBREBUG_BUILD_JNI)
    if(NOT ANDROID)
        find_package(JNI REQUIRED)
    endif()
    add_library(librebug SHARED jni/android/native_bridge.cpp)
    target_link_libraries(librebug PRIVATE librebug_core)
    if(NOT ANDROID)
        target_include_directories(librebug PRIVATE ${JNI_INCLUDE_DIRS})
    endif()
    target_compile_options(librebug PRIVATE -Wall -Wextra -Wpedantic -Werror)
    target_link_options(librebug PRIVATE
        "-Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/jni/exports.map"
        -Wl,--no-undefined -Wl,-z,relro -Wl,-z,now)
    set_property(TARGET librebug APPEND PROPERTY LINK_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/jni/exports.map")
endif()

if(LIBREBUG_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
