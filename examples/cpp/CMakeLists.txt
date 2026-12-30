# SPDX-License-Identifier: Apache-2.0
#
# Examples for the C++ SDK. Two ways to build them:
#
#   as part of the SDK build:   cmake -S cpp -B build -DSYNOSDK_BUILD_EXAMPLES=ON
#   against an installed SDK:   cmake -S examples/cpp -B build-examples \
#                                     -DCMAKE_PREFIX_PATH=<install prefix>
cmake_minimum_required(VERSION 3.16)

if(NOT TARGET synosdk::synosdk)
    project(synosdk_examples LANGUAGES CXX)
    find_package(synosdk REQUIRED)
endif()

add_executable(print_imu print_imu.cpp)
target_link_libraries(print_imu PRIVATE synosdk::synosdk)
target_compile_features(print_imu PRIVATE cxx_std_17)
