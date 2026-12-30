# SPDX-License-Identifier: Apache-2.0
#
# Run synosdk_dump on INPUT and require its stdout to equal EXPECTED byte for
# byte. Invoked by ctest:
#   cmake -DDUMP=... -DINPUT=... -DEXPECTED=... -P run_dump_golden.cmake
foreach(var DUMP INPUT EXPECTED)
    if(NOT DEFINED ${var})
        message(FATAL_ERROR "${var} is not set")
    endif()
endforeach()

execute_process(
    COMMAND ${DUMP} --accel-fs 4 --gyro-fs 2000
    INPUT_FILE ${INPUT}
    OUTPUT_VARIABLE actual
    ERROR_VARIABLE errors
    RESULT_VARIABLE status)
if(NOT status EQUAL 0)
    message(FATAL_ERROR "synosdk_dump exited with ${status}\n${errors}")
endif()

file(READ ${EXPECTED} expected)
if(NOT actual STREQUAL expected)
    file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/dump_actual.jsonl "${actual}")
    message(FATAL_ERROR
        "synosdk_dump output differs from ${EXPECTED}\n"
        "actual output written to ${CMAKE_CURRENT_BINARY_DIR}/dump_actual.jsonl")
endif()
string(REGEX MATCHALL "\n" lines "${actual}")
list(LENGTH lines count)
message(STATUS "synosdk_dump output matches (${count} lines)")
