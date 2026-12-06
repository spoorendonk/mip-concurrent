# ctest's cpp_consumer: runs PROGRAM on MODEL and fails unless it exits 0
# having proved OBJECTIVE optimal.
execute_process(COMMAND "${PROGRAM}" "${MODEL}" OUTPUT_VARIABLE _output RESULT_VARIABLE _status)
message("${_output}")
if(NOT _status EQUAL 0)
    message(FATAL_ERROR "cpp_consumer: exit status ${_status}")
endif()
if(NOT _output MATCHES "status optimal\nobjective ${OBJECTIVE}\n")
    message(FATAL_ERROR "cpp_consumer: no proof of objective ${OBJECTIVE}")
endif()
