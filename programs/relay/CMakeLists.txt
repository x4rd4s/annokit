# SPDX-License-Identifier: GPL-3.0-or-later
# The relay server (docs/relay.md): annokit::net's RelayServer as a program.

add_executable(annokit_relay main.cpp)
set_target_properties(annokit_relay PROPERTIES OUTPUT_NAME annokit-relay)
target_link_libraries(annokit_relay PRIVATE annokit::net)
annokit_set_warnings(annokit_relay)
