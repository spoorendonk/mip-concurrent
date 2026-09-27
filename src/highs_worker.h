#pragma once

// The worker adapter: HiGHS as a racing worker.  The only code here that
// knows HiGHS's types; the race itself does not.

#include "race.h"

#include <cstddef>
#include <expected>
#include <span>
#include <stop_token>
#include <string>
#include <vector>

class HighsLp;

namespace mip_concurrent {

// Reads a MIP with HiGHS's reader.  Refuses a model with a quadratic objective
// or no integer variables, which are not raced.
std::expected<HighsLp, std::string> read_model(const std::string& path);

// Checks `options` against HiGHS on the calling thread: every name must exist
// and take its value, and none may be one the worker sets itself (threads,
// parallelism, seed, time limit and logging).
std::expected<void, std::string> check_options(std::span<const OptionSetting> options);

// Solves a copy of `model` with one single-threaded HiGHS instance on the
// calling thread, until it finishes, `stop` is requested or `time_limit_s`
// passes.  `stop` is polled at HiGHS's MIP interrupt points; the time limit is
// HiGHS's own and also covers the phases before them, presolve among them.
WorkerResult run_highs_worker(const HighsLp& model, const WorkerConfig& config,
                              std::stop_token stop, double time_limit_s);

// Races one HiGHS worker per entry of `configs` on `model` (see `race`).
// `model` must outlive the call; every worker copies it on its own thread.
std::vector<WorkerResult> race_highs(const HighsLp& model, std::span<const WorkerConfig> configs,
                                     double time_limit_s, std::stop_source stop);

}  // namespace mip_concurrent
