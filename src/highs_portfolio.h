#pragma once

// The built-in settings portfolio for HiGHS workers, in the portfolio file
// format (portfolio.h), so it reads like a config file and is parsed like one.
// Every option name is HiGHS v1.15.1's with the mip-heuristics patch; a test
// checks each seat against the linked HiGHS.

#include <string_view>

namespace mip_concurrent {

inline constexpr std::string_view kDefaultPortfolio =
    R"(# Built-in portfolio: eight seats in priority order.
#
# K workers take the first K seats, and more than eight cycle through them
# again with new seeds, so every prefix has to be a sensible race on its own:
# the baseline first, then the settings most unlike it.
#
# The design follows the portfolio of Race, Exchange, Improve (Mexi &
# Rehfeldt, arXiv:2609.05954, section 2.1), ten SCIP settings: default; no
# separation with fast presolve; two feasibility emphases that differ only by
# seed; no presolve; SAT-like depth-first search without LP; periodic
# feasibility jump; periodic local search; perpetual local search; and
# depth-first search with aggressive restarts and primal heuristics.  HiGHS
# has no emphasis settings, and its node selection and depth-first search are
# not configurable without a patch, so the seats below rebuild each intent
# from the switches HiGHS does have:
#
#   default                  SCIP default, which the paper runs once
#   default-2                a second default, from #7's reading "default x2";
#                            it differs from default by its seed and by the
#                            chain being off (below)
#   feasibility, -2          the two feasibility emphases; this is the
#                            paper's seed-only pair
#   no-presolve              no presolving
#   light-separation         no separation with fast presolve
#   heuristic-heavy          depth-first search with restarts and heuristics,
#                            without the depth-first search
#   fast-branching           SAT-like depth-first search without LP, as far as
#                            HiGHS allows: a tree unlike the other seats'
#
# The periodic and perpetual feasibility jump and local search settings are
# not HiGHS seats: the dedicated LocalMIP and FJ worker threads cover them.
#
# FJ and LocalMIP inside the search (mip-concurrent #66): SCIP 11's
# concurrent seats run feasjump and localsearch before the root node of
# every run in each seat with an LP, and its two feasibility seats also at
# every node whose depth is a multiple of 20.  HiGHS solves an LP in every
# seat, so every seat runs them at its roots (the common setting below), and
# the two feasibility seats every 20 levels.  The mip-concurrent hook runs
# them (mip_local_search_freq, this repository's HiGHS patch);
# --no-seat-local-search turns them off in every seat.
#
# The mip-heuristics presolve chain (FJ, FPR, LocalMIP) runs in three seats
# only: default, feasibility and feasibility-2, the seats that most want an
# early incumbent.  The dedicated heuristic threads cover the rest.  "Chain
# off" below sets the three effort options to 0; Scylla and fpr_lp already
# ship at 0.
#
# A seat's seed offset is its index.  Beyond seeding HiGHS's random choices,
# the seed breaks ties in presolve's probing order, so seats whose options are
# equal can still search different presolved spaces.
#
# The heuristic efforts 0.2 and 0.5 are untuned starting points (HiGHS's
# default is 0.05).

mip_local_search_freq = 0

[default]
# HiGHS's defaults with the chain: the single-thread patched baseline, so a
# race always contains it, but for FJ and LocalMIP at its roots (the common
# setting above).

[feasibility]
# SCIP's feasibility emphasis turns primal heuristics up and separation down.
# Here: four times HiGHS's B&B heuristic budget, no cut separation below the
# root, and pseudocost branching without strong branching, so dives start
# sooner.  Chain on; FJ and LocalMIP every 20 levels of the tree.
mip_heuristic_effort = 0.2
mip_allow_cut_separation_at_nodes = false
mip_pscost_minreliable = 0
mip_local_search_freq = 20

[no-presolve]
# The original model as it is: no presolve reductions, so no presolve-derived
# bounds either, and a search space unlike every presolved one.  Chain off.
presolve = off
mip_heuristic_fj_effort = 0
mip_heuristic_fpr_effort = 0
mip_heuristic_local_mip_effort = 0

[default-2]
# HiGHS's defaults under another seed, which also reorders presolve's probing.
# Chain off, which keeps the chain to three seats and makes this the plain
# branch-and-bound default.
mip_heuristic_fj_effort = 0
mip_heuristic_fpr_effort = 0
mip_heuristic_local_mip_effort = 0

[light-separation]
# SCIP's "no separation with fast presolve".
# - Separation: HiGHS has no switch for root separation, so this seat turns
#   off only separation below the root.
# - Fast presolve: presolve_rule_off is a bit mask over HiGHS's presolve rules
#   (PresolveRuleType in lp_data/HConst.h), and the MIP presolve honours it.
#   114688 = 16384 + 32768 + 65536 switches off sparsify (rule 14), probing
#   (rule 15) and enumeration (rule 16), the costly MIP reductions.  SCIP's
#   fast presolving turns probing off among other things; its exact set has
#   no one-to-one HiGHS counterpart, so the choice of these three is ours.
# - No restart: a restart re-runs presolve and the root after root fixings.
#   Skipping it keeps this seat's presolve to a single pass, and the seat to
#   the tree it started.
# Chain off.
mip_allow_cut_separation_at_nodes = false
presolve_rule_off = 114688
mip_allow_restart = false
mip_heuristic_fj_effort = 0
mip_heuristic_fpr_effort = 0
mip_heuristic_local_mip_effort = 0

[feasibility-2]
# feasibility under another seed: the paper's second feasibility emphasis
# differs from the first by the seed only.  Chain on; FJ and LocalMIP every
# 20 levels of the tree.
mip_heuristic_effort = 0.2
mip_allow_cut_separation_at_nodes = false
mip_pscost_minreliable = 0
mip_local_search_freq = 20

[heuristic-heavy]
# SCIP's depth-first search with aggressive restarts and primal heuristics,
# without the depth-first search: ten times HiGHS's B&B heuristic budget, and
# ZI round and shifting on (both off by default).  Restarts are on by default.
# Chain off: this seat tries HiGHS's own heuristics hard, not the chain's.
mip_heuristic_effort = 0.5
mip_heuristic_run_zi_round = true
mip_heuristic_run_shifting = true
mip_heuristic_fj_effort = 0
mip_heuristic_fpr_effort = 0
mip_heuristic_local_mip_effort = 0

[fast-branching]
# SCIP's SAT-like depth-first search without LP.  HiGHS solves an LP at every
# node, and its node selection is fixed, so what is left of the intent is a
# fast, different tree:
# - No strong branching: pseudocost branching from the first node, so nodes
#   are cheaper and the search goes deeper sooner.
# - No symmetry detection: symmetry handling prunes symmetric subtrees in
#   every other seat.  Without it this seat branches on a tree none of the
#   others explores, and skips detection's cost at the root.  On a symmetric
#   model it may revisit symmetric subtrees; that is the price of the
#   diversity, not a speed-up.
# Chain off.
mip_pscost_minreliable = 0
mip_detect_symmetry = false
mip_heuristic_fj_effort = 0
mip_heuristic_fpr_effort = 0
mip_heuristic_local_mip_effort = 0
)";

}  // namespace mip_concurrent
