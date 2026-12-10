# `mip-concurrent --version` exits 0 and prints exactly
# `mip-concurrent <kVersion>`, kVersion read from src/version.h (the
# cli_version ctest test).
#
# Usage: cmake -DSOLVE=<mip-concurrent> -DVERSION_HEADER=<src/version.h>
#              -P cli_version.cmake

# Read whole: file(STRINGS) would split the C++ line at its `;`.
file(READ "${VERSION_HEADER}" header)
if(NOT header MATCHES "kVersion = \"([0-9]+\\.[0-9]+\\.[0-9]+)\"")
    message(FATAL_ERROR "No kVersion in ${VERSION_HEADER}")
endif()
set(expected "mip-concurrent ${CMAKE_MATCH_1}\n")

execute_process(COMMAND "${SOLVE}" --version
    OUTPUT_VARIABLE output
    ERROR_VARIABLE error
    RESULT_VARIABLE result)
if(NOT result EQUAL 0)
    message(FATAL_ERROR "${SOLVE} --version exited with ${result}: ${error}")
endif()
if(NOT output STREQUAL expected)
    message(FATAL_ERROR "${SOLVE} --version printed '${output}', not '${expected}'")
endif()
