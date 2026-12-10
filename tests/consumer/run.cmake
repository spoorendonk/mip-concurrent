# ctest's cpp_consumer: runs PROGRAM on MODEL and fails unless it exits 0
# having proved OBJECTIVE optimal. The printed objective passes within a
# relative 1e-9 of OBJECTIVE, not only as its exact text: which seat wins the
# race decides the last digits (one can end 1e-14 relative off and print them).
# PYTHON compares the two numbers, which CMake cannot.
#
# With OUTPUT_FILE, it checks that file's text instead of running PROGRAM: the
# cpp_consumer_check_* tests run the check itself on canned outputs.
if(DEFINED OUTPUT_FILE)
    file(READ "${OUTPUT_FILE}" _output)
else()
    execute_process(COMMAND "${PROGRAM}" "${MODEL}" OUTPUT_VARIABLE _output RESULT_VARIABLE _status)
    message("${_output}")
    if(NOT _status EQUAL 0)
        message(FATAL_ERROR "cpp_consumer: exit status ${_status}")
    endif()
endif()
if(NOT _output MATCHES "status optimal\nobjective ([^\n]+)\n")
    message(FATAL_ERROR "cpp_consumer: no proof of optimality")
endif()
set(_objective "${CMAKE_MATCH_1}")
execute_process(
    COMMAND "${PYTHON}" -I -c [[
import math, sys
sys.exit(not math.isclose(float(sys.argv[1]), float(sys.argv[2]), rel_tol=1e-9))
]] "${_objective}" "${OBJECTIVE}"
    RESULT_VARIABLE _close)
if(NOT _close EQUAL 0)
    message(FATAL_ERROR "cpp_consumer: objective ${_objective}, not ${OBJECTIVE}")
endif()
