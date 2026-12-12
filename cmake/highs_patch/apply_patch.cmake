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
# checked against the mip-heuristics-patched tree, not against plain v1.16.1.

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
# Version 5: Stage 4, switchable dual presolve reductions (#26) and the
#            bound exchange (#25, #28, #29).
# Version 6: presolve polls the race's stop (#37).
# Version 7: bounds shared through +-1 integral column maps (#34).
# Version 8: a poll tries the next pulled solution after a failed import (#48).
# Version 9: bounds shared through affine column maps, and on continuous
#            columns with a safety relaxation (#43).
# Version 10: bounds exchanged at the root node's query points (#45).
# Version 11: the root ends on a domain emptied at its last points (#45).
# Version 12: root separation, its probing and ziRound poll the race's
#            stop (#65).
# Version 13: strong dual reductions switchable apart from weak ones (#46).
# Version 14: continuous bounds shared exactly, and SCIP's
#            bound-strengthening filter on imports (#63).
# Version 15: the local search hook at the root and in the tree (#66).
# Version 16: the repair LP switchable for imports (#61).
# Version 17: the root LP solution handed out once (#75).
# Version 18: child and node selection options (#53).
# Version 19: HiGHS's adoption of an imported limit timed apart (#87).
# Version 20: the LP solvers' stop poll and the root basis hook (#95).
# Version 22: re-anchored on HiGHS v1.16.0, which screens a user solution in
#            the reduced space itself (the #32 block is dropped) (#104).
# Version 24: the analytic centre, IPX's drop loops and the clique merging
#            poll the race's stop (#129).
# Version 25: the search workers' solutions are added before an infeasible
#            one raises the bound (#130).
# Version 26: re-anchored on HiGHS v1.16.1; a MIP solve keeps its
#            objective_bound (#141).
# Version 27: randomized rounding and shifting poll the race's stop (#153).
# Version 28: the improving-solution callback carries the solution's source
#            letter (#161).
set(PATCH_VERSION "28")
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
# them, through `presolve_rule_off`.  HiGHS v1.16 honours every rule bit
# (chooseRules clears allow_rule_ for each set bit) and gates the calls of
# detectDominatedCol, dualFixing and singletonColStuffing on their rules
# itself; weak domination, and the forcing column nested in it, has its own
# rule (WeaklyDominatedCol), forced off with DominatedCol.  What is left here:
#   - The pairwise dominatedColumns runs ungated from the presolve loop; it is
#     gated on the dominated-column rule.
#   - The implied row-dual arguments, Achterberg et al.'s "dual substitution
#     and bound strengthening" (INFORMS J. Comput. 32(2), section 4.4, beside
#     dual fixing): an inequality whose implied row dual forces it tight
#     treated as an equation (row presolve, column implied bounds, implied
#     integrality) or as the row a free column is substituted from (free
#     column substitution, the aggregator); and the dual detection of an
#     implied-integer continuous column, which keeps only an optimal integral
#     value.  None has a rule of its own, so the dual-fixing bit switches them
#     off too, leaving each to treat only true equations as such.
# The worker's mask also sets the forcing-column, dependent-free-column,
# parallel, column-stuffing, probing dual-fixing and weak-domination bits,
# which upstream honours.  Cutoff-based reductions (reduced-cost fixing,
# objective propagation) are not presolve rules and stay on.  Not a
# reduction, so left alone: checkRowDualInfeasible's dual-infeasibility
# claim from the implied row duals.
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
    # allow_rule_: okSetInput calls isDualImpliedFree before run() sets that
    # up.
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
    # The two-argument forms (v1.16.1), which the one-argument ones call.
    mc_replace_once(HPRESOLVE_CONTENT
      "  return model->row_lower_[row] != -kHighsInf &&\n         implDualLower > options->dual_feasibility_tolerance;\n"
      "  return dualImpliedArgumentsAllowed() &&  // mip-concurrent #26\n         model->row_lower_[row] != -kHighsInf &&\n         implDualLower > options->dual_feasibility_tolerance;\n"
      "the dual-argument switch in isImpliedEquationAtLower (#26)")
    mc_replace_once(HPRESOLVE_CONTENT
      "  return model->row_upper_[row] != kHighsInf &&\n         implDualUpper < -options->dual_feasibility_tolerance;\n"
      "  return dualImpliedArgumentsAllowed() &&  // mip-concurrent #26\n         model->row_upper_[row] != kHighsInf &&\n         implDualUpper < -options->dual_feasibility_tolerance;\n"
      "the dual-argument switch in isImpliedEquationAtUpper (#26)")
    mc_expect("${HPRESOLVE_CONTENT}" "mip-concurrent #26" 3 "HPresolve.cpp"
        "the dual-argument switches (#26)")
    file(WRITE "${PRESOLVE_DIR}/HPresolve.cpp" "${HPRESOLVE_CONTENT}")
    message(STATUS "Applied the dual-argument switches (#26) to HPresolve.cpp")
else()
    message(STATUS "Dual-argument switches (#26) already in HPresolve.cpp, skipping")
endif()

file(READ "${PRESOLVE_DIR}/HPresolveImpliedInts.cpp" HPRESOLVE_II_CONTENT)
set(_key "mip-concurrent #26")
string(FIND "${HPRESOLVE_II_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    mc_replace_once(HPRESOLVE_II_CONTENT
      "  if (!runDualDetection) return StatusResult(false);\n\n  if ((model->col_lower_[col] != -kHighsInf &&\n"
      "  // ${_key}: the dual detection keeps only an optimal value.\n  if (!runDualDetection || !dualImpliedArgumentsAllowed())\n    return StatusResult(false);\n\n  if ((model->col_lower_[col] != -kHighsInf &&\n"
      "the dual-argument switch in isImpliedInteger (#26)")
    mc_expect("${HPRESOLVE_II_CONTENT}" "${_key}" 1 "HPresolveImpliedInts.cpp"
        "the dual-argument switch in isImpliedInteger (#26)")
    file(WRITE "${PRESOLVE_DIR}/HPresolveImpliedInts.cpp" "${HPRESOLVE_II_CONTENT}")
    message(STATUS "Applied the dual-argument switch (#26) to HPresolveImpliedInts.cpp")
else()
    message(STATUS "Dual-argument switch (#26) already in HPresolveImpliedInts.cpp, skipping")
endif()

file(READ "${PRESOLVE_DIR}/HPresolveDominatedCols.cpp" HPRESOLVE_DC_CONTENT)
string(FIND "${HPRESOLVE_DC_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    mc_replace_once(HPRESOLVE_DC_CONTENT
      "HPresolve::Result HPresolve::dominatedColumns(\n    HighsPostsolveStack& postsolve_stack) {\n"
      "HPresolve::Result HPresolve::dominatedColumns(\n    HighsPostsolveStack& postsolve_stack) {\n  // ${_key}\n  if (!allow_rule_[kPresolveRuleDominatedCol]) return Result::kOk;\n"
      "the dominated-column switch in dominatedColumns (#26)")
    mc_expect("${HPRESOLVE_DC_CONTENT}" "${_key}" 1 "HPresolveDominatedCols.cpp"
        "the dominated-column switch in dominatedColumns (#26)")
    file(WRITE "${PRESOLVE_DIR}/HPresolveDominatedCols.cpp" "${HPRESOLVE_DC_CONTENT}")
    message(STATUS "Applied the dominated-column switch (#26) to HPresolveDominatedCols.cpp")
else()
    message(STATUS "Dominated-column switch (#26) already in HPresolveDominatedCols.cpp, skipping")
endif()

# ── Strong dual reductions, switchable apart from weak ones (#46) ──
# A weak dual reduction keeps every optimal solution; a strong one only some
# (SCIP's allowweakdualreds / allowstrongdualreds).  Bounds from seats running
# only weak ones hold for every optimum, so they combine; strong ones stay in
# the dual seat.  The option `presolve_strong_dual_reductions` (default true)
# switched off makes each strong argument return before acting, the weak ones
# untouched; the #26 rule bits keep their meaning on top.  Classification of
# HiGHS's dual arguments (proofs in mip-concurrent #46, re-checked on v1.16 in
# #107):
#   weak, kept:
#   - strict domination in detectDominatedCol: the implied column-dual bound
#     is strictly signed, so every solution off the bound improves strictly;
#   - lock-based dual fixing with a cost strictly toward the bound, and dual
#     bound strengthening (hasTighterBound) with a strictly signed cost: the
#     move to the bound keeps every row and strictly improves;
#   - an inequality made an equation by a strictly signed implied row dual
#     (isImpliedEquationAt*: complementary slackness), and so a free column
#     substituted from it (isDualImpliedFree's strict cases);
#   - parallel rows, a primal reduction under the parallel rule's bit.
#   strong, switched off:
#   - weak domination (a zero reduced cost) and the forcing column in its
#     branch: the WeaklyDominatedCol rule, cleared in chooseRules;
#   - pairwise dominated columns (dominatedColumns: equal costs tie, and its
#     predictive bound analysis argues from c <= 0);
#   - dual fixing and dual bound strengthening at a zero cost, single-equation
#     dual fixing (Achterberg et al. section 6.1) and dual substitution;
#   - singleton column stuffing (cost-ratio ties, zero-cost fixings): its
#     rule, cleared in chooseRules;
#   - probing's dual fixing (DualFixProbing), which fixes on locks with no
#     cost tolerance: its rule, cleared in chooseRules;
#   - parallel columns, dominated or merged;
#   - a free column substituted from an inequality whose row dual may be
#     zero (isDualImpliedFree's non-strict cases, isDualImpliedLeq/Geq);
#   - the dual detection of an implied-integer continuous column;
#   - a zero row-dual bound from an integer column (colPresolve's
#     modifyImpliedRowDualBound): it feeds the strict arguments above, whose
#     proof is LP duality over continuous columns, which does not cover it.
#   "Strictly signed" is beyond the dual feasibility tolerance throughout, as
#   detectDominatedCol reads it: a cost of 1e-8 is a tie at HiGHS's
#   tolerances, and a reduction on it keeps only some optima within the gap.
#   Dependent free columns are a no-op upstream.  An empty zero-cost column
#   fixed at a bound (not switchable) touches no row, so nothing depends on
#   its value, and it is never exported.  Zero-cost singletons are an exact
#   projection, and Fourier-Motzkin is primal while
#   presolve_fm_obj_reformulation is off (its default): both stay on.
set(HOPTIONS_H "${SOURCE_DIR}/highs/lp_data/HighsOptions.h")
file(READ "${HOPTIONS_H}" HOPTIONS_CONTENT)
set(_key "mip-concurrent #46")
string(FIND "${HOPTIONS_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    mc_replace_once(HOPTIONS_CONTENT
      "  bool presolve_remove_slacks;\n"
      "  bool presolve_remove_slacks;\n  bool presolve_strong_dual_reductions;  // ${_key}\n"
      "the strong-dual option's member (#46)")
    mc_replace_once(HOPTIONS_CONTENT
      "        presolve_remove_slacks(false),\n"
      "        presolve_remove_slacks(false),\n        presolve_strong_dual_reductions(true),\n"
      "the strong-dual option's initialiser (#46)")
    set(_anchor "                             advanced, &presolve_remove_slacks, false);\n    records.push_back(record_bool);\n")
    mc_replace_once(HOPTIONS_CONTENT "${_anchor}"
      "${_anchor}\n    // ${_key}\n    record_bool = new OptionRecordBool(\n        \"presolve_strong_dual_reductions\",\n        \"Whether presolve may apply strong dual reductions, those keeping only \"\n        \"some optimal solutions\",\n        advanced, &presolve_strong_dual_reductions, true);\n    records.push_back(record_bool);\n"
      "the strong-dual option's record (#46)")
    mc_expect("${HOPTIONS_CONTENT}" "presolve_strong_dual_reductions" 4 "HighsOptions.h"
        "the strong-dual option (#46)")
    file(WRITE "${HOPTIONS_H}" "${HOPTIONS_CONTENT}")
    message(STATUS "Applied the strong-dual option (#46) to HighsOptions.h")
else()
    message(STATUS "Strong-dual option (#46) already in HighsOptions.h, skipping")
endif()

file(READ "${PRESOLVE_DIR}/HPresolve.h" HPRESOLVE_H_CONTENT)
string(FIND "${HPRESOLVE_H_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    mc_replace_once(HPRESOLVE_H_CONTENT
      "  bool isDualImpliedFree(HighsInt row) const;\n"
      "  bool isDualImpliedFree(HighsInt row) const;\n  bool strongDualAllowed() const;  // ${_key}\n"
      "HPresolve::strongDualAllowed (#46)")
    mc_expect("${HPRESOLVE_H_CONTENT}" "${_key}" 1 "HPresolve.h" "HPresolve::strongDualAllowed (#46)")
    file(WRITE "${PRESOLVE_DIR}/HPresolve.h" "${HPRESOLVE_H_CONTENT}")
    message(STATUS "Applied the strong-dual switch (#46) to HPresolve.h")
else()
    message(STATUS "Strong-dual switch (#46) already in HPresolve.h, skipping")
endif()

file(READ "${PRESOLVE_DIR}/HPresolve.cpp" HPRESOLVE_CONTENT)
string(FIND "${HPRESOLVE_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    mc_replace_once(HPRESOLVE_CONTENT
      "bool HPresolve::isDualImpliedFree(HighsInt row) const {\n"
      "// ${_key}: whether strong dual reductions may run (see the patch script).\nbool HPresolve::strongDualAllowed() const {\n  return options->presolve_strong_dual_reductions;\n}\n\nbool HPresolve::isDualImpliedFree(HighsInt row) const {\n"
      "HPresolve::strongDualAllowed's definition (#46)")
    mc_replace_once(HPRESOLVE_CONTENT
      "  return isEquation(row) || isDualImpliedLeq(row) || isDualImpliedGeq(row);\n"
      "  // ${_key}: without strong reductions, only a strictly signed row dual\n  if (!strongDualAllowed())\n    return isEquation(row) || isImpliedEquationAtLower(row) ||\n           isImpliedEquationAtUpper(row);\n  return isEquation(row) || isDualImpliedLeq(row) || isDualImpliedGeq(row);\n"
      "the strict dual-implied-free row (#46)")
    set(_anchor "  if (!allow_rule_[kPresolveRuleDominatedCol])\n    allow_rule_[kPresolveRuleWeaklyDominatedCol] = false;\n")
    mc_replace_once(HPRESOLVE_CONTENT "${_anchor}"
      "  // ${_key}: weak domination (and the forcing column in its branch),\n  // column stuffing and probing's dual fixing are strong\n  if (!strongDualAllowed()) {\n    allow_rule_[kPresolveRuleWeaklyDominatedCol] = false;\n    allow_rule_[kPresolveRuleColStuffing] = false;\n    allow_rule_[kPresolveRuleDualFixProbing] = false;\n  }\n${_anchor}"
      "the strong rules in chooseRules (#46)")
    mc_replace_once(HPRESOLVE_CONTENT
      "        if (model->integrality_[col] != HighsVarType::kInteger ||\n            (rowsizeInteger[row] == rowsize[row] &&\n"
      "        // ${_key}: the integer column's argument is not LP duality\n        if (model->integrality_[col] != HighsVarType::kInteger ||\n            (strongDualAllowed() && rowsizeInteger[row] == rowsize[row] &&\n"
      "the integer row-dual argument's switch (#46)")
    mc_expect("${HPRESOLVE_CONTENT}" "${_key}" 4 "HPresolve.cpp"
        "the strong-dual switches (#46)")
    file(WRITE "${PRESOLVE_DIR}/HPresolve.cpp" "${HPRESOLVE_CONTENT}")
    message(STATUS "Applied the strong-dual switches (#46) to HPresolve.cpp")
else()
    message(STATUS "Strong-dual switches (#46) already in HPresolve.cpp, skipping")
endif()

file(READ "${PRESOLVE_DIR}/HPresolveImpliedInts.cpp" HPRESOLVE_II_CONTENT)
string(FIND "${HPRESOLVE_II_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    mc_replace_once(HPRESOLVE_II_CONTENT
      "  if ((model->col_lower_[col] != -kHighsInf &&\n       fractionality(model->col_lower_[col]) > options->small_matrix_value) ||\n"
      "  // ${_key}: the dual detection is strong\n  if (!strongDualAllowed()) return StatusResult(false);\n\n  if ((model->col_lower_[col] != -kHighsInf &&\n       fractionality(model->col_lower_[col]) > options->small_matrix_value) ||\n"
      "the implied-integer dual detection (#46)")
    mc_expect("${HPRESOLVE_II_CONTENT}" "${_key}" 1 "HPresolveImpliedInts.cpp"
        "the implied-integer dual detection (#46)")
    file(WRITE "${PRESOLVE_DIR}/HPresolveImpliedInts.cpp" "${HPRESOLVE_II_CONTENT}")
    message(STATUS "Applied the strong-dual switch (#46) to HPresolveImpliedInts.cpp")
else()
    message(STATUS "Strong-dual switch (#46) already in HPresolveImpliedInts.cpp, skipping")
endif()

file(READ "${PRESOLVE_DIR}/HPresolveDominatedCols.cpp" HPRESOLVE_DC_CONTENT)
string(FIND "${HPRESOLVE_DC_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    mc_replace_once(HPRESOLVE_DC_CONTENT
      "  // See section 6.4 \"Dominated columns\", Achterberg et al., Presolve Reductions\n"
      "  // ${_key}: pairwise domination is strong\n  if (!strongDualAllowed()) return Result::kOk;\n  // See section 6.4 \"Dominated columns\", Achterberg et al., Presolve Reductions\n"
      "the pairwise domination switch (#46)")
    mc_expect("${HPRESOLVE_DC_CONTENT}" "${_key}" 1 "HPresolveDominatedCols.cpp"
        "the pairwise domination switch (#46)")
    file(WRITE "${PRESOLVE_DIR}/HPresolveDominatedCols.cpp" "${HPRESOLVE_DC_CONTENT}")
    message(STATUS "Applied the strong-dual switch (#46) to HPresolveDominatedCols.cpp")
else()
    message(STATUS "Strong-dual switch (#46) already in HPresolveDominatedCols.cpp, skipping")
endif()

file(READ "${PRESOLVE_DIR}/HPresolveDualFixing.cpp" HPRESOLVE_DF_CONTENT)
string(FIND "${HPRESOLVE_DF_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    set(_anchor "  if (numDownLocks == 0 || numUpLocks == 0) {\n")
    mc_replace_once(HPRESOLVE_DF_CONTENT "${_anchor}"
      "${_anchor}    // ${_key}: weak only with a cost strictly toward the bound, beyond\n    // the dual tolerance\n    if (!strongDualAllowed() &&\n        !(numDownLocks == 0\n              ? model->col_cost_[col] > options->dual_feasibility_tolerance\n              : model->col_cost_[col] < -options->dual_feasibility_tolerance))\n      return Result::kOk;\n"
      "the lock-based dual fixing switch (#46)")
    mc_replace_once(HPRESOLVE_DF_CONTENT
      "    if (hasSingleDownLock || hasSingleUpLock) {\n"
      "    // ${_key}: single-equation fixing and dual substitution are strong\n    if (strongDualAllowed() && (hasSingleDownLock || hasSingleUpLock)) {\n"
      "the single-equation and substitution switch (#46)")
    set(_anchor "    if (direction * model->col_cost_[col] < 0) return false;\n")
    mc_replace_once(HPRESOLVE_DF_CONTENT "${_anchor}"
      "${_anchor}    // ${_key}: weak only with a cost signed beyond the dual tolerance\n    if (!strongDualAllowed() &&\n        direction * model->col_cost_[col] <= options->dual_feasibility_tolerance)\n      return false;\n"
      "the dual bound strengthening switch (#46)")
    mc_expect("${HPRESOLVE_DF_CONTENT}" "${_key}" 3 "HPresolveDualFixing.cpp"
        "the dual-fixing strong-dual switches (#46)")
    file(WRITE "${PRESOLVE_DIR}/HPresolveDualFixing.cpp" "${HPRESOLVE_DF_CONTENT}")
    message(STATUS "Applied the strong-dual switches (#46) to HPresolveDualFixing.cpp")
else()
    message(STATUS "Strong-dual switches (#46) already in HPresolveDualFixing.cpp, skipping")
endif()

file(READ "${PRESOLVE_DIR}/HPresolveParallelRowsAndCols.cpp" HPRESOLVE_PRC_CONTENT)
string(FIND "${HPRESOLVE_PRC_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    set(_anchor "  const bool debug_report = false;\n  for (HighsInt i = 0; i != model->num_col_; ++i) {\n")
    mc_replace_once(HPRESOLVE_PRC_CONTENT "${_anchor}"
      "${_anchor}    // ${_key}: parallel columns are strong; parallel rows run below\n    if (!strongDualAllowed()) break;\n"
      "the parallel-column switch (#46)")
    mc_expect("${HPRESOLVE_PRC_CONTENT}" "${_key}" 1 "HPresolveParallelRowsAndCols.cpp"
        "the parallel-column switch (#46)")
    file(WRITE "${PRESOLVE_DIR}/HPresolveParallelRowsAndCols.cpp" "${HPRESOLVE_PRC_CONTENT}")
    message(STATUS "Applied the strong-dual switch (#46) to HPresolveParallelRowsAndCols.cpp")
else()
    message(STATUS "Strong-dual switch (#46) already in HPresolveParallelRowsAndCols.cpp, skipping")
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
# an IPM seat's root LP, the iteration-limit fallback; the analytic centre
# polls it, #129) and the separate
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
      "  /**\n   * @brief mip-concurrent #17: attach an external stop to this instance's\n   * MIP solves, or detach it with nullptr.  The MIP solver polls `*record`\n   * (acquire) wherever it checks its limits, in presolve, sub-MIPs, RINS/RENS,\n   * strong branching and its LP relaxations' simplex, and ends with\n   * HighsModelStatus::kHighsInterrupt once it is not kNotset.  LPs solved\n   * by IPX or HiPO, and the separate Highs instances of mip-heuristics'\n   * heuristics (its FPR LP, PDLP), do not poll it (the analytic centre\n   * does, #129): they end on the time limit, and the MIP stops at its next limit check.  The caller\n   * owns `*record`, keeps it alive across run(), and stops the solve from\n   * any thread with a release store of kHighsInterrupt.  A solve that ends\n   * on its own stores kHighsInterrupt there too\n   * (HighsMipSolver::cleanupSolve), so reset it before another run.\n   */\n  ${_key} {\n    callback_.mip_terminator = record;\n  }\n\n  /**\n   * @brief mip-concurrent #17: the terminator this instance's simplex polls\n   * at each bailout check, ending with HighsModelStatus::kInterrupt once it\n   * has terminated.  HighsLpRelaxation sets it to its MIP solver's own.\n   */\n  void setSimplexTerminator(const HighsTerminator* terminator) {\n    callback_.simplex_terminator = terminator;\n  }\n\n${_anchor}"
      "the terminator setters in Highs.h (#17)")
    mc_expect("${HIGHS_H_CONTENT}" "${_key}" 1 "Highs.h" "the terminator setters in Highs.h (#17)")
    file(WRITE "${SOURCE_DIR}/highs/Highs.h" "${HIGHS_H_CONTENT}")
    message(STATUS "Applied the terminator setters (#17) to Highs.h")
else()
    message(STATUS "Terminator setters (#17) already applied to Highs.h, skipping")
endif()

# ── HighsSolve.cpp: the MIP solve attaches the caller's stop (#17) ──
# As a single-instance terminator, instance 0 of a one-entry record, and
# only for the solve itself (solveMip, which Highs::callSolveMip calls): the
# presolve-only HighsMipSolver in runPresolve never checks its limits.
file(READ "${LP_DATA_DIR}/HighsSolve.cpp" HIGHS_SOLVE_CONTENT)
set(_key "solver.initialiseTerminator(1, 0, callback.mip_terminator);")
string(FIND "${HIGHS_SOLVE_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    set(_anchor "  HighsMipSolver solver(callback, options, mip, solution);\n  solver.setProfiling(profiling);\n")
    mc_replace_once(HIGHS_SOLVE_CONTENT
      "${_anchor}"
      "${_anchor}  // mip-concurrent #17: the caller's external stop, if any.\n  if (callback.mip_terminator)\n    ${_key}\n"
      "the MIP terminator in solveMip (#17)")
    mc_expect("${HIGHS_SOLVE_CONTENT}" "${_key}" 1 "HighsSolve.cpp" "the MIP terminator in solveMip (#17)")
    file(WRITE "${LP_DATA_DIR}/HighsSolve.cpp" "${HIGHS_SOLVE_CONTENT}")
    message(STATUS "Applied the MIP terminator (#17) to HighsSolve.cpp")
else()
    message(STATUS "MIP terminator (#17) already applied to HighsSolve.cpp, skipping")
endif()

# ── HighsSolve.cpp: a MIP solve keeps its objective_bound (#141) ──
# HiGHS v1.16.1 (after ERGO-Code/HiGHS#3726) resets objective_bound to +inf
# for every MIP solve, and never restores it.  The LNS sub-solves pass their
# cutoff through it, which the MIP reads as its upper limit, so the reset is
# dropped (cptp#236's route).  The race's seats may not set objective_bound
# (highs_worker.h), so only those sub-solves read it.
set(_key "// mip-concurrent #141: objective_bound is the MIP's cutoff, kept.")
string(FIND "${HIGHS_SOLVE_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    set(_anchor [=[
  // For issue-3726-mip unit test, the following lines ensure that
  // solving the MIP yields HighsModelStatus::kOptimal with objective
  // of 13, but without them it yields HighsModelStatus::kInfeasible
  const double objective_bound = options.objective_bound;
  if (options.objective_bound < kHighsInf) {
    highsLogUser(
        options.log_options, HighsLogType::kWarning,
        "The objective_bound option is for the dual simplex solver, and is "
        "currently interpreted incorrectly in the MIP solver\n");
    highsLogUser(options.log_options, HighsLogType::kWarning,
                 "Resetting the objective_bound value of %g to the default of "
                 "%g for the duration of the MIP solve\n",
                 options.objective_bound, kHighsInf);
    options.objective_bound = kHighsInf;
  }
]=])
    mc_replace_once(HIGHS_SOLVE_CONTENT "${_anchor}" "  ${_key}\n"
      "the objective_bound reset in solveMip (#141)")
    mc_expect("${HIGHS_SOLVE_CONTENT}" "${_key}" 1 "HighsSolve.cpp" "the kept objective_bound (#141)")
    mc_expect("${HIGHS_SOLVE_CONTENT}" "options.objective_bound = kHighsInf" 0 "HighsSolve.cpp"
      "the kept objective_bound (#141)")
    file(WRITE "${LP_DATA_DIR}/HighsSolve.cpp" "${HIGHS_SOLVE_CONTENT}")
    message(STATUS "Applied the kept objective_bound (#141) to HighsSolve.cpp")
else()
    message(STATUS "Kept objective_bound (#141) already in HighsSolve.cpp, skipping")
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
# HiGHS v1.16.0's Fourier-Motzkin objective reformulation in presolve
# (`presolve_fm_obj_reformulation`, off by default) appends a column no
# original column maps to, which mapping an original-space solution into
# presolved space does not handle: the worker refuses the option
# (`kRefusedOptions`).  A pin bump must check this again.

# ── HighsCallback.h: the hook's struct, carried in HighsCallback (#15, #16, #43, #45, #48, #61) ──
# Keyed on the #61 repair time, the newest text inserted.
set(CALLBACK_H "${SOURCE_DIR}/highs/lp_data/HighsCallback.h")
file(READ "${CALLBACK_H}" CALLBACK_H_CONTENT)
set(_key "double import_repair_time = 0.0;")
string(FIND "${CALLBACK_H_CONTENT}" "${_key}" _found)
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
  // When it does not map, the solver calls `rejected`, then `pull` again in
  // the same poll (#48: the next pooled solution), until `pull` returns false
  // or an import succeeds, so `pull` must run out of solutions.
  std::function<bool(double primal_key, std::vector<double>& x,
                     double& objective)>
      pull;
  // Called after the solution `pull` last returned failed to import, or was
  // imported only as repaired (#61: the point itself did not map, and still
  // beats the incumbent, so it must not be offered again); unset: nothing
  // is called.
  std::function<void()> rejected;
  // #61: whether a pulled solution that does not map is repaired as HiGHS
  // repairs a user solution, by an LP over the original model with its
  // integer columns fixed at their rounded values, before it is dropped.
  // The LP's simplex polls the MIP solver's terminator, its presolve only
  // its time limit; each pulled solution that does not map gets its own LP,
  // presolved and solved from scratch.  As for a user solution, a repaired
  // import leaves the unrepaired reduced point as the reduced-space
  // incumbent (what RINS, RENS and the local search hook start from); the
  // objective and the original-space solution are the repaired ones, and
  // being a point the pool does not hold, it goes to the improving-solution
  // callback as the solver's own incumbents do.
  bool repair_imports = false;
  // Statistics.  `polls` counts every poll and `changes` those that saw a new
  // version; only the latter are timed.  `cutoffs` counts cutoffs that lowered
  // the upper limit beyond what the incumbent set, each below the incumbent
  // by more than 1e-9 relative to max(1, |key|, |offset|, |bound|);
  // `imports` and `import_rejects` the pulled solutions that did and did not
  // become the incumbent.  `import_time` is the seconds spent in `pull` and
  // the import, `cutoff_time` those spent applying cutoffs.  Of the
  // pulled solutions, `import_repairs` went to the repair LP and
  // `import_repaired` those the LP reported feasible, imported or not (one
  // no better than the incumbent, or failing the check after the LP, is
  // rejected); `import_repair_time` is the
  // seconds of the imports that ran it, a part of `import_time` (#61).
  // A poll stops pulling once the solver has terminated.
  int64_t polls = 0;
  int64_t changes = 0;
  int64_t cutoffs = 0;
  int64_t imports = 0;
  int64_t import_rejects = 0;
  int64_t import_repairs = 0;
  int64_t import_repaired = 0;
  double import_repair_time = 0.0;
  double import_time = 0.0;
  double cutoff_time = 0.0;

  // mip-concurrent #28/#29: the bound exchange, in the original model's
  // column space, independent of the solution exchange above.
  //
  // Export: called on the solver thread with the current global bounds of
  // original columns presolve did not merge, each mapped back through the
  // affine map presolve replaced it by (#43), whenever one of them has
  // tightened beyond the original model's: after presolve (each restart's
  // included), at the root node's query points (#45), after the root node
  // and once per main-loop iteration; after
  // presolve also with the values of those it removed as fixed by their own
  // bounds.  Integer columns always, rounded inward; continuous ones only
  // with `export_continuous`, exactly.  Each bound
  // holds for every solution of the original model better than the
  // solver's incumbent or imported cutoff at the time; `cols` lists each
  // column once per call.  Unset: nothing is exported (the race's
  // dual/symmetry worker, whose reductions hold only for some optimum).
  std::function<void(const std::vector<HighsInt>& cols,
                     const std::vector<double>& lower,
                     const std::vector<double>& upper)>
      export_bounds;
  // #43/#63: whether continuous columns' bounds are exported too, exactly,
  // as SCIP shares them (see the patch script on continuous bounds).
  bool export_continuous = false;
  // #63: an imported bound is applied only when it moves a lower bound from
  // below zero to at least zero (an upper bound from above to at most), or
  // tightens by more than bound_strengthening * max(min(ub - lb, |b|), 1e-3),
  // b the bound it replaces, as SCIP's SCIPsetIsLbBetter with its
  // numerics/boundstreps (0.05); an integral column's bound rounded first.
  // A replaced bound that is infinite always accepts.  Zero applies any
  // tightening (by more than feastol on a continuous column).
  double bound_strengthening = 0.0;
  // Import: the owner's change counter, written from any thread, releasing,
  // and kept alive for the run; nullptr turns importing off.  Polled after
  // setup (each restart's included), at the root node's query points (#45)
  // and once per main-loop iteration, where no node is installed: a poll
  // that finds it unchanged is one acquire load.  On a change the solver clears the three vectors and calls
  // `pull_bounds`, which appends original-space bounds, each valid for every
  // solution better than the owner's best; the solver applies those tighter
  // than its own on columns presolve did not merge, mapped into the reduced
  // space (#43) and rounded inward on a column integral there.
  const std::atomic<uint64_t>* bound_version = nullptr;
  std::function<void(std::vector<HighsInt>& cols, std::vector<double>& lower,
                     std::vector<double>& upper)>
      pull_bounds;
  // Statistics, the solver thread's like the ones above.  `bound_exports`
  // counts calls of `export_bounds`, `bounds_exported` the columns they
  // carried; `bound_pulls` counts calls of `pull_bounds`, `bounds_imported`
  // the single bounds (lower or upper) that tightened the global domain, and
  // `bound_import_infeasible` the pulls after which the domain was
  // infeasible, which ends the solve.  A run with `bounds_imported` > 0
  // searched only for solutions better than one the owner holds, as one with
  // an import or a cutoff did.  `bound_export_time` and `bound_import_time`
  // are the seconds spent exporting and pulling and applying.
  int64_t bound_exports = 0;
  int64_t bounds_exported = 0;
  int64_t bound_pulls = 0;
  int64_t bounds_imported = 0;
  int64_t bound_import_infeasible = 0;
  double bound_export_time = 0.0;
  double bound_import_time = 0.0;
  // #45: of `bounds_exported` and `bounds_imported`, those exchanged at the
  // root node's query points, so a log tells the root's share apart.
  int64_t root_bounds_exported = 0;
  int64_t root_bounds_imported = 0;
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
    mc_expect("${CALLBACK_H_CONTENT}" "(#48: the next pooled solution)" 1
        "HighsCallback.h" "the external exchange hook's import fallback (#48)")
    mc_expect("${CALLBACK_H_CONTENT}" "bool export_continuous = false;" 1
        "HighsCallback.h" "the external exchange hook's continuous bounds (#43, #63)")
    mc_expect("${CALLBACK_H_CONTENT}" "double bound_strengthening = 0.0;" 1
        "HighsCallback.h" "the external exchange hook's import filter (#63)")
    mc_expect("${CALLBACK_H_CONTENT}" "int64_t root_bounds_imported = 0;" 1
        "HighsCallback.h" "the external exchange hook's root counts (#45)")
    mc_expect("${CALLBACK_H_CONTENT}" "bool repair_imports = false;" 1
        "HighsCallback.h" "the external exchange hook's import repair (#61)")
    mc_expect("${CALLBACK_H_CONTENT}" "${_key}" 1
        "HighsCallback.h" "the external exchange hook's repair time (#61)")
    file(WRITE "${CALLBACK_H}" "${CALLBACK_H_CONTENT}")
    message(STATUS "Applied the external exchange hook (#15, #16, #43, #45, #48, #61) to HighsCallback.h")
else()
    message(STATUS "External exchange hook (#15, #16, #43, #45, #48, #61) already in HighsCallback.h, skipping")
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
  // solution, which is dropped rather than stored when it does not map, and
  // repaired first only with the hook's `repair_imports` (#61); the buffer
  // `pull` writes to.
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

# ── HighsMipSolverData.cpp: poll, cutoff, import; repair for imports on request (#15, #16, #48, #61) ──
# Keyed on the #61 report of a repaired import, the newest text inserted.
# The cutoff mirrors addIncumbent's update of the limits without an
# incumbent: upper_bound, the incumbent's objective, stays as it is.  The
# import screens the solution's objective against upper_bound in O(1) before
# mapping it, skips the original-space check queryExternalSolution makes
# (the pool has checked it), and goes through addIncumbent as a user
# solution, whose postsolve check is the only one left: a solution that does
# not map is dropped there, never stored infeasible, and repaired by
# HiGHS's LP with the integers fixed only with the hook's `repair_imports`
# (#61; the exchange turned it off for cost, #16).
file(READ "${MIP_DIR}/HighsMipSolverData.cpp" MIP_DATA_CONTENT)
string(FIND "${MIP_DATA_CONTENT}" "hears of it as of a refusal" _found)
if(_found EQUAL -1)
    mc_replace_once(MIP_DATA_CONTENT "#include <random>\n" "#include <chrono>\n#include <random>\n"
        "the <chrono> include")
    set(_anchor "HighsInt HighsMipSolverData::terminatorConcurrency() const {\n")
    set(_defs [=[
// mip-concurrent #15/#16: one acquire load while the version is unchanged.
// On a change, first imports the owner's solution if it beats the incumbent,
// whose addIncumbent moves the limits itself, then applies the cutoff, which
// moves them further only when the import did not reach it.  A solution that
// does not map is reported to the owner, and the next one pulled is tried
// (#48), as the paper's "next best solution from the pool and so on".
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
  while (exchange.pull && !getDomain().infeasible() &&
         !mipsolver.terminator_.terminated() &&
         exchange.pull(upper_bound + mipsolver.model_->offset_,
                       external_solution, objective)) {
    if (importExternalSolution(external_solution, objective)) {
      ++exchange.imports;
      break;
    }
    ++exchange.import_rejects;
    if (exchange.rejected) exchange.rejected();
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
  const int64_t repairs_before = total_repair_lp;
  const int64_t repaired_before = total_repair_lp_feasible;
  const auto start = std::chrono::steady_clock::now();
  external_import = true;
  addIncumbent(postSolveStack.getReducedPrimalSolution(solution),
               reduced_objective, kSolutionSourceUserSolution,
               /*print_display_line=*/true, /*is_user_solution=*/true);
  external_import = false;
  HighsExternalExchange& exchange = mipsolver.callback_->external_exchange;
  if (total_repair_lp != repairs_before) {
    exchange.import_repairs += total_repair_lp - repairs_before;
    exchange.import_repaired += total_repair_lp_feasible - repaired_before;
    exchange.import_repair_time += std::chrono::duration<double>(
        std::chrono::steady_clock::now() - start).count();
    // A repaired import adopted: mipsolver.solution_ is the repaired point,
    // which addIncumbent does not report for a user solution.  The pulled
    // point itself did not map, so the owner hears of it as of a refusal.
    if (upper_bound < upper_bound_before && exchange.rejected) exchange.rejected();
    if (upper_bound < upper_bound_before && mipsolver.callback_->user_callback &&
        mipsolver.callback_->active[kCallbackMipImprovingSolution]) {
      mipsolver.callback_->clearHighsCallbackOutput();
      mipsolver.callback_->data_out.mip_solution_source =  // mip-concurrent #161
          solutionSourceToString(kSolutionSourceUserSolution).front();
      mipsolver.callback_->data_out.mip_solution = mipsolver.solution_;
      const bool interrupt = interruptFromCallbackWithData(
          kCallbackMipImprovingSolution, mipsolver.solution_objective_,
          "Improving solution");
      assert(!interrupt);
    }
  }
  return upper_bound < upper_bound_before;
}

]=])
    mc_replace_once(MIP_DATA_CONTENT "${_anchor}" "${_defs}${_anchor}"
        "the external exchange definitions")
    # Upstream text: queryExternalSolution's callback lines, after its assert
    # and after mip-heuristics' long-lived drain (#332) where the pin has one.
    set(_anchor "  HighsCallback* callback = mipsolver.callback_;\n  const bool use_callback =\n")
    mc_replace_once(MIP_DATA_CONTENT "${_anchor}"
        "  pollExternalExchange();  // mip-concurrent #15/#16\n${_anchor}"
        "the poll in queryExternalSolution")
    mc_replace_once(MIP_DATA_CONTENT "  bool allow_try_again = true;\n"
        "  // mip-concurrent #16/#61: no repair LP for an external solution, unless asked.\n  bool allow_try_again =\n      !external_import ||\n      mipsolver.callback_->external_exchange.repair_imports;\n"
        "the repair LP switch")
    mc_replace_once(MIP_DATA_CONTENT "    tmpSolver.setProfiling(mipsolver.profiling_);\n"
        "    tmpSolver.setProfiling(mipsolver.profiling_);\n    // mip-concurrent #61: an import's repair LP stops with the MIP solver.\n    if (external_import) tmpSolver.setSimplexTerminator(&mipsolver.terminator_);\n"
        "the import repair's terminator")
    mc_replace_once(MIP_DATA_CONTENT "      if (!currentFeasible) {\n"
        "      // mip-concurrent #16: an external solution that does not map is dropped.\n      if (!currentFeasible && !external_import) {\n"
        "the infeasible-store switch")
    mc_expect("${MIP_DATA_CONTENT}" "external_import" 5 "HighsMipSolverData.cpp"
        "the external exchange (#15, #16)")
    mc_expect("${MIP_DATA_CONTENT}" "exchange.rejected()" 2 "HighsMipSolverData.cpp"
        "the import fallback (#48) and the repaired import's report (#61)")
    mc_expect("${MIP_DATA_CONTENT}" "external_exchange.repair_imports" 1 "HighsMipSolverData.cpp"
        "the import repair switch (#61)")
    mc_expect("${MIP_DATA_CONTENT}" "exchange.import_repaired +=" 1 "HighsMipSolverData.cpp"
        "the import repair counts (#61)")
    mc_expect("${MIP_DATA_CONTENT}" "hears of it as of a refusal" 1 "HighsMipSolverData.cpp"
        "the repaired import's report (#61)")
    mc_expect("${MIP_DATA_CONTENT}" "tmpSolver.setSimplexTerminator(&mipsolver.terminator_)" 1
        "HighsMipSolverData.cpp" "the import repair's terminator (#61)")
    file(WRITE "${MIP_DIR}/HighsMipSolverData.cpp" "${MIP_DATA_CONTENT}")
    message(STATUS "Applied the external exchange (#15, #16, #48, #61) to HighsMipSolverData.cpp")
else()
    message(STATUS "External exchange (#15, #16, #48, #61) already in HighsMipSolverData.cpp, skipping")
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
        mipsolver.mipdata_->debugSolution.nodePruned(localdom, getCutoffBound());
        treeweight += std::ldexp(1.0, 1 - getCurrentDepth());
        currnode.opensubtrees = 0;
        result = NodeResult::kBoundExceeding;
      } else if (!inheuristic &&
                 currnode.lower_bound > mipworker.getOptimalityLimit()) {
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

# ── Stage 4: the bound exchange (#25, #28, #29, #34, #43) ──
# Bounds travel in the original model's column space, through the
# HighsExternalExchange fields `export_bounds`, `bound_version` and
# `pull_bounds` (declared with the Stage 2 struct above).
#   - #25, #34, #43: the postsolve stack composes, per original column, the
#     linear transforms presolve replaced it by into one affine map x =
#     scale * x' + constant.  All go through HPresolve::transformColumn: the
#     scaling of a continuous column by a power of two, a continuous column
#     made implied integer with a scale, the integer substitution x = d z +
#     b (d and b integral), and the shift of an integer column to a zero
#     lower bound or its negation.  Its bounds travel through the map both
#     ways, a negative scale swapping lower and upper, rounded inward where
#     the target column is integral.  The map is exact on an integer
#     column (integral scales and constants far below 2^53) and under the
#     power-of-two scaling; the implied-integer scale 1 / |a * intScale|
#     carries rounding, once for the scale and again for the constant of
#     any shift composed after it (column presolve shifts an implied
#     integer as it does an integer), far inside the continuous relaxation
#     below.  A
#     duplicate column merged into a column leaves both unmapped: the kept
#     one's bounds are then on a sum, and neither is shared.  Upstream's
#     `linearlyTransformable` does not say this: only a merge clears it, and
#     it only gates later transforms.  The
#     MIP solver rebuilds the inverse of `origColIndex` (original to reduced
#     column; HiGHS's own lookup is a linear search) in every runSetup, so
#     after presolve and each restart.
#   - #91, a deliberate deviation from SCIP: a column presolve substitutes
#     out (a doubleton equation, x = a * y + b) is removed here, and a
#     pooled bound on it is dropped.  SCIP's prop_sync maps such a bound
#     onto the partner through SCIPvarGetProbvarBound.  HiGHS's
#     DoubletonEquation postsolve record would allow the same.  Export
#     covers kept columns only, as SCIP's globalbnd handler covers active
#     variables only, and the exporters' presolves mostly substitute out
#     the same columns.  They can differ: the dual worker keeps the strong
#     dual reductions, each seat permutes its rows, and a restart presolves
#     over one seat's tightened domain.  So a pooled bound on such a column
#     is possible, but rare in practice: an implementation measured 0 of
#     41909 import tightenings through a partner on the smoke list (seed 0,
#     60 s, default seats, issue #91).  Revisit if the exporters' presolves
#     diverge further (per-seat presolve diversification).
#   - #28: exports the global bounds of mapped original columns after
#     presolve (runSetup), after the root node (on entering the main
#     loop) and once per main-loop iteration (in resetGlobalDomain, before the
#     changed columns are cleared), each time only those tighter than the
#     last exported, tracked by a snapshot in reduced space, and tighter than
#     the original model's.  With the first two also the values of the
#     columns presolve removed as fixed because their bounds met
#     (removedFixedCol, which the postsolve stack now records), never those
#     it fixed by a dual argument.
#   - #29: imports in runSetup, before its first propagation (after setup,
#     before the root node, and on every restart), and in the main loop right
#     after syncGlobalDomain, where no node is installed; the propagation,
#     pruning and domain reset that follow there apply the new bounds.  An
#     import that makes the domain infeasible ends the solve as HiGHS's own
#     infeasible global domain does, counted in `bound_import_infeasible`.
# Only the top-level solver exchanges: a sub-MIP's columns are a restricted
# copy's, its bounds valid only under its fixings.
#
# #43/#63: continuous columns are shared only when the owner sets
# `export_continuous`.  HiGHS derives their bounds by propagation with
# the feasibility tolerance as slack (a row violated by feastol moves a
# column's implied bound by feastol / |a|, compounding along a propagation
# chain), so a solution the race accepts at its tolerance may sit just
# outside one.  SCIP shares them exactly all the same (event_globalbnd.c,
# prop_sync.c: no relaxation), and so does the race (#63); #43's relaxation
# by 10 * feastol * max(1, |b|) is gone, to come back only if a race is
# caught cutting off a solution it accepts.  Integer bounds are rounded by
# HiGHS with that same slack and carry the solver's own trust.  A continuous
# column presolve made implied integer is exported as a continuous one, its
# integral reduced bounds mapped exactly.  It is imported into rounded,
# which is valid: presolve made it implied integer from an equation over
# integer columns, so every solution's value is integral in the reduced
# space; or, in the unconfined dual worker alone, by a dual argument, after
# which that worker's reduced space holds only integral values anyway.

# ── HighsPostsolveStack.h: the column maps and the inverse map (#25, #34, #43) ──
# Each linear transform x = scale * x' + constant composes into the original
# column's map: with x = s1 x1 + c1 and x1 = s2 x2 + c2, x = (s1 s2) x2 + (s1
# c2 + c1).  Exact where the Stage 4 overview says.  A duplicate merge marks
# the column unmapped for good.  Keyed on the #43 composition comment.
set(POSTSOLVE_H "${SOURCE_DIR}/highs/presolve/HighsPostsolveStack.h")
file(READ "${POSTSOLVE_H}" POSTSOLVE_H_CONTENT)
set(_key "    // mip-concurrent #25/#43: compose the transform into the column's map.\n")
string(FIND "${POSTSOLVE_H_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    mc_replace_once(POSTSOLVE_H_CONTENT "  std::vector<HighsBool> linearlyTransformable;\n"
        "  std::vector<HighsBool> linearlyTransformable;\n  // mip-concurrent #25/#34/#43: per original column, whether presolve merged\n  // a duplicate column into it or it into one; otherwise the composed map x\n  // = scale * x' + constant onto its reduced column x' (the identity if\n  // untouched).\n  std::vector<uint8_t> origColUnmapped;\n  std::vector<double> origColScale;\n  std::vector<double> origColConstant;\n  // mip-concurrent #28: (original column, value) of each column removed as\n  // fixed by its own bounds, in the order presolve removed them.\n  std::vector<std::pair<HighsInt, double>> removedFixedOrigCols;\n"
        "HighsPostsolveStack::origColUnmapped")
    # Anchored from the signature: removedModelFixedCol (v1.16's LP-only
    # initial sweep, which also removes empty columns by their cost) pushes
    # the same record.
    set(_anchor "  void removedFixedCol(HighsInt col, double fixValue, double colCost,\n                       const HighsMatrixSlice<ColStorageFormat>& colVec) {\n    assert(std::isfinite(fixValue));\n    colValues.clear();\n    for (const HighsSliceNonzero& colVal : colVec)\n      colValues.emplace_back(origRowIndex[colVal.index()], colVal.value());\n\n    reductionValues.push(FixedCol{fixValue, colCost, origColIndex[col],\n                                  HighsBasisStatus::kNonbasic});\n")
    mc_replace_once(POSTSOLVE_H_CONTENT "${_anchor}"
        "${_anchor}    removedFixedOrigCols.emplace_back(origColIndex[col], fixValue);  // mip-concurrent #28\n"
        "the fixed-column record in removedFixedCol")
    mc_replace_once(POSTSOLVE_H_CONTENT
        "    reductionValues.push(LinearTransform{scale, constant, origColIndex[col]});\n"
        "    reductionValues.push(LinearTransform{scale, constant, origColIndex[col]});\n${_key}    const HighsInt origCol = origColIndex[col];\n    origColConstant[origCol] += origColScale[origCol] * constant;\n    origColScale[origCol] *= scale;\n"
        "the column map in linearTransform")
    mc_replace_once(POSTSOLVE_H_CONTENT "    linearlyTransformable[origDuplicateCol] = false;\n"
        "    linearlyTransformable[origDuplicateCol] = false;\n    // mip-concurrent #25: the kept column is now the merged one.\n    origColUnmapped[origCol] = 1;\n    origColUnmapped[origDuplicateCol] = 1;\n"
        "the unmapped record in duplicateColumn")
    set(_anchor "  bool isColLinearlyTransformable(HighsInt col) const {\n")
    set(_methods [=[
  // mip-concurrent #25/#43: whether presolve merged a duplicate column into
  // original column `origCol` or it into one, so that the reduced column's
  // bounds do not map onto its own.  Every linear transform composes into
  // the column's map instead.
  bool isOrigColUnmapped(HighsInt origCol) const {
    assert(origCol >= 0);
    assert(static_cast<size_t>(origCol) < origColUnmapped.size());
    return origColUnmapped[origCol] != 0;
  }

  // mip-concurrent #34/#43: the map x = scale * x' + constant from the
  // reduced column x' of an original column x that is not unmapped,
  // composed over every transform presolve applied to it, the identity for
  // a column presolve left untouched.  Meaningless for an unmapped column.
  double getOrigColScale(HighsInt origCol) const {
    assert(origCol >= 0);
    assert(static_cast<size_t>(origCol) < origColScale.size());
    return origColScale[origCol];
  }
  double getOrigColConstant(HighsInt origCol) const {
    assert(origCol >= 0);
    assert(static_cast<size_t>(origCol) < origColConstant.size());
    return origColConstant[origCol];
  }

  // mip-concurrent #25: the inverse of origColIndex, `map[origCol]` the
  // reduced column of each original column, -1 for one presolve removed.
  void getOrigToReducedColMap(std::vector<HighsInt>& map) const {
    map.assign(origNumCol, -1);
    for (size_t i = 0; i < origColIndex.size(); ++i)
      map[origColIndex[i]] = static_cast<HighsInt>(i);
  }

  // mip-concurrent #28: the columns presolve removed as fixed because their
  // bounds met (removedFixedCol), never those it fixed by a dual argument
  // (fixedColAtLower, fixedColAtUpper, fixedColAtZero), with their values in
  // the space they had then: the column's map takes them to the original
  // one unless it is unmapped.
  const std::vector<std::pair<HighsInt, double>>& getRemovedFixedOrigCols()
      const {
    return removedFixedOrigCols;
  }

]=])
    mc_replace_once(POSTSOLVE_H_CONTENT "${_anchor}" "${_methods}${_anchor}"
        "the column map accessors")
    mc_expect("${POSTSOLVE_H_CONTENT}" "origColUnmapped[" 3 "HighsPostsolveStack.h"
        "the unmapped-column record (#25)")
    mc_expect("${POSTSOLVE_H_CONTENT}" "${_key}" 1 "HighsPostsolveStack.h"
        "the column map's composition (#43)")
    mc_expect("${POSTSOLVE_H_CONTENT}" "origColScale[" 3 "HighsPostsolveStack.h"
        "the column map (#34)")
    mc_expect("${POSTSOLVE_H_CONTENT}" "removedFixedOrigCols" 3 "HighsPostsolveStack.h"
        "the fixed-column record (#28)")
    file(WRITE "${POSTSOLVE_H}" "${POSTSOLVE_H_CONTENT}")
    message(STATUS "Applied the column maps (#25, #34, #43) to HighsPostsolveStack.h")
else()
    message(STATUS "Column maps (#25, #34, #43) already in HighsPostsolveStack.h, skipping")
endif()

# ── HighsPostsolveStack.cpp: every original column starts with the identity map (#25, #34) ──
set(POSTSOLVE_CPP "${SOURCE_DIR}/highs/presolve/HighsPostsolveStack.cpp")
file(READ "${POSTSOLVE_CPP}" POSTSOLVE_CPP_CONTENT)
set(_key "  origColUnmapped.assign(numCol, 0);  // mip-concurrent #25\n  origColScale.assign(numCol, 1.0);  // mip-concurrent #34\n  origColConstant.assign(numCol, 0.0);\n  removedFixedOrigCols.clear();  // mip-concurrent #28\n")
string(FIND "${POSTSOLVE_CPP_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    mc_replace_once(POSTSOLVE_CPP_CONTENT "  linearlyTransformable.resize(numCol, true);\n"
        "  linearlyTransformable.resize(numCol, true);\n${_key}"
        "the column maps in initializeIndexMaps")
    mc_expect("${POSTSOLVE_CPP_CONTENT}" "${_key}" 1 "HighsPostsolveStack.cpp"
        "the column maps' initialisation (#25, #34)")
    file(WRITE "${POSTSOLVE_CPP}" "${POSTSOLVE_CPP_CONTENT}")
    message(STATUS "Applied the column maps' initialisation (#25, #34) to HighsPostsolveStack.cpp")
else()
    message(STATUS "Column maps' initialisation (#25, #34) already in HighsPostsolveStack.cpp, skipping")
endif()

# ── Highs.h: the last presolve's postsolve stack, for tests (#25) ──
file(READ "${HIGHS_H}" HIGHS_H_CONTENT)
set(_key "getPresolvePostsolveStack()")
string(FIND "${HIGHS_H_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    set(_anchor "  const HighsInt* getPresolveOrigColsIndex() const {\n")
    set(_method [=[
  /**
   * @brief mip-concurrent #25: the postsolve stack of the last presolve, its
   * transformed-column record and index maps included
   */
  const presolve::HighsPostsolveStack& getPresolvePostsolveStack() const {
    return presolve_.data_.postSolveStack;
  }

]=])
    mc_replace_once(HIGHS_H_CONTENT "${_anchor}" "${_method}${_anchor}"
        "Highs::getPresolvePostsolveStack")
    mc_expect("${HIGHS_H_CONTENT}" "${_key}" 1 "Highs.h" "the postsolve stack accessor (#25)")
    file(WRITE "${HIGHS_H}" "${HIGHS_H_CONTENT}")
    message(STATUS "Applied the postsolve stack accessor (#25) to Highs.h")
else()
    message(STATUS "Postsolve stack accessor (#25) already in Highs.h, skipping")
endif()

# ── HighsMipSolverData.h: the bound exchange's members (#25, #28, #29, #34, #43) ──
# Keyed on the #43 wording of the members' comment, the newest text inserted.
file(READ "${MIP_DATA_H}" MIP_DATA_H_CONTENT)
set(_key "exported ones, integer or (#43) continuous")
string(FIND "${MIP_DATA_H_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    set(_anchor "      const ExternalMipSolutionQueryOrigin external_solution_query_origin);\n")
    set(_decls [=[
  // mip-concurrent #25/#28/#29/#34/#43: the bound exchange (HighsCallback.h).
  // setupExternalBounds rebuilds the maps and the snapshot for a new reduced
  // model; importExternalBounds returns whether it tightened the domain.
  // appendExternalBound adds one original column's bounds to the export.
  void setupExternalBounds();
  bool importExternalBounds();
  void exportExternalBounds(bool all_cols);
  void appendExternalBound(HighsInt orig_col, double lower, double upper);
  // Original to reduced column for the columns whose bounds are shared (-1
  // for one removed or unmapped), each through its postsolve-stack map;
  // reduced to original for the exported ones, integer or (#43) continuous
  // when shared (-1 otherwise); per reduced column, in the reduced
  // space, the bounds last exported or imported, initially the original
  // ones mapped.  Empty in a sub-MIP and without an exchange.
  std::vector<HighsInt> external_bound_col;
  std::vector<HighsInt> external_bound_orig;
  std::vector<double> external_lower_seen;
  std::vector<double> external_upper_seen;
  // How many of the postsolve stack's removed fixed columns were looked at.
  size_t external_fixed_seen = 0;
  // The bound version last polled; the buffers both directions fill.
  uint64_t external_bound_version_seen = 0;
  std::vector<HighsInt> external_bound_cols;
  std::vector<double> external_bound_lower;
  std::vector<double> external_bound_upper;
]=])
    mc_replace_once(MIP_DATA_H_CONTENT "${_anchor}" "${_anchor}${_decls}"
        "HighsMipSolverData's bound exchange members")
    mc_expect("${MIP_DATA_H_CONTENT}" "importExternalBounds" 2 "HighsMipSolverData.h"
        "the bound exchange members (#25, #28, #29)")
    mc_expect("${MIP_DATA_H_CONTENT}" "${_key}" 1 "HighsMipSolverData.h"
        "the bound exchange members' column maps (#43)")
    file(WRITE "${MIP_DATA_H}" "${MIP_DATA_H_CONTENT}")
    message(STATUS "Applied the bound exchange members (#25, #28, #29, #34, #43) to HighsMipSolverData.h")
else()
    message(STATUS "Bound exchange members (#25, #28, #29, #34, #43) already in HighsMipSolverData.h, skipping")
endif()

# ── HighsMipSolverData.cpp: maps, import and export; the runSetup sites (#25, #28, #29, #34, #43) ──
# Keyed on the #43 column-map helper, the newest text inserted.
file(READ "${MIP_DIR}/HighsMipSolverData.cpp" MIP_DATA_CONTENT)
string(FIND "${MIP_DATA_CONTENT}" "toReducedBounds(" _found)
if(_found EQUAL -1)
    set(_anchor "HighsInt HighsMipSolverData::terminatorConcurrency() const {\n")
    set(_defs [=[
// mip-concurrent #34/#43: [lower, upper] of a reduced column x' mapped onto
// its original column x through x = scale * x' + constant, and back through
// x' = (x - constant) / scale; a negative scale swaps the two.  Exact where
// the patch script says; infinite bounds stay infinite.
static std::pair<double, double> toOriginalBounds(double scale, double constant,
                                                  double lower, double upper) {
  if (scale > 0) return {scale * lower + constant, scale * upper + constant};
  return {scale * upper + constant, scale * lower + constant};
}

static std::pair<double, double> toReducedBounds(double scale, double constant,
                                                 double lower, double upper) {
  if (scale > 0) return {(lower - constant) / scale, (upper - constant) / scale};
  return {(upper - constant) / scale, (lower - constant) / scale};
}

static bool isOrigColIntegral(const HighsLp& orig, HighsInt orig_col) {
  return !orig.integrality_.empty() &&
         orig.integrality_[orig_col] != HighsVarType::kContinuous;
}

// mip-concurrent #25/#34/#43: after every presolve (runSetup).  An original
// column shares its bounds with its reduced column, through the column's map
// (the identity for one presolve left untouched), unless the postsolve stack
// has it unmapped.  Of those, the integer ones are exported, and the
// continuous ones with `export_continuous` (see the patch script on
// continuous bounds).  The snapshot restarts from the original bounds, in the reduced
// space, so the first export after a presolve carries everything presolve
// tightened.
void HighsMipSolverData::setupExternalBounds() {
  const HighsExternalExchange& exchange = mipsolver.callback_->external_exchange;
  external_bound_col.clear();
  external_bound_orig.clear();
  external_lower_seen.clear();
  external_upper_seen.clear();
  if (mipsolver.submip ||
      (!exchange.export_bounds && exchange.bound_version == nullptr))
    return;
  const HighsLp& orig = *mipsolver.orig_model_;
  const HighsInt num_col = mipsolver.numCol();
  const bool continuous = exchange.export_continuous;
  postSolveStack.getOrigToReducedColMap(external_bound_col);
  external_bound_orig.assign(num_col, -1);
  external_lower_seen.assign(num_col, -kHighsInf);
  external_upper_seen.assign(num_col, kHighsInf);
  for (HighsInt col = 0; col < num_col; ++col) {
    const HighsInt orig_col = postSolveStack.getOrigColIndex(col);
    if (postSolveStack.isOrigColUnmapped(orig_col)) {
      external_bound_col[orig_col] = -1;
      continue;
    }
    if (continuous || isOrigColIntegral(orig, orig_col))
      external_bound_orig[col] = orig_col;
    std::tie(external_lower_seen[col], external_upper_seen[col]) =
        toReducedBounds(postSolveStack.getOrigColScale(orig_col),
                        postSolveStack.getOrigColConstant(orig_col),
                        orig.col_lower_[orig_col], orig.col_upper_[orig_col]);
  }
}

// mip-concurrent #29: one acquire load while the version is unchanged.  On a
// change, maps each pulled bound to its reduced column (#43: through the
// column's map, a negative scale swapping lower and upper), rounds it inward
// there when the column is integral, and applies it when tighter: by any
// amount on an integral column, by more than feastol on a continuous one, so
// that an echo of the domain's own bound is no change; and (#63) with
// `bound_strengthening`, only by as much as SCIP's SCIPsetIsLbBetter and
// SCIPsetIsUbBetter ask, in the reduced space as SCIP's in its transformed
// one.  The caller propagates.
bool HighsMipSolverData::importExternalBounds() {
  HighsExternalExchange& exchange = mipsolver.callback_->external_exchange;
  if (exchange.bound_version == nullptr || !exchange.pull_bounds ||
      mipsolver.submip ||
      static_cast<HighsInt>(external_lower_seen.size()) != mipsolver.numCol())
    return false;
  const uint64_t version =
      exchange.bound_version->load(std::memory_order_acquire);
  if (version == external_bound_version_seen) return false;
  external_bound_version_seen = version;
  using Clock = std::chrono::steady_clock;
  const Clock::time_point start = Clock::now();
  external_bound_cols.clear();
  external_bound_lower.clear();
  external_bound_upper.clear();
  ++exchange.bound_pulls;
  exchange.pull_bounds(external_bound_cols, external_bound_lower,
                       external_bound_upper);
  HighsDomain& domain = getDomain();
  const bool was_infeasible = domain.infeasible();
  const HighsInt num_orig = static_cast<HighsInt>(external_bound_col.size());
  const size_t num_pulled =
      std::min({external_bound_cols.size(), external_bound_lower.size(),
                external_bound_upper.size()});
  int64_t tightened = 0;
  for (size_t k = 0; k < num_pulled && !domain.infeasible(); ++k) {
    const HighsInt orig_col = external_bound_cols[k];
    if (orig_col < 0 || orig_col >= num_orig) continue;
    const HighsInt col = external_bound_col[orig_col];
    if (col < 0) continue;
    double lower;
    double upper;
    std::tie(lower, upper) = toReducedBounds(
        postSolveStack.getOrigColScale(orig_col),
        postSolveStack.getOrigColConstant(orig_col), external_bound_lower[k],
        external_bound_upper[k]);
    double margin = feastol;
    if (mipsolver.isColIntegral(col)) {
      lower = std::ceil(lower - feastol);
      upper = std::floor(upper + feastol);
      margin = 0.0;
    }
    // #63: SCIP's minimum strengthening, relative to the bound replaced;
    // none for a bound that fixes the column's sign or empties the domain
    // (SCIP declares that infeasible before its filter), or that replaces an
    // infinite one.  An infinite range leaves |b| as the scale, as SCIP's
    // 1e20 infinity does.  Read from the domain as it stands, so the upper
    // bound is judged against the lower one this pull just set, as SCIP
    // tightens each pulled bound in turn (prop_sync.c).
    const auto step = [&](double old_bound, bool decisive) {
      if (exchange.bound_strengthening <= 0 || !std::isfinite(old_bound) ||
          decisive)
        return 0.0;
      return exchange.bound_strengthening *
             std::max(std::min(domain.col_upper_[col] - domain.col_lower_[col],
                               std::fabs(old_bound)),
                      1e-3);
    };
    const double old_lower = domain.col_lower_[col];
    const double lower_step =
        step(old_lower, (old_lower < 0 && lower >= 0) ||
                            lower > domain.col_upper_[col] + feastol);
    if (lower > old_lower + std::max(margin, lower_step)) {
      domain.changeBound(HighsBoundType::kLower, col, lower,
                         HighsDomain::Reason::unspecified());
      external_lower_seen[col] = domain.col_lower_[col];
      ++tightened;
    }
    if (domain.infeasible()) break;
    const double old_upper = domain.col_upper_[col];
    const double upper_step =
        step(old_upper, (old_upper > 0 && upper <= 0) ||
                            upper < domain.col_lower_[col] - feastol);
    if (upper < old_upper - std::max(margin, upper_step)) {
      domain.changeBound(HighsBoundType::kUpper, col, upper,
                         HighsDomain::Reason::unspecified());
      external_upper_seen[col] = domain.col_upper_[col];
      ++tightened;
    }
  }
  exchange.bounds_imported += tightened;
  if (!was_infeasible && domain.infeasible())
    ++exchange.bound_import_infeasible;
  exchange.bound_import_time +=
      std::chrono::duration<double>(Clock::now() - start).count();
  return tightened > 0;
}

// mip-concurrent #43: appends original column `orig_col`'s bounds to the
// export buffers, rounded inward on an integer column, exact on a
// continuous one (#63), clipped to the original bounds, and only when
// tighter than those.
void HighsMipSolverData::appendExternalBound(HighsInt orig_col, double lower,
                                             double upper) {
  const HighsLp& orig = *mipsolver.orig_model_;
  if (isOrigColIntegral(orig, orig_col)) {
    lower = std::ceil(lower - feastol);
    upper = std::floor(upper + feastol);
  }
  lower = std::max(lower, orig.col_lower_[orig_col]);
  upper = std::min(upper, orig.col_upper_[orig_col]);
  if (!(lower > orig.col_lower_[orig_col]) &&
      !(upper < orig.col_upper_[orig_col]))
    return;
  external_bound_cols.push_back(orig_col);
  external_bound_lower.push_back(lower);
  external_bound_upper.push_back(upper);
}

// mip-concurrent #28: exports the exported columns whose global bounds are
// tighter than the snapshot, all of them or (all_cols false) those the
// domain marked changed since its last clearChangedCols, and updates the
// snapshot, each mapped to its original column (#43).  With all_cols, also
// the columns presolve removed as fixed since the last such export, mapped
// ones of the exported kinds only, which a worker without presolve gains
// the most from.  Nothing from an infeasible domain.
void HighsMipSolverData::exportExternalBounds(bool all_cols) {
  HighsExternalExchange& exchange = mipsolver.callback_->external_exchange;
  const HighsDomain& domain = getDomain();
  if (!exchange.export_bounds || mipsolver.submip || domain.infeasible() ||
      static_cast<HighsInt>(external_bound_orig.size()) != mipsolver.numCol())
    return;
  const std::vector<HighsInt>& changed = domain.getChangedCols();
  if (!all_cols && changed.empty()) return;
  using Clock = std::chrono::steady_clock;
  const Clock::time_point start = Clock::now();
  external_bound_cols.clear();
  external_bound_lower.clear();
  external_bound_upper.clear();
  const auto collect = [&](HighsInt col) {
    const HighsInt orig_col = external_bound_orig[col];
    if (orig_col < 0) return;
    const double lower = domain.col_lower_[col];
    const double upper = domain.col_upper_[col];
    if (!(lower > external_lower_seen[col]) &&
        !(upper < external_upper_seen[col]))
      return;
    external_lower_seen[col] = lower;
    external_upper_seen[col] = upper;
    const auto [orig_lower, orig_upper] = toOriginalBounds(
        postSolveStack.getOrigColScale(orig_col),
        postSolveStack.getOrigColConstant(orig_col), lower, upper);
    appendExternalBound(orig_col, orig_lower, orig_upper);
  };
  if (all_cols) {
    const std::vector<std::pair<HighsInt, double>>& fixed =
        postSolveStack.getRemovedFixedOrigCols();
    const HighsLp& orig = *mipsolver.orig_model_;
    const bool continuous = exchange.export_continuous;
    for (; external_fixed_seen < fixed.size(); ++external_fixed_seen) {
      const auto [orig_col, reduced_value] = fixed[external_fixed_seen];
      if (!(continuous || isOrigColIntegral(orig, orig_col)) ||
          postSolveStack.isOrigColUnmapped(orig_col))
        continue;
      // The column's map then: none composes into a removed column later.
      const double value =
          postSolveStack.getOrigColScale(orig_col) * reduced_value +
          postSolveStack.getOrigColConstant(orig_col);
      appendExternalBound(orig_col, value, value);
    }
    for (HighsInt col = 0; col < mipsolver.numCol(); ++col) collect(col);
  } else {
    for (const HighsInt col : changed) collect(col);
  }
  if (!external_bound_cols.empty()) {
    ++exchange.bound_exports;
    exchange.bounds_exported +=
        static_cast<int64_t>(external_bound_cols.size());
    exchange.export_bounds(external_bound_cols, external_bound_lower,
                           external_bound_upper);
  }
  exchange.bound_export_time +=
      std::chrono::duration<double>(Clock::now() - start).count();
}

]=])
    mc_replace_once(MIP_DATA_CONTENT "${_anchor}" "${_defs}${_anchor}"
        "the bound exchange definitions")
    mc_replace_once(MIP_DATA_CONTENT
        "  getDomain().computeRowActivities();\n  getDomain().propagate();\n"
        "  getDomain().computeRowActivities();\n  // mip-concurrent #25/#29: share bounds over this reduced model, and take\n  // the owner's before the first propagation, whose infeasibility test\n  // below covers them.\n  setupExternalBounds();\n  importExternalBounds();\n  getDomain().propagate();\n"
        "the bound import in runSetup")
    set(_anchor "  for (HighsInt col : getDomain().getChangedCols())\n    implications.cleanupVarbounds(col);\n  getDomain().clearChangedCols();\n")
    mc_replace_once(MIP_DATA_CONTENT "${_anchor}"
        "  exportExternalBounds(true);  // mip-concurrent #28: presolve's bounds\n${_anchor}"
        "the bound export in runSetup")
    mc_expect("${MIP_DATA_CONTENT}" "ExternalBounds(" 6 "HighsMipSolverData.cpp"
        "the bound exchange (#25, #28, #29)")
    mc_expect("${MIP_DATA_CONTENT}" "toReducedBounds(" 3 "HighsMipSolverData.cpp"
        "the bound exchange's column maps (#43)")
    mc_expect("${MIP_DATA_CONTENT}" "appendExternalBound(" 3 "HighsMipSolverData.cpp"
        "the bound exchange's export filter (#43)")
    file(WRITE "${MIP_DIR}/HighsMipSolverData.cpp" "${MIP_DATA_CONTENT}")
    message(STATUS "Applied the bound exchange (#25, #28, #29, #34, #43) to HighsMipSolverData.cpp")
else()
    message(STATUS "Bound exchange (#25, #28, #29, #34, #43) already in HighsMipSolverData.cpp, skipping")
endif()

# ── HighsMipSolver.cpp: the main loop's import and exports (#28, #29) ──
file(READ "${MIP_DIR}/HighsMipSolver.cpp" MIP_SOLVER_CPP_CONTENT)
string(FIND "${MIP_SOLVER_CPP_CONTENT}" "importExternalBounds" _found)
if(_found EQUAL -1)
    mc_replace_once(MIP_SOLVER_CPP_CONTENT
        "    syncGlobalDomain(search_indices);\n    mipdata_->getDomain().propagate();\n"
        "    syncGlobalDomain(search_indices);\n    // mip-concurrent #29: the owner's bounds, where no node is installed;\n    // the propagation, pruning and domain reset below apply them.\n    mipdata_->importExternalBounds();\n    mipdata_->getDomain().propagate();\n"
        "the bound import in the main loop")
    mc_replace_once(MIP_SOLVER_CPP_CONTENT
        "      mipdata_->cliquetable.cleanupFixed(mipdata_->getDomain());\n"
        "      mipdata_->cliquetable.cleanupFixed(mipdata_->getDomain());\n      // mip-concurrent #28: this iteration's global bounds, before the\n      // changed columns are cleared.\n      mipdata_->exportExternalBounds(false);\n"
        "the bound export in resetGlobalDomain")
    set(_anchor "  mipdata_->updateLowerBound(mipdata_->nodequeue.getBestLowerBound());\n  mipdata_->printDisplayLine();\n")
    mc_replace_once(MIP_SOLVER_CPP_CONTENT "${_anchor}"
        "  // mip-concurrent #28: the root node's global bounds.\n  mipdata_->exportExternalBounds(true);\n${_anchor}"
        "the bound export after the root node")
    mc_expect("${MIP_SOLVER_CPP_CONTENT}" "ExternalBounds(" 3 "HighsMipSolver.cpp"
        "the main loop's bound exchange (#28, #29)")
    file(WRITE "${MIP_DIR}/HighsMipSolver.cpp" "${MIP_SOLVER_CPP_CONTENT}")
    message(STATUS "Applied the main loop's bound exchange (#28, #29) to HighsMipSolver.cpp")
else()
    message(STATUS "Main loop's bound exchange (#28, #29) already in HighsMipSolver.cpp, skipping")
endif()

# ── HighsMipSolverData: bounds exchanged at the root's query points (#45) ──
# The root node (root LP, separation rounds, root heuristics) can take most of
# a race, and without this nothing moved during it: a worker without presolve
# found the pool empty at its setup, and root-time tightenings (reduced-cost
# fixing, probing) waited for the main loop.  SCIP's prop_sync runs at every
# propagation round.  queryExternalSolution, which polls the solution
# exchange (#15), is called at five points of evaluateRootNode; at those
# (only), after the solution poll, the pool's bounds are imported and the
# root's own exported:
#   - No node is installed there: the root works on the global domain, with
#     no HighsSearch node, and every root dive or sub-MIP (RENS, RINS) has
#     returned.  A sub-MIP never polls (the query asserts !submip).
#   - An import that tightened is propagated at once, as applyExternalCutoff
#     propagates a cutoff at the same points, so the domain the root reads
#     next (the restart test, percentageInactiveIntegers, the separation
#     round, the root node emplaced at the end) is propagated; the changed
#     columns stay marked, so the next evaluateRootLp or separation round
#     flushes them into the LP.  An infeasible domain is handled as the
#     cutoff's is (tree weight 1, queue cleared) and as the main loop's
#     (lower bound raised to the incumbent's), after which the root's next
#     evaluateRootLp ends it; after the fourth point the root skips the
#     feasibility pump before that LP when the domain is empty.  After the
#     last point no evaluateRootLp follows, so on an empty domain there the
#     root ends at once, before its restart test and before emplacing the
#     root node, with the lower bound raised: this also covers an incumbent
#     whose cutoff emptied the domain there, which raised no bound.
#   - The export scans every column against the snapshot, not the changed
#     list: the root flushes changed columns into its LP (and clears them)
#     between query points.  One O(columns) pass per point, as the root's
#     own per-round direction update already makes.
# Each point counts what it moved in `root_bounds_exported` and
# `root_bounds_imported`.
file(READ "${MIP_DATA_H}" MIP_DATA_H_CONTENT)
set(_key "  void exchangeRootBounds();  // mip-concurrent #45\n")
string(FIND "${MIP_DATA_H_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    mc_replace_once(MIP_DATA_H_CONTENT "  bool importExternalBounds();\n"
        "  bool importExternalBounds();\n${_key}"
        "HighsMipSolverData::exchangeRootBounds")
    mc_expect("${MIP_DATA_H_CONTENT}" "${_key}" 1 "HighsMipSolverData.h"
        "the root's bound exchange (#45)")
    file(WRITE "${MIP_DATA_H}" "${MIP_DATA_H_CONTENT}")
    message(STATUS "Applied the root's bound exchange (#45) to HighsMipSolverData.h")
else()
    message(STATUS "Root's bound exchange (#45) already in HighsMipSolverData.h, skipping")
endif()

file(READ "${MIP_DIR}/HighsMipSolverData.cpp" MIP_DATA_CONTENT)
set(_key "void HighsMipSolverData::exchangeRootBounds() {")
string(FIND "${MIP_DATA_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    set(_anchor "HighsInt HighsMipSolverData::terminatorConcurrency() const {\n")
    set(_defs [=[
// mip-concurrent #45: the bound exchange at a root query point (see the
// patch script): import, propagated at once, then export every column.
void HighsMipSolverData::exchangeRootBounds() {
  HighsExternalExchange& exchange = mipsolver.callback_->external_exchange;
  const int64_t imported = exchange.bounds_imported;
  if (importExternalBounds()) {
    exchange.root_bounds_imported += exchange.bounds_imported - imported;
    getDomain().propagate();
    if (getDomain().infeasible()) {
      pruned_treeweight = 1.0;
      nodequeue.clear();
      updateLowerBound(std::min(kHighsInf, upper_bound));
      return;
    }
  }
  const int64_t exported = exchange.bounds_exported;
  exportExternalBounds(true);
  exchange.root_bounds_exported += exchange.bounds_exported - exported;
}

]=])
    mc_replace_once(MIP_DATA_CONTENT "${_anchor}" "${_defs}${_anchor}"
        "the root's bound exchange definition")
    # Upstream text: queryExternalSolution's callback line, below the #15 poll.
    set(_anchor "  HighsCallback* callback = mipsolver.callback_;\n")
    mc_replace_once(MIP_DATA_CONTENT "${_anchor}"
        "  // mip-concurrent #45: bounds at the root's query points.\n  if (external_solution_query_origin >=\n          kExternalMipSolutionQueryOriginEvaluateRootNode0 &&\n      external_solution_query_origin <=\n          kExternalMipSolutionQueryOriginEvaluateRootNode4)\n    exchangeRootBounds();\n${_anchor}"
        "the root's bound exchange in queryExternalSolution")
    # Upstream text: the root's tail, after its last query point.
    set(_anchor "  if (lower_bound <= upper_limit) {\n    if (!mipsolver.submip && mipsolver.options_mip_->mip_allow_restart &&\n")
    set(_tail [=[
  // mip-concurrent #45: a domain emptied at the last query point.
  if (getDomain().infeasible()) {
    pruned_treeweight = 1.0;
    nodequeue.clear();
    updateLowerBound(std::min(kHighsInf, upper_bound));
    return clockOff(profiling);
  }

]=])
    mc_replace_once(MIP_DATA_CONTENT "${_anchor}" "${_tail}${_anchor}"
        "the root's end on an empty domain")
    # Upstream text: the separation loop's exit after the fourth point.
    mc_replace_once(MIP_DATA_CONTENT
        "    if (upper_limit != kHighsInf || mipsolver.submip) break;\n"
        "    // mip-concurrent #45: no feasibility pump on an emptied domain.\n    if (upper_limit != kHighsInf || mipsolver.submip ||\n        getDomain().infeasible())\n      break;\n"
        "the root's pump skipped on an empty domain")
    mc_expect("${MIP_DATA_CONTENT}" "exchangeRootBounds()" 2 "HighsMipSolverData.cpp"
        "the root's bound exchange (#45)")
    mc_expect("${MIP_DATA_CONTENT}" "a domain emptied at the last query point." 1
        "HighsMipSolverData.cpp" "the root's end on an empty domain (#45)")
    mc_expect("${MIP_DATA_CONTENT}" "no feasibility pump on an emptied domain." 1
        "HighsMipSolverData.cpp" "the root's pump skipped on an empty domain (#45)")
    file(WRITE "${MIP_DIR}/HighsMipSolverData.cpp" "${MIP_DATA_CONTENT}")
    message(STATUS "Applied the root's bound exchange (#45) to HighsMipSolverData.cpp")
else()
    message(STATUS "Root's bound exchange (#45) already in HighsMipSolverData.cpp, skipping")
endif()

# ── HPresolve.cpp, HighsMipSolver.cpp: presolve polls the race's stop (#37) ──
# Presolve checked only the clock, so a worker in its initial or a restart
# presolve ran it to the end after the race had stopped, and the race waited
# for it at the join.  The MIP solver's terminator (#17) now ends presolve
# wherever the time limit does: in `checkTimeLimit` (every 1024 reductions and
# in strengthenInequalities) and in probing's own clock check, the longest
# stretch of presolve on large binary models.  A stopped presolve keeps the
# reductions it made, as a timed-out one does; `terminatorTerminated()` also
# records the stop as the solver's termination status, which the restart
# paths test (`terminate()`).  After the initial presolve the solve then ends
# interrupted at once, beside the time limit's test, instead of running setup
# first; after a restart presolve `performRestart` runs setup, as it must to
# leave a consistent domain, and its existing `terminate()` return ends it.
# Probing's profiling clock is a scope guard, so its return needs nothing
# more.
file(READ "${PRESOLVE_DIR}/HPresolve.cpp" HPRESOLVE_CONTENT)
set(_key "mip-concurrent #37")
string(FIND "${HPRESOLVE_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    set(_anchor "HPresolve::Result HPresolve::checkTimeLimit() {\n  assert(timer);\n")
    mc_replace_once(HPRESOLVE_CONTENT "${_anchor}"
        "${_anchor}  // ${_key}: the MIP solver's terminator ends presolve as the clock does.\n  if (mipsolver != nullptr && mipsolver->mipdata_->terminatorTerminated())\n    return Result::kStopped;\n"
        "the stop in HPresolve::checkTimeLimit (#37)")
    mc_expect("${HPRESOLVE_CONTENT}" "${_key}" 1 "HPresolve.cpp"
        "presolve's poll of the stop (#37)")
    file(WRITE "${PRESOLVE_DIR}/HPresolve.cpp" "${HPRESOLVE_CONTENT}")
    message(STATUS "Applied presolve's poll of the stop (#37) to HPresolve.cpp")
else()
    message(STATUS "Presolve's poll of the stop (#37) already in HPresolve.cpp, skipping")
endif()

file(READ "${PRESOLVE_DIR}/HPresolveProbing.cpp" HPRESOLVE_PROBING_CONTENT)
string(FIND "${HPRESOLVE_PROBING_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    set(_anchor "      // Check for timeout\n      tt = this->timer->read();\n")
    mc_replace_once(HPRESOLVE_PROBING_CONTENT "${_anchor}"
        "      // ${_key}: the MIP solver's terminator ends probing.\n      if (mipsolver->mipdata_->terminatorTerminated()) return Result::kStopped;\n\n${_anchor}"
        "the stop in runProbing (#37)")
    mc_expect("${HPRESOLVE_PROBING_CONTENT}" "${_key}" 1 "HPresolveProbing.cpp"
        "probing's poll of the stop (#37)")
    file(WRITE "${PRESOLVE_DIR}/HPresolveProbing.cpp" "${HPRESOLVE_PROBING_CONTENT}")
    message(STATUS "Applied probing's poll of the stop (#37) to HPresolveProbing.cpp")
else()
    message(STATUS "Probing's poll of the stop (#37) already in HPresolveProbing.cpp, skipping")
endif()

file(READ "${MIP_DIR}/HighsMipSolver.cpp" MIP_SOLVER_CPP_CONTENT)
string(FIND "${MIP_SOLVER_CPP_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    set(_anchor "        modelstatus_ = HighsModelStatus::kPresolveError;\n      }\n    }\n  }\n")
    mc_replace_once(MIP_SOLVER_CPP_CONTENT "${_anchor}"
        "${_anchor}  // ${_key}: so has a stop, polled in presolve or arriving after it.\n  if (modelstatus_ == HighsModelStatus::kNotset &&\n      mipdata_->terminatorTerminated())\n    modelstatus_ = HighsModelStatus::kHighsInterrupt;\n"
        "the stop after presolve in HighsMipSolver::run (#37)")
    mc_expect("${MIP_SOLVER_CPP_CONTENT}" "${_key}" 1 "HighsMipSolver.cpp"
        "the stop after presolve (#37)")
    file(WRITE "${MIP_DIR}/HighsMipSolver.cpp" "${MIP_SOLVER_CPP_CONTENT}")
    message(STATUS "Applied the stop after presolve (#37) to HighsMipSolver.cpp")
else()
    message(STATUS "Stop after presolve (#37) already in HighsMipSolver.cpp, skipping")
endif()

# ── Root separation and ziRound poll the race's stop (#65) ──
# The MIP solver checks its limits between root separation rounds, but three
# stretches inside one round's work had no check, and on a large clique-rich
# model (chromaticindex512-7) each ran for tens of seconds: seats returned up
# to 56 s after the race's stop.  Each now polls the terminator (#17) through
# `terminatorTerminated()`, which also records the stop as the solver's
# termination status, as `checkLimits` does:
#   - Clique separation's Bron-Kerbosch search, bounded only by neighbourhood
#     queries in proportion to the nonzeros and root LP iterations: it polls
#     on entering a call past its pruning and before each vertex its loop
#     tries, so between two polls lies at most one vertex's pair of
#     neighbourhood partitions.  The cliques found so far are kept.
#   - Mod-k separation over GF(k), which has no work bound: `HighsGFkSolve`
#     takes an optional `stopped` predicate, polled once per pivot of the
#     elimination and once per basic solution its enumeration builds; a solve
#     stopped in the elimination reports no solution, one stopped in the
#     enumeration none after the stop; mod-k builds no next k's system.
#   - Implied-bound separation's probing of not yet probed binaries, each
#     probe a propagation: the poll comes before each candidate, a stopped loop
#     goes on as one the clique table's fill ended, but without the clique
#     merging that may follow it, which has no poll either.
#   - ziRound, which recomputes every row activity once per fractional integer
#     column (fractional columns x nonzeros per pass): the poll comes before
#     each recomputation, and a stopped ziRound tries no solution.
# And the separator loop of `separationRound` returns its count so far before
# the next separator once stopped, so a long separator is not followed by the
# rest.
# After any of them the round's caller re-solves the root LP, whose simplex
# bails out on the same terminator, and the next limit check ends the solve.
set(_key "mip-concurrent #65")
file(READ "${MIP_DIR}/HighsCliqueTable.h" CLIQUE_H_CONTENT)
string(FIND "${CLIQUE_H_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    set(_anchor "    int64_t numNeighbourhoodQueries = 0;\n\n    bool stop() const {\n      return maxcalls == ncalls || int(cliques.size()) == maxcliques ||\n")
    mc_replace_once(CLIQUE_H_CONTENT "${_anchor}"
        "    int64_t numNeighbourhoodQueries = 0;\n    // ${_key}: the solver whose terminator the search polls, once per\n    // recursive call and per vertex tried, and whether it found it\n    // terminated.\n    const HighsMipSolver* mipsolver = nullptr;\n    bool terminated = false;\n\n    bool stop() const {\n      return terminated || maxcalls == ncalls ||\n             int(cliques.size()) == maxcliques ||\n"
        "the Bron-Kerbosch stop in HighsCliqueTable.h (#65)")
    mc_expect("${CLIQUE_H_CONTENT}" "${_key}" 1 "HighsCliqueTable.h"
        "the Bron-Kerbosch stop (#65)")
    file(WRITE "${MIP_DIR}/HighsCliqueTable.h" "${CLIQUE_H_CONTENT}")
    message(STATUS "Applied the Bron-Kerbosch stop (#65) to HighsCliqueTable.h")
else()
    message(STATUS "Bron-Kerbosch stop (#65) already in HighsCliqueTable.h, skipping")
endif()

file(READ "${MIP_DIR}/HighsCliqueTable.cpp" CLIQUE_CPP_CONTENT)
string(FIND "${CLIQUE_CPP_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    set(_anchor "  ++data.ncalls;\n\n  if (data.stop()) return;\n")
    mc_replace_once(CLIQUE_CPP_CONTENT "${_anchor}"
        "  ++data.ncalls;\n\n  // ${_key}: the search ends on the MIP solver's terminator.\n  if (data.mipsolver != nullptr &&\n      data.mipsolver->mipdata_->terminatorTerminated())\n    data.terminated = true;\n\n  if (data.stop()) return;\n"
        "the poll in bronKerboschRecurse (#65)")
    set(_anchor "  for (CliqueVar v : PminusNu) {\n")
    mc_replace_once(CLIQUE_CPP_CONTENT "${_anchor}"
        "${_anchor}    // ${_key}: and once per vertex tried, so a call whose children all\n    // prune does not run its whole loop unpolled.\n    if (data.mipsolver != nullptr &&\n        data.mipsolver->mipdata_->terminatorTerminated()) {\n      data.terminated = true;\n      return;\n    }\n"
        "the poll in bronKerboschRecurse's loop (#65)")
    set(_anchor "  BronKerboschData data(sol);\n  data.feastol = feastol;\n  data.maxNeighbourhoodQueries = 1000000 +\n")
    mc_replace_once(CLIQUE_CPP_CONTENT "${_anchor}"
        "  BronKerboschData data(sol);\n  data.feastol = feastol;\n  data.mipsolver = &mipsolver;  // ${_key}\n  data.maxNeighbourhoodQueries = 1000000 +\n"
        "the solver in separateCliques (#65)")
    mc_expect("${CLIQUE_CPP_CONTENT}" "${_key}" 3 "HighsCliqueTable.cpp"
        "clique separation's poll of the stop (#65)")
    file(WRITE "${MIP_DIR}/HighsCliqueTable.cpp" "${CLIQUE_CPP_CONTENT}")
    message(STATUS "Applied clique separation's poll of the stop (#65) to HighsCliqueTable.cpp")
else()
    message(STATUS "Clique separation's poll of the stop (#65) already in HighsCliqueTable.cpp, skipping")
endif()

file(READ "${MIP_DIR}/HighsGFkSolve.h" GFK_H_CONTENT)
string(FIND "${GFK_H_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    set(_anchor "  HighsInt findNonzero(HighsInt row, HighsInt col);\n")
    mc_replace_once(GFK_H_CONTENT "${_anchor}"
        "${_anchor}\n  // ${_key}: when set, polled once per pivot of the elimination and once per\n  // basic solution enumerated; a solve it stops reports no further solution.\n  std::function<bool()> stopped;\n"
        "the stop predicate in HighsGFkSolve (#65)")
    set(_anchor "    while (!pqueue.empty()) {\n      HighsInt pivotCol;\n")
    mc_replace_once(GFK_H_CONTENT "${_anchor}"
        "    while (!pqueue.empty()) {\n      if (stopped && stopped()) return;  // ${_key}\n      HighsInt pivotCol;\n"
        "the poll in HighsGFkSolve::solve (#65)")
    set(_anchor "    HighsInt basisSwapPos = 0;\n\n    bool performedBasisSwap;\n    do {\n      performedBasisSwap = false;\n")
    mc_replace_once(GFK_H_CONTENT "${_anchor}"
        "    HighsInt basisSwapPos = 0;\n\n    bool performedBasisSwap;\n    do {\n      if (stopped && stopped()) return;  // ${_key}\n      performedBasisSwap = false;\n"
        "the poll in HighsGFkSolve's enumeration (#65)")
    mc_expect("${GFK_H_CONTENT}" "${_key}" 3 "HighsGFkSolve.h"
        "the GF(k) solve's poll of the stop (#65)")
    file(WRITE "${MIP_DIR}/HighsGFkSolve.h" "${GFK_H_CONTENT}")
    message(STATUS "Applied the GF(k) solve's poll of the stop (#65) to HighsGFkSolve.h")
else()
    message(STATUS "GF(k) solve's poll of the stop (#65) already in HighsGFkSolve.h, skipping")
endif()

file(READ "${MIP_DIR}/HighsModkSeparator.cpp" MODK_CONTENT)
string(FIND "${MODK_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    set(_anchor "                             FoundModKCut&& foundModKCut) {\n  HighsGFkSolve GFkSolve;\n")
    mc_replace_once(MODK_CONTENT "${_anchor}"
        "                             FoundModKCut&& foundModKCut,\n                             const std::function<bool()>& stopped) {\n  // ${_key}: no next k's system is built once stopped.\n  if (stopped()) return false;\n  HighsGFkSolve GFkSolve;\n  GFkSolve.stopped = stopped;  // ${_key}\n"
        "the stop in separateModKCuts (#65)")
    set(_anchor "cutpool, lp.num_col_, foundCut))")
    mc_count(_calls "${MODK_CONTENT}" "${_anchor}")
    if(NOT _calls EQUAL 4)
        message(FATAL_ERROR
            "mip-concurrent HiGHS patch: the anchor for the separateModKCuts "
            "calls (#65) matches ${_calls} times, not 4 (upstream reformat?). "
            "Update that block in cmake/highs_patch/apply_patch.cmake. ${CLEAN_REBUILD}")
    endif()
    string(REPLACE "${_anchor}" "cutpool, lp.num_col_, foundCut, stopped))" MODK_CONTENT "${MODK_CONTENT}")
    set(_anchor "  k = 2;\n  if (separateModKCuts<2>(")
    mc_replace_once(MODK_CONTENT "${_anchor}"
        "  // ${_key}: each k's elimination polls the MIP solver's terminator.\n  const std::function<bool()> stopped = [&mipsolver] {\n    return mipsolver.mipdata_->terminatorTerminated();\n  };\n\n${_anchor}"
        "the stop predicate in separateLpSolution (#65)")
    mc_expect("${MODK_CONTENT}" "${_key}" 3 "HighsModkSeparator.cpp"
        "mod-k separation's poll of the stop (#65)")
    mc_expect("${MODK_CONTENT}" "foundCut, stopped))" 4 "HighsModkSeparator.cpp"
        "the separateModKCuts calls (#65)")
    file(WRITE "${MIP_DIR}/HighsModkSeparator.cpp" "${MODK_CONTENT}")
    message(STATUS "Applied mod-k separation's poll of the stop (#65) to HighsModkSeparator.cpp")
else()
    message(STATUS "Mod-k separation's poll of the stop (#65) already in HighsModkSeparator.cpp, skipping")
endif()

file(READ "${MIP_DIR}/HighsSeparation.cpp" SEPARATION_CONTENT)
string(FIND "${SEPARATION_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    set(_anchor "  for (const std::unique_ptr<HighsSeparator>& separator : separators) {\n    separator->run(")
    mc_replace_once(SEPARATION_CONTENT "${_anchor}"
        "  for (const std::unique_ptr<HighsSeparator>& separator : separators) {\n    // ${_key}: no further separator once the solve is stopped.\n    if (mipdata.terminatorTerminated()) return ncuts;\n    separator->run("
        "the poll in separationRound (#65)")
    mc_expect("${SEPARATION_CONTENT}" "${_key}" 1 "HighsSeparation.cpp"
        "the separator loop's poll of the stop (#65)")
    file(WRITE "${MIP_DIR}/HighsSeparation.cpp" "${SEPARATION_CONTENT}")
    message(STATUS "Applied the separator loop's poll of the stop (#65) to HighsSeparation.cpp")
else()
    message(STATUS "Separator loop's poll of the stop (#65) already in HighsSeparation.cpp, skipping")
endif()

file(READ "${MIP_DIR}/HighsPrimalHeuristics.cpp" HEURISTICS_CONTENT)
string(FIND "${HEURISTICS_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    set(_anchor "      rowActivities.assign(currentLp.num_row_, 0.0);\n      calculateRowValuesQuad(currentLp, current_relax_solution, rowActivities);\n")
    mc_replace_once(HEURISTICS_CONTENT "${_anchor}"
        "      // ${_key}: each column's O(nonzeros) pass first polls the stop.\n      if (mipsolver.mipdata_->terminatorTerminated()) return;\n\n${_anchor}"
        "the poll in ziRound (#65)")
    mc_expect("${HEURISTICS_CONTENT}" "${_key}" 1 "HighsPrimalHeuristics.cpp"
        "ziRound's poll of the stop (#65)")
    file(WRITE "${MIP_DIR}/HighsPrimalHeuristics.cpp" "${HEURISTICS_CONTENT}")
    message(STATUS "Applied ziRound's poll of the stop (#65) to HighsPrimalHeuristics.cpp")
else()
    message(STATUS "ziRound's poll of the stop (#65) already in HighsPrimalHeuristics.cpp, skipping")
endif()

file(READ "${MIP_DIR}/HighsImplications.cpp" IMPLICATIONS_CONTENT)
string(FIND "${IMPLICATIONS_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    set(_anchor "      HighsInt col = fracint.first;\n      if (globaldom.col_lower_[col] != 0.0 ||\n          globaldom.col_upper_[col] != 1.0 ||\n          (probedBefore(col, 0) && probedBefore(col, 1)))\n        continue;\n")
    mc_replace_once(IMPLICATIONS_CONTENT "${_anchor}"
        "      // ${_key}: no further probe once the solve is stopped.\n      if (mipsolver.mipdata_->terminatorTerminated()) break;\n${_anchor}"
        "the poll in separateImpliedBounds' probing (#65)")
    set(_anchor "    if (nextCleanupCall < 0) {\n")
    mc_replace_once(IMPLICATIONS_CONTENT "${_anchor}"
        "    // ${_key}: no clique merging, unpolled, once stopped.\n    if (nextCleanupCall < 0 && !mipsolver.mipdata_->terminatorTerminated()) {\n"
        "the clique merging skipped on a stop (#65)")
    mc_expect("${IMPLICATIONS_CONTENT}" "${_key}" 2 "HighsImplications.cpp"
        "implied-bound probing's poll of the stop (#65)")
    file(WRITE "${MIP_DIR}/HighsImplications.cpp" "${IMPLICATIONS_CONTENT}")
    message(STATUS "Applied implied-bound probing's poll of the stop (#65) to HighsImplications.cpp")
else()
    message(STATUS "Implied-bound probing's poll of the stop (#65) already in HighsImplications.cpp, skipping")
endif()

# ── Local search at the root and in the tree (#66) ──
# SCIP 11 runs feasjump and localsearch (heur_feasjump.c, heur_localsearch.c:
# frequency 0, timing BEFORENODE) before the root node of every run, so again
# after each restart, and its aggressive heuristic emphasis, the two
# feasibility seats of concurrent SCIP, at every node whose depth is a
# multiple of 20 (paramset.c).  Here the top-level MIP solver calls an
# outside hook (HighsLocalSearchHook, set with Highs::setLocalSearchHook) at
# the same points, by the option mip_local_search_freq with SCIP's `freq`
# reading: -1 never, 0 the root only, k > 0 also every node at a positive
# multiple of k below it.  Unset, nothing runs, so plain HiGHS is unchanged.
# The hook gets the presolved model, the domain's bounds, the incumbent and
# hands solutions back through trySolution, tagged FJ or LocalMIP.
#
# Where: at the top of evaluateRootNode's restart label, after its
# external-solution query, which every run's root passes (the first, a root
# restart's goto, and a tree restart through HighsMipSolver::run's restart
# label); in HighsSearch::dive once a node below the root is evaluated and
# still open, not in a heuristic's dive (the first dive starts at the root).  SCIP's BEFORENODE is before the node's propagation and
# LP; after evaluation the node's bounds are propagated and a pruned node
# costs nothing, which is our reading.  Never in a sub-MIP (SCIP runs them in
# sub-SCIPs too) or under the parallel lock, as the exchange poll.
set(_key "mip-concurrent #66")
file(READ "${HOPTIONS_H}" HOPTIONS_CONTENT)
string(FIND "${HOPTIONS_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    mc_replace_once(HOPTIONS_CONTENT
      "  HighsInt mip_pscost_minreliable;\n"
      "  HighsInt mip_pscost_minreliable;\n  HighsInt mip_local_search_freq;  // ${_key}\n"
      "the local search option's member (#66)")
    mc_replace_once(HOPTIONS_CONTENT
      "        mip_pscost_minreliable(0),\n"
      "        mip_pscost_minreliable(0),\n        mip_local_search_freq(-1),\n"
      "the local search option's initialiser (#66)")
    set(_anchor "        advanced, &mip_pscost_minreliable, 0, 8, kHighsIInf);\n    records.push_back(record_int);\n")
    mc_replace_once(HOPTIONS_CONTENT "${_anchor}"
      "${_anchor}\n    // ${_key}\n    record_int = new OptionRecordInt(\n        \"mip_local_search_freq\",\n        \"Depth frequency of the local search hook: -1 never, 0 at the root \"\n        \"only, k > 0 also at every node whose depth is a multiple of k\",\n        advanced, &mip_local_search_freq, -1, -1, kHighsIInf);\n    records.push_back(record_int);\n"
      "the local search option's record (#66)")
    mc_expect("${HOPTIONS_CONTENT}" "mip_local_search_freq" 4 "HighsOptions.h"
        "the local search option (#66)")
    file(WRITE "${HOPTIONS_H}" "${HOPTIONS_CONTENT}")
    message(STATUS "Applied the local search option (#66) to HighsOptions.h")
else()
    message(STATUS "Local search option (#66) already in HighsOptions.h, skipping")
endif()

file(READ "${CALLBACK_H}" CALLBACK_H_CONTENT)
string(FIND "${CALLBACK_H_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    set(_struct [=[
class HighsLp;

// mip-concurrent #66: local search the top-level MIP solver runs before each
// run's root node and, by mip_local_search_freq, at nodes in the tree, set
// with Highs::setLocalSearchHook; an empty `run` turns it off.  Everything is
// the solver thread's: it calls `run` and writes the statistics, which the
// owner reads once the run has returned.
struct HighsLocalSearchHook {
  // Called with the presolved model, the column bounds to search within (the
  // global domain's at the root, the node's in the tree), the incumbent in
  // the presolved space (empty for none), the node's depth below the root (0
  // for the root), `stopped`, the solver's terminator and time limit, to be
  // polled, and `submit`, which offers a solution of the presolved model as
  // found by FJ (`local_mip` false) or LocalMIP, and returns whether it
  // became the incumbent.
  std::function<void(
      const HighsLp& model, const std::vector<double>& col_lower,
      const std::vector<double>& col_upper,
      const std::vector<double>& incumbent, HighsInt depth,
      const std::function<bool()>& stopped,
      const std::function<bool(const std::vector<double>& x, bool local_mip)>&
          submit)>
      run;
  // Calls at a root and in the tree, solutions that became the incumbent,
  // and the seconds spent in `run`.
  int64_t root_calls = 0;
  int64_t tree_calls = 0;
  int64_t solutions = 0;
  double time = 0.0;
};

struct HighsCallback {
]=])
    mc_replace_once(CALLBACK_H_CONTENT "struct HighsCallback {\n" "${_struct}"
        "HighsLocalSearchHook")
    mc_replace_once(CALLBACK_H_CONTENT "  HighsCallbackInput data_in;\n"
        "  HighsCallbackInput data_in;\n  // ${_key}: see HighsLocalSearchHook.\n  HighsLocalSearchHook local_search;\n"
        "HighsCallback::local_search")
    mc_expect("${CALLBACK_H_CONTENT}" "${_key}" 2 "HighsCallback.h"
        "the local search hook (#66)")
    file(WRITE "${CALLBACK_H}" "${CALLBACK_H_CONTENT}")
    message(STATUS "Applied the local search hook (#66) to HighsCallback.h")
else()
    message(STATUS "Local search hook (#66) already in HighsCallback.h, skipping")
endif()

file(READ "${HIGHS_H}" HIGHS_H_CONTENT)
string(FIND "${HIGHS_H_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    set(_anchor "  HighsStatus stopCallback(const HighsCallbackType callback_type);\n")
    set(_methods [=[

  /**
   * @brief mip-concurrent #66: set the local search hook the MIP solver calls
   * (see HighsLocalSearchHook), and read it back, statistics included, once
   * the run has returned
   */
  void setLocalSearchHook(HighsLocalSearchHook hook) {
    callback_.local_search = std::move(hook);
  }
  const HighsLocalSearchHook& getLocalSearchHook() const {
    return callback_.local_search;
  }
]=])
    mc_replace_once(HIGHS_H_CONTENT "${_anchor}" "${_anchor}${_methods}" "Highs::setLocalSearchHook")
    mc_expect("${HIGHS_H_CONTENT}" "${_key}" 1 "Highs.h" "the local search hook's setter (#66)")
    file(WRITE "${HIGHS_H}" "${HIGHS_H_CONTENT}")
    message(STATUS "Applied the local search hook's setter (#66) to Highs.h")
else()
    message(STATUS "Local search hook's setter (#66) already in Highs.h, skipping")
endif()

file(READ "${MIP_DATA_H}" MIP_DATA_H_CONTENT)
string(FIND "${MIP_DATA_H_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    set(_anchor "      const ExternalMipSolutionQueryOrigin external_solution_query_origin);\n")
    mc_replace_once(MIP_DATA_H_CONTENT "${_anchor}"
        "${_anchor}  // ${_key}: the local search hook at `depth` below the root (0: the\n  // root) within `domain`; true when it found a new incumbent.\n  bool runLocalSearchHook(const HighsDomain& domain, HighsInt depth);\n"
        "HighsMipSolverData::runLocalSearchHook")
    mc_expect("${MIP_DATA_H_CONTENT}" "${_key}" 1 "HighsMipSolverData.h"
        "the local search hook's declaration (#66)")
    file(WRITE "${MIP_DATA_H}" "${MIP_DATA_H_CONTENT}")
    message(STATUS "Applied the local search hook's declaration (#66) to HighsMipSolverData.h")
else()
    message(STATUS "Local search hook's declaration (#66) already in HighsMipSolverData.h, skipping")
endif()

file(READ "${MIP_DIR}/HighsMipSolverData.cpp" MIP_DATA_CONTENT)
string(FIND "${MIP_DATA_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    set(_anchor "HighsInt HighsMipSolverData::terminatorConcurrency() const {\n")
    set(_defs [=[
// mip-concurrent #66: SCIP's heuristic frequency: every root at a frequency
// of 0 or more, a node at a positive multiple of a positive one.  The
// <chrono> include is the #15/#16 block's.
bool HighsMipSolverData::runLocalSearchHook(const HighsDomain& domain,
                                            HighsInt depth) {
  HighsLocalSearchHook& hook = mipsolver.callback_->local_search;
  const HighsInt freq = mipsolver.options_mip_->mip_local_search_freq;
  if (!hook.run || mipsolver.submip || parallelLockActive() || freq < 0 ||
      (depth > 0 && (freq == 0 || depth % freq != 0)) ||
      domain.infeasible() || terminatorTerminated())
    return false;
  const auto start = std::chrono::steady_clock::now();
  ++(depth == 0 ? hook.root_calls : hook.tree_calls);
  const double upper_before = upper_limit;
  const std::function<bool()> stopped = [this] {
    return terminatorTerminated() ||
           mipsolver.timer_.read() >= mipsolver.options_mip_->time_limit;
  };
  const std::function<bool(const std::vector<double>&, bool)> submit =
      [this, &hook](const std::vector<double>& x, bool local_mip) {
        // trySolution is true for any feasible point; only a better one
        // counts.
        const double before = upper_bound;
        trySolution(x, local_mip ? kSolutionSourceLocalMIP : kSolutionSourceFJ);
        const bool taken = upper_bound < before;
        hook.solutions += taken;
        return taken;
      };
  hook.run(*mipsolver.model_, domain.col_lower_, domain.col_upper_, incumbent,
           depth, stopped, submit);
  hook.time += std::chrono::duration<double>(
                   std::chrono::steady_clock::now() - start)
                   .count();
  return upper_limit < upper_before;
}

]=])
    mc_replace_once(MIP_DATA_CONTENT "${_anchor}" "${_defs}${_anchor}"
        "HighsMipSolverData::runLocalSearchHook's definition")
    set(_anchor "        kExternalMipSolutionQueryOriginEvaluateRootNode0);\n")
    mc_replace_once(MIP_DATA_CONTENT "${_anchor}"
        "${_anchor}\n  // ${_key}: FJ and LocalMIP before every run's root node; a new\n  // incumbent tightens the root LP's objective limit, set above.\n  if (runLocalSearchHook(getDomain(), 0))\n    getLp().setObjectiveLimit(upper_limit);\n"
        "the root's local search (#66)")
    mc_expect("${MIP_DATA_CONTENT}" "${_key}" 2 "HighsMipSolverData.cpp"
        "the local search hook's definition and root call (#66)")
    file(WRITE "${MIP_DIR}/HighsMipSolverData.cpp" "${MIP_DATA_CONTENT}")
    message(STATUS "Applied the local search hook (#66) to HighsMipSolverData.cpp")
else()
    message(STATUS "Local search hook (#66) already in HighsMipSolverData.cpp, skipping")
endif()

# A new incumbent from the hook can prune the node, as the #15/#16 poll's
# cutoff does just above it, with the same checks.
file(READ "${MIP_DIR}/HighsSearch.cpp" SEARCH_CONTENT)
string(FIND "${SEARCH_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    set(_anchor "    if (checkLimits(nnodes)) return result;\n")
    set(_call [=[
    // mip-concurrent #66: FJ and LocalMIP at this node's depth, except at
    // the root itself (depth 1, the first dive's first node), which
    // evaluateRootNode's call has already searched.
    if (result == NodeResult::kOpen && !inheuristic && getCurrentDepth() > 1 &&
        mipsolver.mipdata_->runLocalSearchHook(localdom,
                                               getCurrentDepth() - 1)) {
      NodeData& currnode = nodestack.back();
      if (currnode.lower_bound > getCutoffBound()) {
        addBoundExceedingConflict();
        mipsolver.mipdata_->debugSolution.nodePruned(localdom, getCutoffBound());
        treeweight += std::ldexp(1.0, 1 - getCurrentDepth());
        currnode.opensubtrees = 0;
        result = NodeResult::kBoundExceeding;
      } else if (currnode.lower_bound > mipworker.getOptimalityLimit()) {
        addBoundExceedingConflict();
        result = NodeResult::kSubOptimal;
      }
    }

]=])
    mc_replace_once(SEARCH_CONTENT "${_anchor}" "${_call}${_anchor}" "the local search in HighsSearch::dive")
    mc_expect("${SEARCH_CONTENT}" "${_key}" 1 "HighsSearch.cpp" "the dive's local search (#66)")
    file(WRITE "${MIP_DIR}/HighsSearch.cpp" "${SEARCH_CONTENT}")
    message(STATUS "Applied the dive's local search (#66) to HighsSearch.cpp")
else()
    message(STATUS "Dive's local search (#66) already in HighsSearch.cpp, skipping")
endif()

# ── The root LP solution, handed out once (#75) ──
# An extension beyond Race, Exchange, Improve: SCIP's ALNS builds RINS and
# proximity neighbourhoods from the LP relaxation, which the race's LNS
# worker has no LP of its own to read.  The top-level MIP solver hands the
# root node's LP solution, after root separation, to an outside hook
# (HighsRootLpHook, set with Highs::setRootLpHook), mapped back to the
# original model's columns by primal postsolve, as HiGHS maps an incumbent.
# Once per run: a restart's root does not call it again.  Only an LP the
# solver judged primal feasible unscaled is handed out; a root the race's
# stop ended mid-LP, or an infeasible one, hands out nothing.  Never in a
# sub-MIP or under the parallel lock, as the exchange poll.
#
# Where: right where evaluateRootNode stores rootlpsol, the point HiGHS's own
# RINS and shifting read as the root LP solution.
set(_key "mip-concurrent #75")
file(READ "${CALLBACK_H}" CALLBACK_H_CONTENT)
string(FIND "${CALLBACK_H_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    set(_struct [=[
// mip-concurrent #75: the root LP solution, after root separation, in the
// original model's columns, handed to `run` once per run by the top-level
// MIP solver, on its thread; an empty `run` turns it off.  `calls` is the
// solver thread's, read by the owner once the run has returned.
struct HighsRootLpHook {
  std::function<void(const std::vector<double>& x)> run;
  int64_t calls = 0;
};

struct HighsCallback {
]=])
    mc_replace_once(CALLBACK_H_CONTENT "struct HighsCallback {\n" "${_struct}"
        "HighsRootLpHook")
    mc_replace_once(CALLBACK_H_CONTENT "  HighsCallbackInput data_in;\n"
        "  HighsCallbackInput data_in;\n  // ${_key}: see HighsRootLpHook.\n  HighsRootLpHook root_lp;\n"
        "HighsCallback::root_lp")
    mc_expect("${CALLBACK_H_CONTENT}" "${_key}" 2 "HighsCallback.h"
        "the root LP hook (#75)")
    file(WRITE "${CALLBACK_H}" "${CALLBACK_H_CONTENT}")
    message(STATUS "Applied the root LP hook (#75) to HighsCallback.h")
else()
    message(STATUS "Root LP hook (#75) already in HighsCallback.h, skipping")
endif()

file(READ "${HIGHS_H}" HIGHS_H_CONTENT)
string(FIND "${HIGHS_H_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    set(_anchor "  HighsStatus stopCallback(const HighsCallbackType callback_type);\n")
    set(_methods [=[

  /**
   * @brief mip-concurrent #75: set the root LP hook the MIP solver calls
   * (see HighsRootLpHook), and read it back once the run has returned
   */
  void setRootLpHook(HighsRootLpHook hook) {
    callback_.root_lp = std::move(hook);
  }
  const HighsRootLpHook& getRootLpHook() const { return callback_.root_lp; }
]=])
    mc_replace_once(HIGHS_H_CONTENT "${_anchor}" "${_anchor}${_methods}" "Highs::setRootLpHook")
    mc_expect("${HIGHS_H_CONTENT}" "${_key}" 1 "Highs.h" "the root LP hook's setter (#75)")
    file(WRITE "${HIGHS_H}" "${HIGHS_H_CONTENT}")
    message(STATUS "Applied the root LP hook's setter (#75) to Highs.h")
else()
    message(STATUS "Root LP hook's setter (#75) already in Highs.h, skipping")
endif()

file(READ "${MIP_DATA_H}" MIP_DATA_H_CONTENT)
string(FIND "${MIP_DATA_H_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    set(_anchor "      const ExternalMipSolutionQueryOrigin external_solution_query_origin);\n")
    mc_replace_once(MIP_DATA_H_CONTENT "${_anchor}"
        "${_anchor}  // ${_key}: hands rootlpsol, postsolved, to the root LP hook.\n  void runRootLpHook();\n"
        "HighsMipSolverData::runRootLpHook")
    mc_expect("${MIP_DATA_H_CONTENT}" "${_key}" 1 "HighsMipSolverData.h"
        "the root LP hook's declaration (#75)")
    file(WRITE "${MIP_DATA_H}" "${MIP_DATA_H_CONTENT}")
    message(STATUS "Applied the root LP hook's declaration (#75) to HighsMipSolverData.h")
else()
    message(STATUS "Root LP hook's declaration (#75) already in HighsMipSolverData.h, skipping")
endif()

file(READ "${MIP_DIR}/HighsMipSolverData.cpp" MIP_DATA_CONTENT)
string(FIND "${MIP_DATA_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    set(_anchor "HighsInt HighsMipSolverData::terminatorConcurrency() const {\n")
    set(_defs [=[
// mip-concurrent #75: the first root of a run whose LP ended primal feasible.
void HighsMipSolverData::runRootLpHook() {
  HighsRootLpHook& hook = mipsolver.callback_->root_lp;
  if (!hook.run || hook.calls > 0 || mipsolver.submip ||
      parallelLockActive() ||
      !HighsLpRelaxation::unscaledPrimalFeasible(getLp().getStatus()) ||
      static_cast<HighsInt>(rootlpsol.size()) != mipsolver.numCol())
    return;
  HighsSolution solution;
  solution.col_value = rootlpsol;
  solution.value_valid = true;
  postSolveStack.undoPrimal(*mipsolver.options_mip_, solution);
  ++hook.calls;
  hook.run(solution.col_value);
}

]=])
    mc_replace_once(MIP_DATA_CONTENT "${_anchor}" "${_defs}${_anchor}"
        "HighsMipSolverData::runRootLpHook's definition")
    set(_anchor "  rootlpsol = getLp().getLpSolver().getSolution().col_value;\n  rootlpsolobj = getLp().getObjective();\n")
    mc_replace_once(MIP_DATA_CONTENT "${_anchor}"
        "${_anchor}  // ${_key}: the root LP solution, once per run.\n  runRootLpHook();\n"
        "the root LP hook's call (#75)")
    mc_expect("${MIP_DATA_CONTENT}" "${_key}" 2 "HighsMipSolverData.cpp"
        "the root LP hook's definition and call (#75)")
    file(WRITE "${MIP_DIR}/HighsMipSolverData.cpp" "${MIP_DATA_CONTENT}")
    message(STATUS "Applied the root LP hook (#75) to HighsMipSolverData.cpp")
else()
    message(STATUS "Root LP hook (#75) already in HighsMipSolverData.cpp, skipping")
endif()

# ── Child and node selection, switchable (#53) ──
# Two of the paper's ten seats search depth-first, and SCIP's concurrent
# solver changes child selection per seat (concurrent/changechildsel).
# HiGHS fixes both: the top-level search picks the child guided by the root
# LP solution (HighsSearch's constructor; sub-MIPs and heuristic dives use
# hybrid inference/cost), and with one search worker HighsMipSolver::run
# hands out the queue's best-bound node once 10 leaves have passed since the
# last one and its best-estimate node otherwise.  Two options expose them,
# each defaulting to upstream behaviour:
#   mip_child_selection      -1 keeps HiGHS's choice; 0-8 picks
#                            HighsSearch::ChildSelectionRule in its declared
#                            order (up, down, root solution, objective,
#                            random, best cost, worst cost, disjunction,
#                            hybrid inference/cost), at the top level only:
#                            sub-MIPs and heuristic dives keep theirs.
#   mip_best_bound_interval  the 10; 0 never takes the best-bound node, so
#                            the search plunges and then takes the
#                            best-estimate node: depth-first-like.  At the
#                            top level only: sub-MIPs copy their parent's
#                            options, and keep HiGHS's 10.
# With several search workers (threads > 1; the race runs one), worker 0
# still takes the best-bound node every round, as upstream.
set(_key "mip-concurrent #53")
file(READ "${HOPTIONS_H}" HOPTIONS_CONTENT)
string(FIND "${HOPTIONS_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    mc_replace_once(HOPTIONS_CONTENT
      "  HighsInt mip_max_leaves;\n"
      "  HighsInt mip_max_leaves;\n  HighsInt mip_child_selection;  // ${_key}\n  HighsInt mip_best_bound_interval;  // ${_key}\n"
      "the selection options' members (#53)")
    mc_replace_once(HOPTIONS_CONTENT
      "        mip_max_leaves(0),\n"
      "        mip_max_leaves(0),\n        mip_child_selection(-1),\n        mip_best_bound_interval(10),\n"
      "the selection options' initialisers (#53)")
    set(_anchor "        &mip_max_leaves, 0, kHighsIInf, kHighsIInf);\n    records.push_back(record_int);\n")
    mc_replace_once(HOPTIONS_CONTENT "${_anchor}"
      "${_anchor}\n    // ${_key}\n    record_int = new OptionRecordInt(\n        \"mip_child_selection\",\n        \"Child selection of the top-level search: -1 HiGHS's choice; 0 up, \"\n        \"1 down, 2 root solution, 3 objective, 4 random, 5 best cost, \"\n        \"6 worst cost, 7 disjunction, 8 hybrid inference/cost\",\n        advanced, &mip_child_selection, -1, -1, 8);\n    records.push_back(record_int);\n\n    // ${_key}\n    record_int = new OptionRecordInt(\n        \"mip_best_bound_interval\",\n        \"Leaves between best-bound node selections, best estimate otherwise; \"\n        \"0 never selects by best bound\",\n        advanced, &mip_best_bound_interval, 0, 10, kHighsIInf);\n    records.push_back(record_int);\n"
      "the selection options' records (#53)")
    mc_expect("${HOPTIONS_CONTENT}" "mip_child_selection" 4 "HighsOptions.h"
        "the child selection option (#53)")
    mc_expect("${HOPTIONS_CONTENT}" "mip_best_bound_interval" 4 "HighsOptions.h"
        "the best-bound interval option (#53)")
    file(WRITE "${HOPTIONS_H}" "${HOPTIONS_CONTENT}")
    message(STATUS "Applied the selection options (#53) to HighsOptions.h")
else()
    message(STATUS "Selection options (#53) already in HighsOptions.h, skipping")
endif()

# The cast relies on the enum's order, which the anchor pins.
file(READ "${MIP_DIR}/HighsSearch.h" SEARCH_H_CONTENT)
mc_count(_enum_hits "${SEARCH_H_CONTENT}" "  enum class ChildSelectionRule {\n    kUp,\n    kDown,\n    kRootSol,\n    kObj,\n    kRandom,\n    kBestCost,\n    kWorstCost,\n    kDisjunction,\n    kHybridInferenceCost,\n  };\n")
if(NOT _enum_hits EQUAL 1)
    message(FATAL_ERROR
        "HighsSearch.h: ChildSelectionRule no longer lists its nine rules in "
        "the order mip_child_selection numbers them (#53). Update that block "
        "in cmake/highs_patch/apply_patch.cmake. ${CLEAN_REBUILD}")
endif()

file(READ "${MIP_DIR}/HighsSearch.cpp" SEARCH_CONTENT)
string(FIND "${SEARCH_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    mc_replace_once(SEARCH_CONTENT
      "  childselrule = mipsolver.submip ? ChildSelectionRule::kHybridInferenceCost\n                                  : ChildSelectionRule::kRootSol;\n"
      "  childselrule = mipsolver.submip ? ChildSelectionRule::kHybridInferenceCost\n                                  : ChildSelectionRule::kRootSol;\n  // ${_key}: the top-level search's child selection, by option.\n  if (!mipsolver.submip && mipsolver.options_mip_->mip_child_selection >= 0)\n    childselrule = static_cast<ChildSelectionRule>(\n        mipsolver.options_mip_->mip_child_selection);\n"
      "the child selection option's read (#53)")
    mc_expect("${SEARCH_CONTENT}" "${_key}" 1 "HighsSearch.cpp"
        "the child selection option (#53)")
    file(WRITE "${MIP_DIR}/HighsSearch.cpp" "${SEARCH_CONTENT}")
    message(STATUS "Applied the child selection option (#53) to HighsSearch.cpp")
else()
    message(STATUS "Child selection option (#53) already in HighsSearch.cpp, skipping")
endif()

file(READ "${MIP_DIR}/HighsMipSolver.cpp" MIP_SOLVER_CPP_CONTENT)
string(FIND "${MIP_SOLVER_CPP_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    mc_replace_once(MIP_SOLVER_CPP_CONTENT
      "      if ((indices.size() == 1 && numQueueLeaves - lastLbLeave >= 10) ||\n"
      "      // ${_key}: the top-level best-bound interval, by option; 0 never.\n      const HighsInt bestBoundInterval =\n          submip ? 10 : options_mip_->mip_best_bound_interval;\n      if ((indices.size() == 1 && bestBoundInterval > 0 &&\n           numQueueLeaves - lastLbLeave >= bestBoundInterval) ||\n"
      "the best-bound interval's read (#53)")
    mc_expect("${MIP_SOLVER_CPP_CONTENT}" "${_key}" 1 "HighsMipSolver.cpp"
        "the best-bound interval option (#53)")
    file(WRITE "${MIP_DIR}/HighsMipSolver.cpp" "${MIP_SOLVER_CPP_CONTENT}")
    message(STATUS "Applied the best-bound interval option (#53) to HighsMipSolver.cpp")
else()
    message(STATUS "Best-bound interval option (#53) already in HighsMipSolver.cpp, skipping")
endif()

# ── HiGHS's adoption of an imported limit, timed apart (#87) ──
# An import that becomes the incumbent, and a cutoff that lowers the upper
# limit, are followed by what HiGHS does after any improved limit, its own
# incumbents' included: propagation, root reduced-cost fixing, the
# objective's cliques (extractObjCliques) and pruning the node queue.  That
# is the engine's work, not the exchange's, and it can dominate: on
# comp07-2idx each extractObjCliques takes 0.2-0.5 s, as long for an
# incumbent HiGHS found itself as for an imported one, against 1-7 ms for
# the import's pull, postsolve and check.  `adopt_time` counts those seconds
# after an import or a cutoff; `import_time`, `import_repair_time` and
# `cutoff_time` leave them out, so the three time the exchange alone.
#
# Where: addIncumbent's improved-limit block, timed from its first step to
# its every return while an external solution is being imported, and the
# same steps in applyExternalCutoff.
set(_key "mip-concurrent #87")
file(READ "${CALLBACK_H}" CALLBACK_H_CONTENT)
string(FIND "${CALLBACK_H_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    mc_replace_once(CALLBACK_H_CONTENT "  double cutoff_time = 0.0;\n"
        "  double cutoff_time = 0.0;\n  // ${_key}: the seconds HiGHS spent adopting the upper limit an import\n  // or a cutoff improved (propagation, root reduced-cost fixing, the\n  // objective's cliques, pruning the node queue), as it does after its own\n  // incumbents; in none of the times above.\n  double adopt_time = 0.0;\n"
        "HighsExternalExchange::adopt_time")
    mc_expect("${CALLBACK_H_CONTENT}" "${_key}" 1 "HighsCallback.h"
        "the external exchange hook's adoption time (#87)")
    file(WRITE "${CALLBACK_H}" "${CALLBACK_H_CONTENT}")
    message(STATUS "Applied the adoption time (#87) to HighsCallback.h")
else()
    message(STATUS "Adoption time (#87) already in HighsCallback.h, skipping")
endif()

file(READ "${MIP_DIR}/HighsMipSolverData.cpp" MIP_DATA_CONTENT)
string(FIND "${MIP_DATA_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    mc_replace_once(MIP_DATA_CONTENT "#include \"util/HighsIntegers.h\"\n"
        "#include \"util/HighsIntegers.h\"\n\nnamespace {\n// ${_key}: adds the seconds from its construction to its destruction\n// to `*seconds`; nothing with nullptr.\nclass ExternalAdoptTimer {\n public:\n  explicit ExternalAdoptTimer(double* seconds)\n      : seconds_(seconds), start_(std::chrono::steady_clock::now()) {}\n  ~ExternalAdoptTimer() {\n    if (seconds_ != nullptr)\n      *seconds_ += std::chrono::duration<double>(\n                       std::chrono::steady_clock::now() - start_)\n                       .count();\n  }\n  ExternalAdoptTimer(const ExternalAdoptTimer&) = delete;\n  ExternalAdoptTimer& operator=(const ExternalAdoptTimer&) = delete;\n\n private:\n  double* seconds_;\n  std::chrono::steady_clock::time_point start_;\n};\n}  // namespace\n"
        "the adoption timer (#87)")
    mc_replace_once(MIP_DATA_CONTENT "      debugSolution.newIncumbentFound();\n"
        "      debugSolution.newIncumbentFound();\n      // ${_key}: an import's adoption, to every return below.\n      const ExternalAdoptTimer adopt_timer(\n          external_import ? &mipsolver.callback_->external_exchange.adopt_time\n                          : nullptr);\n"
        "the import's adoption timer (#87)")
    mc_replace_once(MIP_DATA_CONTENT
        "  getDomain().propagate();\n  if (!getDomain().infeasible()) redcostfixing.propagateRootRedcost(mipsolver);\n"
        "  // ${_key}: the cutoff's adoption, to every return below.\n  const ExternalAdoptTimer adopt_timer(\n      &mipsolver.callback_->external_exchange.adopt_time);\n  getDomain().propagate();\n  if (!getDomain().infeasible()) redcostfixing.propagateRootRedcost(mipsolver);\n"
        "the cutoff's adoption timer (#87)")
    mc_replace_once(MIP_DATA_CONTENT
        "  const Clock::time_point start = Clock::now();\n  double objective = 0.0;\n"
        "  const Clock::time_point start = Clock::now();\n  const double adopt_start = exchange.adopt_time;  // ${_key}\n  double objective = 0.0;\n"
        "the poll's adoption start (#87)")
    mc_replace_once(MIP_DATA_CONTENT
        "  exchange.import_time +=\n      std::chrono::duration<double>(imported - start).count();\n"
        "  const double adopt_imported = exchange.adopt_time;\n  exchange.import_time +=\n      std::chrono::duration<double>(imported - start).count() -\n      (adopt_imported - adopt_start);\n"
        "the import time less its adoption (#87)")
    mc_replace_once(MIP_DATA_CONTENT
        "    exchange.cutoff_time +=\n        std::chrono::duration<double>(Clock::now() - imported).count();\n"
        "    exchange.cutoff_time +=\n        std::chrono::duration<double>(Clock::now() - imported).count() -\n        (exchange.adopt_time - adopt_imported);\n"
        "the cutoff time less its adoption (#87)")
    mc_replace_once(MIP_DATA_CONTENT
        "  const auto start = std::chrono::steady_clock::now();\n  external_import = true;\n"
        "  const auto start = std::chrono::steady_clock::now();\n  const double adopt_before =  // ${_key}\n      mipsolver.callback_->external_exchange.adopt_time;\n  external_import = true;\n"
        "the repair's adoption start (#87)")
    mc_replace_once(MIP_DATA_CONTENT
        "    exchange.import_repair_time += std::chrono::duration<double>(\n        std::chrono::steady_clock::now() - start).count();\n"
        "    exchange.import_repair_time +=\n        std::chrono::duration<double>(std::chrono::steady_clock::now() -\n                                      start).count() -\n        (exchange.adopt_time - adopt_before);\n"
        "the repair time less its adoption (#87)")
    mc_expect("${MIP_DATA_CONTENT}" "${_key}" 5 "HighsMipSolverData.cpp"
        "the adoption timers (#87)")
    mc_expect("${MIP_DATA_CONTENT}" "(adopt_imported - adopt_start)" 1 "HighsMipSolverData.cpp"
        "the import time less its adoption (#87)")
    mc_expect("${MIP_DATA_CONTENT}" "(exchange.adopt_time - adopt_imported)" 1 "HighsMipSolverData.cpp"
        "the cutoff time less its adoption (#87)")
    mc_expect("${MIP_DATA_CONTENT}" "(exchange.adopt_time - adopt_before)" 1 "HighsMipSolverData.cpp"
        "the repair time less its adoption (#87)")
    file(WRITE "${MIP_DIR}/HighsMipSolverData.cpp" "${MIP_DATA_CONTENT}")
    message(STATUS "Applied the adoption timers (#87) to HighsMipSolverData.cpp")
else()
    message(STATUS "Adoption timers (#87) already in HighsMipSolverData.cpp, skipping")
endif()

# ── An outside stop for the LP solvers, and an outside root basis (#95) ──
# Two mechanisms for racing the root LP methods (mip-concurrent #93), after
# cuOpt's concurrent root solve: each seat's own dual simplex races IPM and
# PDLP solves of the original model's LP relaxation, run once beside the
# seats, and the first optimal basis goes to every seat still solving.
#
# The stop poll: a function a Highs instance's simplex (HEkk::bailout), IPX
# (Control::InterruptCheck, its crossover included) and cuPDLP-C (at its
# termination checks) call, ending with HighsModelStatus::kInterrupt once
# it returns true (Highs::setStopPoll).  cuPDLP-C also polls the instance's
# simplex terminator (#17).  HiPDLP (solver = hipdlp) polls neither.
#
# The root basis hook (HighsRootBasisHook, set with Highs::setRootBasisHook):
# an outside basis in the original model's space for the top-level MIP
# solver's first root LP.  If it is ready before that LP, it is set before
# the solve; otherwise the LP's simplex polls `ready` and stops once it is
# true, and the LP is solved again from the basis.  The basis is mapped into
# the presolved model as basisTransfer maps a sub-MIP's root basis, through
# the postsolve stack's original column and row indices, a column whose
# composed transform (#34, #43) has a negative scale taking its other bound,
# and set as an alien basis, which setBasis completes and repairs.  Once per
# setRootBasisHook (a later run of the instance does not arm it again), never
# in a sub-MIP, after a restart, under the parallel lock, or with a basis
# already set; an IPM root LP is not stopped, nor one whose `ready` was true
# before it (its basis, if any, is set then).
#
# Where: HighsLpRelaxation::run, around its simplex call.
set(_key "mip-concurrent #95")
file(READ "${CALLBACK_H}" CALLBACK_H_CONTENT)
string(FIND "${CALLBACK_H_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    set(_struct [=[
// mip-concurrent #95: an outside basis for the top-level MIP solver's first
// root LP, in the original model's columns and rows.  `ready` says whether
// `take` has one: false until it has, then true for good; any thread may
// make it true, and the solver thread polls it before that LP and, while the
// LP's simplex runs, at each bailout check, stopping the simplex once it is
// true.  `take` fills the original model's column and row statuses and
// returns false for none; it is called on the solver thread after `ready`
// returned true, so `ready` must load with acquire what the thread that
// wrote the basis stored with release.  Empty functions turn the hook off.
// It arms once per setRootBasisHook: a later run of the same instance (or a
// restart) does not poll it until it is set again.  The rest is the solver
// thread's, read by the owner once the run has returned: `armed` the root
// LPs that polled the hook (at most one), `taken`
// the bases set, `stops` the simplex solves stopped for one, and
// `lp_iterations` and `lp_objective` the armed root LP's simplex iterations
// (both solves, if stopped) and objective in the presolved model's space
// (NaN unless it ended optimal).
struct HighsRootBasisHook {
  std::function<bool()> ready;
  std::function<bool(std::vector<HighsBasisStatus>& col_status,
                     std::vector<HighsBasisStatus>& row_status)>
      take;
  int64_t armed = 0;
  int64_t taken = 0;
  int64_t stops = 0;
  int64_t lp_iterations = 0;
  double lp_objective = 0.0;
};

struct HighsCallback {
]=])
    mc_replace_once(CALLBACK_H_CONTENT "struct HighsCallback {\n" "${_struct}"
        "HighsRootBasisHook")
    mc_replace_once(CALLBACK_H_CONTENT "  HighsRootLpHook root_lp;\n"
        "  HighsRootLpHook root_lp;\n  // ${_key}: see HighsRootBasisHook, and the stop poll the simplex, IPX\n  // and cuPDLP-C of this instance call (Highs::setStopPoll).\n  HighsRootBasisHook root_basis;\n  const std::function<bool()>* stop_poll = nullptr;\n"
        "HighsCallback::root_basis")
    mc_expect("${CALLBACK_H_CONTENT}" "${_key}" 2 "HighsCallback.h"
        "the root basis hook and the stop poll (#95)")
    file(WRITE "${CALLBACK_H}" "${CALLBACK_H_CONTENT}")
    message(STATUS "Applied the root basis hook (#95) to HighsCallback.h")
else()
    message(STATUS "Root basis hook (#95) already in HighsCallback.h, skipping")
endif()

file(READ "${HIGHS_H}" HIGHS_H_CONTENT)
string(FIND "${HIGHS_H_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    set(_anchor "  const HighsRootLpHook& getRootLpHook() const { return callback_.root_lp; }\n")
    set(_methods [=[

  /**
   * @brief mip-concurrent #95: set the root basis hook the MIP solver polls
   * (see HighsRootBasisHook), and read it back once the run has returned
   */
  void setRootBasisHook(HighsRootBasisHook hook) {
    callback_.root_basis = std::move(hook);
  }
  const HighsRootBasisHook& getRootBasisHook() const {
    return callback_.root_basis;
  }

  /**
   * @brief mip-concurrent #95: a function this instance's simplex, IPX
   * (crossover included) and cuPDLP-C call at their interrupt checks, ending
   * with HighsModelStatus::kInterrupt once it returns true, or nullptr for
   * none.  The caller keeps `*poll` alive across run(); it is called on the
   * solving thread.
   */
  void setStopPoll(const std::function<bool()>* poll) {
    callback_.stop_poll = poll;
  }
]=])
    mc_replace_once(HIGHS_H_CONTENT "${_anchor}" "${_anchor}${_methods}" "Highs::setRootBasisHook")
    mc_expect("${HIGHS_H_CONTENT}" "${_key}" 2 "Highs.h" "the root basis hook's and stop poll's setters (#95)")
    file(WRITE "${HIGHS_H}" "${HIGHS_H_CONTENT}")
    message(STATUS "Applied the root basis hook's setters (#95) to Highs.h")
else()
    message(STATUS "Root basis hook's setters (#95) already in Highs.h, skipping")
endif()

file(READ "${SIMPLEX_DIR}/HEkk.cpp" EKK_CONTENT)
string(FIND "${EKK_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    set(_anchor "  } else if (callback_->user_callback &&\n             callback_->active[kCallbackSimplexInterrupt]) {\n")
    mc_replace_once(EKK_CONTENT "${_anchor}"
        "  } else if (callback_->stop_poll && (*callback_->stop_poll)()) {\n    // ${_key}: the instance's stop poll.\n    solve_bailout_ = true;\n    model_status_ = HighsModelStatus::kInterrupt;\n${_anchor}"
        "the HEkk::bailout stop poll (#95)")
    mc_expect("${EKK_CONTENT}" "${_key}" 1 "HEkk.cpp" "the HEkk::bailout stop poll (#95)")
    file(WRITE "${SIMPLEX_DIR}/HEkk.cpp" "${EKK_CONTENT}")
    message(STATUS "Applied the stop poll (#95) to HEkk.cpp")
else()
    message(STATUS "Stop poll (#95) already in HEkk.cpp, skipping")
endif()

set(IPX_CONTROL "${SOURCE_DIR}/highs/ipm/ipx/control.cc")
file(READ "${IPX_CONTROL}" IPX_CONTROL_CONTENT)
string(FIND "${IPX_CONTROL_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    set(_anchor "      if (callback_->user_callback && callback_->active[kCallbackIpmInterrupt]) {\n")
    mc_replace_once(IPX_CONTROL_CONTENT "${_anchor}"
        "      // ${_key}: the instance's stop poll.\n      if (callback_->stop_poll && (*callback_->stop_poll)())\n        return IPX_ERROR_user_interrupt;\n${_anchor}"
        "the IPX stop poll (#95)")
    mc_expect("${IPX_CONTROL_CONTENT}" "${_key}" 1 "control.cc" "the IPX stop poll (#95)")
    file(WRITE "${IPX_CONTROL}" "${IPX_CONTROL_CONTENT}")
    message(STATUS "Applied the stop poll (#95) to ipx/control.cc")
else()
    message(STATUS "Stop poll (#95) already in ipx/control.cc, skipping")
endif()

set(CUPDLP_DIR "${SOURCE_DIR}/highs/pdlp/cupdlp")
file(READ "${CUPDLP_DIR}/cupdlp_defs.h" CUPDLP_DEFS_CONTENT)
string(FIND "${CUPDLP_DEFS_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    set(_anchor "struct CUPDLP_WORK {\n  CUPDLPproblem *problem;\n")
    mc_replace_once(CUPDLP_DEFS_CONTENT "${_anchor}"
        "${_anchor}  // ${_key}: an outside stop, polled at the termination checks\n  // when not NULL; mc_stopped records that it ended the solve.\n  int (*mc_stop)(void *data);\n  void *mc_stop_data;\n  int mc_stopped;\n"
        "CUPDLP_WORK::mc_stop (#95)")
    mc_expect("${CUPDLP_DEFS_CONTENT}" "${_key}" 1 "cupdlp_defs.h" "the cuPDLP-C stop (#95)")
    file(WRITE "${CUPDLP_DIR}/cupdlp_defs.h" "${CUPDLP_DEFS_CONTENT}")
    message(STATUS "Applied the stop (#95) to cupdlp_defs.h")
else()
    message(STATUS "Stop (#95) already in cupdlp_defs.h, skipping")
endif()

file(READ "${CUPDLP_DIR}/cupdlp_solver.c" CUPDLP_SOLVER_CONTENT)
string(FIND "${CUPDLP_SOLVER_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    set(_anchor "      if (timers->dSolvingTime > settings->dTimeLim) {\n        // cupdlp_printf(\"Time limit reached.\\n\");\n        resobj->termCode = TIMELIMIT_OR_ITERLIMIT;\n        break;\n      }\n")
    mc_replace_once(CUPDLP_SOLVER_CONTENT "${_anchor}"
        "      // ${_key}: the outside stop, as a limit.\n      if (pdhg->mc_stop && pdhg->mc_stop(pdhg->mc_stop_data)) {\n        pdhg->mc_stopped = 1;\n        resobj->termCode = TIMELIMIT_OR_ITERLIMIT;\n        break;\n      }\n\n${_anchor}"
        "the cuPDLP-C stop check (#95)")
    mc_expect("${CUPDLP_SOLVER_CONTENT}" "${_key}" 1 "cupdlp_solver.c" "the cuPDLP-C stop check (#95)")
    file(WRITE "${CUPDLP_DIR}/cupdlp_solver.c" "${CUPDLP_SOLVER_CONTENT}")
    message(STATUS "Applied the stop check (#95) to cupdlp_solver.c")
else()
    message(STATUS "Stop check (#95) already in cupdlp_solver.c, skipping")
endif()

set(CUPDLP_WRAPPER "${SOURCE_DIR}/highs/pdlp/CupdlpWrapper.cpp")
file(READ "${CUPDLP_WRAPPER}" CUPDLP_WRAPPER_CONTENT)
string(FIND "${CUPDLP_WRAPPER_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    set(_anchor "HighsStatus solveLpCupdlp(HighsLpSolverObject& solver_object) {\n")
    set(_fn [=[
// mip-concurrent #95: cuPDLP-C's outside stop, the instance's simplex
// terminator (#17) or its stop poll.
static int mcCupdlpStop(void* data) {
  const HighsCallback* callback = static_cast<const HighsCallback*>(data);
  return (callback->simplex_terminator &&
          callback->simplex_terminator->terminated()) ||
         (callback->stop_poll && (*callback->stop_poll)());
}

]=])
    mc_replace_once(CUPDLP_WRAPPER_CONTENT "${_anchor}" "${_fn}${_anchor}" "mcCupdlpStop (#95)")
    mc_replace_once(CUPDLP_WRAPPER_CONTENT "#include \"pdlp/CupdlpWrapper.h\"\n"
        "#include \"pdlp/CupdlpWrapper.h\"\n\n#include \"mip/HighsMipSolver.h\"  // ${_key}: HighsTerminator\n"
        "the CupdlpWrapper.cpp include (#95)")
    # Before PDHG_Alloc, which mip-heuristics' patch rewrites (its #430) and
    # which leaves these fields alone.
    set(_anchor "  w->problem = prob;\n  w->scaling = scaling;\n")
    mc_replace_once(CUPDLP_WRAPPER_CONTENT "${_anchor}"
        "${_anchor}  // ${_key}: the outside stop.\n  w->mc_stop = mcCupdlpStop;\n  w->mc_stop_data = &callback;\n  w->mc_stopped = 0;\n"
        "the cuPDLP-C stop's setup (#95)")
    mc_replace_once(CUPDLP_WRAPPER_CONTENT "  highs_info.pdlp_iteration_count = pdlp_num_iter;\n"
        "  highs_info.pdlp_iteration_count = pdlp_num_iter;\n  const bool mc_stopped = w->mc_stopped != 0;  // ${_key}\n"
        "the cuPDLP-C stop's record (#95)")
    mc_replace_once(CUPDLP_WRAPPER_CONTENT "    } else if (pdlp_model_status == TIMELIMIT_OR_ITERLIMIT) {\n"
        "    } else if (mc_stopped) {  // ${_key}: the outside stop\n      model_status = HighsModelStatus::kInterrupt;\n    } else if (pdlp_model_status == TIMELIMIT_OR_ITERLIMIT) {\n"
        "the cuPDLP-C stop's status (#95)")
    mc_expect("${CUPDLP_WRAPPER_CONTENT}" "${_key}" 5 "CupdlpWrapper.cpp" "the cuPDLP-C stop (#95)")
    file(WRITE "${CUPDLP_WRAPPER}" "${CUPDLP_WRAPPER_CONTENT}")
    message(STATUS "Applied the stop (#95) to CupdlpWrapper.cpp")
else()
    message(STATUS "Stop (#95) already in CupdlpWrapper.cpp, skipping")
endif()

file(READ "${MIP_DATA_H}" MIP_DATA_H_CONTENT)
string(FIND "${MIP_DATA_H_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    set(_anchor "  void runRootLpHook();\n")
    mc_replace_once(MIP_DATA_H_CONTENT "${_anchor}"
        "${_anchor}  // ${_key}: the root basis hook for `lp`'s solve now, or nullptr, and\n  // its basis mapped into the presolved model and set on `lpsolver`.\n  HighsRootBasisHook* armRootBasisHook(const HighsLpRelaxation& lp);\n  bool setRootBasis(Highs& lpsolver);\n"
        "HighsMipSolverData::armRootBasisHook")
    mc_expect("${MIP_DATA_H_CONTENT}" "${_key}" 1 "HighsMipSolverData.h"
        "the root basis hook's declarations (#95)")
    file(WRITE "${MIP_DATA_H}" "${MIP_DATA_H_CONTENT}")
    message(STATUS "Applied the root basis hook's declarations (#95) to HighsMipSolverData.h")
else()
    message(STATUS "Root basis hook's declarations (#95) already in HighsMipSolverData.h, skipping")
endif()

file(READ "${MIP_DIR}/HighsMipSolverData.cpp" MIP_DATA_CONTENT)
string(FIND "${MIP_DATA_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    set(_anchor "HighsInt HighsMipSolverData::terminatorConcurrency() const {\n")
    set(_defs [=[
// mip-concurrent #95: the top-level MIP's first root LP, model rows only, no
// basis yet, the hook on and not yet armed this run.
HighsRootBasisHook* HighsMipSolverData::armRootBasisHook(
    const HighsLpRelaxation& lp) {
  HighsRootBasisHook& hook = mipsolver.callback_->root_basis;
  if (!hook.ready || !hook.take || hook.armed > 0 || mipsolver.submip ||
      numRestarts > 0 || parallelLockActive() || &lp != &getLp() ||
      lp.getLpSolver().getBasis().valid ||
      lp.getLpSolver().getNumRow() != mipsolver.numRow() ||
      lp.getLpSolver().getNumCol() != mipsolver.numCol())
    return nullptr;
  ++hook.armed;
  hook.lp_iterations = 0;
  hook.lp_objective = std::numeric_limits<double>::quiet_NaN();
  return &hook;
}

// mip-concurrent #95: the hook's basis, mapped as basisTransfer maps a
// sub-MIP's root basis, a column of negative composed scale taking its other
// bound, and set as an alien basis.  False, and no basis, if the hook has
// none, its sizes are not the original model's, or setBasis rejects it.
bool HighsMipSolverData::setRootBasis(Highs& lpsolver) {
  HighsRootBasisHook& hook = mipsolver.callback_->root_basis;
  std::vector<HighsBasisStatus> col_status;
  std::vector<HighsBasisStatus> row_status;
  if (!hook.take(col_status, row_status) ||
      static_cast<HighsInt>(col_status.size()) != mipsolver.orig_model_->num_col_ ||
      static_cast<HighsInt>(row_status.size()) != mipsolver.orig_model_->num_row_)
    return false;
  const HighsInt numRow = mipsolver.numRow();
  const HighsInt numCol = mipsolver.numCol();
  HighsBasis basis;
  basis.col_status.resize(numCol);
  basis.row_status.resize(numRow);
  for (HighsInt i = 0; i < numRow; ++i)
    basis.row_status[i] = row_status[postSolveStack.getOrigRowIndex(i)];
  for (HighsInt i = 0; i < numCol; ++i) {
    const HighsInt orig = postSolveStack.getOrigColIndex(i);
    HighsBasisStatus status = col_status[orig];
    if (postSolveStack.getOrigColScale(orig) < 0) {
      if (status == HighsBasisStatus::kLower)
        status = HighsBasisStatus::kUpper;
      else if (status == HighsBasisStatus::kUpper)
        status = HighsBasisStatus::kLower;
    }
    basis.col_status[i] = status;
  }
  basis.valid = true;
  basis.alien = true;
  basis.useful = true;
  if (lpsolver.setBasis(basis, "mip-concurrent #95") != HighsStatus::kOk)
    return false;
  ++hook.taken;
  return true;
}

]=])
    mc_replace_once(MIP_DATA_CONTENT "${_anchor}" "${_defs}${_anchor}"
        "HighsMipSolverData::armRootBasisHook's definition")
    mc_expect("${MIP_DATA_CONTENT}" "${_key}" 3 "HighsMipSolverData.cpp"
        "the root basis hook's definitions (#95)")
    file(WRITE "${MIP_DIR}/HighsMipSolverData.cpp" "${MIP_DATA_CONTENT}")
    message(STATUS "Applied the root basis hook (#95) to HighsMipSolverData.cpp")
else()
    message(STATUS "Root basis hook (#95) already in HighsMipSolverData.cpp, skipping")
endif()

file(READ "${MIP_DIR}/HighsLpRelaxation.cpp" LP_RELAXATION_CONTENT)
string(FIND "${LP_RELAXATION_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    set(_anchor "  const bool valid_basis = lpsolver.getBasis().valid;\n")
    mc_replace_once(LP_RELAXATION_CONTENT "${_anchor}"
        "  // ${_key}: the root basis hook, for the top-level MIP's first root LP:\n  // its basis is set now if ready, else the simplex polls for it below.\n  HighsRootBasisHook* mc_root_basis =\n      mipsolver.mipdata_->armRootBasisHook(*this);\n  bool mc_root_basis_polled = mc_root_basis != nullptr;\n  if (mc_root_basis != nullptr && mc_root_basis->ready()) {\n    (void)mipsolver.mipdata_->setRootBasis(lpsolver);\n    mc_root_basis_polled = false;\n  }\n  HighsInt mc_stopped_iters = 0;\n${_anchor}"
        "the root basis hook's arming (#95)")
    set(_anchor "  // Now allowing the use of IPM at the root node\n  lpsolver.setOptionValue(\"solver\", use_solver);\n")
    mc_replace_once(LP_RELAXATION_CONTENT "${_anchor}"
        "${_anchor}  // ${_key}: a simplex solve from no basis stops for the hook's.\n  if (mc_root_basis_polled && !valid_basis && !useIpm(use_solver))\n    lpsolver.setStopPoll(&mc_root_basis->ready);\n"
        "the root basis hook's poll (#95)")
    # v1.16.1's solver selection logs between the simplex solve and the revert.
    set(_anchor "    callstatus = lpsolver.optimizeLp();\n  }\n  if (use_choose)\n")
    set(_resolve [=[
    callstatus = lpsolver.optimizeLp();
    // mip-concurrent #95: stopped for the hook's basis, not by the MIP's
    // terminator: solve again from it.
    if (mc_root_basis_polled) {
      lpsolver.setStopPoll(nullptr);
      if (callstatus != HighsStatus::kError &&
          lpsolver.getModelStatus() == HighsModelStatus::kInterrupt &&
          !mipsolver.terminator_.terminated()) {
        ++mc_root_basis->stops;
        mc_stopped_iters = std::max(HighsInt{0}, info.simplex_iteration_count);
        (void)mipsolver.mipdata_->setRootBasis(lpsolver);
        callstatus = lpsolver.optimizeLp();
      }
    }
  }
  if (use_choose)
]=])
    mc_replace_once(LP_RELAXATION_CONTENT "${_anchor}" "${_resolve}"
        "the root basis hook's re-solve (#95)")
    set(_anchor "                   std::max(HighsInt{0}, info.crossover_iteration_count);\n    numlpiters += itercount;\n  }\n")
    mc_replace_once(LP_RELAXATION_CONTENT "${_anchor}"
        "${_anchor}  if (mc_root_basis != nullptr) {  // ${_key}: the stopped solve's share\n    numlpiters += mc_stopped_iters;\n    mc_root_basis->lp_iterations = mc_stopped_iters + std::max(HighsInt{0}, itercount);\n    if (lpsolver.getModelStatus() == HighsModelStatus::kOptimal)\n      mc_root_basis->lp_objective = info.objective_function_value;\n  }\n"
        "the root basis hook's record (#95)")
    mc_expect("${LP_RELAXATION_CONTENT}" "${_key}" 4 "HighsLpRelaxation.cpp"
        "the root basis hook in HighsLpRelaxation::run (#95)")
    file(WRITE "${MIP_DIR}/HighsLpRelaxation.cpp" "${LP_RELAXATION_CONTENT}")
    message(STATUS "Applied the root basis hook (#95) to HighsLpRelaxation.cpp")
else()
    message(STATUS "Root basis hook (#95) already in HighsLpRelaxation.cpp, skipping")
endif()

# ── HighsMipSolverData.cpp: dive tasks only read the stop (#118) ──
# `terminatorTerminated()` records the terminator's status (#17) in the
# solver's plain `termination_status_`.  Under v1.16's parallel tree search a
# seat with more than one thread runs its dives as tasks of one task group,
# whose `checkLocalLimits` all call it at once: a data race on that field
# (ThreadSanitizer).  While the parallel lock is held each task only reads the
# atomic record; the main thread records the stop at its next `checkLimits`
# once the group is joined, as it does for every other limit the tasks see.
file(READ "${MIP_DIR}/HighsMipSolverData.cpp" MIP_DATA_TERM_CONTENT)
set(_key "mip-concurrent #118")
string(FIND "${MIP_DATA_TERM_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    set(_anchor "bool HighsMipSolverData::terminatorTerminated() const {\n  if (this->terminatorActive())\n")
    mc_replace_once(MIP_DATA_TERM_CONTENT "${_anchor}"
        "bool HighsMipSolverData::terminatorTerminated() const {\n  // ${_key}: a dive task reads the stop; the main thread records it.\n  if (this->terminatorActive() && parallelLockActive())\n    return mipsolver.terminator_.terminated() ||\n           mipsolver.termination_status_ != HighsModelStatus::kNotset;\n  if (this->terminatorActive())\n"
        "the dive tasks' read-only stop (#118)")
    mc_expect("${MIP_DATA_TERM_CONTENT}" "${_key}" 1 "HighsMipSolverData.cpp"
        "the dive tasks' read-only stop (#118)")
    file(WRITE "${MIP_DIR}/HighsMipSolverData.cpp" "${MIP_DATA_TERM_CONTENT}")
    message(STATUS "Applied the dive tasks' read-only stop (#118) to HighsMipSolverData.cpp")
else()
    message(STATUS "Dive tasks' read-only stop (#118) already in HighsMipSolverData.cpp, skipping")
endif()

# ── The root's unpolled stretches on a large LP (#129) ──
# neos-4532248-waihi overran the race's stop by minutes in three places.  The
# first two now end on the stop and on the time limit; the third ends on the
# stop alone, so a solve with only a time limit (an LNS sub-solve) can still
# overrun it there.
#
# HighsMipSolverData.cpp: the analytic centre is an LP solved by a Highs
# instance of its own, given no time limit and no stop.  It gets what the MIP
# has left and the MIP's terminator as its stop poll; the task may run on
# another thread, so the poll only reads the record.  A solve either ended has
# no centre: nothing is fixed from its last point.
set(_key "mip-concurrent #129")
file(READ "${MIP_DIR}/HighsMipSolverData.cpp" MIP_DATA_AC_CONTENT)
string(FIND "${MIP_DATA_AC_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    set(_anchor "    Highs ipm;\n    ipm.setProfiling(mipsolver.profiling_);\n")
    mc_replace_once(MIP_DATA_AC_CONTENT "${_anchor}"
        "    // ${_key}: the MIP's stop and time limit end it too.\n    const std::function<bool()> mc_stopped = [this]() {\n      return mipsolver.terminator_.terminated();\n    };\n${_anchor}    ipm.setStopPoll(&mc_stopped);\n    ipm.setOptionValue(\"time_limit\",\n                       std::max(mipsolver.options_mip_->time_limit -\n                                    mipsolver.timer_.read(),\n                                0.0));\n"
        "the analytic centre's stop (#129)")
    set(_anchor "    if (HighsInt(sol.size()) != mipsolver.numCol()) return;\n    analyticCenterStatus = ipm.getModelStatus();\n")
    mc_replace_once(MIP_DATA_AC_CONTENT "${_anchor}"
        "    // ${_key}: a solve the stop or the limit ended has no centre; an end\n    // in the centring steps can leave any model status.\n    if (mc_stopped() ||\n        mipsolver.timer_.read() >= mipsolver.options_mip_->time_limit) {\n      if (ipm.getModelStatus() != HighsModelStatus::kOptimal)\n        analyticCenterStatus = ipm.getModelStatus();\n      return;\n    }\n${_anchor}"
        "the analytic centre's result (#129)")
    mc_expect("${MIP_DATA_AC_CONTENT}" "${_key}" 2 "HighsMipSolverData.cpp"
        "the analytic centre's stop (#129)")
    file(WRITE "${MIP_DIR}/HighsMipSolverData.cpp" "${MIP_DATA_AC_CONTENT}")
    message(STATUS "Applied the analytic centre's stop (#129) to HighsMipSolverData.cpp")
else()
    message(STATUS "Analytic centre's stop (#129) already in HighsMipSolverData.cpp, skipping")
endif()

# kkt_solver_basis.cc: each factorization of IPX's basis KKT solver first
# drops the degenerate variables, one tableau row or column solve per
# candidate, and checked for an interrupt only once done.  It now checks per
# candidate; a drop is complete between candidates, and _Factorize returns on
# the error flag, as it does for a failed drop.
set(IPX_DIR "${SOURCE_DIR}/highs/ipm/ipx")
file(READ "${IPX_DIR}/kkt_solver_basis.cc" KKT_BASIS_CONTENT)
string(FIND "${KKT_BASIS_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    foreach(_candidate "jb" "jn")
        set(_anchor "    while (!candidates.empty()) {\n        Int ${_candidate} = candidates.back();\n")
        mc_replace_once(KKT_BASIS_CONTENT "${_anchor}"
            "    while (!candidates.empty()) {\n        // ${_key}: interruptible per candidate.\n        if ((info->errflag = control_.InterruptCheck()) != 0)\n            return;\n        Int ${_candidate} = candidates.back();\n"
            "IPX's drop loop over ${_candidate} (#129)")
    endforeach()
    mc_expect("${KKT_BASIS_CONTENT}" "${_key}" 2 "kkt_solver_basis.cc"
        "IPX's drop loops (#129)")
    file(WRITE "${IPX_DIR}/kkt_solver_basis.cc" "${KKT_BASIS_CONTENT}")
    message(STATUS "Applied IPX's drop loops' interrupt check (#129) to kkt_solver_basis.cc")
else()
    message(STATUS "IPX's drop loops' interrupt check (#129) already in kkt_solver_basis.cc, skipping")
endif()

# HighsDomain.h, HighsCliqueTable.cpp: presolve's clique merging after
# probing.  Once stopped, each of its two loops (the model's cliques, then the
# others) ends at a clique's start, where the table, its extensions and its
# deleted rows are all settled.
file(READ "${MIP_DIR}/HighsDomain.h" DOMAIN_STOP_CONTENT)
string(FIND "${DOMAIN_STOP_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    set(_anchor "  bool inSubmip() const { return mipsolver->submip; }\n")
    mc_replace_once(DOMAIN_STOP_CONTENT "${_anchor}"
        "${_anchor}\n  // ${_key}: whether the MIP's terminator has stopped it.\n  bool stopped() const { return mipsolver->terminator_.terminated(); }\n"
        "HighsDomain's stop query (#129)")
    mc_expect("${DOMAIN_STOP_CONTENT}" "${_key}" 1 "HighsDomain.h"
        "HighsDomain's stop query (#129)")
    file(WRITE "${MIP_DIR}/HighsDomain.h" "${DOMAIN_STOP_CONTENT}")
    message(STATUS "Applied the stop query (#129) to HighsDomain.h")
else()
    message(STATUS "Stop query (#129) already in HighsDomain.h, skipping")
endif()

file(READ "${MIP_DIR}/HighsCliqueTable.cpp" CLIQUE_MERGE_CONTENT)
string(FIND "${CLIQUE_MERGE_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    set(_anchor "    assert(numclqvars != 0);\n    if (numclqvars == 0) continue;\n\n    CliqueVar* clqvars = &cliqueentries[cliques[k].start];\n")
    mc_replace_once(CLIQUE_MERGE_CONTENT "${_anchor}"
        "    assert(numclqvars != 0);\n    if (numclqvars == 0) continue;\n    if (globaldomain.stopped()) break;  // ${_key}\n\n    CliqueVar* clqvars = &cliqueentries[cliques[k].start];\n"
        "the model cliques' merging (#129)")
    set(_anchor "    for (HighsInt k = 0; k != numcliqueslots; ++k) {\n      if (cliques[k].start == -1) continue;\n      if (cliques[k].origin != -1) continue;\n")
    mc_replace_once(CLIQUE_MERGE_CONTENT "${_anchor}"
        "    for (HighsInt k = 0; k != numcliqueslots; ++k) {\n      if (globaldomain.stopped()) return;  // ${_key}\n      if (cliques[k].start == -1) continue;\n      if (cliques[k].origin != -1) continue;\n"
        "the other cliques' merging (#129)")
    mc_expect("${CLIQUE_MERGE_CONTENT}" "${_key}" 2 "HighsCliqueTable.cpp"
        "the clique merging's stop (#129)")
    file(WRITE "${MIP_DIR}/HighsCliqueTable.cpp" "${CLIQUE_MERGE_CONTENT}")
    message(STATUS "Applied the clique merging's stop (#129) to HighsCliqueTable.cpp")
else()
    message(STATUS "Clique merging's stop (#129) already in HighsCliqueTable.cpp, skipping")
endif()

# ── HighsMipSolver.cpp: the workers' solutions before the bound (#130) ──
# A search worker buffers each improving solution and prunes under the last
# one.  Once its domain is empty, the main loop raised the lower bound to the
# upper bound of before the dive and left the loop, and only then added the
# buffered solutions: every callback of one but the best reported its
# objective as the dual bound too, a gap of 0 that nothing had proved.  They
# are now added first, as the loop does where no worker's domain is empty.
set(_key "mip-concurrent #130")
file(READ "${MIP_DIR}/HighsMipSolver.cpp" MIP_SOLVER_CPP_CONTENT)
string(FIND "${MIP_SOLVER_CPP_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    set(_infeasible "    if (infeasible) {\n      mipdata_->nodequeue.clear();\n      mipdata_->pruned_treeweight = 1.0;\n      mipdata_->updateLowerBound(std::min(kHighsInf, mipdata_->upper_bound));\n      break;\n    }\n")
    mc_replace_once(MIP_SOLVER_CPP_CONTENT
        "${_infeasible}\n    syncSolutions();\n"
        "    // ${_key}: ahead of the branch below, which raises the bound.\n    syncSolutions();\n\n${_infeasible}"
        "the workers' solutions before the bound (#130)")
    mc_expect("${MIP_SOLVER_CPP_CONTENT}" "    syncSolutions();\n\n${_infeasible}" 1
        "HighsMipSolver.cpp" "the workers' solutions before the bound (#130)")
    file(WRITE "${MIP_DIR}/HighsMipSolver.cpp" "${MIP_SOLVER_CPP_CONTENT}")
    message(STATUS "Applied the workers' solutions before the bound (#130) to HighsMipSolver.cpp")
else()
    message(STATUS "Workers' solutions before the bound (#130) already in HighsMipSolver.cpp, skipping")
endif()

# ── HighsPrimalHeuristics.cpp: the root's rounding heuristics poll the stop (#153) ──
# The root runs randomized rounding and, where it is on, shifting on its first
# LP's point, and again in each separation round while there is no incumbent,
# with no limit check before them: a stop that ended the root LP still ran
# both to their end on its point.  Neither polled the stop, and on a large
# dense model (square41, square47) a seat returned minutes after it:
#   - randomized rounding fixes and propagates each integral column in turn;
#     it now polls before each column;
#   - shifting makes up to one pass per integral column, each a scan of an
#     infeasible row's entries against the fractional columns plus a
#     recomputation of every row's activity; it now polls before each pass.
# Either, once stopped, returns there and tries no solution, as ziRound (#65).
set(_key "mip-concurrent #153")
file(READ "${MIP_DIR}/HighsPrimalHeuristics.cpp" ROUNDING_CONTENT)
string(FIND "${ROUNDING_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    set(_anchor "  for (HighsInt i : intcols) {\n    double intval;\n")
    mc_replace_once(ROUNDING_CONTENT "${_anchor}"
        "  for (HighsInt i : intcols) {\n    // ${_key}: each fixing and its propagation first polls the stop.\n    if (mipsolver.mipdata_->terminatorTerminated()) return;\n    double intval;\n"
        "the poll in randomizedRounding (#153)")
    set(_anchor "    t++;\n    bool fractionalIntegersReduced = false;\n")
    mc_replace_once(ROUNDING_CONTENT "${_anchor}"
        "    // ${_key}: each pass first polls the stop.\n    if (mipsolver.mipdata_->terminatorTerminated()) return;\n${_anchor}"
        "the poll in shifting (#153)")
    mc_expect("${ROUNDING_CONTENT}" "${_key}" 2 "HighsPrimalHeuristics.cpp"
        "the rounding heuristics' poll of the stop (#153)")
    file(WRITE "${MIP_DIR}/HighsPrimalHeuristics.cpp" "${ROUNDING_CONTENT}")
    message(STATUS "Applied the rounding heuristics' poll of the stop (#153) to HighsPrimalHeuristics.cpp")
else()
    message(STATUS "Rounding heuristics' poll of the stop (#153) already in HighsPrimalHeuristics.cpp, skipping")
endif()

# ── The improving-solution callback carries the solution's source (#161) ──
# HiGHS's log letters each new incumbent with the heuristic that found it
# (solutionSourceToString's code), but its improving-solution callback did not
# say.  addIncumbent still has the source where it calls saveReportMipSolution,
# which makes that callback, so it is passed on there and handed over as the
# log's letter in a new field of the callback's output, blank for none:
#   - a model presolve solves outright is reported by HighsMipSolver::run
#     without addIncumbent, and gets HiGHS's letter for an empty MIP (P), as a
#     model presolve leaves without columns does;
#   - a start solution, reported by checkAddSolution, has no letter in HiGHS's
#     log either, and stays blank;
#   - a repaired import is reported by importExternalSolution (above), which
#     sets the user solution's (X) itself, as the log letters it.
set(_key "mip-concurrent #161")
file(READ "${SOURCE_DIR}/highs/lp_data/HighsCallback.h" SOURCE_CB_H_CONTENT)
string(FIND "${SOURCE_CB_H_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    set(_anchor "  std::vector<double> mip_solution;\n")
    mc_replace_once(SOURCE_CB_H_CONTENT "${_anchor}"
        "${_anchor}  // ${_key}: the letter HiGHS's log gives the improving solution's source;\n  // blank for none, and in every other callback.\n  char mip_solution_source = ' ';\n"
        "the callback's solution source (#161)")
    mc_expect("${SOURCE_CB_H_CONTENT}" "char mip_solution_source = ' ';" 1 "HighsCallback.h"
        "the callback's solution source (#161)")
    file(WRITE "${SOURCE_DIR}/highs/lp_data/HighsCallback.h" "${SOURCE_CB_H_CONTENT}")
    message(STATUS "Applied the callback's solution source (#161) to HighsCallback.h")
else()
    message(STATUS "Callback's solution source (#161) already in HighsCallback.h, skipping")
endif()

file(READ "${SOURCE_DIR}/highs/lp_data/HighsCallback.cpp" SOURCE_CB_CPP_CONTENT)
string(FIND "${SOURCE_CB_CPP_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    set(_anchor "  this->data_out.mip_solution.clear();\n")
    mc_replace_once(SOURCE_CB_CPP_CONTENT "${_anchor}"
        "${_anchor}  this->data_out.mip_solution_source = ' ';  // ${_key}\n"
        "the solution source's reset (#161)")
    mc_expect("${SOURCE_CB_CPP_CONTENT}" "${_key}" 1 "HighsCallback.cpp"
        "the solution source's reset (#161)")
    file(WRITE "${SOURCE_DIR}/highs/lp_data/HighsCallback.cpp" "${SOURCE_CB_CPP_CONTENT}")
    message(STATUS "Applied the solution source's reset (#161) to HighsCallback.cpp")
else()
    message(STATUS "Solution source's reset (#161) already in HighsCallback.cpp, skipping")
endif()

file(READ "${MIP_DIR}/HighsMipSolverData.h" SOURCE_DATA_H_CONTENT)
string(FIND "${SOURCE_DATA_H_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    mc_replace_once(SOURCE_DATA_H_CONTENT
        "  void saveReportMipSolution(const double new_upper_limit);\n"
        "  // ${_key}: `solution_source` goes to the improving-solution callback.\n  void saveReportMipSolution(const double new_upper_limit,\n                             const int solution_source = kSolutionSourceNone);\n"
        "saveReportMipSolution's declaration (#161)")
    mc_expect("${SOURCE_DATA_H_CONTENT}" "${_key}" 1 "HighsMipSolverData.h"
        "saveReportMipSolution's declaration (#161)")
    file(WRITE "${MIP_DIR}/HighsMipSolverData.h" "${SOURCE_DATA_H_CONTENT}")
    message(STATUS "Applied saveReportMipSolution's source (#161) to HighsMipSolverData.h")
else()
    message(STATUS "saveReportMipSolution's source (#161) already in HighsMipSolverData.h, skipping")
endif()

# The exchange's definitions above carry this key too, in the repaired
# import's report, so this file's probe is the new signature.
file(READ "${MIP_DIR}/HighsMipSolverData.cpp" SOURCE_DATA_CONTENT)
set(_signature "void HighsMipSolverData::saveReportMipSolution(const double new_upper_limit,\n                                               const int solution_source) {\n")
string(FIND "${SOURCE_DATA_CONTENT}" "${_signature}" _found)
if(_found EQUAL -1)
    mc_replace_once(SOURCE_DATA_CONTENT
        "void HighsMipSolverData::saveReportMipSolution(const double new_upper_limit) {\n"
        "${_signature}"
        "saveReportMipSolution's definition (#161)")
    set(_anchor "    if (mipsolver.callback_->active[kCallbackMipImprovingSolution]) {\n      mipsolver.callback_->clearHighsCallbackOutput();\n")
    mc_replace_once(SOURCE_DATA_CONTENT "${_anchor}"
        "${_anchor}      // ${_key}: the letter printDisplayLine gives it.\n      mipsolver.callback_->data_out.mip_solution_source =\n          solutionSourceToString(solution_source).front();\n"
        "the improving-solution callback's source (#161)")
    mc_replace_once(SOURCE_DATA_CONTENT
        "    if (!is_user_solution && !mipsolver.submip)\n      saveReportMipSolution(new_upper_limit);\n"
        "    if (!is_user_solution && !mipsolver.submip)\n      saveReportMipSolution(new_upper_limit, solution_source);  // ${_key}\n"
        "addIncumbent's source (#161)")
    # The two here and the repaired import's.
    mc_expect("${SOURCE_DATA_CONTENT}" "${_key}" 3 "HighsMipSolverData.cpp"
        "the improving solution's source (#161)")
    file(WRITE "${MIP_DIR}/HighsMipSolverData.cpp" "${SOURCE_DATA_CONTENT}")
    message(STATUS "Applied the improving solution's source (#161) to HighsMipSolverData.cpp")
else()
    message(STATUS "Improving solution's source (#161) already in HighsMipSolverData.cpp, skipping")
endif()

file(READ "${MIP_DIR}/HighsMipSolver.cpp" SOURCE_SOLVER_CONTENT)
string(FIND "${SOURCE_SOLVER_CONTENT}" "${_key}" _found)
if(_found EQUAL -1)
    mc_replace_once(SOURCE_SOLVER_CONTENT
        "      mipdata_->saveReportMipSolution(solution_objective);\n"
        "      mipdata_->saveReportMipSolution(solution_objective,\n                                      kSolutionSourceEmptyMip);  // ${_key}\n"
        "the source of presolve's solution (#161)")
    mc_expect("${SOURCE_SOLVER_CONTENT}" "${_key}" 1 "HighsMipSolver.cpp"
        "the source of presolve's solution (#161)")
    file(WRITE "${MIP_DIR}/HighsMipSolver.cpp" "${SOURCE_SOLVER_CONTENT}")
    message(STATUS "Applied the source of presolve's solution (#161) to HighsMipSolver.cpp")
else()
    message(STATUS "Source of presolve's solution (#161) already in HighsMipSolver.cpp, skipping")
endif()
