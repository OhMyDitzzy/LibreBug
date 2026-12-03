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

# Known answers must stay tied to the reviewed upstream and generated fixtures.
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/upstream.lock.json" fixture_lock)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/upstream.lock.json")
string(JSON fixture_count LENGTH "${fixture_lock}" files)
math(EXPR last_fixture "${fixture_count} - 1")
foreach(index RANGE 0 ${last_fixture})
    string(JSON path MEMBER "${fixture_lock}" files ${index})
    string(JSON expected GET "${fixture_lock}" files "${path}")
    set(fixture_path "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/${path}")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${fixture_path}")
    file(SHA256 "${fixture_path}" actual)
    if(NOT actual STREQUAL expected)
        message(FATAL_ERROR "Test fixture checksum mismatch: ${path}")
    endif()
endforeach()

add_executable(librebug_runtime_test runtime_test.cpp)
target_link_libraries(librebug_runtime_test PRIVATE librebug_core)
target_compile_options(librebug_runtime_test PRIVATE -Wall -Wextra -Wpedantic -Werror)
add_test(NAME native_runtime COMMAND librebug_runtime_test)

add_executable(librebug_usb_session_test usb_session_test.cpp)
target_link_libraries(librebug_usb_session_test PRIVATE librebug_core)
target_compile_options(librebug_usb_session_test PRIVATE -Wall -Wextra -Wpedantic -Werror)
add_test(NAME usb_session COMMAND librebug_usb_session_test)
set_tests_properties(usb_session PROPERTIES TIMEOUT 60)

add_executable(librebug_adb_packet_test adb_packet_test.cpp)
target_link_libraries(librebug_adb_packet_test PRIVATE librebug_core)
target_compile_options(librebug_adb_packet_test PRIVATE -Wall -Wextra -Wpedantic -Werror)
add_test(NAME adb_packet COMMAND librebug_adb_packet_test)

add_executable(librebug_adb_handshake_test adb_handshake_test.cpp)
target_link_libraries(librebug_adb_handshake_test PRIVATE librebug_core)
target_compile_options(librebug_adb_handshake_test PRIVATE -Wall -Wextra -Wpedantic -Werror)
add_test(NAME adb_handshake COMMAND librebug_adb_handshake_test)

add_executable(librebug_adb_rsa_identity_test adb_rsa_identity_test.cpp)
target_link_libraries(librebug_adb_rsa_identity_test PRIVATE librebug_core)
target_compile_options(librebug_adb_rsa_identity_test PRIVATE -Wall -Wextra -Wpedantic -Werror)
add_test(NAME adb_rsa_identity COMMAND librebug_adb_rsa_identity_test)

add_executable(librebug_adb_stream_test adb_stream_test.cpp)
target_link_libraries(librebug_adb_stream_test PRIVATE librebug_core)
target_compile_options(librebug_adb_stream_test PRIVATE -Wall -Wextra -Wpedantic -Werror)
add_test(NAME adb_stream COMMAND librebug_adb_stream_test)

add_executable(librebug_adb_usb_transport_test adb_usb_transport_test.cpp)
target_link_libraries(librebug_adb_usb_transport_test PRIVATE librebug_core)
target_compile_options(librebug_adb_usb_transport_test PRIVATE -Wall -Wextra -Wpedantic -Werror)
add_test(NAME adb_usb_transport COMMAND librebug_adb_usb_transport_test)
set_tests_properties(adb_usb_transport PROPERTIES TIMEOUT 20)

add_executable(librebug_adb_handshake_worker_test adb_handshake_worker_test.cpp)
target_link_libraries(librebug_adb_handshake_worker_test PRIVATE librebug_core)
target_compile_options(librebug_adb_handshake_worker_test PRIVATE -Wall -Wextra -Wpedantic -Werror)
add_test(NAME adb_handshake_worker COMMAND librebug_adb_handshake_worker_test)
set_tests_properties(adb_handshake_worker PROPERTIES TIMEOUT 10)

add_executable(librebug_adb_channels_test adb_channels_test.cpp)
target_link_libraries(librebug_adb_channels_test PRIVATE librebug_core)
target_compile_options(librebug_adb_channels_test PRIVATE -Wall -Wextra -Wpedantic -Werror)
add_test(NAME adb_channels COMMAND librebug_adb_channels_test)
set_tests_properties(adb_channels PROPERTIES TIMEOUT 10)

add_executable(librebug_adb_channel_worker_test adb_channel_worker_test.cpp)
target_link_libraries(librebug_adb_channel_worker_test PRIVATE librebug_core)
target_compile_options(librebug_adb_channel_worker_test PRIVATE -Wall -Wextra -Wpedantic -Werror)
add_test(NAME adb_channel_worker COMMAND librebug_adb_channel_worker_test)
set_tests_properties(adb_channel_worker PROPERTIES TIMEOUT 30)

add_executable(librebug_adb_shell_test adb_shell_test.cpp)
target_link_libraries(librebug_adb_shell_test PRIVATE librebug_core)
target_compile_options(librebug_adb_shell_test PRIVATE -Wall -Wextra -Wpedantic -Werror)
add_test(NAME adb_shell COMMAND librebug_adb_shell_test)
set_tests_properties(adb_shell PROPERTIES TIMEOUT 10)

add_executable(librebug_fastboot_test fastboot_test.cpp)
target_link_libraries(librebug_fastboot_test PRIVATE librebug_core)
target_compile_options(librebug_fastboot_test PRIVATE -Wall -Wextra -Wpedantic -Werror)
add_test(NAME fastboot COMMAND librebug_fastboot_test)
set_tests_properties(fastboot PROPERTIES TIMEOUT 30)
