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
# Version 4: the terminated-restart guard in evaluateRootNode (Stage 3).
# Version 5: Stage 4, switchable dual presolve reductions (#26).
set(PATCH_VERSION "5")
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

# ── Helpers for the Stage 2 blocks below (#15, #16, #17) ──
# mc_count(<out> <content> <needle>): occurrences of the literal `needle`.
function(mc_count out content needle)
    string(REPLACE "${needle}" "" _without "${content}")
    string(LENGTH "${content}" _len)
    string(LENGTH "${_without}" _len_without)
    string(LENGTH "${needle}" _len_needle)
    math(EXPR _count "(${_len} - ${_len_without}) / ${_len_needle}")
    set(${out} ${_count} PARENT_SCOPE)
endfunction()

# mc_replace_once(<content_var> <anchor> <replacement> <what>): replaces the
# one occurrence of the upstream `anchor` in the caller's `content_var`;
# fatal, naming `what`, unless it occurs exactly once.
function(mc_replace_once content_var anchor replacement what)
    mc_count(_count "${${content_var}}" "${anchor}")
    if(NOT _count EQUAL 1)
        message(FATAL_ERROR
            "mip-concurrent HiGHS patch: the anchor for ${what} matches "
            "${_count} times, not once (upstream reformat?). Update that block "
            "in cmake/highs_patch/apply_patch.cmake. ${CLEAN_REBUILD}")
    endif()
    string(REPLACE "${anchor}" "${replacement}" _content "${${content_var}}")
    set(${content_var} "${_content}" PARENT_SCOPE)
endfunction()

# mc_expect(<content> <needle> <count> <file> <what>): the post-patch sanity
# check, fatal unless `needle` occurs `count` times.
function(mc_expect content needle count file what)
    mc_count(_hits "${content}" "${needle}")
    if(NOT _hits EQUAL ${count})
        message(FATAL_ERROR
            "${file} post-patch sanity check failed for ${what} "
            "(hits=${_hits}, expected ${count}). Update that block in "
            "cmake/highs_patch/apply_patch.cmake. ${CLEAN_REBUILD}")
    endif()
endfunction()

# ── Dual presolve reductions, switchable (#26) ──
# With bounds shared between workers, dual reductions in two workers could
# together cut off every optimal solution, so all but one worker run without
# them, through `presolve_rule_off`.  Upstream, three of the dual rules ignore
# their bit, and one dual argument has none:
#   - Dominated columns (rule 5, bit 32) sat before kPresolveRuleFirstAllowOff,
#     so its bit was refused with a warning.  The enum below moves that marker
#     onto it instead of moving the rule: every rule keeps its value and bit,
#     so existing masks (the light-separation seat's 114688) mean what they
#     did.  Both routines applying it, detectDominatedCol (strong and weak
#     domination; the forcing-column branch keeps its own bit) and the
#     pairwise dominatedColumns, are gated on it.
#   - Dual fixing (rule 17, bit 131072) and column stuffing (rule 18, bit
#     262144) were settable but never read; dualFixing and
#     singletonColStuffing are gated on them.
#   - The implied row-dual arguments, Achterberg et al.'s "dual substitution
#     and bound strengthening" (INFORMS J. Comput. 32(2), section 4.4, beside
#     dual fixing): an inequality whose implied row dual forces it tight
#     treated as an equation (row presolve, column implied bounds, implied
#     integrality) or as the row a free column is substituted from (free
#     column substitution, the aggregator); and the dual detection of an
#     implied-integer continuous column, which keeps only an optimal integral
#     value.  None has a rule of its own, so the dual-fixing bit switches them
#     off too, leaving each to treat only true equations as such.
# Forcing columns (bit 128), dependent free columns (bit 2048) and parallel
# rows and columns (bit 8192) already honour their bits.  Cutoff-based
# reductions (reduced-cost fixing, objective propagation) are not presolve
# rules and stay on.
set(HCONST_H "${SOURCE_DIR}/highs/lp_data/HConst.h")
file(READ "${HCONST_H}" HCONST_CONTENT)
set(_key "  kPresolveRuleDominatedCol = kPresolveRuleFirstAllowOff,  // mip-concurrent #26\n")
string(FIND "${HCONST_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    mc_replace_once(HCONST_CONTENT
      "  kPresolveRuleDominatedCol,\n  // The remaining rules can be switched off\n  kPresolveRuleFirstAllowOff,\n  kPresolveRuleForcingRow = kPresolveRuleFirstAllowOff,\n"
      "  // The remaining rules can be switched off\n  kPresolveRuleFirstAllowOff,\n${_key}  kPresolveRuleForcingRow,\n"
      "the switchable dominated-column rule (#26)")
    mc_expect("${HCONST_CONTENT}" "mip-concurrent #26" 1 "HConst.h"
        "the switchable dominated-column rule (#26)")
    file(WRITE "${HCONST_H}" "${HCONST_CONTENT}")
    message(STATUS "Applied the switchable dominated-column rule (#26) to HConst.h")
else()
    message(STATUS "Switchable dominated-column rule (#26) already in HConst.h, skipping")
endif()

set(PRESOLVE_DIR "${SOURCE_DIR}/highs/presolve")
file(READ "${PRESOLVE_DIR}/HPresolve.h" HPRESOLVE_H_CONTENT)
set(_key "  bool dualImpliedArgumentsAllowed() const;  // mip-concurrent #26\n")
string(FIND "${HPRESOLVE_H_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    mc_replace_once(HPRESOLVE_H_CONTENT
      "  bool isDualImpliedFree(HighsInt row) const;\n"
      "  bool isDualImpliedFree(HighsInt row) const;\n${_key}"
      "HPresolve::dualImpliedArgumentsAllowed (#26)")
    mc_expect("${HPRESOLVE_H_CONTENT}" "mip-concurrent #26" 1 "HPresolve.h"
        "HPresolve::dualImpliedArgumentsAllowed (#26)")
    file(WRITE "${PRESOLVE_DIR}/HPresolve.h" "${HPRESOLVE_H_CONTENT}")
    message(STATUS "Applied the dual-argument switch (#26) to HPresolve.h")
else()
    message(STATUS "Dual-argument switch (#26) already in HPresolve.h, skipping")
endif()

file(READ "${PRESOLVE_DIR}/HPresolve.cpp" HPRESOLVE_CONTENT)
set(_key "bool HPresolve::dualImpliedArgumentsAllowed() const {")
string(FIND "${HPRESOLVE_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    # The implied row-dual arguments.  They read the option itself, not
    # analysis_.allow_rule_: okSetInput calls isDualImpliedFree before run()
    # sets that up.
    set(_def [=[
// mip-concurrent #26: the implied row-dual arguments are dual reductions,
// switched off with dual fixing (see the patch script).
bool HPresolve::dualImpliedArgumentsAllowed() const {
  return !(options->presolve_rule_off & (HighsInt{1} << kPresolveRuleDualFixing));
}

bool HPresolve::isDualImpliedFree(HighsInt row) const {
  if (!dualImpliedArgumentsAllowed()) return isEquation(row);
]=])
    mc_replace_once(HPRESOLVE_CONTENT
      "bool HPresolve::isDualImpliedFree(HighsInt row) const {\n"
      "${_def}"
      "the dual-argument switch in isDualImpliedFree (#26)")
    mc_replace_once(HPRESOLVE_CONTENT
      "  bool isLbndPositive =\n      implRowDualLower[row] > options->dual_feasibility_tolerance;\n"
      "  bool isLbndPositive =\n      dualImpliedArgumentsAllowed() &&  // mip-concurrent #26\n      implRowDualLower[row] > options->dual_feasibility_tolerance;\n"
      "the dual-argument switch in isImpliedEquationAtLower (#26)")
    mc_replace_once(HPRESOLVE_CONTENT
      "  bool isUbndNegative =\n      implRowDualUpper[row] < -options->dual_feasibility_tolerance;\n"
      "  bool isUbndNegative =\n      dualImpliedArgumentsAllowed() &&  // mip-concurrent #26\n      implRowDualUpper[row] < -options->dual_feasibility_tolerance;\n"
      "the dual-argument switch in isImpliedEquationAtUpper (#26)")
    mc_replace_once(HPRESOLVE_CONTENT
      "  if (!runDualDetection) return StatusResult(false);\n\n  if ((model->col_lower_[col] != -kHighsInf &&\n"
      "  // mip-concurrent #26: the dual detection keeps only an optimal value.\n  if (!runDualDetection || !dualImpliedArgumentsAllowed())\n    return StatusResult(false);\n\n  if ((model->col_lower_[col] != -kHighsInf &&\n"
      "the dual-argument switch in isImpliedInteger (#26)")

    # The rules: each routine returns before doing anything when its bit is set.
    mc_replace_once(HPRESOLVE_CONTENT
      "HPresolve::Result HPresolve::dominatedColumns(\n    HighsPostsolveStack& postsolve_stack) {\n"
      "HPresolve::Result HPresolve::dominatedColumns(\n    HighsPostsolveStack& postsolve_stack) {\n  // mip-concurrent #26\n  if (!analysis_.allow_rule_[kPresolveRuleDominatedCol]) return Result::kOk;\n"
      "the dominated-column switch in dominatedColumns (#26)")
    mc_replace_once(HPRESOLVE_CONTENT
      "    if (direction * bound == -kHighsInf) return Result::kDualInfeasible;\n"
      "    if (direction * bound == -kHighsInf) return Result::kDualInfeasible;\n    // mip-concurrent #26\n    if (!analysis_.allow_rule_[kPresolveRuleDominatedCol]) return Result::kOk;\n"
      "the dominated-column switch in detectDominatedCol (#26)")
    mc_replace_once(HPRESOLVE_CONTENT
      "    if (direction * bound != -kHighsInf) {\n"
      "    if (direction * bound != -kHighsInf) {\n      // mip-concurrent #26\n      if (!analysis_.allow_rule_[kPresolveRuleDominatedCol]) return Result::kOk;\n"
      "the weakly-dominated-column switch in detectDominatedCol (#26)")
    mc_replace_once(HPRESOLVE_CONTENT
      "HPresolve::Result HPresolve::dualFixing(HighsPostsolveStack& postsolve_stack,\n                                        HighsInt col) {\n"
      "HPresolve::Result HPresolve::dualFixing(HighsPostsolveStack& postsolve_stack,\n                                        HighsInt col) {\n  // mip-concurrent #26\n  if (!analysis_.allow_rule_[kPresolveRuleDualFixing]) return Result::kOk;\n"
      "the dual-fixing switch (#26)")
    mc_replace_once(HPRESOLVE_CONTENT
      "HPresolve::Result HPresolve::singletonColStuffing(\n    HighsPostsolveStack& postsolve_stack, HighsInt col) {\n"
      "HPresolve::Result HPresolve::singletonColStuffing(\n    HighsPostsolveStack& postsolve_stack, HighsInt col) {\n  // mip-concurrent #26\n  if (!analysis_.allow_rule_[kPresolveRuleColStuffing]) return Result::kOk;\n"
      "the column-stuffing switch (#26)")
    mc_expect("${HPRESOLVE_CONTENT}" "mip-concurrent #26" 9 "HPresolve.cpp"
        "the dual presolve switches (#26)")
    file(WRITE "${PRESOLVE_DIR}/HPresolve.cpp" "${HPRESOLVE_CONTENT}")
    message(STATUS "Applied the dual presolve switches (#26) to HPresolve.cpp")
else()
    message(STATUS "Dual presolve switches (#26) already in HPresolve.cpp, skipping")
endif()

# ── External stop (#17): what the blocks below do ──
# HiGHS's MIP solver carries a terminator (HighsTerminator): a record of
# model statuses that checkLimits (strong branching's included), the
# per-node local limits and RINS/RENS poll, and that every sub-MIP inherits
# from its parent (solveSubMip's initialiseTerminator).  Nothing upstream
# activates it, and its record is a plain array.  The blocks below make the
# record atomic, let a caller attach one through `Highs::setMipTerminator`,
# and have the LP relaxations' simplex poll the same terminator, so one
# store from any thread stops the solve, sub-MIPs included.  Only the
# simplex polls it: an LP solved by an interior point method (IPX or HiPO:
# an IPM seat's root LP, the iteration-limit fallback) and the separate
# Highs instances mip-heuristics' heuristics run (its FPR LP, PDLP) are not
# interrupted; they end on the time limit, and the MIP stops at its next
# limit check after they return.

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
    mc_replace_once(CALLBACK_CONTENT
      "#include <functional>\n\n// forward declaration to avoid circular dependency\nenum class HighsStatus;\nclass Highs;\n"
      "#include <atomic>\n#include <functional>\n\n// forward declaration to avoid circular dependency\nenum class HighsStatus;\nclass Highs;\nstruct HighsTerminator;  // mip-concurrent #17: mip/HighsMipSolver.h\n"
      "the HighsCallback.h includes (#17)")
    mc_replace_once(CALLBACK_CONTENT
      "  HighsCallbackInput data_in;\n"
      "  HighsCallbackInput data_in;\n  // mip-concurrent #17: the external stop the next MIP solve attaches as\n  // its terminator (Highs::setMipTerminator), and the terminator this\n  // instance's simplex polls in HEkk::bailout (Highs::setSimplexTerminator).\n  std::atomic<HighsModelStatus>* mip_terminator = nullptr;\n  ${_key}\n"
      "the HighsCallback terminators (#17)")
    mc_expect("${CALLBACK_CONTENT}" "${_key}" 1 "HighsCallback.h" "the HighsCallback terminators (#17)")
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
    mc_replace_once(HIGHS_H_CONTENT
      "${_anchor}"
      "  /**\n   * @brief mip-concurrent #17: attach an external stop to this instance's\n   * MIP solves, or detach it with nullptr.  The MIP solver polls `*record`\n   * (acquire) wherever it checks its limits, in sub-MIPs, RINS/RENS, strong\n   * branching and its LP relaxations' simplex, and ends with\n   * HighsModelStatus::kHighsInterrupt once it is not kNotset.  LPs solved\n   * by IPX or HiPO, and the separate Highs instances of mip-heuristics'\n   * heuristics (its FPR LP, PDLP), do not poll it: they end on the time\n   * limit, and the MIP stops at its next limit check.  The caller\n   * owns `*record`, keeps it alive across run(), and stops the solve from\n   * any thread with a release store of kHighsInterrupt.  A solve that ends\n   * on its own stores kHighsInterrupt there too\n   * (HighsMipSolver::cleanupSolve), so reset it before another run.\n   */\n  ${_key} {\n    callback_.mip_terminator = record;\n  }\n\n  /**\n   * @brief mip-concurrent #17: the terminator this instance's simplex polls\n   * at each bailout check, ending with HighsModelStatus::kInterrupt once it\n   * has terminated.  HighsLpRelaxation sets it to its MIP solver's own.\n   */\n  void setSimplexTerminator(const HighsTerminator* terminator) {\n    callback_.simplex_terminator = terminator;\n  }\n\n${_anchor}"
      "the terminator setters in Highs.h (#17)")
    mc_expect("${HIGHS_H_CONTENT}" "${_key}" 1 "Highs.h" "the terminator setters in Highs.h (#17)")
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
    mc_replace_once(HIGHS_CPP_CONTENT
      "${_anchor}"
      "${_anchor}  // mip-concurrent #17: the caller's external stop, if any.\n  if (callback_.mip_terminator)\n    ${_key}\n"
      "the MIP terminator in callSolveMip (#17)")
    mc_expect("${HIGHS_CPP_CONTENT}" "${_key}" 1 "Highs.cpp" "the MIP terminator in callSolveMip (#17)")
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
    mc_replace_once(MIP_SOLVER_H_CONTENT
      "  HighsModelStatus* record;\n"
      "${_key}\n"
      "HighsTerminator::record (#17)")
    mc_replace_once(MIP_SOLVER_H_CONTENT
      "                  HighsModelStatus* record_);\n"
      "                  std::atomic<HighsModelStatus>* record_);\n"
      "HighsTerminator::initialise (#17)")
    mc_replace_once(MIP_SOLVER_H_CONTENT
      "                            HighsModelStatus* record_ = nullptr);\n"
      "                            std::atomic<HighsModelStatus>* record_ = nullptr);\n"
      "HighsMipSolver::initialiseTerminator (#17)")
    mc_expect("${MIP_SOLVER_H_CONTENT}" "${_key}" 1 "HighsMipSolver.h" "the atomic terminator record (#17)")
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
    mc_replace_once(MIP_SOLVER_CPP_CONTENT
      "                                          HighsModelStatus* record_) {"
      "${_key}"
      "HighsMipSolver::initialiseTerminator (#17)")
    mc_expect("${MIP_SOLVER_CPP_CONTENT}" "${_key}" 1 "HighsMipSolver.cpp" "HighsMipSolver::initialiseTerminator (#17)")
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
    mc_replace_once(MIP_DATA_CONTENT
      "                                 HighsModelStatus* record_) {"
      "                                 std::atomic<HighsModelStatus>* record_) {"
      "HighsTerminator::initialise (#17)")
    mc_replace_once(MIP_DATA_CONTENT
      "  this->record[this->my_instance] = HighsModelStatus::kHighsInterrupt;\n"
      "  this->record[this->my_instance].store(HighsModelStatus::kHighsInterrupt,\n                                         std::memory_order_release);\n"
      "HighsTerminator::terminate (#17)")
    mc_replace_once(MIP_DATA_CONTENT
      "    if (this->record[instance] != HighsModelStatus::kNotset)\n      return this->record[instance];\n"
      "    const HighsModelStatus status =\n        this->record[instance].load(std::memory_order_acquire);\n    if (status != HighsModelStatus::kNotset) return status;\n"
      "HighsTerminator::terminationStatus (#17)")
    mc_replace_once(MIP_DATA_CONTENT
      "                 int(this->record[instance]));"
      "                 int(this->record[instance].load(std::memory_order_acquire)));"
      "HighsTerminator::report (#17)")
    mc_replace_once(MIP_DATA_CONTENT
      "HighsInt HighsTerminator::concurrency() const { return this->num_instance; }\n"
      "HighsInt HighsTerminator::concurrency() const { return this->num_instance; }\n\n// mip-concurrent #17: false for an empty terminator.\n${_key}\n  return this->num_instance > 0 &&\n         this->terminationStatus() != HighsModelStatus::kNotset;\n}\n"
      "HighsTerminator::terminated (#17)")
    mc_expect("${MIP_DATA_CONTENT}" "${_key}" 1 "HighsMipSolverData.cpp" "the terminator's atomic accesses (#17)")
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
    mc_replace_once(LP_RELAXATION_CONTENT
      "${_anchor}"
      "${_anchor}  // mip-concurrent #17: the MIP's external stop interrupts this LP too.\n  ${_key}\n"
      "the simplex terminator in HighsLpRelaxation::run (#17)")
    mc_replace_once(LP_RELAXATION_CONTENT
      "    case HighsModelStatus::kTimeLimit:\n      return Status::kError;\n"
      "    case HighsModelStatus::kInterrupt:  // mip-concurrent #17: as the time limit\n    case HighsModelStatus::kTimeLimit:\n      return Status::kError;\n"
      "the interrupted LP status (#17)")
    mc_expect("${LP_RELAXATION_CONTENT}" "${_key}" 1 "HighsLpRelaxation.cpp" "the simplex terminator in HighsLpRelaxation (#17)")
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
    mc_replace_once(EKK_CONTENT
      "#include \"simplex/HEkk.h\"\n"
      "#include \"simplex/HEkk.h\"\n\n#include \"mip/HighsMipSolver.h\"  // mip-concurrent #17: HighsTerminator\n"
      "the HEkk.cpp include (#17)")
    mc_replace_once(EKK_CONTENT
      "           model_status_ == HighsModelStatus::kObjectiveTarget);\n"
      "           model_status_ == HighsModelStatus::kObjectiveTarget ||\n           model_status_ == HighsModelStatus::kInterrupt);\n"
      "the HEkk::bailout assert (#17)")
    set(_anchor "  } else if (callback_->user_callback &&\n             callback_->active[kCallbackSimplexInterrupt]) {\n")
    mc_replace_once(EKK_CONTENT
      "${_anchor}"
      "  } else if (callback_->simplex_terminator &&\n             ${_key}) {\n    // mip-concurrent #17: the MIP's external stop.\n    solve_bailout_ = true;\n    model_status_ = HighsModelStatus::kInterrupt;\n${_anchor}"
      "the HEkk::bailout terminator (#17)")
    mc_expect("${EKK_CONTENT}" "${_key}" 1 "HEkk.cpp" "the HEkk::bailout terminator (#17)")
    file(WRITE "${SIMPLEX_DIR}/HEkk.cpp" "${EKK_CONTENT}")
    message(STATUS "Applied the simplex terminator (#17) to HEkk.cpp")
else()
    message(STATUS "Simplex terminator (#17) already applied to HEkk.cpp, skipping")
endif()

# ── Stage 2: the external exchange hook (#15, #16) ──
# One hook, set on a Highs instance before its run, through which the MIP
# solver reads the race's exchange pool at node boundaries:
#   - `cutoff`, the pool's best objective in minimisation form over the
#     original model (sense * objective, offset included), applied as an
#     objective cutoff (#15);
#   - `version`, the pool's change counter: while it is unchanged a poll is
#     one acquire load and nothing else;
#   - `pull`, which hands over the pool's best solution when it beats the
#     incumbent, imported by a direct path cheaper than the user-solution
#     callback's (#16).
# It is polled in HighsSearch::dive after every evaluateNode, and at the top
# of queryExternalSolution, which HiGHS calls after setup (before the root
# node), at five root points and in the main loop before each plunge.  None
# of these sits inside presolve or performRestart, where upper_limit
# temporarily excludes the reduced model's offset.  Only the top-level
# solver polls: a sub-MIP shares its parent's HighsCallback but solves a
# restricted copy of the presolved model, whose offset is not the parent's,
# and it starts with the parent's upper limit as its objective_bound anyway.
# Nor is it polled under the parallel lock, which the worker never takes
# (threads=1).
#
# HiGHS v1.15.1 has no Fourier-Motzkin objective reformulation in presolve
# (none of its presolve rules substitutes the objective into a column), so
# there is nothing to keep off for #16; a pin bump must check this again,
# since mapping an original-space solution into presolved space does not
# handle such a column.

# ── HighsCallback.h: the hook's struct, carried in HighsCallback (#15, #16) ──
set(CALLBACK_H "${SOURCE_DIR}/highs/lp_data/HighsCallback.h")
file(READ "${CALLBACK_H}" CALLBACK_H_CONTENT)
string(FIND "${CALLBACK_H_CONTENT}" "struct HighsExternalExchange" _found)
if(_found EQUAL -1)
    # <atomic> is not added here: the #17 block above already includes it.
    mc_replace_once(CALLBACK_H_CONTENT "#include <functional>\n"
        "#include <cstdint>\n#include <functional>\n#include <vector>\n"
        "HighsCallback.h includes")
    set(_struct [=[
// mip-concurrent #15/#16: an external solution exchange the MIP solver polls
// at node boundaries, set with Highs::setExternalExchange; nullptr `version`
// turns it off.  The owner writes the two atomics from any thread, releasing,
// and keeps them alive for the run; the solver only loads them, acquiring.
// Everything else is the solver thread's: it calls `pull` and writes the
// statistics, which the owner reads once the run has returned.  Polled by the
// top-level MIP solver only, never by a sub-MIP or under the parallel lock.
struct HighsExternalExchange {
  // The best objective known outside, in minimisation form over the original
  // model: sense * objective, offset included; +inf for none.  Applied as an
  // objective cutoff, never as an incumbent, whenever `version` changes.
  const std::atomic<double>* cutoff = nullptr;
  // Bumped by the owner after every change to `cutoff` or to what `pull` can
  // return; a poll that finds it unchanged does nothing else.
  const std::atomic<uint64_t>* version = nullptr;
  // Called when `version` has changed, with the incumbent's objective in the
  // same minimisation form (+inf for none): writes a solution of the original
  // model that beats it to `x`, and its objective, in the model's sense with
  // its offset, to `objective`; false for none.  The solver does not check it
  // in the original space again (the owner must have), only once mapped.
  std::function<bool(double primal_key, std::vector<double>& x,
                     double& objective)>
      pull;
  // Statistics.  `polls` counts every poll and `changes` those that saw a new
  // version; only the latter are timed.  `cutoffs` counts cutoffs that lowered
  // the upper limit beyond what the incumbent set, each below the incumbent
  // by more than 1e-9 relative to max(1, |key|, |offset|, |bound|);
  // `imports` and `import_rejects` the pulled solutions that did and did not
  // become the incumbent.  `import_time` is the seconds spent in `pull` and
  // the import, `cutoff_time` those spent applying cutoffs.
  int64_t polls = 0;
  int64_t changes = 0;
  int64_t cutoffs = 0;
  int64_t imports = 0;
  int64_t import_rejects = 0;
  double import_time = 0.0;
  double cutoff_time = 0.0;
};

struct HighsCallback {
]=])
    mc_replace_once(CALLBACK_H_CONTENT "struct HighsCallback {\n" "${_struct}"
        "HighsExternalExchange")
    mc_replace_once(CALLBACK_H_CONTENT "  HighsCallbackInput data_in;\n"
        "  HighsCallbackInput data_in;\n  // mip-concurrent #15/#16: see HighsExternalExchange.\n  HighsExternalExchange external_exchange;\n"
        "HighsCallback::external_exchange")
    mc_expect("${CALLBACK_H_CONTENT}" "HighsExternalExchange external_exchange;" 1
        "HighsCallback.h" "the external exchange hook (#15, #16)")
    file(WRITE "${CALLBACK_H}" "${CALLBACK_H_CONTENT}")
    message(STATUS "Applied the external exchange hook (#15, #16) to HighsCallback.h")
else()
    message(STATUS "External exchange hook (#15, #16) already in HighsCallback.h, skipping")
endif()

# ── Highs.h: set and read the hook (#15, #16) ──
set(HIGHS_H "${SOURCE_DIR}/highs/Highs.h")
file(READ "${HIGHS_H}" HIGHS_H_CONTENT)
string(FIND "${HIGHS_H_CONTENT}" "setExternalExchange" _found)
if(_found EQUAL -1)
    set(_anchor "  HighsStatus stopCallback(const HighsCallbackType callback_type);\n")
    set(_methods [=[

  /**
   * @brief mip-concurrent #15/#16: set the external exchange the MIP solver
   * polls (see HighsExternalExchange), and read it back, statistics
   * included, once the run has returned
   */
  void setExternalExchange(HighsExternalExchange exchange) {
    callback_.external_exchange = std::move(exchange);
  }
  const HighsExternalExchange& getExternalExchange() const {
    return callback_.external_exchange;
  }
]=])
    mc_replace_once(HIGHS_H_CONTENT "${_anchor}" "${_anchor}${_methods}" "Highs::setExternalExchange")
    mc_expect("${HIGHS_H_CONTENT}" "setExternalExchange" 1 "Highs.h"
        "the external exchange setter (#15, #16)")
    file(WRITE "${HIGHS_H}" "${HIGHS_H_CONTENT}")
    message(STATUS "Applied the external exchange setter (#15, #16) to Highs.h")
else()
    message(STATUS "External exchange setter (#15, #16) already in Highs.h, skipping")
endif()

# ── HighsMipSolverData.h: the poll, the cutoff and the import (#15, #16) ──
set(MIP_DATA_H "${MIP_DIR}/HighsMipSolverData.h")
file(READ "${MIP_DATA_H}" MIP_DATA_H_CONTENT)
string(FIND "${MIP_DATA_H_CONTENT}" "pollExternalExchange" _found)
if(_found EQUAL -1)
    set(_anchor "      const ExternalMipSolutionQueryOrigin external_solution_query_origin);\n")
    set(_decls [=[
  // mip-concurrent #15/#16: the external exchange (HighsExternalExchange).
  // pollExternalExchange returns whether it lowered upper_limit.
  bool pollExternalExchange();
  bool applyExternalCutoff(double cutoff);
  bool importExternalSolution(const std::vector<double>& solution,
                              double objective);
  // The version last polled; whether addIncumbent is importing an external
  // solution, which is dropped rather than repaired or stored when it does
  // not map; the buffer `pull` writes to.
  uint64_t external_version_seen = 0;
  bool external_import = false;
  std::vector<double> external_solution;
]=])
    mc_replace_once(MIP_DATA_H_CONTENT "${_anchor}" "${_anchor}${_decls}"
        "HighsMipSolverData's external exchange members")
    mc_expect("${MIP_DATA_H_CONTENT}" "pollExternalExchange" 2 "HighsMipSolverData.h"
        "the external exchange members (#15, #16)")
    file(WRITE "${MIP_DATA_H}" "${MIP_DATA_H_CONTENT}")
    message(STATUS "Applied the external exchange members (#15, #16) to HighsMipSolverData.h")
else()
    message(STATUS "External exchange members (#15, #16) already in HighsMipSolverData.h, skipping")
endif()

# ── HighsMipSolverData.cpp: poll, cutoff, import; no repair for imports (#15, #16) ──
# The cutoff mirrors addIncumbent's update of the limits without an
# incumbent: upper_bound, the incumbent's objective, stays as it is.  The
# import screens the solution's objective against upper_bound in O(1) before
# mapping it, skips the original-space check queryExternalSolution makes
# (the pool has checked it), and goes through addIncumbent as a user
# solution, whose postsolve check is the only one left: a solution that does
# not map is dropped there, never repaired by an LP or stored infeasible.
file(READ "${MIP_DIR}/HighsMipSolverData.cpp" MIP_DATA_CONTENT)
string(FIND "${MIP_DATA_CONTENT}" "HighsMipSolverData::pollExternalExchange" _found)
if(_found EQUAL -1)
    mc_replace_once(MIP_DATA_CONTENT "#include <random>\n" "#include <chrono>\n#include <random>\n"
        "the <chrono> include")
    set(_anchor "HighsInt HighsMipSolverData::terminatorConcurrency() const {\n")
    set(_defs [=[
// mip-concurrent #15/#16: one acquire load while the version is unchanged.
// On a change, first imports the owner's solution if it beats the incumbent,
// whose addIncumbent moves the limits itself, then applies the cutoff, which
// moves them further only when the import did not reach it.
bool HighsMipSolverData::pollExternalExchange() {
  HighsExternalExchange& exchange = mipsolver.callback_->external_exchange;
  if (exchange.version == nullptr || mipsolver.submip || parallelLockActive())
    return false;
  ++exchange.polls;
  const uint64_t version = exchange.version->load(std::memory_order_acquire);
  if (version == external_version_seen) return false;
  external_version_seen = version;
  ++exchange.changes;
  using Clock = std::chrono::steady_clock;
  const double upper_limit_before = upper_limit;
  const Clock::time_point start = Clock::now();
  double objective = 0.0;
  if (exchange.pull && !getDomain().infeasible() &&
      exchange.pull(upper_bound + mipsolver.model_->offset_, external_solution,
                    objective)) {
    if (importExternalSolution(external_solution, objective))
      ++exchange.imports;
    else
      ++exchange.import_rejects;
  }
  const Clock::time_point imported = Clock::now();
  exchange.import_time +=
      std::chrono::duration<double>(imported - start).count();
  if (exchange.cutoff != nullptr && !getDomain().infeasible()) {
    // The key less the reduced model's offset, which already carries the
    // sense flip: the reduced, minimisation-form objective upper_limit is in.
    // Only a cutoff below the incumbent by more than a 1e-9 relative margin
    // is applied (mip-concurrent's kImportMargin): the worker's own publish
    // comes back as the pool's best through the original space, off
    // upper_bound by the rounding of key - offset, about an ulp of the
    // larger of |key| and |offset|, and must not count as an external
    // cutoff.  So the margin scales with max(1, |key|, |offset|, |bound|):
    // presolve can move most of the objective into the offset, leaving a
    // reduced bound far smaller than that rounding.
    const double key = exchange.cutoff->load(std::memory_order_acquire);
    const double offset = mipsolver.model_->offset_;
    const double cutoff = key - offset;
    const double scale = std::max({1.0, std::fabs(key), std::fabs(offset),
                                   std::fabs(upper_bound)});
    if (key < kHighsInf &&
        (upper_bound == kHighsInf || cutoff < upper_bound - 1e-9 * scale) &&
        applyExternalCutoff(cutoff))
      ++exchange.cutoffs;
    exchange.cutoff_time +=
        std::chrono::duration<double>(Clock::now() - imported).count();
  }
  return upper_limit < upper_limit_before;
}

bool HighsMipSolverData::applyExternalCutoff(double cutoff) {
  const double new_upper_limit = computeNewUpperLimit(cutoff, 0.0, 0.0);
  if (!(new_upper_limit < upper_limit)) return false;
  upper_limit = new_upper_limit;
  optimality_limit =
      computeNewUpperLimit(cutoff, mipsolver.options_mip_->mip_abs_gap,
                           mipsolver.options_mip_->mip_rel_gap);
  nodequeue.setOptimalityLimit(optimality_limit);
  for (HighsMipWorker& worker : workers) {
    worker.upper_limit = upper_limit;
    worker.optimality_limit = optimality_limit;
  }
  getDomain().propagate();
  if (!getDomain().infeasible()) redcostfixing.propagateRootRedcost(mipsolver);
  if (getDomain().infeasible()) {
    pruned_treeweight = 1.0;
    nodequeue.clear();
    return true;
  }
  cliquetable.extractObjCliques(mipsolver);
  if (getDomain().infeasible()) {
    pruned_treeweight = 1.0;
    nodequeue.clear();
    return true;
  }
  pruned_treeweight += nodequeue.performBounding(upper_limit);
  return true;
}

bool HighsMipSolverData::importExternalSolution(
    const std::vector<double>& solution, double objective) {
  if (static_cast<HighsInt>(solution.size()) != mipsolver.orig_model_->num_col_)
    return false;
  // In the reduced space, as queryExternalSolution's screen (#32).
  const double reduced_objective =
      objective * static_cast<HighsInt>(mipsolver.orig_model_->sense_) -
      mipsolver.model_->offset_;
  if (!(reduced_objective < upper_bound)) return false;
  const double upper_bound_before = upper_bound;
  external_import = true;
  addIncumbent(postSolveStack.getReducedPrimalSolution(solution),
               reduced_objective, kSolutionSourceUserSolution,
               /*print_display_line=*/true, /*is_user_solution=*/true);
  external_import = false;
  return upper_bound < upper_bound_before;
}

]=])
    mc_replace_once(MIP_DATA_CONTENT "${_anchor}" "${_defs}${_anchor}"
        "the external exchange definitions")
    set(_anchor "  assert(!mipsolver.submip);\n  HighsCallback* callback = mipsolver.callback_;\n")
    mc_replace_once(MIP_DATA_CONTENT "${_anchor}"
        "  assert(!mipsolver.submip);\n  pollExternalExchange();  // mip-concurrent #15/#16\n  HighsCallback* callback = mipsolver.callback_;\n"
        "the poll in queryExternalSolution")
    mc_replace_once(MIP_DATA_CONTENT "  bool allow_try_again = true;\n"
        "  // mip-concurrent #16: no repair LP for an external solution.\n  bool allow_try_again = !external_import;\n"
        "the repair LP switch")
    mc_replace_once(MIP_DATA_CONTENT "      if (!currentFeasible) {\n"
        "      // mip-concurrent #16: an external solution that does not map is dropped.\n      if (!currentFeasible && !external_import) {\n"
        "the infeasible-store switch")
    mc_expect("${MIP_DATA_CONTENT}" "external_import" 4 "HighsMipSolverData.cpp"
        "the external exchange (#15, #16)")
    file(WRITE "${MIP_DIR}/HighsMipSolverData.cpp" "${MIP_DATA_CONTENT}")
    message(STATUS "Applied the external exchange (#15, #16) to HighsMipSolverData.cpp")
else()
    message(STATUS "External exchange (#15, #16) already in HighsMipSolverData.cpp, skipping")
endif()

# ── HighsSearch.cpp: poll after every node of a dive (#15, #16) ──
# A cutoff or import lowering the limits can prune the node just evaluated:
# the same checks as evaluateNode's tail, with the new limits.
file(READ "${MIP_DIR}/HighsSearch.cpp" SEARCH_CONTENT)
string(FIND "${SEARCH_CONTENT}" "pollExternalExchange" _found)
if(_found EQUAL -1)
    set(_anchor "    NodeResult result = evaluateNode();\n\n    if (checkLimits(nnodes)) return result;\n")
    set(_poll [=[
    NodeResult result = evaluateNode();

    // mip-concurrent #15/#16: poll the external exchange after every node.
    if (mipsolver.mipdata_->pollExternalExchange() &&
        result == NodeResult::kOpen) {
      NodeData& currnode = nodestack.back();
      if (currnode.lower_bound > getCutoffBound()) {
        addBoundExceedingConflict();
        mipsolver.mipdata_->debugSolution.nodePruned(localdom);
        treeweight += std::ldexp(1.0, 1 - getCurrentDepth());
        currnode.opensubtrees = 0;
        result = NodeResult::kBoundExceeding;
      } else if (!inheuristic &&
                 currnode.lower_bound > getOptimalityLimit()) {
        addBoundExceedingConflict();
        result = NodeResult::kSubOptimal;
      }
    }

    if (checkLimits(nnodes)) return result;
]=])
    mc_replace_once(SEARCH_CONTENT "${_anchor}" "${_poll}" "the poll in HighsSearch::dive")
    mc_expect("${SEARCH_CONTENT}" "pollExternalExchange" 1 "HighsSearch.cpp"
        "the dive's poll (#15, #16)")
    file(WRITE "${MIP_DIR}/HighsSearch.cpp" "${SEARCH_CONTENT}")
    message(STATUS "Applied the dive's poll (#15, #16) to HighsSearch.cpp")
else()
    message(STATUS "Dive's poll (#15, #16) already in HighsSearch.cpp, skipping")
endif()

# ── HighsMipSolverData.cpp: a stop during the root LP ends the root (Stage 3) ──
# The terminator interrupts the root LP's simplex (#17), which the LP
# relaxation reports as an error, not infeasible, so `evaluateRootNode` goes
# on to its first restart test.  With enough columns fixed (an LNS
# neighbourhood) it restarts, and `performRestart` returns early on
# `terminate()` without setting a model status, so the root jumps back to
# `restart:` and loops, re-presolving without end or crashing on a domain the
# early return left half-built.  The second restart site in the same function
# already returns on `terminate()` after `performRestart`; the first gets the
# same guard.
file(READ "${MIP_DIR}/HighsMipSolverData.cpp" MIP_DATA_CONTENT)
set(_key "      // mip-concurrent: as the second restart site, stop on a terminated solve.\n      if (mipsolver.terminate()) return clockOff(profiling);\n")
string(FIND "${MIP_DATA_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    set(_anchor "      profiling->stop(kMipClockPerformRestart);\n      ++numRestartsRoot;\n")
    mc_replace_once(MIP_DATA_CONTENT
      "${_anchor}"
      "      profiling->stop(kMipClockPerformRestart);\n${_key}      ++numRestartsRoot;\n"
      "the terminated-restart guard in evaluateRootNode")
    mc_expect("${MIP_DATA_CONTENT}" "${_key}" 1 "HighsMipSolverData.cpp"
        "the terminated-restart guard in evaluateRootNode")
    file(WRITE "${MIP_DIR}/HighsMipSolverData.cpp" "${MIP_DATA_CONTENT}")
    message(STATUS "Applied the terminated-restart guard to HighsMipSolverData.cpp")
else()
    message(STATUS "Terminated-restart guard already in HighsMipSolverData.cpp, skipping")
endif()
