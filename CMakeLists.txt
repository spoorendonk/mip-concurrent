cmake_minimum_required(VERSION 3.25)
# The one version: `kVersion` in src/version.h, which the project, the CMake
# package's version file and the wheel (pyproject.toml's regex) all read.
file(STRINGS "${CMAKE_CURRENT_LIST_DIR}/src/version.h" _version_line
     REGEX "kVersion = \"[0-9]+\\.[0-9]+\\.[0-9]+\";")
if(NOT _version_line MATCHES "\"([0-9]+\\.[0-9]+\\.[0-9]+)\"")
    message(FATAL_ERROR "Cannot read kVersion from src/version.h: keep its line exactly "
                        "'inline constexpr std::string_view kVersion = \"<x.y.z>\";'.")
endif()
project(mip-concurrent VERSION ${CMAKE_MATCH_1} LANGUAGES CXX)
unset(_version_line)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS src/version.h)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
# Before the fetch and HiGHS's compile: GCC 13, Ubuntu 24.04's default, takes
# -std=c++23 and lacks this header.
include(CheckIncludeFileCXX)
check_include_file_cxx(print MIP_CONCURRENT_HAS_PRINT)
if(NOT MIP_CONCURRENT_HAS_PRINT)
    message(FATAL_ERROR "${CMAKE_CXX_COMPILER} has no C++23 <print>, which needs GCC 14 or later. "
                        "On Ubuntu 24.04: install g++-14, set CC=gcc-14 and CXX=g++-14, and "
                        "configure a new build directory.")
endif()

# As a subproject (FetchContent or add_subdirectory) the project defines its
# libraries and their install rules, `mip_concurrent::mip_concurrent`, and the
# patched `highs::highs` it fetches: no executable, tests, lint or docs gates,
# bench tests, git hooks or wheel.  The parent declares no HiGHS of its own
# before it, and its own `Highs` solves then run this patched HiGHS.
option(MIP_CONCURRENT_INSTALL_GIT_HOOKS
       "Point this checkout's core.hooksPath at the tracked .githooks/" ${PROJECT_IS_TOP_LEVEL})
# The Python wheel (pyproject.toml) turns the tests off and the module on.
option(MIP_CONCURRENT_BUILD_TESTS
       "Build the tests, the lint gates and the Python wheel the tests install"
       ${PROJECT_IS_TOP_LEVEL})
# `cmake --install` names only the files it changes, the dependencies' too:
# the consumer build below re-installs this tree on every library rebuild.
if(PROJECT_IS_TOP_LEVEL AND NOT DEFINED CMAKE_INSTALL_MESSAGE)
    set(CMAKE_INSTALL_MESSAGE LAZY)
endif()
option(MIP_CONCURRENT_PYTHON "Build the Python module mip_concurrent._core" OFF)
# The module is a shared object over the static libraries, HiGHS's included,
# so every target compiles position-independent.  Set before the fetch, so
# the dependencies' targets take it.
if(MIP_CONCURRENT_PYTHON)
    set(CMAKE_POSITION_INDEPENDENT_CODE ON)
endif()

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
# clean-tree guarantee.  This block covers this project's own targets;
# mip-heuristics sets the launcher for its targets and HiGHS's through its own
# `MIP_HEURISTICS_CCACHE`, which the fetch below sets from this switch, so the
# one switch turns the cache on or off for every target.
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

# ThreadSanitizer build, for the race's concurrency tests.  Set before any
# dependency is fetched, so HiGHS, mip-heuristics and Catch2 are instrumented
# too: an uninstrumented library hides the accesses TSan needs to see.  Use a
# build directory of its own (dev/testing.md, ThreadSanitizer).
option(MIP_CONCURRENT_TSAN "Build every target with ThreadSanitizer" OFF)
if(MIP_CONCURRENT_TSAN)
    add_compile_options(-fsanitize=thread -g)
    add_link_options(-fsanitize=thread)
endif()

# CUDA: builds the fetched mip-heuristics with MIP_HEURISTICS_CUDA, its GPU
# paths (the GPU FJ race, Scylla's GPU PDLP).  AUTO turns it on when the
# toolkit is one mip-heuristics is known to build with and there is a GPU to
# build for: CUDA_HOME set (HiGHS's FindCUDAConf reads it), its bin/nvcc CUDA
# 13 or later (mip-heuristics' README: its suite is green on 13.1, and 13.0
# fails CMake's nvcc check on glibc 2.42), and nvidia-smi listing a device
# (mip-heuristics builds for arch `native` unless MIP_HEURISTICS_CUDA_
# ARCHITECTURES names one), and CMake's CUDA compiler check passing on that
# nvcc.  On, AUTO or ON, CUDA_HOME's nvcc is CMAKE_CUDA_COMPILER, since CMake
# would otherwise take the first on PATH.  ON skips AUTO's checks:
# mip-heuristics' cmake/FetchHiGHS fails at once without CUDA_HOME, its
# bin/nvcc or a CUDA compiler, but checks no version and no GPU.  Never
# for the wheel, which ships no CUDA runtime beside the module, nor under
# TSan, whose -fsanitize=thread would reach nvcc.
set(MIP_CONCURRENT_CUDA AUTO CACHE STRING
    "Build mip-heuristics with CUDA: AUTO (when a CUDA 13 toolkit and a GPU are there), ON or OFF")
set_property(CACHE MIP_CONCURRENT_CUDA PROPERTY STRINGS AUTO ON OFF)
string(TOUPPER "${MIP_CONCURRENT_CUDA}" _cuda_mode)
if(NOT _cuda_mode MATCHES "^(AUTO|ON|OFF|TRUE|FALSE|YES|NO|1|0)$")
    message(FATAL_ERROR "MIP_CONCURRENT_CUDA is '${MIP_CONCURRENT_CUDA}': use AUTO, ON or OFF.")
endif()
if(_cuda_mode STREQUAL "AUTO")
    set(MIP_HEURISTICS_CUDA OFF)
    set(_nvcc "$ENV{CUDA_HOME}/bin/nvcc")
    if(MIP_CONCURRENT_PYTHON)
        set(_cuda_why "the Python module is CPU-only")
    elseif(MIP_CONCURRENT_TSAN)
        set(_cuda_why "MIP_CONCURRENT_TSAN is on, and nvcc takes no -fsanitize=thread")
    elseif(NOT DEFINED ENV{CUDA_HOME})
        find_program(_nvcc_on_path nvcc)
        if(_nvcc_on_path)
            set(_cuda_why "nvcc is at ${_nvcc_on_path} but CUDA_HOME is unset; export it to the toolkit root")
        else()
            set(_cuda_why "no CUDA toolkit (CUDA_HOME unset, no nvcc on PATH)")
        endif()
        unset(_nvcc_on_path CACHE)
    elseif(NOT EXISTS "${_nvcc}")
        set(_cuda_why "CUDA_HOME is '$ENV{CUDA_HOME}', which has no bin/nvcc")
    else()
        execute_process(COMMAND "${_nvcc}" --version
            OUTPUT_VARIABLE _nvcc_out RESULT_VARIABLE _nvcc_rc ERROR_QUIET)
        string(REGEX MATCH "release ([0-9]+)\\.([0-9]+)" _nvcc_release "${_nvcc_out}")
        if(NOT _nvcc_rc EQUAL 0 OR CMAKE_MATCH_1 STREQUAL "")
            set(_cuda_why "${_nvcc} --version names no release")
        elseif(CMAKE_MATCH_1 LESS 13)
            set(_cuda_why "${_nvcc} is CUDA ${CMAKE_MATCH_1}.${CMAKE_MATCH_2}; mip-heuristics needs 13 or later")
        else()
            set(_cuda_release "${CMAKE_MATCH_1}.${CMAKE_MATCH_2}")
            set(_cuda_gpu TRUE)
            if(NOT DEFINED MIP_HEURISTICS_CUDA_ARCHITECTURES
                    OR MIP_HEURISTICS_CUDA_ARCHITECTURES STREQUAL "native")
                execute_process(COMMAND nvidia-smi -L
                    OUTPUT_VARIABLE _smi_out RESULT_VARIABLE _smi_rc ERROR_QUIET)
                if(NOT _smi_rc EQUAL 0 OR NOT _smi_out MATCHES "GPU [0-9]+:")
                    set(_cuda_gpu FALSE)
                endif()
                unset(_smi_out)
                unset(_smi_rc)
            endif()
            if(NOT _cuda_gpu)
                set(_cuda_why "CUDA ${_cuda_release} at ${_nvcc}, but nvidia-smi lists no GPU to build for; set MIP_HEURISTICS_CUDA_ARCHITECTURES to build anyway")
            elseif(NOT DEFINED CMAKE_CUDA_COMPILER AND NOT DEFINED ENV{CUDACXX})
                # The version stands in for "nvcc works here"; CMake's own
                # check settles it (13.0 on glibc 2.42, a host GCC newer than
                # nvcc takes), caching the compiler it accepts.
                set(ENV{CUDACXX} "${_nvcc}")
                include(CheckLanguage)
                check_language(CUDA)
                unset(ENV{CUDACXX})
                if(NOT CMAKE_CUDA_COMPILER)
                    unset(CMAKE_CUDA_COMPILER CACHE)
                    set(_cuda_why "CUDA ${_cuda_release} at ${_nvcc} fails CMake's CUDA compiler check (a host compiler or glibc too new for it?)")
                else()
                    set(MIP_HEURISTICS_CUDA ON)
                    set(_cuda_why "CUDA ${_cuda_release} at ${_nvcc}")
                endif()
            else()
                # A compiler given or cached: the check below matches it to
                # CUDA_HOME's.
                set(MIP_HEURISTICS_CUDA ON)
                set(_cuda_why "CUDA ${_cuda_release} at ${_nvcc}")
            endif()
            unset(_cuda_release)
            unset(_cuda_gpu)
        endif()
        unset(_nvcc_out)
        unset(_nvcc_rc)
        unset(_nvcc_release)
    endif()
    unset(_nvcc)
elseif(MIP_CONCURRENT_CUDA)
    if(MIP_CONCURRENT_PYTHON)
        message(FATAL_ERROR "MIP_CONCURRENT_CUDA=ON with MIP_CONCURRENT_PYTHON: the module is CPU-only.")
    endif()
    if(MIP_CONCURRENT_TSAN)
        message(FATAL_ERROR "MIP_CONCURRENT_CUDA=ON with MIP_CONCURRENT_TSAN: nvcc takes no -fsanitize=thread.")
    endif()
    set(MIP_HEURISTICS_CUDA ON)
    set(_cuda_why "MIP_CONCURRENT_CUDA=ON")
else()
    set(MIP_HEURISTICS_CUDA OFF)
    set(_cuda_why "MIP_CONCURRENT_CUDA=OFF")
endif()
# One nvcc, CUDA_HOME's: HiGHS takes CUDA's headers and libraries from
# CUDA_HOME, so a compiler from another toolkit (the first nvcc on PATH, or
# one cached before CUDA_HOME moved) would build a mixed toolkit.
if(MIP_HEURISTICS_CUDA AND EXISTS "$ENV{CUDA_HOME}/bin/nvcc")
    set(_nvcc "$ENV{CUDA_HOME}/bin/nvcc")
    if(DEFINED CMAKE_CUDA_COMPILER)
        set(_cuda_given "${CMAKE_CUDA_COMPILER}")
    elseif(DEFINED ENV{CUDACXX})
        set(_cuda_given "$ENV{CUDACXX}")
    else()
        set(_cuda_given "${_nvcc}")
        set(CMAKE_CUDA_COMPILER "${_nvcc}" CACHE FILEPATH "CUDA compiler")
    endif()
    file(REAL_PATH "${_cuda_given}" _cuda_given_real)
    file(REAL_PATH "${_nvcc}" _nvcc_real)
    if(NOT _cuda_given_real STREQUAL _nvcc_real)
        message(FATAL_ERROR "The CUDA compiler is ${_cuda_given}, but CUDA_HOME's is ${_nvcc}, and "
            "HiGHS takes CUDA's headers and libraries from CUDA_HOME.  Point CUDA_HOME at that "
            "compiler's toolkit, or configure a clean build directory.")
    endif()
    unset(_nvcc)
    unset(_cuda_given)
    unset(_cuda_given_real)
    unset(_nvcc_real)
endif()
# The normal variable set above hides a cached MIP_HEURISTICS_CUDA (a -D of
# mip-heuristics' own switch, or its option() in a tree configured before this
# switch), so refuse one that says otherwise rather than ignore it.
if(DEFINED CACHE{MIP_HEURISTICS_CUDA})
    if("$CACHE{MIP_HEURISTICS_CUDA}")
        set(_cuda_cached ON)
    else()
        set(_cuda_cached OFF)
    endif()
    if(MIP_HEURISTICS_CUDA)
        set(_cuda_decided ON)
    else()
        set(_cuda_decided OFF)
    endif()
    if(NOT _cuda_cached STREQUAL _cuda_decided)
        message(FATAL_ERROR "MIP_HEURISTICS_CUDA is ${_cuda_cached} in the cache, but MIP_CONCURRENT_CUDA "
            "(${MIP_CONCURRENT_CUDA}) decided ${_cuda_decided}: ${_cuda_why}.  Choose with "
            "MIP_CONCURRENT_CUDA and drop the other: -UMIP_HEURISTICS_CUDA.")
    endif()
    unset(_cuda_cached)
    unset(_cuda_decided)
endif()
if(MIP_HEURISTICS_CUDA)
    message(STATUS "CUDA: on (${_cuda_why})")
else()
    message(STATUS "CUDA: off (${_cuda_why})")
endif()
# What was decided, for bench/stages.py's manifest (a CUDA build's first seat
# runs the long-lived GPU arm where a device is visible).
if(MIP_HEURISTICS_CUDA)
    set(MIP_CONCURRENT_CUDA_BUILD ON CACHE INTERNAL "mip-heuristics built with CUDA")
else()
    set(MIP_CONCURRENT_CUDA_BUILD OFF CACHE INTERNAL "mip-heuristics built with CUDA")
endif()
unset(_cuda_mode)
unset(_cuda_why)

# --- mip-heuristics: HiGHS with the heuristics compiled in ---
# Pinned to a full commit SHA, never a branch: a moving ref would change the
# engine under every benchmark without a diff here.  Fetched shallowly through
# a tag on that commit, which must peel to the SHA (configure fails if the tag
# has moved); a commit with no tag yet is fetched by its SHA, which a shallow
# clone cannot reach, so in full (MIP_HEURISTICS_TAG empty).  Bump it in a
# commit of its own, with only what the new pin makes the gate need.
set(MIP_HEURISTICS_TAG "")
set(MIP_HEURISTICS_SHA 5a89b6389a3937decf28f9a890bdee7811f15700)
if(MIP_HEURISTICS_TAG)
    set(_mip_heuristics_ref ${MIP_HEURISTICS_TAG})
    set(_mip_heuristics_shallow ON)
else()
    set(_mip_heuristics_ref ${MIP_HEURISTICS_SHA})
    set(_mip_heuristics_shallow OFF)
endif()
#
# As a subproject mip-heuristics registers no tests, lint gates or hooks and
# provides two targets: `highs` (alias `highs::highs`), HiGHS v1.16.1 with the
# heuristics injected, and `mip_heuristics_core`, the heuristics without the
# solver, run on a caller-owned `HighsLp`.  It fetches and patches HiGHS
# itself; the HiGHS switches it sets stay in its own directory scope.  The
# worker adapter and the tests link them; `mip_concurrent` links the core
# privately and its headers include no HiGHS header (AGENTS.md, CMake).
include(FetchContent)
FetchContent_Declare(mip_heuristics
    GIT_REPOSITORY https://github.com/spoorendonk/mip-heuristics.git
    GIT_TAG ${_mip_heuristics_ref}
    GIT_SHALLOW ${_mip_heuristics_shallow}
)
# A normal variable, which its option() honours (CMP0077) without touching
# the cache.
set(MIP_HEURISTICS_CCACHE ${MIP_CONCURRENT_CCACHE})
# This repository's own HiGHS patch, run by mip-heuristics after its own in
# the same FetchContent patch step, with the script's hash in the stamped
# command so an edit re-patches.  A normal variable, which takes precedence
# over mip-heuristics' cache entry (CMP0126).
set(MIP_CONCURRENT_HIGHS_PATCH "${CMAKE_CURRENT_SOURCE_DIR}/cmake/highs_patch/apply_patch.cmake")
set(MIP_HEURISTICS_EXTRA_HIGHS_PATCHES "${MIP_CONCURRENT_HIGHS_PATCH}")
FetchContent_MakeAvailable(mip_heuristics)

# Only for the fetched tree: a local override (FETCHCONTENT_SOURCE_DIR_*) may
# be any commit, a candidate bump before it is tagged.
if(NOT FETCHCONTENT_SOURCE_DIR_MIP_HEURISTICS)
    find_package(Git REQUIRED)
    execute_process(
        COMMAND "${GIT_EXECUTABLE}" rev-parse HEAD
        WORKING_DIRECTORY "${mip_heuristics_SOURCE_DIR}"
        RESULT_VARIABLE _mip_heuristics_rc
        OUTPUT_VARIABLE _mip_heuristics_head
        ERROR_QUIET
        OUTPUT_STRIP_TRAILING_WHITESPACE)
    if(NOT _mip_heuristics_rc EQUAL 0 OR NOT _mip_heuristics_head STREQUAL MIP_HEURISTICS_SHA)
        message(FATAL_ERROR
            "mip-heuristics ${_mip_heuristics_ref} is at '${_mip_heuristics_head}', "
            "not the pinned ${MIP_HEURISTICS_SHA}: the tag has moved (pin a tag on "
            "that commit), or the fetched tree is stale (rebuild from a clean build "
            "directory: rm -rf ${CMAKE_BINARY_DIR}).")
    endif()
endif()

# A pin older than mip-heuristics' split into core and adapter configures
# fine and then fails deep in the HiGHS compile; say so before building.
if(NOT TARGET mip_heuristics_core)
    message(FATAL_ERROR
        "mip-heuristics at the pinned commit provides no mip_heuristics_core target: "
        "the pin predates the core library. Pin a commit that has it (abfd338 or later).")
endif()

# `highs_SOURCE_DIR` is set by mip-heuristics' FetchContent_MakeAvailable in
# its own directory scope, so it is not visible here; FetchContent's
# properties are global, and this reads them back.
FetchContent_GetProperties(highs)

# A pin without the extra-patch hook (mip-heuristics #172) ignores
# MIP_HEURISTICS_EXTRA_HIGHS_PATCHES and builds an engine without this
# repository's patch.  The script's banner carries its version, so a tree it
# did not patch, or patched at another version, fails here instead.
file(STRINGS "${MIP_CONCURRENT_HIGHS_PATCH}" _patch_version_line
     REGEX "^set\\(PATCH_VERSION \"[0-9]+\"\\)$")
string(REGEX REPLACE ".*\"([0-9]+)\".*" "\\1" _patch_version "${_patch_version_line}")
if(_patch_version STREQUAL "")
    message(FATAL_ERROR
        "Cannot read PATCH_VERSION from ${MIP_CONCURRENT_HIGHS_PATCH}: keep its "
        "line exactly 'set(PATCH_VERSION \"<n>\")'.")
endif()
file(READ "${highs_SOURCE_DIR}/highs/io/HighsIO.cpp" _highs_io)
string(FIND "${_highs_io}" "mip-concurrent patch version ${_patch_version} active" _patch_found)
if(_patch_found EQUAL -1)
    message(FATAL_ERROR
        "HiGHS at '${highs_SOURCE_DIR}' does not carry mip-concurrent's HiGHS patch "
        "version '${_patch_version}' (cmake/highs_patch/apply_patch.cmake). Either the "
        "pinned mip-heuristics predates MIP_HEURISTICS_EXTRA_HIGHS_PATCHES (its #172): "
        "pin a commit that has it; or the tree is stale: rm -rf build and configure again.")
endif()
unset(_highs_io)
unset(_patch_found)
unset(_patch_version)
unset(_patch_version_line)

# The race, its configuration, the command line, the exchange pool and the
# bound pool, whose headers name no HiGHS type.  The exchange pool builds on mip-heuristics'
# `SolutionPool` behind a pointer: linked privately, so no HiGHS or
# mip-heuristics header reaches a target through `mip_concurrent`'s own
# headers.
include(GNUInstallDirs)
add_library(mip_concurrent STATIC
    src/api.h
    src/bound_pool.cpp
    src/bound_pool.h
    src/cli.cpp
    src/cli.h
    src/exchange_pool.cpp
    src/exchange_pool.h
    src/incumbent_trace.cpp
    src/incumbent_trace.h
    src/live_table.cpp
    src/live_table.h
    src/lns.cpp
    src/lns.h
    src/original_model.cpp
    src/original_model.h
    src/portfolio.cpp
    src/portfolio.h
    src/race.cpp
    src/race.h
    src/race_board.cpp
    src/race_board.h
    src/solution_files.cpp
    src/solution_files.h
    src/version.h
)
target_include_directories(mip_concurrent PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/mip_concurrent>)
target_link_libraries(mip_concurrent PRIVATE mip_heuristics_core)
# The installed headers are C++23 (`std::expected`), so a caller compiles
# with it too.
target_compile_features(mip_concurrent PUBLIC cxx_std_23)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(mip_concurrent PRIVATE -Werror=unused-result -Werror=switch)
endif()

# The worker adapter: the one library that links HiGHS.
add_library(mip_concurrent_highs STATIC
    src/highs_api.h
    src/highs_exchange.cpp
    src/highs_exchange.h
    src/highs_heuristic_worker.cpp
    src/highs_heuristic_worker.h
    src/highs_lns_worker.cpp
    src/highs_lns_worker.h
    src/highs_local_search.cpp
    src/highs_local_search.h
    src/highs_original_model.h
    src/highs_portfolio.h
    src/highs_root_lp_race.cpp
    src/highs_root_lp_race.h
    src/highs_run.h
    src/highs_solve.cpp
    src/highs_solve.h
    src/highs_worker.cpp
    src/highs_worker.h
)
target_link_libraries(mip_concurrent_highs PUBLIC mip_concurrent highs::highs mip_heuristics_core)
set_target_properties(mip_concurrent_highs PROPERTIES LINK_LIBRARIES_ONLY_TARGETS ON)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(mip_concurrent_highs PRIVATE -Werror=unused-result -Werror=switch)
endif()

# --- The C++ library, as a consumer sees it ---
# `mip_concurrent::mip_concurrent` is the worker adapter (its `highs_api.h`
# is the one header a caller includes), `mip_concurrent::race` the race
# beneath it, which the adapter links: an alias each as a subproject, and
# the same names from the installed package (`find_package(mip_concurrent)`,
# cmake/mip_concurrent-config.cmake.in).  The package's HiGHS is the patched
# `highs` package installed beside it, with mip-heuristics' core, which the
# race links privately.
add_library(mip_concurrent::mip_concurrent ALIAS mip_concurrent_highs)
add_library(mip_concurrent::race ALIAS mip_concurrent)
set_target_properties(mip_concurrent_highs PROPERTIES EXPORT_NAME mip_concurrent)
set_target_properties(mip_concurrent PROPERTIES EXPORT_NAME race)
include(CMakePackageConfigHelpers)
set(_package_dir "${CMAKE_INSTALL_LIBDIR}/cmake/mip_concurrent")
install(TARGETS mip_concurrent mip_concurrent_highs
    EXPORT mip_concurrent-targets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    COMPONENT libs)
install(FILES src/api.h src/highs_api.h
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/mip_concurrent
    COMPONENT libs)
install(EXPORT mip_concurrent-targets
    NAMESPACE mip_concurrent::
    DESTINATION ${_package_dir}
    COMPONENT libs)
if(MIP_HEURISTICS_CUDA)
    set(_package_cuda ON)
else()
    set(_package_cuda OFF)
endif()
configure_package_config_file(cmake/mip_concurrent-config.cmake.in
    "${CMAKE_CURRENT_BINARY_DIR}/mip_concurrent-config.cmake"
    INSTALL_DESTINATION ${_package_dir}
    NO_SET_AND_CHECK_MACRO NO_CHECK_REQUIRED_COMPONENTS_MACRO)
# 0.y.z: a minor version may break the API, so only the same minor matches.
write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/mip_concurrent-config-version.cmake"
    COMPATIBILITY SameMinorVersion)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/mip_concurrent-config.cmake"
              "${CMAKE_CURRENT_BINARY_DIR}/mip_concurrent-config-version.cmake"
    DESTINATION ${_package_dir}
    COMPONENT libs)
unset(_package_cuda)
unset(_package_dir)

# --- Python module ---
# `mip_concurrent._core`, the C++ entry point (`highs_api.h`) for the
# package in python/mip_concurrent.  pybind11 comes from the wheel's build
# requirements.  Installed as component `python` alone, which the wheel
# installs, so the dependencies' install rules stay out of it.
if(MIP_CONCURRENT_PYTHON)
    find_package(Python 3.10 REQUIRED COMPONENTS Interpreter Development.Module)
    find_package(pybind11 CONFIG REQUIRED)
    pybind11_add_module(_core python/core.cpp)
    target_link_libraries(_core PRIVATE mip_concurrent_highs)
    set_target_properties(_core PROPERTIES LINK_LIBRARIES_ONLY_TARGETS ON)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(_core PRIVATE -Werror=unused-result -Werror=switch)
    endif()
    install(TARGETS _core LIBRARY DESTINATION mip_concurrent COMPONENT python)
endif()

if(NOT PROJECT_IS_TOP_LEVEL)
    return()
endif()

add_executable(mip-concurrent src/main.cpp)
target_link_libraries(mip-concurrent PRIVATE mip_concurrent_highs)
install(TARGETS mip-concurrent RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR} COMPONENT cli)

# The exchange pool's microbenchmark (#62), built only on request: it times
# publishes and pulls on a large synthetic model, which no test should.
add_executable(mip_concurrent_pool_bench EXCLUDE_FROM_ALL bench/pool_bench.cpp)
target_link_libraries(mip_concurrent_pool_bench PRIVATE mip_concurrent)
# The bound pool's, the feasibility check's and the race board's (#49).
add_executable(mip_concurrent_bound_bench EXCLUDE_FROM_ALL bench/bound_bench.cpp)
target_link_libraries(mip_concurrent_bound_bench PRIVATE mip_concurrent)

foreach(_target mip-concurrent mip_concurrent_pool_bench mip_concurrent_bound_bench)
    set_target_properties(${_target} PROPERTIES LINK_LIBRARIES_ONLY_TARGETS ON)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(${_target} PRIVATE -Werror=unused-result -Werror=switch)
    endif()
endforeach()

if(NOT MIP_CONCURRENT_BUILD_TESTS)
    return()
endif()

# Compile-only guard for the HiGHS boundary: every public header, built with
# `mip_concurrent`'s usage requirements alone.  The private link carries no
# include directories, so a stray HiGHS or mip-heuristics include in a public
# header fails here.  Built by default, so the push gate's build catches it.
# Every `src/*.h` is public except the worker adapter's, which are named
# `highs_*.h` and may include HiGHS; the translation unit is generated from
# that glob, so a new public header is covered without being listed.  The
# consumer build below compiles the installed headers again from the install
# prefix alone.
file(GLOB MIP_CONCURRENT_PUBLIC_HEADERS CONFIGURE_DEPENDS
     "${CMAKE_CURRENT_SOURCE_DIR}/src/*.h")
list(FILTER MIP_CONCURRENT_PUBLIC_HEADERS EXCLUDE REGEX "/highs_[^/]*\\.h$")
set(_public_headers_tu "")
# By file name, found through `mip_concurrent`'s include directory: an
# absolute path would make the file differ per checkout, so ccache would miss
# it in every fresh push-gate worktree.  Angle brackets, so a file of the same
# name in the build directory, beside this one, is never taken instead.
foreach(_header IN LISTS MIP_CONCURRENT_PUBLIC_HEADERS)
    get_filename_component(_header "${_header}" NAME)
    string(APPEND _public_headers_tu "#include <${_header}>\n")
endforeach()
file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/check_public_headers.cpp"
     CONTENT "${_public_headers_tu}" @ONLY)
add_library(mip_concurrent_public_headers OBJECT
    "${CMAKE_CURRENT_BINARY_DIR}/check_public_headers.cpp")
target_link_libraries(mip_concurrent_public_headers PRIVATE mip_concurrent)
set_target_properties(mip_concurrent_public_headers PROPERTIES LINK_LIBRARIES_ONLY_TARGETS ON)

# --- Tests ---
set(MIP_CONCURRENT_INSTANCES_DIR "${highs_SOURCE_DIR}/check/instances")
if(NOT EXISTS "${MIP_CONCURRENT_INSTANCES_DIR}/flugpl.mps")
    message(FATAL_ERROR
        "HiGHS's bundled instances were not found at '${MIP_CONCURRENT_INSTANCES_DIR}'; "
        "the tests read them from there.")
endif()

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
    tests/instances.cpp
    tests/test_bound_pool.cpp
    tests/test_cli.cpp
    tests/test_exchange_pool.cpp
    tests/test_exchange_side.cpp
    tests/test_heuristics_core.cpp
    tests/test_highs_api.cpp
    tests/test_highs_bound_exchange.cpp
    tests/test_highs_exchange.cpp
    tests/test_highs_external_exchange.cpp
    tests/test_highs_dual_reductions.cpp
    tests/test_highs_weak_dual_reductions.cpp
    tests/test_highs_heuristic_presolve.cpp
    tests/test_highs_heuristics.cpp
    tests/test_highs_link.cpp
    tests/test_highs_local_search.cpp
    tests/test_highs_lns.cpp
    tests/test_highs_portfolio.cpp
    tests/test_highs_race.cpp
    tests/test_highs_root_basis.cpp
    tests/test_highs_root_lp_race.cpp
    tests/test_highs_root_lp.cpp
    tests/test_highs_selection.cpp
    tests/test_highs_termination.cpp
    tests/test_incumbent_trace.cpp
    tests/test_live_table.cpp
    tests/test_lns.cpp
    tests/test_original_model.cpp
    tests/test_portfolio.cpp
    tests/test_race.cpp
    tests/test_race_board.cpp
    tests/test_solution_files.cpp
    tests/test_version.cpp
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(mip_concurrent_tests PRIVATE -Werror=unused-result -Werror=switch)
endif()
# On one source only (tests/instances.h says why).
set_source_files_properties(tests/instances.cpp PROPERTIES
    COMPILE_DEFINITIONS "INSTANCES_DIR=\"${MIP_CONCURRENT_INSTANCES_DIR}\"")
target_link_libraries(mip_concurrent_tests PRIVATE
    mip_concurrent_highs mip_heuristics_core Catch2::Catch2WithMain)
# A name that is not a target is an error at generate time, not a `-l` flag
# the linker rejects after the HiGHS compile.
set_target_properties(mip_concurrent_tests PROPERTIES LINK_LIBRARIES_ONLY_TARGETS ON)

# TSan's runtime aborts ("unexpected memory mapping") under the address-space
# randomisation of recent Linux kernels, so a TSan test binary runs with it
# turned off: Catch2's test discovery and ctest both run it through this
# emulator.
if(MIP_CONCURRENT_TSAN)
    find_program(SETARCH_EXE setarch REQUIRED)
    set_target_properties(mip_concurrent_tests PROPERTIES
        CROSSCOMPILING_EMULATOR "${SETARCH_EXE};${CMAKE_HOST_SYSTEM_PROCESSOR};-R")
endif()

# Two registrations partitioning the suite on the reserved `[serial]` tag (see
# AGENTS.md, Testing): timing-dependent cases run alone, everything else in
# parallel.  The specs are complements, so every case is registered once.
#
# Every case finishes in seconds; the timeout makes a case that ignores the
# race's stop signal or its deadline fail instead of hang.
catch_discover_tests(mip_concurrent_tests
    TEST_SPEC "[serial]"
    TEST_LIST mip_concurrent_tests_SERIAL
    PROPERTIES RUN_SERIAL TRUE TIMEOUT 120)
catch_discover_tests(mip_concurrent_tests
    TEST_SPEC "~[serial]"
    TEST_LIST mip_concurrent_tests_PARALLEL
    PROPERTIES TIMEOUT 120)

# bench/stages.py's correctness tests (bench/test_stages.py): its dry run,
# its refusals, resume, budget and lock behaviour against a fake vanilla
# binary, the harness's scoring of hand-made results trees, HiGHS's and the
# race's, the feature and tuning lists' selection rule
# (bench/select_instances.py) on hand-made rows, and end-to-end runs on two
# bundled models with the built mip-concurrent.  No MIPLIB instance is
# solved.  One ctest entry per unittest class so they run in parallel; the
# end-to-end class with the harness's arms reports SKIP where no unpatched
# HiGHS is installed.  3.10.12 is the first 3.10 with tarfile's extraction
# filters, which stages.py stages with.
find_package(Python3 3.10.12 REQUIRED COMPONENTS Interpreter)
foreach(_case DryRun Failures Resume RunFailure ScipArm Hardware RootLp Lock Scoring
        RaceScoring SolveTrace CuoptScoring PairedScoring Selection RaceEndToEnd EndToEnd)
    add_test(NAME bench_stages_${_case}
        COMMAND "${Python3_EXECUTABLE}" -m unittest -v test_stages.${_case}
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/bench")
    set_tests_properties(bench_stages_${_case} PROPERTIES
        LABELS bench
        SKIP_REGULAR_EXPRESSION "OK \\(skipped="
        ENVIRONMENT "STAGES_BUILD_DIR=${CMAKE_BINARY_DIR};STAGES_INSTANCES_DIR=${MIP_CONCURRENT_INSTANCES_DIR}")
endforeach()

# Every results number on README.md and docs/results.md is written by
# bench/results_pages.py from the committed per-run rows (bench/hard25/runs.csv)
# with the pinned harness's statistics; the test fails when a page differs.
add_test(NAME results_pages
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/bench/results_pages.py"
        --check --harness "${mip_heuristics_SOURCE_DIR}/bench")
set_tests_properties(results_pages PROPERTIES LABELS docs TIMEOUT 120)

# The Python module's smoke (tests/python): the wheel is built here, in the
# build step, so its second compile of HiGHS (position-independent, in a tree
# of its own) runs under no test timeout, and the ctest case only installs it
# in a clean venv and runs pytest, in seconds.  The wheel's build reuses the
# sources fetched and patched above rather than fetching again, and this
# tree's compilers and MIP_CONCURRENT_CCACHE reach it through its own
# configure.  Built last, so
# its compile does not overlap this tree's.  Not under TSan, whose runtime a
# Python interpreter does not load.
if(NOT MIP_CONCURRENT_TSAN)
    find_program(UV_EXECUTABLE uv REQUIRED)
    set(_wheel_dir "${CMAKE_BINARY_DIR}/python")
    file(GLOB_RECURSE _wheel_sources CONFIGURE_DEPENDS
         "${CMAKE_CURRENT_SOURCE_DIR}/src/*" "${CMAKE_CURRENT_SOURCE_DIR}/python/*"
         "${CMAKE_CURRENT_SOURCE_DIR}/cmake/highs_patch/*")
    add_custom_command(
        OUTPUT "${_wheel_dir}/wheel.stamp"
        COMMAND "${CMAKE_COMMAND}" -E rm -rf "${_wheel_dir}/dist"
        COMMAND "${UV_EXECUTABLE}" build --wheel --quiet --python "${Python3_EXECUTABLE}"
                --out-dir "${_wheel_dir}/dist"
                -C "build-dir=${_wheel_dir}/build"
                -C "cmake.define.FETCHCONTENT_SOURCE_DIR_MIP_HEURISTICS=${mip_heuristics_SOURCE_DIR}"
                -C "cmake.define.FETCHCONTENT_SOURCE_DIR_HIGHS=${highs_SOURCE_DIR}"
                -C "cmake.define.MIP_CONCURRENT_CCACHE=${MIP_CONCURRENT_CCACHE}"
                -C "cmake.define.CMAKE_C_COMPILER=${CMAKE_C_COMPILER}"
                -C "cmake.define.CMAKE_CXX_COMPILER=${CMAKE_CXX_COMPILER}"
                "${CMAKE_CURRENT_SOURCE_DIR}"
        COMMAND "${CMAKE_COMMAND}" -E touch "${_wheel_dir}/wheel.stamp"
        DEPENDS ${_wheel_sources} "${CMAKE_CURRENT_SOURCE_DIR}/CMakeLists.txt"
                "${CMAKE_CURRENT_SOURCE_DIR}/pyproject.toml"
        COMMENT "Building the Python wheel"
        VERBATIM)
    add_custom_target(mip_concurrent_wheel ALL DEPENDS "${_wheel_dir}/wheel.stamp")
    add_dependencies(mip_concurrent_wheel mip-concurrent mip_concurrent_tests)
    add_test(NAME python_smoke
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/python/smoke.py"
                --uv "${UV_EXECUTABLE}" --dist "${_wheel_dir}/dist" --venv "${_wheel_dir}/venv"
                --executable "$<TARGET_FILE:mip-concurrent>"
                --instances "${MIP_CONCURRENT_INSTANCES_DIR}")
    set_tests_properties(python_smoke PROPERTIES LABELS python TIMEOUT 120)
endif()

# The C++ consumer (tests/consumer, label `consumer`): this tree installed
# into a prefix inside it, and the example program built against that prefix
# alone with find_package, both in the build step, so ctest only runs the
# program on flugpl.  Its build also compiles each installed header from the
# prefix, with no build-tree include path.  The prefix's -I path is under the
# build directory, which ccache's base_dir rewrites.  Not under TSan: an
# uninstrumented consumer cannot link instrumented libraries.
#
# Beside it, a configure-only FetchContent subproject check
# (tests/subproject) over this checkout and the sources fetched above: no
# clone, no second HiGHS compile.
if(NOT MIP_CONCURRENT_TSAN)
    set(_consumer_dir "${CMAKE_BINARY_DIR}/consumer")
    # The install copies every target with an install rule, so it waits on
    # each one whose dependencies do not already include it: the executable
    # covers both libraries, HiGHS's and mip-heuristics' core.
    set(_consumer_deps mip-concurrent)
    foreach(_target highs-bin highs_extras _core)
        if(TARGET ${_target})
            list(APPEND _consumer_deps ${_target})
        endif()
    endforeach()
    # The generator, compilers, flags and platform this tree was configured
    # with, so the consumer links what it built; the C ones for the
    # subproject check alone, the consumer being C++ only.
    set(_tool_args -G "${CMAKE_GENERATOR}" -DCMAKE_FIND_USE_PACKAGE_REGISTRY=OFF)
    set(_c_args "")
    foreach(_var CMAKE_MAKE_PROGRAM CMAKE_BUILD_TYPE CMAKE_CXX_COMPILER
            CMAKE_CXX_COMPILER_LAUNCHER CMAKE_CXX_FLAGS CMAKE_EXE_LINKER_FLAGS
            CMAKE_TOOLCHAIN_FILE CMAKE_OSX_ARCHITECTURES CMAKE_OSX_SYSROOT
            CMAKE_OSX_DEPLOYMENT_TARGET CMAKE_C_COMPILER CMAKE_C_COMPILER_LAUNCHER CMAKE_C_FLAGS)
        if(NOT "${${_var}}" STREQUAL "")
            string(REPLACE ";" "$<SEMICOLON>" _value "${${_var}}")
            if(_var MATCHES "^CMAKE_C_")
                list(APPEND _c_args "-D${_var}=${_value}")
            else()
                list(APPEND _tool_args "-D${_var}=${_value}")
            endif()
        endif()
    endforeach()
    # The CUDA runtime the build linked: the package's config finds it from
    # CUDAToolkit_ROOT, which FindCUDAToolkit reads and CUDA_HOME is not.
    if(MIP_HEURISTICS_CUDA)
        list(APPEND _tool_args "-DCUDAToolkit_ROOT=$ENV{CUDA_HOME}")
    endif()
    add_custom_command(
        OUTPUT "${_consumer_dir}/consumer.stamp"
        COMMAND "${CMAKE_COMMAND}" --install "${CMAKE_BINARY_DIR}" --prefix "${_consumer_dir}/prefix"
        COMMAND "${CMAKE_COMMAND}" -S "${CMAKE_CURRENT_SOURCE_DIR}/tests/consumer"
                -B "${_consumer_dir}/build" ${_tool_args}
                "-DCMAKE_PREFIX_PATH=${_consumer_dir}/prefix" -DMIP_CONCURRENT_CHECK_HEADERS=ON
        COMMAND "${CMAKE_COMMAND}" --build "${_consumer_dir}/build"
        COMMAND "${CMAKE_COMMAND}" -E touch "${_consumer_dir}/consumer.stamp"
        DEPENDS ${_consumer_deps}
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/consumer/CMakeLists.txt"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/consumer/solve_model.cpp"
                "${CMAKE_CURRENT_BINARY_DIR}/mip_concurrent-config.cmake"
                "${CMAKE_CURRENT_BINARY_DIR}/mip_concurrent-config-version.cmake"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/api.h"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/highs_api.h"
        COMMENT "Installing this tree and building the C++ consumer against it"
        VERBATIM)
    add_custom_target(mip_concurrent_consumer ALL DEPENDS "${_consumer_dir}/consumer.stamp")
    add_test(NAME cpp_consumer
        COMMAND "${CMAKE_COMMAND}" "-DPROGRAM=${_consumer_dir}/build/solve_model"
                "-DMODEL=${MIP_CONCURRENT_INSTANCES_DIR}/flugpl.mps" -DOBJECTIVE=1201500
                "-DPYTHON=${Python3_EXECUTABLE}"
                -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/consumer/run.cmake")
    set_tests_properties(cpp_consumer PROPERTIES LABELS consumer TIMEOUT 120)
    # The check itself, on canned outputs and no solve: the optimum printed
    # with digits passes, a wrong objective or another status fails.
    foreach(_case IN ITEMS "digits|optimal|1201500.00000001|FALSE" "wrong|optimal|1201501|TRUE"
                           "status|other limit|1201500|TRUE")
        string(REPLACE "|" ";" _case "${_case}")
        list(GET _case 0 _name)
        list(GET _case 1 _status)
        list(GET _case 2 _objective)
        list(GET _case 3 _will_fail)
        set(_output_file "${_consumer_dir}/check_${_name}.txt")
        file(WRITE "${_output_file}" "status ${_status}\nobjective ${_objective}\nwinner none\n")
        add_test(NAME cpp_consumer_check_${_name}
            COMMAND "${CMAKE_COMMAND}" "-DOUTPUT_FILE=${_output_file}" -DOBJECTIVE=1201500
                    "-DPYTHON=${Python3_EXECUTABLE}"
                    -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/consumer/run.cmake")
        set_tests_properties(cpp_consumer_check_${_name} PROPERTIES LABELS consumer
                                                                    WILL_FAIL ${_will_fail})
    endforeach()

    file(GLOB_RECURSE _subproject_deps LIST_DIRECTORIES false CONFIGURE_DEPENDS
         "${CMAKE_CURRENT_SOURCE_DIR}/cmake/*")
    list(APPEND _subproject_deps "${CMAKE_CURRENT_SOURCE_DIR}/src/version.h")
    add_custom_command(
        OUTPUT "${CMAKE_BINARY_DIR}/subproject/subproject.stamp"
        COMMAND "${CMAKE_COMMAND}" -E rm -rf "${CMAKE_BINARY_DIR}/subproject/build"
        COMMAND "${CMAKE_COMMAND}" -S "${CMAKE_CURRENT_SOURCE_DIR}/tests/subproject"
                -B "${CMAKE_BINARY_DIR}/subproject/build" ${_tool_args} ${_c_args}
                "-DMIP_CONCURRENT_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
                "-DFETCHCONTENT_SOURCE_DIR_MIP_HEURISTICS=${mip_heuristics_SOURCE_DIR}"
                "-DFETCHCONTENT_SOURCE_DIR_HIGHS=${highs_SOURCE_DIR}"
                -DMIP_CONCURRENT_CUDA=OFF
        COMMAND "${CMAKE_COMMAND}" -E touch "${CMAKE_BINARY_DIR}/subproject/subproject.stamp"
        DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/tests/subproject/CMakeLists.txt"
                "${CMAKE_CURRENT_SOURCE_DIR}/CMakeLists.txt" ${_subproject_deps}
        COMMENT "Configuring mip-concurrent as a FetchContent subproject"
        VERBATIM)
    add_custom_target(mip_concurrent_subproject ALL
        DEPENDS "${CMAKE_BINARY_DIR}/subproject/subproject.stamp")
    unset(_consumer_deps)
    unset(_subproject_deps)
    unset(_tool_args)
    unset(_c_args)
    unset(_value)
endif()

# docs/options.md carries `mip-concurrent --help` verbatim; the test fails
# when the two differ, and the update target rewrites the doc's help block.
set(MIP_CONCURRENT_OPTIONS_DOC_ARGS
    -DSOLVE=$<TARGET_FILE:mip-concurrent>
    -DDOC=${CMAKE_CURRENT_SOURCE_DIR}/docs/options.md
    -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR})
add_test(NAME options_doc
    COMMAND ${CMAKE_COMMAND} ${MIP_CONCURRENT_OPTIONS_DOC_ARGS} -DMODE=check
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/options_doc.cmake)
set_tests_properties(options_doc PROPERTIES LABELS docs TIMEOUT 120)
add_custom_target(mip_concurrent_options_doc_update
    COMMAND ${CMAKE_COMMAND} ${MIP_CONCURRENT_OPTIONS_DOC_ARGS} -DMODE=update
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/options_doc.cmake
    DEPENDS mip-concurrent
    COMMENT "Refreshing docs/options.md from mip-concurrent --help"
    VERBATIM)

# `mip-concurrent --version` prints `mip-concurrent <kVersion>` and exits 0.
add_test(NAME cli_version
    COMMAND ${CMAKE_COMMAND}
        -DSOLVE=$<TARGET_FILE:mip-concurrent>
        -DVERSION_HEADER=${CMAKE_CURRENT_SOURCE_DIR}/src/version.h
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/cli_version.cmake)
set_tests_properties(cli_version PROPERTIES TIMEOUT 120)

# A release's version in the files that carry it by hand (the C++ page's
# FetchContent tag, CITATION.cff, the README's BibTeX) matches kVersion.
add_test(NAME version_sync
    COMMAND ${CMAKE_COMMAND}
        -DVERSION_HEADER=${CMAKE_CURRENT_SOURCE_DIR}/src/version.h
        -DDOC=${CMAKE_CURRENT_SOURCE_DIR}/docs/cpp.md
        -DCITATION=${CMAKE_CURRENT_SOURCE_DIR}/CITATION.cff
        -DREADME=${CMAKE_CURRENT_SOURCE_DIR}/README.md
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/version_sync.cmake)
set_tests_properties(version_sync PROPERTIES LABELS docs TIMEOUT 120)

# The documentation site builds warning-free (docs_build, label `docs`): the
# docs workflow's build, `-W` included, with `-E` re-reading every page so a
# warning in one that did not change is not lost to Sphinx's cache.  It needs
# a Python with the `docs` dependency group, .venv's first (the push gate puts
# this checkout's on PATH); without one, configure fails under
# MIP_CONCURRENT_REQUIRE_LINT (declared in cmake/Lint.cmake, set by the gate),
# as a missing lint tool does, and warns otherwise: the gate installs nothing.
find_program(MIP_CONCURRENT_DOCS_PYTHON NAMES python3 python
    HINTS "${CMAKE_CURRENT_SOURCE_DIR}/.venv/bin" NAMES_PER_DIR NO_CACHE)
if(MIP_CONCURRENT_DOCS_PYTHON)
    execute_process(COMMAND "${MIP_CONCURRENT_DOCS_PYTHON}" -c
        "import furo, myst_parser, autoapi, sphinx, sphinx_llms_txt, sphinxcontrib.pseudocode, sphinxext.opengraph"
        RESULT_VARIABLE _docs_python_status OUTPUT_QUIET ERROR_QUIET)
endif()
if(MIP_CONCURRENT_DOCS_PYTHON AND _docs_python_status EQUAL 0)
    add_test(NAME docs_build
        COMMAND "${MIP_CONCURRENT_DOCS_PYTHON}" -m sphinx -W -E -q -b html
            "${CMAKE_CURRENT_SOURCE_DIR}/docs" "${CMAKE_CURRENT_BINARY_DIR}/docs/html")
    set_tests_properties(docs_build PROPERTIES LABELS docs TIMEOUT 120)
else()
    if(MIP_CONCURRENT_REQUIRE_LINT)
        set(_docs_python_severity FATAL_ERROR)
    else()
        set(_docs_python_severity WARNING)
    endif()
    message(${_docs_python_severity} "No Python with the docs group found: docs_build is not "
                    "registered, so the gate skips the Sphinx build of docs/. "
                    "Install the group with: "
                    "uv pip install --python .venv/bin/python --group docs")
endif()

include(cmake/Lint.cmake)
