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
