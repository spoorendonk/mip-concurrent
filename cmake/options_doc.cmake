# docs/options.md carries `mip-concurrent --help` verbatim between two marker
# lines.  MODE=check (the options_doc ctest test) fails when the block differs
# from what this build's mip-concurrent prints; MODE=update (the
# mip_concurrent_options_doc_update target) rewrites the block in place,
# leaving the prose around it alone.
#
# Usage: cmake -DSOLVE=<mip-concurrent> -DDOC=<docs/options.md> -DMODE=check|update
#              [-DWORK_DIR=<dir for check's diff files>] -P options_doc.cmake
#
# WORK_DIR defaults to the directory the script runs in.

if(NOT WORK_DIR)
    set(WORK_DIR "${CMAKE_CURRENT_BINARY_DIR}")
endif()

set(begin_marker "<!-- mip-concurrent --help: begin -->\n")
set(end_marker "<!-- mip-concurrent --help: end -->")

execute_process(COMMAND "${SOLVE}" --help
    OUTPUT_VARIABLE help
    RESULT_VARIABLE help_result)
if(NOT help_result EQUAL 0)
    message(FATAL_ERROR "${SOLVE} --help exited with ${help_result}")
endif()
set(block "${begin_marker}```text\n${help}```\n${end_marker}")

if(NOT EXISTS "${DOC}")
    message(FATAL_ERROR "${DOC} is missing")
endif()
file(READ "${DOC}" doc)
string(FIND "${doc}" "${begin_marker}" begin_pos)
string(FIND "${doc}" "${end_marker}" end_pos)
if(begin_pos EQUAL -1 OR end_pos EQUAL -1 OR end_pos LESS begin_pos)
    message(FATAL_ERROR "${DOC} lacks the marker lines around the help block")
endif()
string(LENGTH "${end_marker}" end_length)
math(EXPR block_length "${end_pos} + ${end_length} - ${begin_pos}")
string(SUBSTRING "${doc}" ${begin_pos} ${block_length} committed)

if(MODE STREQUAL "update")
    string(SUBSTRING "${doc}" 0 ${begin_pos} head)
    math(EXPR tail_pos "${begin_pos} + ${block_length}")
    string(SUBSTRING "${doc}" ${tail_pos} -1 tail)
    file(WRITE "${DOC}" "${head}${block}${tail}")
elseif(MODE STREQUAL "check")
    if(NOT committed STREQUAL block)
        # For the diff, in the build tree.
        set(expected "${WORK_DIR}/options_doc.expected")
        set(actual "${WORK_DIR}/options_doc.committed")
        file(WRITE "${expected}" "${block}\n")
        file(WRITE "${actual}" "${committed}\n")
        execute_process(COMMAND diff -u "${actual}" "${expected}")
        message(FATAL_ERROR "${DOC} is out of date with mip-concurrent --help: "
                            "build the mip_concurrent_options_doc_update target and commit it")
    endif()
else()
    message(FATAL_ERROR "MODE must be check or update, not '${MODE}'")
endif()
