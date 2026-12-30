# SPDX-License-Identifier: Apache-2.0

add_executable(synosdk_tests
    test_main.cpp
    test_clock.cpp
    test_codec.cpp
    test_quaternion.cpp
    test_queue.cpp
    test_session.cpp)
target_link_libraries(synosdk_tests PRIVATE synosdk::synosdk synosdk_build_flags)
# Internal headers under test (bounded queue, statistics) and the dump format.
target_include_directories(synosdk_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${PROJECT_SOURCE_DIR}/src
    ${PROJECT_SOURCE_DIR}/tools)

# One ctest entry per suite; `synosdk_tests --list` shows the individual cases.
foreach(suite clock codec quaternion queue session)
    add_test(NAME synosdk.${suite} COMMAND synosdk_tests ${suite})
    set_tests_properties(synosdk.${suite} PROPERTIES TIMEOUT 120)
endforeach()

# End-to-end check of the synosdk_dump executable against the decode vectors
# shared by every SDK in this repository (conformance/decode at the root).
set(SYNOSDK_CONFORMANCE_DIR ${PROJECT_SOURCE_DIR}/../conformance/decode)
if(SYNOSDK_BUILD_TOOLS AND EXISTS ${SYNOSDK_CONFORMANCE_DIR})
    foreach(vectors edge generated)
        add_test(NAME synosdk.dump_${vectors}
            COMMAND ${CMAKE_COMMAND}
                -DDUMP=$<TARGET_FILE:synosdk_dump>
                -DINPUT=${SYNOSDK_CONFORMANCE_DIR}/${vectors}.txt
                -DEXPECTED=${SYNOSDK_CONFORMANCE_DIR}/${vectors}.expected.jsonl
                -P ${CMAKE_CURRENT_SOURCE_DIR}/run_dump_golden.cmake)
        set_tests_properties(synosdk.dump_${vectors} PROPERTIES TIMEOUT 60)
    endforeach()
endif()
