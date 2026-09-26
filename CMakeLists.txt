cmake_minimum_required(VERSION 3.25)
project(mip-concurrent LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(MIP_CONCURRENT_INSTALL_GIT_HOOKS
       "Point this checkout's core.hooksPath at the tracked .githooks/" ON)

# The git hooks live in .githooks/ under version control, so a fresh clone gets
# them for free -- but git only runs hooks from core.hooksPath, which is
# per-checkout config and cannot be tracked.  Configure sets it, since
# `cmake -B build` is the first thing anyone runs here.  Idempotent, and it
# never overwrites a value someone else set deliberately: only an unset
# hooksPath, or one already pointing at .githooks, is touched.
# EXISTS, not IS_DIRECTORY: in a linked worktree .git is a file.
if(MIP_CONCURRENT_INSTALL_GIT_HOOKS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/.git")
    find_package(Git QUIET)
    if(GIT_FOUND)
        execute_process(
            COMMAND "${GIT_EXECUTABLE}" config --get core.hooksPath
            WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
            OUTPUT_VARIABLE MIP_CONCURRENT_HOOKS_PATH
            OUTPUT_STRIP_TRAILING_WHITESPACE
            ERROR_QUIET)
        if(NOT MIP_CONCURRENT_HOOKS_PATH)
            execute_process(
                COMMAND "${GIT_EXECUTABLE}" config core.hooksPath .githooks
                WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}")
            message(STATUS "git hooks: core.hooksPath -> .githooks")
        elseif(NOT MIP_CONCURRENT_HOOKS_PATH STREQUAL ".githooks")
            message(WARNING
                "git hooks: core.hooksPath is '${MIP_CONCURRENT_HOOKS_PATH}', not '.githooks'. "
                "The tracked hooks under .githooks/ are NOT running. "
                "Fix with: git config core.hooksPath .githooks")
        endif()
    endif()
endif()

# Compiler cache.  The pre-push gate is a *clean* rebuild (`rm -rf build`), and
# once HiGHS is fetched that rebuild is dominated by the HiGHS tree; ccache
# keys on source content, so it gives the time back without weakening the
# clean-tree guarantee.  Must stay ahead of any FetchContent of HiGHS so its
# targets inherit the launcher.
option(MIP_CONCURRENT_CCACHE
       "Route compilation through ccache when it is installed" ON)
if(MIP_CONCURRENT_CCACHE)
    find_program(CCACHE_EXE ccache)
    if(CCACHE_EXE)
        set(CMAKE_C_COMPILER_LAUNCHER "${CCACHE_EXE}")
        set(CMAKE_CXX_COMPILER_LAUNCHER "${CCACHE_EXE}")
        message(STATUS "ccache: enabled (${CCACHE_EXE})")
    else()
        message(STATUS "ccache: not found, compiling without a cache")
    endif()
endif()

add_library(mip_concurrent INTERFACE)
target_include_directories(mip_concurrent INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/src)

# --- Tests ---
include(FetchContent)
FetchContent_Declare(Catch2
    GIT_REPOSITORY https://github.com/catchorg/Catch2.git
    GIT_TAG v3.7.1
    GIT_SHALLOW ON
)
FetchContent_MakeAvailable(Catch2)
list(APPEND CMAKE_MODULE_PATH ${catch2_SOURCE_DIR}/extras)
include(CTest)
include(Catch)

add_executable(mip_concurrent_tests
    tests/test_version.cpp
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(mip_concurrent_tests PRIVATE -Werror=unused-result -Werror=switch)
endif()
target_link_libraries(mip_concurrent_tests PRIVATE mip_concurrent Catch2::Catch2WithMain)

# Two registrations partitioning the suite on the reserved `[serial]` tag (see
# CLAUDE.md, Testing): timing-dependent cases run alone, everything else in
# parallel.  The specs are complements, so every case is registered once.
catch_discover_tests(mip_concurrent_tests
    TEST_SPEC "[serial]"
    TEST_LIST mip_concurrent_tests_SERIAL
    PROPERTIES RUN_SERIAL TRUE)
catch_discover_tests(mip_concurrent_tests
    TEST_SPEC "~[serial]"
    TEST_LIST mip_concurrent_tests_PARALLEL)

include(cmake/Lint.cmake)
