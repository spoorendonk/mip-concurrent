#pragma once

// The worker adapter: HiGHS as a racing worker.  The only code here that
// knows HiGHS's types; the race itself does not.

#include "portfolio.h"
#include "race.h"

#include <array>
#include <chrono>
#include <cstddef>
#include <expected>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

class HighsLp;

namespace mip_concurrent {

// Reads a MIP with HiGHS's reader.  Refuses a model with a quadratic objective
// or no integer variables, which are not raced.
std::expected<HighsLp, std::string> read_model(const std::string& path);

// Options a config may not set.  The first seven the worker sets itself.  The
// rest make HiGHS write a file, the same one from every worker: the file names,
// and the switches that write the model, solution, basis or matrix image.
inline constexpr std::array<std::string_view, 18> kRefusedOptions = {
    "threads",
    "parallel",
    "random_seed",
    "time_limit",
    "output_flag",
    "log_to_console",
    "log_file",
    "solution_file",
    "write_solution_to_file",
    "write_model_file",
    "write_model_to_file",
    "write_presolved_model_file",
    "write_presolved_model_to_file",
    "write_basis_file",
    "write_iis_model_file",
    "mip_improving_solution_file",
    "write_matrix_image",
    "write_hessian_image",
};

// Checks `options` against HiGHS on the calling thread: every name must exist
// and take its value, and none may be one the worker sets itself (threads,
// parallelism, seed, time limit and logging) or one that makes HiGHS write a
// file, which K workers would all write to.
std::expected<void, std::string> check_options(std::span<const OptionSetting> options);

// `check_options` for every seat of `portfolio`, each with the common options
// it runs with, not only the seats a given K takes: a config's error must not
// hide until a larger K reaches its seat.  The error names the seat.
std::expected<void, std::string> check_portfolio(const Portfolio& portfolio);

// Solves a copy of `model` with one single-threaded HiGHS instance on the
// calling thread, until it finishes, `stop` is requested or `deadline` passes.
// `stop` is polled at HiGHS's MIP interrupt points only; the deadline becomes
// HiGHS's own time limit, set just before the run, so it also covers the
// phases the interrupt does not reach, presolve among them.  `deadline` of
// `time_point::max()` is no limit.
//
// The calling thread must not have run HiGHS with a `threads` value other
// than 1: HiGHS's scheduler is thread-local and keeps the size of the first
// run on its thread, and the run then fails.  A fresh thread is always safe.
WorkerResult run_highs_worker(const HighsLp& model, const WorkerConfig& config,
                              std::stop_token stop, std::chrono::steady_clock::time_point deadline);

// Races one HiGHS worker per entry of `configs` on `model` (see `race`).
// `model` must outlive the call; every worker copies it on its own thread.
std::vector<WorkerResult> race_highs(const HighsLp& model, std::span<const WorkerConfig> configs,
                                     double time_limit_s, std::stop_source stop);

}  // namespace mip_concurrent
