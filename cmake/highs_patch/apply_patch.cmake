# mip-concurrent's own HiGHS patch, layered on the tree mip-heuristics has
# already patched.  mip-heuristics runs it from the same FetchContent
# PATCH_COMMAND, after its own apply_patch.cmake, as
#   cmake -DSOURCE_DIR=<HiGHS tree> -DPATCH_SCRIPT_SHA=<this file's sha256> -P <this file>
# (its MIP_HEURISTICS_EXTRA_HIGHS_PATCHES hook, set in the root CMakeLists.txt).
# PATCH_SCRIPT_SHA is unused here: it is in the stamped command only so that
# editing this file re-runs the whole patch step.
#
# The step re-runs on every reconfigure, on an already patched tree, so every
# block is idempotent: it searches for the text it inserts and skips when that
# is present.  It follows mip-heuristics' conventions: exact-string
# replacements, anchored on upstream HiGHS text rather than on text either
# patch inserted; a fatal sanity check after each block; and a version marker
# that rejects a tree patched by an older version of this script.  Anchors are
# checked against the mip-heuristics-patched tree, not against plain v1.15.1.

# The remedy for nearly every failure below, stated once.  This script tells
# "already applied?" by the text it inserted, so a tree patched by an older
# version of it cannot be rewritten in place.
string(CONCAT CLEAN_REBUILD
    "Clean the HiGHS source tree and rebuild: "
    "rm -rf build/_deps/highs-src build/_deps/highs-subbuild build/CMakeCache.txt "
    "&& cmake -B build -DCMAKE_BUILD_TYPE=Release -DMIP_CONCURRENT_REQUIRE_LINT=ON "
    "&& cmake --build build")

set(IO_DIR "${SOURCE_DIR}/highs/io")
set(MIP_DIR "${SOURCE_DIR}/highs/mip")
if(NOT EXISTS "${IO_DIR}/HighsIO.cpp" OR NOT EXISTS "${MIP_DIR}/HighsMipSolverData.cpp")
    message(FATAL_ERROR
        "mip-concurrent HiGHS patch: '${SOURCE_DIR}' does not have the HiGHS "
        "v1.13+ layout (highs/io, highs/mip) this script patches.")
endif()

# ── Version marker: reject a tree patched by an older version of this script ──
# Every block below keys on text it inserted, so none can tell a tree patched
# by an earlier version of this script from a current one.  The marker is the
# one probe.  It is the log banner itself (next block), so a log names the
# patch version it came from, and the root CMakeLists.txt reads the same line
# back after the fetch to prove the patch ran at all.
#
# Bump PATCH_VERSION whenever any inserted text changes.  It distinguishes
# trees, not commits: changes landing together need one bump.  The trailing
# " active" delimits the number, so version 1 is not a prefix of version 10.
#
# Version 1: the banner.
# Version 2: the user-solution pre-screen fix (#32).
set(PATCH_VERSION "2")
set(MARKER "mip-concurrent patch version ${PATCH_VERSION} active")
file(READ "${IO_DIR}/HighsIO.cpp" IO_CONTENT)
string(FIND "${IO_CONTENT}" "${MARKER}" _marker_found)
if(_marker_found EQUAL -1)
    string(FIND "${IO_CONTENT}" "mip-concurrent patch version" _stale_found)
    if(NOT _stale_found EQUAL -1)
        message(FATAL_ERROR
            "HighsIO.cpp was patched by an older version of mip-concurrent's "
            "cmake/highs_patch/apply_patch.cmake (expected '${MARKER}'). "
            "The inserted text has changed since; an in-place rewrite is not safe. "
            "${CLEAN_REBUILD}")
    endif()
endif()

# ── HighsIO.cpp: banner, so logs from builds with this patch can be told apart ──
# One line after mip-heuristics' own "mip-heuristics patch active" line, in
# highsLogHeader, the single banner site of the CLI and the library API.  It
# anchors on the upstream line that follows both banners, so it lands after
# mip-heuristics' line without depending on that line's text.  Keep the
# leading "mip-concurrent patch version" stable: the probe above and the root
# CMakeLists.txt search for it.
if(_marker_found EQUAL -1)
    set(_anchor "  if (HighsExternalApi::isAvailable<HighsExtras::blas>()) {")
    string(REPLACE
      "${_anchor}"
      "  highsLogUser(log_options, HighsLogType::kInfo,\n               \"${MARKER} (spoorendonk/mip-concurrent)\\n\");\n\n${_anchor}"
      IO_CONTENT "${IO_CONTENT}")

    string(REGEX MATCHALL "mip-concurrent patch version" _hits "${IO_CONTENT}")
    list(LENGTH _hits _hit_count)
    if(NOT _hit_count EQUAL 1)
        message(FATAL_ERROR
            "HighsIO.cpp post-patch sanity check failed for the mip-concurrent "
            "banner (hits=${_hit_count}): the HighsExtras::blas anchor in "
            "highsLogHeader no longer matches exactly once (upstream reformat?). "
            "Update the banner block in cmake/highs_patch/apply_patch.cmake. "
            "${CLEAN_REBUILD}")
    endif()
    file(WRITE "${IO_DIR}/HighsIO.cpp" "${IO_CONTENT}")
    message(STATUS "Applied banner '${MARKER}' to HighsIO.cpp")
else()
    message(STATUS "mip-concurrent banner already applied to HighsIO.cpp, skipping")
endif()

# ── HighsMipSolverData.cpp: user-solution pre-screen in the reduced space (#32) ──
# queryExternalSolution passes a supplied solution's objective in the original
# space, sense and offset included, to addIncumbent, which pre-screens it with
# `solobj < upper_bound`; upper_bound is in reduced minimisation form, without
# the offset.  Once a worker has an incumbent, an improving import was dropped
# silently whenever the reduced model's offset made the two disagree.  Convert
# first, as the comment above the call derives and the MIP-start path in the
# same file does: s*p - f1, with s the original sense and f1 the reduced
# model's offset.  addIncumbent recomputes the objective of a solution it
# keeps (transformNewIntegerFeasibleSolution), so only the screen changes.
file(READ "${MIP_DIR}/HighsMipSolverData.cpp" MIP_DATA_CONTENT)
set(_prescreen_fix "user_solution_objective_value * (int)mipsolver.orig_model_->sense_ -")
string(FIND "${MIP_DATA_CONTENT}" "${_prescreen_fix}" _prescreen_found)
if(_prescreen_found EQUAL -1)
    string(REPLACE
      "      addIncumbent(reduced_user_solution, user_solution_objective_value,\n                   kSolutionSourceUserSolution, print_display_line,\n                   is_user_solution);"
      "      // mip-concurrent #32: screen in the reduced space, as the MIP start does.\n      addIncumbent(reduced_user_solution,\n                   ${_prescreen_fix}\n                       mipsolver.model_->offset_,\n                   kSolutionSourceUserSolution, print_display_line,\n                   is_user_solution);"
      MIP_DATA_CONTENT "${MIP_DATA_CONTENT}")

    string(REGEX MATCHALL "mip-concurrent #32" _hits "${MIP_DATA_CONTENT}")
    list(LENGTH _hits _hit_count)
    if(NOT _hit_count EQUAL 1)
        message(FATAL_ERROR
            "HighsMipSolverData.cpp post-patch sanity check failed for the "
            "user-solution pre-screen fix (hits=${_hit_count}): the "
            "addIncumbent(reduced_user_solution, ...) call in "
            "queryExternalSolution no longer matches exactly (upstream "
            "reformat?). Update the #32 block in "
            "cmake/highs_patch/apply_patch.cmake. ${CLEAN_REBUILD}")
    endif()
    file(WRITE "${MIP_DIR}/HighsMipSolverData.cpp" "${MIP_DATA_CONTENT}")
    message(STATUS "Applied user-solution pre-screen fix (#32) to HighsMipSolverData.cpp")
else()
    message(STATUS "User-solution pre-screen fix (#32) already applied, skipping")
endif()
