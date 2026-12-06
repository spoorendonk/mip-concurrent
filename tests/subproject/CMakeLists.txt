# Configure-only check that mip-concurrent as a FetchContent subproject
# defines its library targets and registers nothing else: no executable,
# tests, lint or docs gates, bench tests, git hooks or wheel.  The build runs
# it with FETCHCONTENT_SOURCE_DIR_MIP_CONCURRENT at this checkout and the
# main tree's fetched mip-heuristics and HiGHS, so nothing is cloned or
# compiled.
cmake_minimum_required(VERSION 3.25)
project(mip_concurrent_subproject LANGUAGES C CXX)

include(FetchContent)
FetchContent_Declare(mip_concurrent
    GIT_REPOSITORY https://github.com/spoorendonk/mip-concurrent.git
    GIT_TAG main)
FetchContent_MakeAvailable(mip_concurrent)

foreach(_target mip_concurrent::mip_concurrent mip_concurrent::race highs::highs)
    if(NOT TARGET ${_target})
        message(FATAL_ERROR "subproject: no target ${_target}")
    endif()
endforeach()
get_property(_targets DIRECTORY "${mip_concurrent_SOURCE_DIR}" PROPERTY BUILDSYSTEM_TARGETS)
list(SORT _targets)
if(NOT _targets STREQUAL "mip_concurrent;mip_concurrent_highs")
    message(FATAL_ERROR "subproject: targets beyond the libraries: ${_targets}")
endif()
get_property(_tests DIRECTORY "${mip_concurrent_SOURCE_DIR}" PROPERTY TESTS)
if(_tests)
    message(FATAL_ERROR "subproject: tests registered: ${_tests}")
endif()
if(MIP_CONCURRENT_BUILD_TESTS OR MIP_CONCURRENT_INSTALL_GIT_HOOKS)
    message(FATAL_ERROR "subproject: tests or git hooks on by default")
endif()
if(DEFINED catch2_SOURCE_DIR)
    message(FATAL_ERROR "subproject: Catch2 fetched")
endif()
