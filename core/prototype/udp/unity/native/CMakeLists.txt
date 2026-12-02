# SPDX-License-Identifier: MPL-2.0
# Shared-library build of the C-ABI UDP client for Unity (Android arm64 / Windows x64).
# Uses the bundled libsodium backend; no OpenSSL needed.
cmake_minimum_required(VERSION 3.20)
project(zlink_udp_client_shared LANGUAGES C CXX)
set(UDP_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../..")
set(YJ "${UDP_DIR}/external/yojimbo")
file(GLOB YJ_CPP "${YJ}/source/*.cpp")
set(ZLINK_UDP_CLIENT_SRC "${UDP_DIR}/client/client.cpp" CACHE FILEPATH "client.cpp to build (override to test a patched copy)")
add_library(zlink_udp_client SHARED
    "${ZLINK_UDP_CLIENT_SRC}" ${YJ_CPP}
    "${YJ}/tlsf/tlsf.c" "${YJ}/netcode/netcode.c" "${YJ}/reliable/reliable.c")
add_library(zlink_udp_sodium_probe OBJECT "${YJ}/sodium/sodium.c") # measured only, not linked
target_include_directories(zlink_udp_sodium_probe PRIVATE "${YJ}/sodium")
set_target_properties(zlink_udp_sodium_probe PROPERTIES EXCLUDE_FROM_ALL ON)
target_sources(zlink_udp_client PRIVATE "${YJ}/sodium/sodium.c")
target_include_directories(zlink_udp_client PRIVATE
    "${UDP_DIR}/client/include" "${UDP_DIR}/server" "${UDP_DIR}/../../external/boost"
    "${YJ}" "${YJ}/include" "${YJ}/netcode" "${YJ}/reliable" "${YJ}/serialize" "${YJ}/tlsf" "${YJ}/sodium")
set_target_properties(zlink_udp_client PROPERTIES LINKER_LANGUAGE CXX)
target_compile_features(zlink_udp_client PRIVATE cxx_std_17)
target_compile_definitions(zlink_udp_client PRIVATE NETCODE_ENABLE_TESTS=0 RELIABLE_ENABLE_TESTS=0)
set_source_files_properties("${YJ}/sodium/sodium.c" PROPERTIES COMPILE_OPTIONS
    "$<IF:$<C_COMPILER_ID:MSVC>,/w,-w>")
if(WIN32)
    target_sources(zlink_udp_client PRIVATE zlink_udp_client.def)
    target_compile_definitions(zlink_udp_client PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX WIN32_LEAN_AND_MEAN NOUSER _WIN32_WINNT=0x0A00)
    target_link_libraries(zlink_udp_client PRIVATE ws2_32 iphlpapi)
elseif(ANDROID)
    target_compile_options(zlink_udp_client PRIVATE -ffunction-sections -fdata-sections)
    target_link_options(zlink_udp_client PRIVATE --driver-mode=g++ -Wl,-z,max-page-size=16384 -Wl,--gc-sections
        -Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/exports.map)
    target_link_libraries(zlink_udp_client PRIVATE log m)
endif()

# Native stand-in probe (no Unity), same behaviour as the Unity test app.
add_executable(device_probe probe/device_probe.c)
set_target_properties(device_probe PROPERTIES EXCLUDE_FROM_ALL ON)
target_include_directories(device_probe PRIVATE "${UDP_DIR}/client/include")
target_link_libraries(device_probe PRIVATE zlink_udp_client)
