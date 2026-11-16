#pragma once

// A settings portfolio: the seats the racing workers take, each an engine
// option set plus a seed, and the options every seat shares.  Nothing here
// knows the engine; the options are checked by the worker adapter, and the
// built-in portfolio lives with it (highs_portfolio.h).

#include "race.h"

#include <cstddef>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace mip_concurrent {

// The parser's bound on a seat's seed offset, and the number of workers the
// distinct-seed guarantee of `assign_seats` holds for under it:
// kMaxSeedOffset * kMaxDistinctSeedWorkers = 2^31.
inline constexpr int kMaxSeedOffset = 1 << 20;
inline constexpr std::size_t kMaxDistinctSeedWorkers = std::size_t{1} << 11;

struct Portfolio {
    // Applied to every worker, before its seat's own options.
    std::vector<OptionSetting> common;
    // Each seat's name, seed and options.  `log_file` is not used here.
    std::vector<WorkerConfig> seats;
};

// A portfolio file.  Its lines follow the rules of the engine's own
// options-file reader: a line that is empty, starts with `#` or holds only
// spaces is skipped; any other line needs an `=` with something after it;
// whitespace and quotes around the name and the value are trimmed, and the
// value may trim to empty.  A name that trims to empty is refused.  Some
// lines are the portfolio's own:
//
//   [name]      starts a seat called `name`, which no other seat may have;
//               the settings after it, up to the next header, are that seat's
//   seed = n    in a seat, at most once, its seed offset, from 0 to
//               kMaxSeedOffset - 1; without one a seat's offset is its index
//   like = s    in a seat, its first line: it starts as earlier seat `s`,
//               its worker kind, engine options and tree local search
//   worker = w  in a seat, at most once, what it runs: `highs` (the
//               default), `lns`, `local-mip` or `fj` (`WorkerKind`); only a
//               `highs` seat takes engine options and `tree_local_search`
//   tree_local_search = t
//               in a `highs` seat, at most once, which of FJ and LocalMIP it
//               runs below the root: `both` (the default), `fj` or
//               `local-mip` (`TreeLocalSearch`)
//
// Settings before the first header are common to every `highs` seat: each
// starts from them and may set them again.  A file without a header is
// therefore a plain engine options file, all of it common.
std::expected<Portfolio, std::string> parse_portfolio(std::string_view text);

std::expected<Portfolio, std::string> read_portfolio_file(const std::string& path);

// `config` on top of `defaults`.  A config with seats replaces the defaults'
// seats, and its common options follow the defaults' common ones.  A config
// without seats overrides every default `highs` seat: its options go after
// each seat's own, so they win where a seat sets the same option.
Portfolio with_config(Portfolio defaults, const Portfolio& config);

// One config per thread, the seats taken in priority order.  With S seats,
// thread i takes seat i mod S: T <= S threads take the first T seats, so a
// portfolio lists its seats in priority order, and T > S cycles through them
// again.  A HiGHS worker's options are the common ones, then its seat's;
// any other worker has none.  Its seed is `base_seed` + its seat's offset
// + stride * (i / S), wrapped to [0, 2^31), where the stride is S or the
// largest offset + 1, whichever is more.  So a cycled copy differs from its
// seat by the seed alone.  Before the wrap no two workers' seeds are equal as
// long as no two seats share an offset; the wrap keeps that for up to
// kMaxDistinctSeedWorkers workers, since the offsets, and so the stride, stay
// below kMaxSeedOffset and the seeds then span less than 2^31.  A portfolio
// without seats gives every worker the common options and seed
// `base_seed` + i.  Worker i's rows are permuted with seed i
// (`WorkerConfig::row_permutation`), whatever `base_seed`, as SCIP's
// concurrent solver does, so worker 0 keeps the model's order.  The first
// HiGHS worker (the built-in portfolio's "default") is the dual worker
// (`WorkerConfig::dual_worker`); no other is.
std::vector<WorkerConfig> assign_seats(const Portfolio& portfolio, std::size_t threads,
                                       int base_seed);

// Whether `configs` holds a HiGHS worker, without which a race proves
// nothing and never ends on its own.
bool has_mip_worker(std::span<const WorkerConfig> configs);

// Gives every LNS worker of `configs` the first HiGHS worker's name, options
// and tree local search, as the paper's ablation without solution exchange
// turns its LNS seat into a default branch-and-bound seat (Table 2,
// mip-concurrent #68): each keeps its seed, row permutation and log file,
// and is not the dual worker.  Nothing without a HiGHS worker.
void lns_to_default_seats(std::vector<WorkerConfig>& configs);

// Drops the LocalMIP and FJ workers from `configs`, the others keeping
// their order.
void drop_heuristic_workers(std::vector<WorkerConfig>& configs);

// Gives the HiGHS workers of `configs` `seat_threads` threads each, in the
// same total (#118): the other workers keep their thread and place, and the
// threads the HiGHS workers held go to them in priority order, `seat_threads`
// at a time, the last taking what is left; the HiGHS workers beyond those are
// dropped.  Each kept one keeps its seed and row permutation, and the first,
// the dual worker, is always kept.  Nothing for `seat_threads` 1 (or 0).
// The memory guard's estimate needs no change: each of a seat's threads
// searches with an LP copy of its own (HiGHS's parallel tree search), so a
// k-thread seat holds about k threads' memory.
void share_seat_threads(std::vector<WorkerConfig>& configs, std::size_t seat_threads);

// Turns the first LocalMIP worker of `configs` into an FJ worker, which runs
// FJ from the race's start on the heuristic workers' model (the original,
// minimally presolved by the race, not by HiGHS) until the pool holds a solution, then LocalMIP, so
// the seats' presolve time is spent on FJ (cuOpt's FJ during presolve,
// mip-concurrent #92).  It keeps its name, seed and place.  Another FJ entry
// a portfolio already holds does not count: that one stays as it is.  FJ
// tracks no least-violated point, so while the pool is empty no LNS worker
// has one to start from unless another LocalMIP worker runs.
// Whether a LocalMIP worker was there to turn.
bool early_fj_worker(std::vector<WorkerConfig>& configs);

// What one thread is estimated to need, in MB, for a model of `rows` rows,
// `cols` columns and `nonzeros` nonzeros: SCIP's estimate of the LP solver's
// memory (scip_solve.c, `externmemestim`), at least 1 MB.  SCIP caps a
// concurrent solve's threads at the memory limit over four of these per
// thread (scip_solve.c, SCIPsolveConcurrent), a whole SCIP copy; a HiGHS
// seat is about one: supportcase12 (166782 rows, 799616 columns, 2.4 million
// nonzeros) peaks near 7.8 GB at 10 threads, 0.94 estimates of 834 MB each
// (mip-concurrent #66, #67).
double thread_memory_mb(double rows, double cols, double nonzeros);

// Of `threads`, how many fit `budget_mb` at `per_thread_mb` each, at least
// one: the race drops its trailing seats beyond them.
std::size_t threads_within_memory(std::size_t threads, double per_thread_mb, double budget_mb);

// The side root LP race's threads (IPX and PDLP, mip-concurrent #97), beyond
// the race's own while the seats are at their roots; each holds a copy of the
// original LP, counted as one thread's memory.
inline constexpr std::size_t kRootLpRaceThreads = 2;

// Whether the side root LP race's threads fit `budget_mb` beside `threads` at
// `per_thread_mb` each.  The race starts it only then: it never drops a seat
// for the side race, which is optional.
bool root_lp_race_fits(std::size_t threads, double per_thread_mb, double budget_mb);

}  // namespace mip_concurrent
