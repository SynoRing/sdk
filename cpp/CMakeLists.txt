# SPDX-License-Identifier: Apache-2.0
cmake_minimum_required(VERSION 3.16)

project(synosdk
    VERSION 0.1.0
    DESCRIPTION "C++17 SDK for the SynoRing smart ring"
    LANGUAGES C CXX)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    set(SYNOSDK_TOP_LEVEL ON)
else()
    set(SYNOSDK_TOP_LEVEL OFF)
endif()

option(SYNOSDK_BUILD_TESTS "Build the unit tests (run with ctest)" ${SYNOSDK_TOP_LEVEL})
option(SYNOSDK_BUILD_TOOLS "Build the synosdk_dump frame-dump tool" ${SYNOSDK_TOP_LEVEL})
option(SYNOSDK_BUILD_EXAMPLES "Build the programs in examples/cpp" OFF)
option(SYNOSDK_INSTALL "Generate install rules and the CMake package" ${SYNOSDK_TOP_LEVEL})
option(SYNOSDK_SANITIZE "Build with AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
option(SYNOSDK_WERROR "Treat compiler warnings as errors" OFF)

# The BlueZ (D-Bus, sd-bus) backend exists on Linux only.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    option(SYNOSDK_BLUEZ "Build the Linux BLE backend (BlueZ over D-Bus, needs libsystemd)" ON)
else()
    set(SYNOSDK_BLUEZ OFF CACHE BOOL
        "Build the Linux BLE backend (BlueZ over D-Bus, needs libsystemd)" FORCE)
endif()

if(SYNOSDK_TOP_LEVEL AND NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
endif()

find_package(Threads REQUIRED)

# --- warnings and sanitizers, applied to everything this project builds -----

add_library(synosdk_build_flags INTERFACE)
if(MSVC)
    target_compile_options(synosdk_build_flags INTERFACE /W4)
    if(SYNOSDK_WERROR)
        target_compile_options(synosdk_build_flags INTERFACE /WX)
    endif()
else()
    target_compile_options(synosdk_build_flags INTERFACE -Wall -Wextra -Wpedantic)
    if(SYNOSDK_WERROR)
        target_compile_options(synosdk_build_flags INTERFACE -Werror)
    endif()
endif()
if(SYNOSDK_SANITIZE)
    if(MSVC)
        message(FATAL_ERROR "SYNOSDK_SANITIZE supports GCC and Clang only")
    endif()
    target_compile_options(synosdk_build_flags INTERFACE
        -fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer)
    target_link_options(synosdk_build_flags INTERFACE -fsanitize=address,undefined)
endif()

# --- library -----------------------------------------------------------------

set(SYNOSDK_NANOPB_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/nanopb)

add_library(synosdk
    src/clock.cpp
    src/codec.cpp
    src/common.cpp
    src/default_transport.cpp
    src/ring.cpp
    src/session.cpp
    src/generated/synoring.pb.c
    ${SYNOSDK_NANOPB_DIR}/pb_common.c
    ${SYNOSDK_NANOPB_DIR}/pb_decode.c
    ${SYNOSDK_NANOPB_DIR}/pb_encode.c)
add_library(synosdk::synosdk ALIAS synosdk)

target_compile_features(synosdk PUBLIC cxx_std_17)
set_target_properties(synosdk PROPERTIES
    CXX_EXTENSIONS OFF
    C_STANDARD 11
    C_EXTENSIONS OFF
    POSITION_INDEPENDENT_CODE ON
    VERSION ${PROJECT_VERSION}
    SOVERSION ${PROJECT_VERSION_MAJOR})

target_include_directories(synosdk
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/src/generated
        ${SYNOSDK_NANOPB_DIR})

# nanopb is a private implementation detail: its symbols are renamed (see
# src/synosdk_pb_system.h) so that an application's own nanopb cannot clash.
target_compile_definitions(synosdk PRIVATE PB_SYSTEM_HEADER="synosdk_pb_system.h")

if(NOT MSVC)
    # Timestamps and unit conversion must match the other SDK implementations
    # bit for bit: no fused multiply-add.
    target_compile_options(synosdk PRIVATE -ffp-contract=off)
endif()

target_link_libraries(synosdk
    PUBLIC Threads::Threads
    PRIVATE $<BUILD_INTERFACE:synosdk_build_flags>)
if(SYNOSDK_SANITIZE)
    # Whatever links an instrumented synosdk from this build tree (examples, a
    # parent project) needs the sanitizer runtime too.
    target_link_options(synosdk INTERFACE $<BUILD_INTERFACE:-fsanitize=address,undefined>)
endif()

if(SYNOSDK_BLUEZ)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(SYNOSDK_SYSTEMD REQUIRED IMPORTED_TARGET libsystemd)
    target_sources(synosdk PRIVATE src/bluez/bluez_transport.cpp)
    target_compile_definitions(synosdk PRIVATE SYNOSDK_HAVE_BLUEZ=1)
    target_link_libraries(synosdk PRIVATE PkgConfig::SYNOSDK_SYSTEMD)
endif()

# --- tools, tests, examples --------------------------------------------------

if(SYNOSDK_BUILD_TOOLS)
    add_executable(synosdk_dump tools/synosdk_dump.cpp)
    target_link_libraries(synosdk_dump PRIVATE synosdk::synosdk synosdk_build_flags)
endif()

if(SYNOSDK_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

if(SYNOSDK_BUILD_EXAMPLES)
    add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../examples/cpp
                     ${CMAKE_CURRENT_BINARY_DIR}/examples)
endif()

# --- install and package config ----------------------------------------------

if(SYNOSDK_INSTALL)
    include(GNUInstallDirs)
    include(CMakePackageConfigHelpers)

    install(TARGETS synosdk
        EXPORT synosdkTargets
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
    install(DIRECTORY include/synosdk DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
    install(FILES third_party/nanopb/LICENSE.txt
        DESTINATION ${CMAKE_INSTALL_DATADIR}/licenses/synosdk
        RENAME nanopb-LICENSE.txt)
    if(SYNOSDK_BUILD_TOOLS)
        install(TARGETS synosdk_dump RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
    endif()

    set(SYNOSDK_CONFIG_DIR ${CMAKE_INSTALL_LIBDIR}/cmake/synosdk)
    install(EXPORT synosdkTargets
        NAMESPACE synosdk::
        DESTINATION ${SYNOSDK_CONFIG_DIR})
    configure_package_config_file(
        cmake/synosdkConfig.cmake.in
        ${CMAKE_CURRENT_BINARY_DIR}/synosdkConfig.cmake
        INSTALL_DESTINATION ${SYNOSDK_CONFIG_DIR})
    write_basic_package_version_file(
        ${CMAKE_CURRENT_BINARY_DIR}/synosdkConfigVersion.cmake
        VERSION ${PROJECT_VERSION}
        COMPATIBILITY SameMinorVersion)
    install(FILES
        ${CMAKE_CURRENT_BINARY_DIR}/synosdkConfig.cmake
        ${CMAKE_CURRENT_BINARY_DIR}/synosdkConfigVersion.cmake
        DESTINATION ${SYNOSDK_CONFIG_DIR})
endif()
