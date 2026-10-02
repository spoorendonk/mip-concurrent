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
# Version 3: Stage 2 exchange patches (#15, #16, #17).
set(PATCH_VERSION "3")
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

# ── External stop (#17): what the blocks below do, and two helpers ──
# HiGHS's MIP solver carries a terminator (HighsTerminator): a record of
# model statuses that checkLimits (strong branching's included), the
# per-node local limits and RINS/RENS poll, and that every sub-MIP inherits
# from its parent (solveSubMip's initialiseTerminator).  Nothing upstream
# activates it, and its record is a plain array.  The blocks below make the
# record atomic, let a caller attach one through `Highs::setMipTerminator`,
# and have the LP relaxations' simplex poll the same terminator, so one
# store from any thread stops the whole solve, sub-MIPs included.
#
# Replaces the single occurrence of `old` in the variable named
# `content_var` by `new`; fatal unless `old` occurs exactly once, which is
# each block's check that its upstream anchor still matches.  Named
# parameters keep the snippets' semicolons, which a list would split on.
function(mc_replace_once content_var what old new)
    set(_content "${${content_var}}")
    string(FIND "${_content}" "${old}" _first)
    string(FIND "${_content}" "${old}" _last REVERSE)
    if(_first EQUAL -1 OR NOT _first EQUAL _last)
        message(FATAL_ERROR
            "mip-concurrent HiGHS patch: the anchor for ${what} does not match "
            "exactly once (upstream reformat?). Update its block in "
            "cmake/highs_patch/apply_patch.cmake. ${CLEAN_REBUILD}")
    endif()
    string(REPLACE "${old}" "${new}" _content "${_content}")
    set(${content_var} "${_content}" PARENT_SCOPE)
endfunction()

# Each block's post-patch sanity check: fatal unless `key`, the text the
# block inserted and keys its idempotence on, occurs exactly once.
function(mc_require_once content what key)
    string(FIND "${content}" "${key}" _first)
    string(FIND "${content}" "${key}" _last REVERSE)
    if(_first EQUAL -1 OR NOT _first EQUAL _last)
        message(FATAL_ERROR
            "mip-concurrent HiGHS patch: post-patch sanity check failed for "
            "${what}. Update its block in cmake/highs_patch/apply_patch.cmake. "
            "${CLEAN_REBUILD}")
    endif()
endfunction()

set(LP_DATA_DIR "${SOURCE_DIR}/highs/lp_data")
set(SIMPLEX_DIR "${SOURCE_DIR}/highs/simplex")

# ── HighsCallback.h: where a Highs instance keeps its terminators (#17) ──
# HighsCallback is the per-instance channel for external signals, and the
# one object both the MIP solver (its callback_) and the simplex (HEkk's
# callback_) already point at, so the terminators ride on it rather than
# on new plumbing.  HighsCallback::clear() leaves them alone: setting a user
# callback keeps an attached stop.
file(READ "${LP_DATA_DIR}/HighsCallback.h" CALLBACK_CONTENT)
set(_key "const HighsTerminator* simplex_terminator = nullptr;")
string(FIND "${CALLBACK_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    mc_replace_once(CALLBACK_CONTENT "the HighsCallback.h includes (#17)"
      "#include <functional>\n\n// forward declaration to avoid circular dependency\nenum class HighsStatus;\nclass Highs;\n"
      "#include <atomic>\n#include <functional>\n\n// forward declaration to avoid circular dependency\nenum class HighsStatus;\nclass Highs;\nstruct HighsTerminator;  // mip-concurrent #17: mip/HighsMipSolver.h\n")
    mc_replace_once(CALLBACK_CONTENT "the HighsCallback terminators (#17)"
      "  HighsCallbackInput data_in;\n"
      "  HighsCallbackInput data_in;\n  // mip-concurrent #17: the external stop the next MIP solve attaches as\n  // its terminator (Highs::setMipTerminator), and the terminator this\n  // instance's simplex polls in HEkk::bailout (Highs::setSimplexTerminator).\n  std::atomic<HighsModelStatus>* mip_terminator = nullptr;\n  ${_key}\n")
    mc_require_once("${CALLBACK_CONTENT}" "the HighsCallback terminators (#17)" "${_key}")
    file(WRITE "${LP_DATA_DIR}/HighsCallback.h" "${CALLBACK_CONTENT}")
    message(STATUS "Applied the terminator fields (#17) to HighsCallback.h")
else()
    message(STATUS "Terminator fields (#17) already applied to HighsCallback.h, skipping")
endif()

# ── Highs.h: the terminator setters (#17) ──
file(READ "${SOURCE_DIR}/highs/Highs.h" HIGHS_H_CONTENT)
set(_key "void setMipTerminator(std::atomic<HighsModelStatus>* record)")
string(FIND "${HIGHS_H_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    set(_anchor "  /**\n   * @brief Set the callback method to use for HiGHS\n   */\n")
    mc_replace_once(HIGHS_H_CONTENT "the terminator setters in Highs.h (#17)"
      "${_anchor}"
      "  /**\n   * @brief mip-concurrent #17: attach an external stop to this instance's\n   * MIP solves, or detach it with nullptr.  The MIP solver polls `*record`\n   * (acquire) wherever it checks its limits, in sub-MIPs, RINS/RENS, strong\n   * branching and its LP relaxations' simplex, and ends with\n   * HighsModelStatus::kHighsInterrupt once it is not kNotset.  The caller\n   * owns `*record`, keeps it alive across run(), and stops the solve from\n   * any thread with a release store of kHighsInterrupt.  A solve that ends\n   * on its own stores kHighsInterrupt there too\n   * (HighsMipSolver::cleanupSolve), so reset it before another run.\n   */\n  ${_key} {\n    callback_.mip_terminator = record;\n  }\n\n  /**\n   * @brief mip-concurrent #17: the terminator this instance's simplex polls\n   * at each bailout check, ending with HighsModelStatus::kInterrupt once it\n   * has terminated.  HighsLpRelaxation sets it to its MIP solver's own.\n   */\n  void setSimplexTerminator(const HighsTerminator* terminator) {\n    callback_.simplex_terminator = terminator;\n  }\n\n${_anchor}")
    mc_require_once("${HIGHS_H_CONTENT}" "the terminator setters in Highs.h (#17)" "${_key}")
    file(WRITE "${SOURCE_DIR}/highs/Highs.h" "${HIGHS_H_CONTENT}")
    message(STATUS "Applied the terminator setters (#17) to Highs.h")
else()
    message(STATUS "Terminator setters (#17) already applied to Highs.h, skipping")
endif()

# ── Highs.cpp: the MIP solve attaches the caller's stop (#17) ──
# As a single-instance terminator, instance 0 of a one-entry record, and
# only for the solve itself: the presolve-only HighsMipSolver in
# runPresolve never checks its limits.
file(READ "${LP_DATA_DIR}/Highs.cpp" HIGHS_CPP_CONTENT)
set(_key "solver.initialiseTerminator(1, 0, callback_.mip_terminator);")
string(FIND "${HIGHS_CPP_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    set(_anchor "  HighsMipSolver solver(callback_, options_, lp, solution_);\n  solver.setProfiling(this->profiling_);\n")
    mc_replace_once(HIGHS_CPP_CONTENT "the MIP terminator in callSolveMip (#17)"
      "${_anchor}"
      "${_anchor}  // mip-concurrent #17: the caller's external stop, if any.\n  if (callback_.mip_terminator)\n    ${_key}\n")
    mc_require_once("${HIGHS_CPP_CONTENT}" "the MIP terminator in callSolveMip (#17)" "${_key}")
    file(WRITE "${LP_DATA_DIR}/Highs.cpp" "${HIGHS_CPP_CONTENT}")
    message(STATUS "Applied the MIP terminator (#17) to Highs.cpp")
else()
    message(STATUS "MIP terminator (#17) already applied to Highs.cpp, skipping")
endif()

# ── HighsMipSolver.h: an atomic terminator record (#17) ──
# Written from any thread (the caller's stop, or another instance's
# finish) and read by the solve's own: as a plain array it was a data race.
file(READ "${MIP_DIR}/HighsMipSolver.h" MIP_SOLVER_H_CONTENT)
set(_key "  std::atomic<HighsModelStatus>* record;  // mip-concurrent #17")
string(FIND "${MIP_SOLVER_H_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    mc_replace_once(MIP_SOLVER_H_CONTENT "HighsTerminator::record (#17)"
      "  HighsModelStatus* record;\n"
      "${_key}\n")
    mc_replace_once(MIP_SOLVER_H_CONTENT "HighsTerminator::initialise (#17)"
      "                  HighsModelStatus* record_);\n"
      "                  std::atomic<HighsModelStatus>* record_);\n")
    mc_replace_once(MIP_SOLVER_H_CONTENT "HighsMipSolver::initialiseTerminator (#17)"
      "                            HighsModelStatus* record_ = nullptr);\n"
      "                            std::atomic<HighsModelStatus>* record_ = nullptr);\n")
    mc_require_once("${MIP_SOLVER_H_CONTENT}" "the atomic terminator record (#17)" "${_key}")
    file(WRITE "${MIP_DIR}/HighsMipSolver.h" "${MIP_SOLVER_H_CONTENT}")
    message(STATUS "Applied the atomic terminator record (#17) to HighsMipSolver.h")
else()
    message(STATUS "Atomic terminator record (#17) already applied to HighsMipSolver.h, skipping")
endif()

# ── HighsMipSolver.cpp: initialiseTerminator takes the atomic record (#17) ──
file(READ "${MIP_DIR}/HighsMipSolver.cpp" MIP_SOLVER_CPP_CONTENT)
set(_key "                                          std::atomic<HighsModelStatus>* record_) {")
string(FIND "${MIP_SOLVER_CPP_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    mc_replace_once(MIP_SOLVER_CPP_CONTENT "HighsMipSolver::initialiseTerminator (#17)"
      "                                          HighsModelStatus* record_) {"
      "${_key}")
    mc_require_once("${MIP_SOLVER_CPP_CONTENT}" "HighsMipSolver::initialiseTerminator (#17)" "${_key}")
    file(WRITE "${MIP_DIR}/HighsMipSolver.cpp" "${MIP_SOLVER_CPP_CONTENT}")
    message(STATUS "Applied the atomic terminator record (#17) to HighsMipSolver.cpp")
else()
    message(STATUS "Atomic terminator record (#17) already applied to HighsMipSolver.cpp, skipping")
endif()

# ── HighsMipSolverData.cpp: the terminator's atomic accesses (#17) ──
# Release store, acquire load.  The stop carries no data, so the ordering
# guards nothing today, but it is free on x86 and leaves the record a plain
# publish/observe contract.  `terminated()` was declared upstream and never
# defined; the simplex polls it.
file(READ "${MIP_DIR}/HighsMipSolverData.cpp" MIP_DATA_CONTENT)
set(_key "bool HighsTerminator::terminated() const {")
string(FIND "${MIP_DATA_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    mc_replace_once(MIP_DATA_CONTENT "HighsTerminator::initialise (#17)"
      "                                 HighsModelStatus* record_) {"
      "                                 std::atomic<HighsModelStatus>* record_) {")
    mc_replace_once(MIP_DATA_CONTENT "HighsTerminator::terminate (#17)"
      "  this->record[this->my_instance] = HighsModelStatus::kHighsInterrupt;\n"
      "  this->record[this->my_instance].store(HighsModelStatus::kHighsInterrupt,\n                                         std::memory_order_release);\n")
    mc_replace_once(MIP_DATA_CONTENT "HighsTerminator::terminationStatus (#17)"
      "    if (this->record[instance] != HighsModelStatus::kNotset)\n      return this->record[instance];\n"
      "    const HighsModelStatus status =\n        this->record[instance].load(std::memory_order_acquire);\n    if (status != HighsModelStatus::kNotset) return status;\n")
    mc_replace_once(MIP_DATA_CONTENT "HighsTerminator::report (#17)"
      "                 int(this->record[instance]));"
      "                 int(this->record[instance].load(std::memory_order_acquire)));")
    mc_replace_once(MIP_DATA_CONTENT "HighsTerminator::terminated (#17)"
      "HighsInt HighsTerminator::concurrency() const { return this->num_instance; }\n"
      "HighsInt HighsTerminator::concurrency() const { return this->num_instance; }\n\n// mip-concurrent #17: false for an empty terminator.\n${_key}\n  return this->num_instance > 0 &&\n         this->terminationStatus() != HighsModelStatus::kNotset;\n}\n")
    mc_require_once("${MIP_DATA_CONTENT}" "the terminator's atomic accesses (#17)" "${_key}")
    file(WRITE "${MIP_DIR}/HighsMipSolverData.cpp" "${MIP_DATA_CONTENT}")
    message(STATUS "Applied the terminator's atomic accesses (#17) to HighsMipSolverData.cpp")
else()
    message(STATUS "Terminator's atomic accesses (#17) already applied, skipping")
endif()

# ── HighsLpRelaxation.cpp: the LP relaxation's simplex polls the terminator (#17) ──
# Set before every LP solve (a pointer store), so each relaxation, a
# sub-MIP's and strong branching's included, polls its own MIP solver's
# terminator, which a sub-MIP shares with its parent.  An interrupted LP is
# treated as one stopped by the time limit: an error status, after which
# the MIP's next limit check ends the solve, the terminator staying set.
file(READ "${MIP_DIR}/HighsLpRelaxation.cpp" LP_RELAXATION_CONTENT)
set(_key "lpsolver.setSimplexTerminator(&mipsolver.terminator_);")
string(FIND "${LP_RELAXATION_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    set(_anchor "  lpsolver.setOptionValue(\"time_limit\", this_time_limit);\n")
    mc_replace_once(LP_RELAXATION_CONTENT "the simplex terminator in HighsLpRelaxation::run (#17)"
      "${_anchor}"
      "${_anchor}  // mip-concurrent #17: the MIP's external stop interrupts this LP too.\n  ${_key}\n")
    mc_replace_once(LP_RELAXATION_CONTENT "the interrupted LP status (#17)"
      "    case HighsModelStatus::kTimeLimit:\n      return Status::kError;\n"
      "    case HighsModelStatus::kInterrupt:  // mip-concurrent #17: as the time limit\n    case HighsModelStatus::kTimeLimit:\n      return Status::kError;\n")
    mc_require_once("${LP_RELAXATION_CONTENT}" "the simplex terminator in HighsLpRelaxation (#17)" "${_key}")
    file(WRITE "${MIP_DIR}/HighsLpRelaxation.cpp" "${LP_RELAXATION_CONTENT}")
    message(STATUS "Applied the simplex terminator (#17) to HighsLpRelaxation.cpp")
else()
    message(STATUS "Simplex terminator (#17) already applied to HighsLpRelaxation.cpp, skipping")
endif()

# ── HEkk.cpp: the simplex bails out on its terminator (#17) ──
# Beside the user's simplex-interrupt callback and with the same status,
# which the bailout assert now admits for either path.
file(READ "${SIMPLEX_DIR}/HEkk.cpp" EKK_CONTENT)
set(_key "callback_->simplex_terminator->terminated()")
string(FIND "${EKK_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    mc_replace_once(EKK_CONTENT "the HEkk.cpp include (#17)"
      "#include \"simplex/HEkk.h\"\n"
      "#include \"simplex/HEkk.h\"\n\n#include \"mip/HighsMipSolver.h\"  // mip-concurrent #17: HighsTerminator\n")
    mc_replace_once(EKK_CONTENT "the HEkk::bailout assert (#17)"
      "           model_status_ == HighsModelStatus::kObjectiveTarget);\n"
      "           model_status_ == HighsModelStatus::kObjectiveTarget ||\n           model_status_ == HighsModelStatus::kInterrupt);\n")
    set(_anchor "  } else if (callback_->user_callback &&\n             callback_->active[kCallbackSimplexInterrupt]) {\n")
    mc_replace_once(EKK_CONTENT "the HEkk::bailout terminator (#17)"
      "${_anchor}"
      "  } else if (callback_->simplex_terminator &&\n             ${_key}) {\n    // mip-concurrent #17: the MIP's external stop.\n    solve_bailout_ = true;\n    model_status_ = HighsModelStatus::kInterrupt;\n${_anchor}")
    mc_require_once("${EKK_CONTENT}" "the HEkk::bailout terminator (#17)" "${_key}")
    file(WRITE "${SIMPLEX_DIR}/HEkk.cpp" "${EKK_CONTENT}")
    message(STATUS "Applied the simplex terminator (#17) to HEkk.cpp")
else()
    message(STATUS "Simplex terminator (#17) already applied to HEkk.cpp, skipping")
endif()
