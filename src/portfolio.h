#pragma once

// A settings portfolio: the seats the racing workers take, each an engine
// option set plus a seed, and the options every seat shares.  Nothing here
// knows the engine; the options are checked by the worker adapter, and the
// built-in portfolio lives with it (highs_portfolio.h).

#include "race.h"

#include <cstddef>
#include <expected>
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
// value may trim to empty.  A name that trims to empty is refused.  Two kinds
// of line are the portfolio's own:
//
//   [name]      starts a seat called `name`, which no other seat may have;
//               the settings after it, up to the next header, are that seat's
//   seed = n    in a seat, at most once, its seed offset, from 0 to
//               kMaxSeedOffset - 1; without one a seat's offset is its index
//
// Settings before the first header are common to every seat: each seat
// starts from them and may set them again.  A file without a header is
// therefore a plain engine options file, all of it common.
std::expected<Portfolio, std::string> parse_portfolio(std::string_view text);

std::expected<Portfolio, std::string> read_portfolio_file(const std::string& path);

// `config` on top of `defaults`.  A config with seats replaces the defaults'
// seats, and its common options follow the defaults' common ones.  A config
// without seats overrides every default seat: its options go after each seat's
// own, so they win where a seat sets the same option.
Portfolio with_config(Portfolio defaults, const Portfolio& config);

// One config per worker.  With S seats, worker i takes seat i mod S: K <= S
// workers take the first K seats, so a portfolio lists its seats in priority
// order, and K > S cycles through them again.  A worker's options are the
// common ones, then its seat's.  Its seed is `base_seed` + its seat's offset
// + stride * (i / S), wrapped to [0, 2^31), where the stride is S or the
// largest offset + 1, whichever is more.  So a cycled copy differs from its
// seat by the seed alone.  Before the wrap no two workers' seeds are equal as
// long as no two seats share an offset; the wrap keeps that for up to
// kMaxDistinctSeedWorkers workers, since the offsets, and so the stride, stay
// below kMaxSeedOffset and the seeds then span less than 2^31.  A portfolio
// without seats gives every worker the common options and seed
// `base_seed` + i.  Worker i's rows are permuted with seed i
// (`WorkerConfig::row_permutation`), whatever `base_seed`, as SCIP's
// concurrent solver does, so worker 0 keeps the model's order.  Worker 0,
// the first seat (the built-in portfolio's "default"), is the dual worker
// (`WorkerConfig::dual_worker`); no other is.
std::vector<WorkerConfig> assign_seats(const Portfolio& portfolio, std::size_t workers,
                                       int base_seed);

// Turns the last `lns` of `configs`, at most all of them, into LNS workers
// named "lns", as the paper replaces a branch-and-bound seat with its LNS
// worker at the same thread count: each keeps its seed and log file, and
// loses its options, which a sub-solve does not take, and is no longer the
// dual worker if it was: that one is a MIP worker or none.
void add_lns_workers(std::vector<WorkerConfig>& configs, std::size_t lns);

// Gives the last `seats` of `configs`, never the first, the first's name and
// options, as the paper's ablation without solution exchange turns its LNS
// seat into a default branch-and-bound seat (Table 2, mip-concurrent #68):
// each keeps its seed, row permutation and log file, and is not the dual
// worker.
void add_default_seats(std::vector<WorkerConfig>& configs, std::size_t seats);

// Appends `local_mip` LocalMIP and `fj` FJ worker configs to `configs`,
// after its HiGHS workers, named "local-mip" and "fj".  Worker i of the
// whole list is seeded `base_seed` + i, wrapped to [0, 2^31).  A heuristic
// worker's options are not read, so it has none.
void add_heuristic_workers(std::vector<WorkerConfig>& configs, std::size_t local_mip,
                           std::size_t fj, int base_seed);

}  // namespace mip_concurrent
