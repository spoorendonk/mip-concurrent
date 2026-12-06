#pragma once

// mip-concurrent's C++ entry points: race the model of a HiGHS `HighsModel`
// or `Highs` object and return what the race found.  The command line and
// the Python module run the same race (`api.h` has the options, the result
// and the callbacks).
//
// The HiGHS these link is mip-concurrent's own: HiGHS with mip-heuristics'
// heuristics and this project's patch compiled in.  A program that links them
// takes HiGHS from mip-concurrent and builds no other; its own `Highs`
// solves then run that HiGHS too.
//
// As a library: the race writes nothing (its setup's warnings go to
// `Callbacks::on_log`, its HiGHS workers log only to `Options::log_dir`),
// installs no signal handler and pins no CPU.  It runs on threads of its
// own, as many as the command line's (`Options::threads`, each HiGHS seat's
// `Options::seat_threads` within them, and the side root LP race's two
// beyond them when it runs), and returns once every one has joined.

#include "api.h"

#include <expected>
#include <stop_token>
#include <string>

class Highs;
class HighsModel;

namespace mip_concurrent {

// Races `model` with `options` until a worker proves optimality,
// infeasibility or unboundedness, the race's gaps are met, its time limit
// passes, or `stop` is requested from any thread.  The error, with nothing
// run, is one of: options the command line would refuse (the error naming
// the flag), a model HiGHS refuses, or one with a quadratic
// objective or no integer variables, an unusable `Options::config_path` or
// `Options::log_dir`, no HiGHS seat among the threads, or a stop requested
// before the race starts.  A race whose every HiGHS worker failed is a
// result, with `RaceStatus::kError`.  `callbacks` must outlive the call.
std::expected<Result, std::string> solve(const HighsModel& model, const Options& options = {},
                                         std::stop_token stop = {},
                                         const Callbacks& callbacks = {});

// `solve` on `highs`'s current model (`Highs::getModel`), which it reads
// and leaves as it was: no option, model, solution or log of `highs`
// changes, and the race's workers are HiGHS instances of their own.  They
// read that model in place while the race runs, so `highs` must not be
// changed or run from another thread until `solve` returns.
std::expected<Result, std::string> solve(const Highs& highs, const Options& options = {},
                                         std::stop_token stop = {},
                                         const Callbacks& callbacks = {});

}  // namespace mip_concurrent
