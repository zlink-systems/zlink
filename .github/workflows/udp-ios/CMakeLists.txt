# SPDX-License-Identifier: MPL-2.0
# Workflow-only build of the UDP prototype C-ABI client as a STATIC library for iOS (issue #3816 criterion 2, iOS part).
# Mirrors core/prototype/udp/unity/native/CMakeLists.txt (which is SHARED-only) without modifying prototype files.
# Pass -DZLINK_UDP_DIR=<path to core/prototype/udp or core/udp>.
cmake_minimum_required(VERSION 3.20)
project(zlink_udp_client_ios LANGUAGES C CXX)
set(UDP_DIR "${ZLINK_UDP_DIR}" CACHE PATH "UDP prototype directory")
set(YJ "${UDP_DIR}/external/yojimbo")
file(GLOB YJ_CPP "${YJ}/source/*.cpp")
add_library(zlink_udp_client STATIC
    "${UDP_DIR}/client/client.cpp" ${YJ_CPP}
    "${YJ}/tlsf/tlsf.c" "${YJ}/netcode/netcode.c" "${YJ}/reliable/reliable.c" "${YJ}/sodium/sodium.c")
target_include_directories(zlink_udp_client PRIVATE
    "${UDP_DIR}/client/include" "${UDP_DIR}/server" "${UDP_DIR}/../../external/boost"
    "${YJ}" "${YJ}/include" "${YJ}/netcode" "${YJ}/reliable" "${YJ}/serialize" "${YJ}/tlsf" "${YJ}/sodium")
target_compile_features(zlink_udp_client PRIVATE cxx_std_17)
target_compile_definitions(zlink_udp_client PRIVATE NETCODE_ENABLE_TESTS=0 RELIABLE_ENABLE_TESTS=0)
target_compile_options(zlink_udp_client PRIVATE -ffunction-sections -fdata-sections)
set_source_files_properties("${YJ}/sodium/sodium.c" PROPERTIES COMPILE_OPTIONS "-w")
# Native stand-in probe (no Unity): the same file the Android/Windows device runs use.
add_executable(device_probe "${UDP_DIR}/unity/native/probe/device_probe.c")
set_target_properties(device_probe PROPERTIES MACOSX_BUNDLE OFF)
target_include_directories(device_probe PRIVATE "${UDP_DIR}/client/include")
target_link_libraries(device_probe PRIVATE zlink_udp_client c++)
target_link_options(device_probe PRIVATE -Wl,-dead_strip)
