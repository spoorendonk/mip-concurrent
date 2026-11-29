// mip_concurrent._core: the command line's race for Python.  The public API
// is the package's `solve` (python/mip_concurrent/__init__.py), which builds
// the argument list this module parses exactly as the executable does.

#include "cli.h"
#include "highs_solve.h"
#include "race.h"
#include "race_board.h"

#include <chrono>
#include <cstddef>
#include <expected>
#include <future>
#include <optional>
#include <pybind11/pybind11.h>
#include <pybind11/stl.h>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace py = pybind11;

namespace {

using mip_concurrent::CliRace;

// How often the waiting thread takes the GIL to run Python's signal
// handlers: the latency of Ctrl-C, not of the race's own end.
constexpr std::chrono::milliseconds kSignalPoll{100};

// The worker table's row for worker `i`, with its error.
py::dict worker_row(const CliRace& solved, std::size_t i) {
    const mip_concurrent::WorkerResult& r = solved.race.workers[i];
    py::dict row;
    row["worker"] = i;
    row["seat"] = i < solved.configs.size() ? solved.configs[i].name : std::string("-");
    row["status"] = std::string(mip_concurrent::to_string(r.status));
    row["primal_bound"] = r.primal_bound;
    row["dual_bound"] = r.dual_bound;
    row["run_time"] = r.run_time_s;
    row["published"] = r.exchange.published;
    row["imported"] = r.exchange.imported;
    row["rejected"] = r.exchange.import_rejected;
    row["detail"] = r.detail;
    return row;
}

py::dict result_dict(const CliRace& solved) {
    const mip_concurrent::RaceResult& race = solved.race;
    py::dict result;
    result["status"] = std::string(mip_concurrent::to_string(race.status));
    result["reason"] = std::string(mip_concurrent::to_string(race.reason));
    result["objective"] = race.objective;
    result["dual_bound"] = race.dual_bound;
    result["gap"] = race.gap;
    result["solution"] = race.solution;
    result["winner"] = race.winner;
    result["run_time"] = race.run_time_s;
    py::list workers;
    for (std::size_t i = 0; i < race.workers.size(); ++i) {
        workers.append(worker_row(solved, i));
    }
    result["workers"] = workers;
    return result;
}

// Parses `args` as the executable's (the program name left out) and runs
// the race with the GIL released, on a thread of its own: this one wakes
// every `kSignalPoll` to run Python's signal handlers, and on an exception
// from one (Ctrl-C's KeyboardInterrupt) stops the race, waits for it and
// raises that exception.
py::dict solve(const std::vector<std::string>& args) {
    const std::vector<std::string_view> views(args.begin(), args.end());
    const auto cli = mip_concurrent::parse_args(views);
    if (!cli) {
        throw py::value_error(cli.error());
    }
    if (cli->help) {
        throw py::value_error("--help is the executable's; solve() takes no help flag");
    }
    std::stop_source stop;
    // The handler's exception, taken off this thread while the GIL is held,
    // so whatever the race then does cannot replace it.
    std::optional<py::error_already_set> interrupt;
    std::expected<CliRace, std::string> solved;
    {
        const py::gil_scoped_release release;
        auto race = std::async(std::launch::async, [&cli = *cli, stop] {
            return mip_concurrent::solve_cli(cli, stop);
        });
        while (race.wait_for(kSignalPoll) != std::future_status::ready) {
            const py::gil_scoped_acquire acquire;
            if (PyErr_CheckSignals() != 0) {
                interrupt.emplace();
                stop.request_stop();
                break;
            }
        }
        race.wait();
        if (!interrupt) {
            solved = race.get();
        }
    }
    if (interrupt) {
        throw std::move(*interrupt);
    }
    if (!solved) {
        throw std::runtime_error(solved.error());
    }
    // The executable's exit status 1 with a table: here the first error.
    if (mip_concurrent::all_mip_workers_failed(solved->configs, solved->race.workers)) {
        for (const mip_concurrent::WorkerResult& r : solved->race.workers) {
            if (r.kind == mip_concurrent::WorkerKind::kMip) {
                throw std::runtime_error("every HiGHS worker failed: " + r.detail);
            }
        }
    }
    return result_dict(*solved);
}

}  // namespace

PYBIND11_MODULE(_core, m) {
    m.doc() = "The race of mip-concurrent's command line; use mip_concurrent.solve.";
    m.def("solve", &solve, py::arg("args"),
          "Runs the race the executable runs for `args` (its flags, the model first) and returns "
          "its result as a dict. A usage error raises ValueError, an unusable model, config or "
          "log directory RuntimeError.");
    const mip_concurrent::GapLimits gaps;
    m.attr("default_mip_rel_gap") = gaps.relative;
    m.attr("default_mip_abs_gap") = gaps.absolute;
}
