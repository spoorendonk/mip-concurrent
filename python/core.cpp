// mip_concurrent._core: the C++ entry point for Python.  The public API is the
// package's `solve` (python/mip_concurrent/__init__.py), which hands this
// module its keywords; each fills the `Options` field its flag sets, with no
// round trip through the command line.

#include "api.h"
#include "cli.h"
#include "Highs.h"
#include "highs_api.h"

#include <algorithm>
#include <chrono>
#include <climits>
#include <cstddef>
#include <cstdio>
#include <expected>
#include <format>
#include <functional>
#include <future>
#include <mutex>
#include <optional>
#include <print>
#include <pybind11/pybind11.h>
#include <pybind11/stl.h>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace py = pybind11;

namespace {

using mip_concurrent::Options;

// How often the waiting thread takes the GIL to run Python's signal handlers
// and hand new incumbents to the caller's callable: the latency of Ctrl-C and
// of that callable, not of the race's own end.
constexpr std::chrono::milliseconds kSignalPoll{100};

// What a keyword's value did: set its field, or an error naming its flag.
using Set = std::expected<void, std::string>;

// The keywords' own state while they are read: `--integer-bounds-only` is
// checked against bound sharing once every keyword is in, as the command
// line checks it.
struct Reading {
    Options options;
    bool integers_only = false;
};

// One keyword: its flag's name with underscores, and what it sets from a
// value that is neither None nor False.
struct Keyword {
    std::string_view name;
    std::function<Set(Reading&, std::string_view flag, py::handle value)> set;
};

std::string flag_of(std::string_view keyword) {
    std::string flag = "--";
    for (const char c : keyword) {
        flag += c == '_' ? '-' : c;
    }
    return flag;
}

// `value` as Python shows it, for an error message.
std::string describe(py::handle value) {
    return py::repr(value).cast<std::string>();
}

// `value` as an integer, as `operator.index` takes it (a numpy integer too),
// or nothing; never a bool, a float or text.  `value_keyword` refuses a
// Python bool first.
std::optional<py::int_> as_integer(py::handle value) {
    if (PyIndex_Check(value.ptr()) == 0) {
        return std::nullopt;
    }
    PyObject* index = PyNumber_Index(value.ptr());
    if (index == nullptr) {
        PyErr_Clear();
        return std::nullopt;
    }
    return py::reinterpret_steal<py::int_>(index);
}

// `value` as a number, through its `__float__` or `__index__` (a numpy
// scalar too), or nothing; never text, which has neither.
std::optional<double> as_number(py::handle value) {
    const double number = PyFloat_AsDouble(value.ptr());
    if (number == -1.0 && PyErr_Occurred() != nullptr) {
        PyErr_Clear();
        return std::nullopt;
    }
    return number;
}

// A switch: True sets it, as its flag alone does.
template <typename F>
Keyword switch_keyword(std::string_view name, F apply) {
    return {name, [apply](Reading& reading, std::string_view flag, py::handle value) -> Set {
                if (!py::isinstance<py::bool_>(value)) {
                    return std::unexpected(std::format("{} is a switch: True or False, got {}",
                                                       flag, describe(value)));
                }
                apply(reading);
                return {};
            }};
}

// An option with a value, which `parse` turns into its field; True is its
// flag without the value.
template <typename F>
Keyword value_keyword(std::string_view name, F parse) {
    return {name, [parse](Reading& reading, std::string_view flag, py::handle value) -> Set {
                if (py::isinstance<py::bool_>(value)) {
                    return std::unexpected(std::format("{} is no switch and needs a value", flag));
                }
                return parse(reading, flag, value);
            }};
}

// A number into the field `field` returns; its range is `validate`'s.
template <typename F>
Keyword number_keyword(std::string_view name, F field) {
    return value_keyword(
        name, [field](Reading& reading, std::string_view flag, py::handle value) -> Set {
            const std::optional<double> number = as_number(value);
            if (!number) {
                return std::unexpected(
                    std::format("{} needs a number, got {}", flag, describe(value)));
            }
            field(reading.options) = *number;
            return {};
        });
}

// An integer of at least `min` into the field `field` returns.
template <typename F>
Keyword count_keyword(std::string_view name, std::size_t min, F field) {
    return value_keyword(
        name, [field, min](Reading& reading, std::string_view flag, py::handle value) -> Set {
            const auto refused = [&] {
                return std::unexpected(std::format("{} must be an integer of at least {}, got {}",
                                                   flag, min, describe(value)));
            };
            const std::optional<py::int_> count = as_integer(value);
            if (!count || *count < py::int_(min)) {
                return refused();
            }
            try {
                field(reading.options) = count->cast<std::size_t>();
            } catch (const py::cast_error&) {
                return refused();
            }
            return {};
        });
}

// A path or text (`os.fspath`) into the field `field` returns.
template <typename F>
Keyword text_keyword(std::string_view name, F field) {
    return value_keyword(
        name, [field](Reading& reading, std::string_view flag, py::handle value) -> Set {
            py::object text;
            try {
                text = py::module_::import("os").attr("fspath")(value);
            } catch (const py::error_already_set&) {
                text = py::none();
            }
            if (!py::isinstance<py::str>(text)) {
                return std::unexpected(
                    std::format("{} needs a path or text, got {}", flag, describe(value)));
            }
            field(reading.options) = text.cast<std::string>();
            return {};
        });
}

// One of `choices`, by name, into the field `field` returns.
template <typename E, typename F>
Keyword choice_keyword(std::string_view name, std::vector<std::pair<std::string_view, E>> choices,
                       std::string_view listed, F field) {
    return value_keyword(
        name, [=](Reading& reading, std::string_view flag, py::handle value) -> Set {
            if (py::isinstance<py::str>(value)) {
                const auto text = value.cast<std::string>();
                for (const auto& [choice, setting] : choices) {
                    if (text == choice) {
                        field(reading.options) = setting;
                        return {};
                    }
                }
            }
            return std::unexpected(
                std::format("{} must be one of {}, got {}", flag, listed, describe(value)));
        });
}

// Every keyword, one per flag of the command line but `--help` and
// `--version`, each setting what its flag sets (`cli.cpp`'s `set_switch` and
// `set_option`).  The suite checks the names against the executable's
// `--help`.
const std::vector<Keyword>& keywords() {
    using mip_concurrent::BoundSharing;
    using mip_concurrent::DualConfinement;
    using mip_concurrent::HeuristicRestart;
    using mip_concurrent::RootLpRace;
    static const std::vector<Keyword> table{
        number_keyword("time_limit", [](Options& o) -> double& { return o.time_limit_s; }),
        count_keyword("threads", 1, [](Options& o) -> std::size_t& { return o.threads; }),
        count_keyword("seat_threads", 1, [](Options& o) -> std::size_t& { return o.seat_threads; }),
        number_keyword("memory_limit",
                       [](Options& o) -> double& { return o.memory_limit_mb.emplace(); }),
        value_keyword("seed",
                      [](Reading& reading, std::string_view flag, py::handle value) -> Set {
                          const std::optional<py::int_> seed = as_integer(value);
                          if (seed && *seed >= py::int_(0) && *seed <= py::int_(INT_MAX)) {
                              reading.options.seed = seed->cast<int>();
                              return {};
                          }
                          return std::unexpected(
                              std::format("{} must be an integer from 0 to {}, got {}", flag,
                                          INT_MAX, describe(value)));
                      }),
        text_keyword("config", [](Options& o) -> std::string& { return o.config_path; }),
        text_keyword("log_dir", [](Options& o) -> std::string& { return o.log_dir; }),
        text_keyword("solution_file", [](Options& o) -> std::string& { return o.solution_file; }),
        text_keyword("solution_dir", [](Options& o) -> std::string& { return o.solution_dir; }),
        number_keyword("mip_rel_gap", [](Options& o) -> double& { return o.gaps.relative; }),
        number_keyword("mip_abs_gap", [](Options& o) -> double& { return o.gaps.absolute; }),
        switch_keyword("no_heuristics", [](Reading& r) { r.options.no_heuristics = true; }),
        switch_keyword("early_fj", [](Reading& r) { r.options.early_fj = true; }),
        switch_keyword("no_exchange",
                       [](Reading& r) {
                           r.options.solution_exchange = false;
                           r.options.bound_sharing = BoundSharing::kOff;
                       }),
        switch_keyword("no_solution_exchange",
                       [](Reading& r) { r.options.solution_exchange = false; }),
        switch_keyword("no_bound_sharing",
                       [](Reading& r) { r.options.bound_sharing = BoundSharing::kOff; }),
        switch_keyword("no_bound_exchange",
                       [](Reading& r) { r.options.bound_sharing = BoundSharing::kOff; }),
        switch_keyword("integer_bounds_only", [](Reading& r) { r.integers_only = true; }),
        switch_keyword("bound_import_any", [](Reading& r) { r.options.bound_import_any = true; }),
        switch_keyword("confine_dual_reductions",
                       [](Reading& r) { r.options.dual_confinement = DualConfinement::kAll; }),
        switch_keyword("dual_worker_import_only",
                       [](Reading& r) { r.options.dual_worker_exports = false; }),
        count_keyword("import_tries", 0, [](Options& o) -> std::size_t& { return o.import_tries; }),
        switch_keyword("repair_imports", [](Reading& r) { r.options.repair_imports = true; }),
        switch_keyword("no_permute_rows", [](Reading& r) { r.options.permute_rows = false; }),
        switch_keyword("no_seat_local_search",
                       [](Reading& r) { r.options.seat_local_search = false; }),
        switch_keyword("no_local_mip_violation_patience",
                       [](Reading& r) { r.options.local_mip_violation_patience = false; }),
        switch_keyword("dfs_seats", [](Reading& r) { r.options.dfs_seats = true; }),
        switch_keyword("no_heuristic_presolve",
                       [](Reading& r) { r.options.heuristics.local_search_presolve = false; }),
        switch_keyword("crossover_restarts",
                       [](Reading& r) { r.options.heuristics.crossover_restarts = true; }),
        switch_keyword("no_lns_least_violated_start",
                       [](Reading& r) { r.options.heuristics.lns_least_violated_start = false; }),
        number_keyword("lns_time_limit",
                       [](Options& o) -> double& { return o.heuristics.lns_time_limit_s; }),
        number_keyword("lns_min_improve",
                       [](Options& o) -> double& { return o.heuristics.lns_min_improve; }),
        switch_keyword("lns_live_cutoff",
                       [](Reading& r) { r.options.heuristics.lns_live_cutoff = true; }),
        switch_keyword("lns_extended_operators",
                       [](Reading& r) { r.options.heuristics.lns_extended_operators = true; }),
        switch_keyword("no_lns_pool_bounds",
                       [](Reading& r) { r.options.heuristics.lns_pool_bounds = false; }),
        number_keyword("fj_effort", [](Options& o) -> double& { return o.heuristics.fj_effort; }),
        number_keyword("fj_patience",
                       [](Options& o) -> double& { return o.heuristics.fj_patience; }),
        number_keyword("local_mip_effort",
                       [](Options& o) -> double& { return o.heuristics.local_mip_effort; }),
        number_keyword("local_mip_patience",
                       [](Options& o) -> double& { return o.heuristics.local_mip_patience; }),
        choice_keyword<HeuristicRestart>(
            "local_mip_restart",
            {{"default", HeuristicRestart::kDefault},
             {"best", HeuristicRestart::kBest},
             {"hybrid", HeuristicRestart::kHybrid}},
            "default, best and hybrid",
            [](Options& o) -> HeuristicRestart& { return o.heuristics.local_mip_restart; }),
        switch_keyword("local_mip_restart_weights",
                       [](Reading& r) { r.options.heuristics.local_mip_restart_weights = true; }),
        choice_keyword<RootLpRace>(
            "root_lp_race",
            {{"off", RootLpRace::kOff}, {"on", RootLpRace::kOn}, {"auto", RootLpRace::kAuto}},
            "off, on and auto",
            [](Options& o) -> RootLpRace& { return o.heuristics.root_lp_race; }),
        number_keyword(
            "root_lp_race_min_nonzeros",
            [](Options& o) -> double& { return o.heuristics.root_lp_race_min_nonzeros; }),
    };
    return table;
}

// `kwargs` as the race's options, checked as the command line checks its
// flags: None or False leaves a keyword out, whatever its name, as it leaves
// out its flag.
Set fill_options(const py::dict& kwargs, Options& options) {
    Reading reading;
    for (const auto& [key, value] : kwargs) {
        if (value.is_none() || (py::isinstance<py::bool_>(value) && !value.cast<bool>())) {
            continue;
        }
        const auto name = key.cast<std::string>();
        const std::string flag = flag_of(name);
        if (name == "help" || name == "version") {
            return std::unexpected(
                std::format("{} is the executable's; solve() takes no such flag", flag));
        }
        const auto& table = keywords();
        const auto keyword = std::ranges::find(table, name, &Keyword::name);
        if (keyword == table.end()) {
            return std::unexpected(std::format("unknown option '{}'", flag));
        }
        if (auto set = keyword->set(reading, flag, value); !set) {
            return set;
        }
    }
    if (reading.integers_only) {
        if (reading.options.bound_sharing == mip_concurrent::BoundSharing::kOff) {
            return std::unexpected(
                "--integer-bounds-only shares bounds, which --no-bound-sharing and --no-exchange "
                "turn off");
        }
        reading.options.bound_sharing = mip_concurrent::BoundSharing::kIntegers;
    }
    if (auto valid = mip_concurrent::validate(reading.options); !valid) {
        return valid;
    }
    options = std::move(reading.options);
    return {};
}

py::dict result_dict(const mip_concurrent::Result& result) {
    py::dict dict;
    dict["status"] = std::string(mip_concurrent::to_string(result.status));
    dict["reason"] = std::string(mip_concurrent::to_string(result.reason));
    dict["objective"] = result.objective;
    dict["dual_bound"] = result.dual_bound;
    dict["gap"] = result.gap;
    dict["solution"] = result.solution;
    dict["winner"] = result.winner;
    dict["winner_seat"] = result.winner_seat;
    dict["run_time"] = result.run_time_s;
    py::list workers;
    for (std::size_t i = 0; i < result.workers.size(); ++i) {
        const mip_concurrent::WorkerRow& r = result.workers[i];
        py::dict row;
        row["worker"] = i;
        row["seat"] = r.seat;
        row["status"] = std::string(mip_concurrent::to_string(r.status));
        row["primal_bound"] = r.primal_bound;
        row["dual_bound"] = r.dual_bound;
        row["run_time"] = r.run_time_s;
        row["published"] = r.published;
        row["imported"] = r.imported;
        row["rejected"] = r.rejected;
        row["detail"] = r.detail;
        workers.append(row);
    }
    dict["workers"] = workers;
    py::list trace;
    for (const mip_concurrent::Incumbent& entry : result.trace) {
        trace.append(py::make_tuple(entry.time_s, entry.objective, entry.worker, entry.source));
    }
    dict["trace"] = trace;
    return dict;
}

// The race's incumbents not yet handed to the caller's callable.  Owned by
// `solve`; the race's `on_incumbent` appends under `mutex` from whichever
// thread found one, and the waiting thread takes the entries under it.
struct IncumbentQueue {
    std::mutex mutex;
    std::vector<mip_concurrent::Incumbent> entries;
};

// Hands `queue`'s entries to `callable` in order, with the GIL held; an
// exception from it is kept in `raised` and the rest are dropped.
void deliver(IncumbentQueue& queue, const py::object& callable,
             std::optional<py::error_already_set>& raised) {
    std::vector<mip_concurrent::Incumbent> entries;
    {
        const std::scoped_lock lock(queue.mutex);
        entries.swap(queue.entries);
    }
    for (const mip_concurrent::Incumbent& entry : entries) {
        try {
            callable(entry.time_s, entry.objective, entry.worker, entry.source);
        } catch (py::error_already_set& error) {
            raised.emplace(std::move(error));
            return;
        }
    }
}

// Reads `model_path` and races it with the options `kwargs` give, the GIL
// released, on a thread of its own: this one wakes every `kSignalPoll` to run
// Python's signal handlers and hand new incumbents to `on_incumbent` (a
// callable of time, objective, worker and source, or None).  On an exception from
// either (Ctrl-C's KeyboardInterrupt) it stops the race, waits for it and
// raises that exception.
py::dict solve(const std::string& model_path, const py::dict& kwargs,
               const py::object& on_incumbent) {
    Options options;
    if (auto filled = fill_options(kwargs, options); !filled) {
        throw py::value_error(filled.error());
    }
    IncumbentQueue queue;
    // The setup's warnings on stderr, as the executable writes them.
    mip_concurrent::Callbacks callbacks{.on_incumbent = {}, .on_log = [](std::string_view message) {
                                            std::println(stderr, "{}", message);
                                        }};
    if (!on_incumbent.is_none()) {
        callbacks.on_incumbent = [&queue](const mip_concurrent::Incumbent& entry) {
            const std::scoped_lock lock(queue.mutex);
            queue.entries.push_back(entry);
        };
    }
    std::stop_source stop;
    // The exception to raise, taken off this thread while the GIL is held, so
    // whatever the race then does cannot replace it.
    std::optional<py::error_already_set> raised;
    std::expected<mip_concurrent::Result, std::string> solved;
    {
        const py::gil_scoped_release release;
        auto race = std::async(
            std::launch::async,
            [&, token = stop.get_token()] -> std::expected<mip_concurrent::Result, std::string> {
                Highs highs;
                highs.setOptionValue("output_flag", false);
                if (highs.readModel(model_path) == HighsStatus::kError) {
                    return std::unexpected(std::format("cannot read model '{}'", model_path));
                }
                return mip_concurrent::solve(highs, options, token, callbacks);
            });
        while (race.wait_for(kSignalPoll) != std::future_status::ready) {
            const py::gil_scoped_acquire acquire;
            if (PyErr_CheckSignals() != 0) {
                raised.emplace();
            } else if (!on_incumbent.is_none()) {
                deliver(queue, on_incumbent, raised);
            }
            if (raised) {
                stop.request_stop();
                break;
            }
        }
        race.wait();
        if (!raised) {
            solved = race.get();
        }
    }
    if (!raised && !on_incumbent.is_none()) {
        deliver(queue, on_incumbent, raised);
    }
    if (raised) {
        throw std::move(*raised);
    }
    if (!solved) {
        throw std::runtime_error(solved.error());
    }
    // A race that ended in error, every HiGHS worker failed before the time
    // limit: the executable's exit status 1 with a table, here the first
    // worker's error.  `Result` names no worker's kind, so it may be a
    // heuristic worker's.
    if (solved->status == mip_concurrent::RaceStatus::kError) {
        const auto failed = std::ranges::find(solved->workers, mip_concurrent::WorkerStatus::kError,
                                              &mip_concurrent::WorkerRow::status);
        throw std::runtime_error("every HiGHS worker failed" +
                                 (failed == solved->workers.end() ? "" : ": " + failed->detail));
    }
    return result_dict(*solved);
}

std::vector<std::string_view> keyword_names() {
    std::vector<std::string_view> names;
    names.reserve(keywords().size());
    for (const Keyword& keyword : keywords()) {
        names.push_back(keyword.name);
    }
    return names;
}

}  // namespace

PYBIND11_MODULE(_core, m) {
    m.doc() = "mip-concurrent's C++ entry point; use mip_concurrent.solve.";
    m.def("solve", &solve, py::arg("model_path"), py::arg("options"), py::arg("on_incumbent"),
          "Races the model file at `model_path` with `options`, the executable's flags as "
          "keywords, and returns its result as a dict; `on_incumbent`, unless None, is called "
          "with each new incumbent's time, objective, worker and source. An option the executable "
          "refuses raises ValueError, an unusable model, config or log directory, or a race "
          "whose every HiGHS worker failed, RuntimeError.");
    m.attr("keywords") = keyword_names();
    const mip_concurrent::GapLimits gaps;
    m.attr("default_mip_rel_gap") = gaps.relative;
    m.attr("default_mip_abs_gap") = gaps.absolute;
}
