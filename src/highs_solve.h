#pragma once

// Worker-adapter side: the race's setup, which the C++ entry points
// (`highs_api.h`), the executable and the Python module all run.

#include "api.h"
#include "race.h"
#include "race_board.h"

#include <expected>
#include <stop_token>
#include <string>
#include <vector>

class HighsLp;

namespace mip_concurrent {

struct CliArgs;

// A race's result and the configs its workers ran, worker i on
// `configs[i]`.
struct SolvedRace {
    RaceResult race;
    std::vector<WorkerConfig> configs;
};

// Everything between a model and the race's result: `options` checked
// (`validate`), the built-in portfolio with `Options::config_path` on top,
// the log directory, the threads (`resolve_threads`) less what the memory
// guard drops, the ablations, then the race, which `stop` ends early.
// Invalid options, an unusable portfolio or log directory, a model the race
// cannot check solutions over, no HiGHS seat among the threads, or a stop
// before the race starts, is the error, with nothing run; warnings go to
// `callbacks.on_log`, and the trace's entries to `callbacks.on_incumbent`.
// A race whose every HiGHS worker failed is a result (see
// `all_mip_workers_failed`).
std::expected<SolvedRace, std::string> solve_race(const HighsLp& model, Options options,
                                                  std::stop_token stop, const Callbacks& callbacks);

// The command line's race, which the executable and the Python module run:
// `cli`'s model read (`read_model`), then `solve_race` with the setup's
// warnings on stderr.
std::expected<SolvedRace, std::string> solve_cli(const CliArgs& cli, std::stop_token stop);

// The C++ entry points' result for `solved`.
Result to_result(const SolvedRace& solved);

}  // namespace mip_concurrent
