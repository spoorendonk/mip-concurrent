#pragma once

// Worker-adapter side: the command line's race, shared by the executable and
// the Python module.

#include "cli.h"
#include "race.h"
#include "race_board.h"

#include <expected>
#include <stop_token>
#include <string>
#include <vector>

namespace mip_concurrent {

// A race run from the command line: its result and the configs its workers
// ran, worker i on `configs[i]`.
struct CliRace {
    RaceResult race;
    std::vector<WorkerConfig> configs;
};

// What the executable does between parsing `cli` and printing: the built-in
// portfolio with `--config` on top, the log directory, the model, the threads
// (`resolve_threads`) less what the memory guard drops, the ablations, then
// the race, which `stop` ends early.  An unusable portfolio, log directory or
// model, no HiGHS seat among the threads, or a stop before the race starts,
// is the error, with nothing run;
// warnings go to stderr as the executable's do.  A race whose every HiGHS
// worker failed is a result (see `all_mip_workers_failed`).
std::expected<CliRace, std::string> solve_cli(CliArgs cli, std::stop_source stop);

}  // namespace mip_concurrent
