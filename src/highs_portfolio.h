#pragma once

// The built-in portfolio, HiGHS seats and heuristic workers in one priority
// list, in the portfolio file format (portfolio.h), so it reads like a
// config file and is parsed like one.
// Every option name is HiGHS v1.15.1's with the mip-heuristics patch; a test
// checks each seat against the linked HiGHS.

#include <array>
#include <string_view>

namespace mip_concurrent {

inline constexpr std::string_view kDefaultPortfolio =
    R"(# Built-in portfolio: one priority list of 24 entries, a thread each.
#
# --threads T takes the first T entries, and more than 24 cycle through them
# again with new seeds, so every prefix has to be a sensible race on its own
# (mip-concurrent #67, confirmed 2026-10-16):
#
#   1-10   Race, Exchange, Improve (Mexi & Rehfeldt, arXiv:2609.05954,
#          section 2.1 and Fig. 1): eight branch-and-bound seats, the
#          perpetual local search (ReXiLS, the LocalMIP worker) and the LNS
#          worker (ReXiLNS).  The paper's ten SCIP settings are default; no
#          separation with fast presolve; two feasibility emphases that
#          differ only by seed; no presolve; SAT-like depth-first search
#          without LP; periodic feasibility jump; periodic local search;
#          perpetual local search; and depth-first search with aggressive
#          restarts and primal heuristics.  The LNS worker takes the SAT-like
#          seat's place, which HiGHS can only approximate (fast-branching,
#          entry 11); the perpetual local search is the LocalMIP worker.
#   11-16  SCIP's concurrent seats the paper does not run (concsolver_scip.c,
#          applyParamPortfolioSettings: configs 1, 5/8, 6 and 9), then a
#          second LNS and LocalMIP worker: the paper finds solution exchange
#          and LNS matter most.
#   17-24  copies of the seats of entries 1-8 under new seeds and row
#          permutations, the feasibility pair copied once, then a third LNS
#          worker.
#
# HiGHS has no emphasis settings, so the seats rebuild each intent from the
# switches HiGHS does have; each says how.  Child and node selection are
# switches of this repository's HiGHS patch (#53), which only --dfs-seats
# sets (kDfsSeats below): the depth-first seats wait for their measurement.  There is no FJ
# worker: the periodic-FJ seat covers FJ (#51).
#
# FJ and LocalMIP inside the search (mip-concurrent #66): SCIP 11's
# concurrent seats run feasjump and localsearch before the root node of
# every run in each seat with an LP, and its two feasibility seats also at
# every node whose depth is a multiple of 20.  HiGHS solves an LP in every
# seat, so every seat runs them at its roots (the common setting below), and
# the feasibility and periodic seats every 20 levels.  The mip-concurrent hook
# runs them (mip_local_search_freq, this repository's HiGHS patch);
# --no-seat-local-search turns them off in every seat.
#
# The mip-heuristics presolve chain (FJ, FPR, LocalMIP) runs in the default
# and feasibility seats and their copies only, the seats that most want an
# early incumbent.  "Chain off" below sets the three effort options to 0;
# Scylla and fpr_lp already ship at 0.
#
# A seat's seed offset is its index.  Beyond seeding HiGHS's random choices,
# the seed breaks ties in presolve's probing order, so seats whose options are
# equal can still search different presolved spaces.  A thread's rows are
# permuted by its index (assign_seats), so a copy also sees another row order.
#
# The heuristic efforts 0.2, 0.25 and 0.5 are untuned starting points
# (HiGHS's default is 0.05).

mip_local_search_freq = 0

# ---- 1-10: the paper ----

[default]
# HiGHS's defaults with the chain: the single-thread patched baseline, so a
# race always contains it, but for FJ and LocalMIP at its roots (the common
# setting above).  Paper: default; SCIP config 0.

[light-separation]
# Paper: no separation with fast presolve; SCIP config 4.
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

[feasibility]
# Paper: feasibility emphasis; SCIP config 2.  SCIP's feasibility emphasis
# turns primal heuristics up and separation down.  Here: four times HiGHS's
# B&B heuristic budget, no cut separation below the root, and pseudocost
# branching without strong branching, so dives start sooner.  Chain on; FJ
# and LocalMIP every 20 levels of the tree.
mip_heuristic_effort = 0.2
mip_allow_cut_separation_at_nodes = false
mip_pscost_minreliable = 0
mip_local_search_freq = 20

[feasibility-2]
# Paper: the second feasibility emphasis, which differs from the first by
# the seed only; SCIP config 3.
like = feasibility

[no-presolve]
# Paper: no presolve; SCIP config 7.  The original model as it is: no
# presolve reductions, so no presolve-derived bounds either, and a search
# space unlike every presolved one.  Chain off.
presolve = off
mip_heuristic_fj_effort = 0
mip_heuristic_fpr_effort = 0
mip_heuristic_local_mip_effort = 0

[periodic-fj]
# Paper: periodic feasibility jump.  The paper gives no frequency; 20 is the
# one SCIP sets for feasjump when it runs it periodically (its aggressive
# heuristics emphasis), untuned.  HiGHS's defaults, FJ and LocalMIP at its
# roots as every seat, and FJ alone every 20 levels of the tree.  Chain off:
# the seat's own FJ is the point.
mip_local_search_freq = 20
tree_local_search = fj
mip_heuristic_fj_effort = 0
mip_heuristic_fpr_effort = 0
mip_heuristic_local_mip_effort = 0

[periodic-ls]
# Paper: periodic local search.  As periodic-fj, with LocalMIP alone every
# 20 levels of the tree, from the seat's incumbent.
like = periodic-fj
tree_local_search = local-mip

[heuristic-heavy]
# Paper: depth-first search with aggressive restarts and primal heuristics,
# without the depth-first search unless --dfs-seats: ten times HiGHS's B&B heuristic budget, and
# ZI round and shifting on (both off by default).  Restarts are on by default.
# Chain off: this seat tries HiGHS's own heuristics hard, not the chain's.
mip_heuristic_effort = 0.5
mip_heuristic_run_zi_round = true
mip_heuristic_run_shifting = true
mip_heuristic_fj_effort = 0
mip_heuristic_fpr_effort = 0
mip_heuristic_local_mip_effort = 0

[local-mip]
# Paper: the perpetual local search, ReXiLS, on a thread of its own.
worker = local-mip

[lns]
# Paper: ReXiLNS, on a thread of its own, in place of the SAT-like seat.
worker = lns

# ---- 11-16: SCIP's extra seats, more LNS and local search ----

[fast-branching]
# Paper: SAT-like depth-first search without LP; SCIP configs 5 and 8 (CP
# solver emphasis).  HiGHS solves an LP at every node, so what is left of
# the intent is a fast, different tree, depth-first with --dfs-seats:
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

[default-2]
# SCIP config 1: a second default under another seed, which also reorders
# presolve's probing.  Chain off, which makes this the plain
# branch-and-bound default.
mip_heuristic_fj_effort = 0
mip_heuristic_fpr_effort = 0
mip_heuristic_local_mip_effort = 0

[lns-improver]
# SCIP config 6: the large neighbourhood search heuristics fired hard, less
# separation.  HiGHS's sub-MIP heuristics are RINS and RENS, both on by
# default, inside its B&B heuristic budget: five times HiGHS's budget, and
# no cut separation below the root.  HiGHS has no count of cut rounds, so
# SCIP's fewer root rounds have no counterpart.  Chain off.
mip_heuristic_effort = 0.25
mip_allow_cut_separation_at_nodes = false
mip_heuristic_fj_effort = 0
mip_heuristic_fpr_effort = 0
mip_heuristic_local_mip_effort = 0

[heavy-separation]
# SCIP config 9: more separation and strong branching to drive the dual
# bound.  SCIP doubles relpscost's maxreliable (5 to 10); here HiGHS's
# reliability threshold doubles likewise (8 to 16).  HiGHS has no count of
# cut rounds or cuts per round, so the cuts are kept instead: twice the age
# a cut may reach in the LP and in the cut pool, and twice the pool's soft
# size limit.  Our reading of "more separation" in HiGHS's terms.  Chain off.
mip_pscost_minreliable = 16
mip_lp_age_limit = 20
mip_pool_age_limit = 60
mip_pool_soft_limit = 20000
mip_heuristic_fj_effort = 0
mip_heuristic_fpr_effort = 0
mip_heuristic_local_mip_effort = 0

[lns-2]
worker = lns

[local-mip-2]
worker = local-mip

# ---- 17-24: copies of 1-8 under new seeds and row orders, a third LNS ----

[default-3]
like = default

[feasibility-3]
like = feasibility

[no-presolve-2]
like = no-presolve

[light-separation-2]
like = light-separation

[periodic-fj-2]
like = periodic-fj

[periodic-ls-2]
like = periodic-ls

[heuristic-heavy-2]
like = heuristic-heavy

[lns-3]
worker = lns
)";

// --dfs-seats (#53): the seats that search depth-first-like, approximating
// the paper's two depth-first seats, each with its own child rule, as
// SCIP's concurrent solver changes child selection per seat
// (concurrent/changechildsel).  They never take the best-bound node
// (mip_best_bound_interval = 0): each plunges, then takes the best-estimate
// node.  fast-branching, the SAT-like seat's stand-in, branches down first,
// as a SAT solver's default phase; heuristic-heavy up, and its copy by
// hybrid inference/cost, HiGHS's rule in sub-MIPs.  The rules are untuned.
// Matched by seat name, so a --config portfolio's seats of these names take
// them too.
struct DfsSeat {
    std::string_view name;
    // A HiGHS mip_child_selection value (this repository's patch).
    std::string_view child_selection;
};
inline constexpr std::array<DfsSeat, 3> kDfsSeats = {{
    {.name = "fast-branching", .child_selection = "1"},     // down
    {.name = "heuristic-heavy", .child_selection = "0"},    // up
    {.name = "heuristic-heavy-2", .child_selection = "8"},  // hybrid inference/cost
}};

}  // namespace mip_concurrent
