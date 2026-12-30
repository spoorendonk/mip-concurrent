#pragma once

// The race's incumbent trace: each improvement of the race's best objective,
// when it happened and which worker made it.  What a primal integral is
// computed from.  Engine-free, like the race.

#include "api.h"
#include "original_model.h"

#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <vector>

namespace mip_concurrent {

class SolutionFiles;

// Shared state.  Owned by the race driver, which outlives every worker
// thread.  Written by whichever thread improves the race's best objective:
// with exchange, the publisher whose publish the pool counted a new best
// (`ExchangePool`), so every entry is a solution the pool checked; without
// it, each HiGHS worker on a new incumbent of its own.  Read by the driver
// while the workers run (`since`) and once every one has joined (`finish`).
//
// `mutex_` guards `entries_`.  It is taken only on an improvement, which is
// rare next to anything else a worker does, and held for one comparison, one
// clock read and one push_back into reserved storage; no I/O.  Comparing and
// reading the clock under the lock makes the trace improving in objective
// and non-decreasing in time whatever order concurrent improvements arrive
// in: one that arrives after a better one is dropped.  `on_record_`, when
// set, is called with each entry right after its append, under the same
// lock, so it sees the entries in the trace's order (`Callbacks::on_incumbent`
// is the caller's contract); it is set at construction and only read after.
// `files_`, when set, is handed each entry's solution under the same lock, so
// its files are numbered and queued in the trace's order (`SolutionFiles`).
class IncumbentTrace {
public:
    using Clock = std::chrono::steady_clock;
    using OnRecord = std::function<void(const Incumbent&)>;

    // `start` is the race's start, which every entry's time counts from.
    // `on_record`, when set, is called with each entry the trace keeps;
    // `files`, when set, outlives this and is posted each entry's solution.
    IncumbentTrace(OriginalModel::Sense sense, Clock::time_point start, OnRecord on_record = {},
                   SolutionFiles* files = nullptr);

    IncumbentTrace(const IncumbentTrace&) = delete;
    IncumbentTrace& operator=(const IncumbentTrace&) = delete;

    // Records `objective`, found by `worker` through `source`
    // (`Incumbent::source`), if it beats the last entry in
    // the model's sense by more than `kImportMargin`: one within it is the
    // last entry found again, whose time and finder the trace keeps.
    // `solution`, the vector of `objective` in the original model's space,
    // goes to the solution files with the entry; one without it gets no file.
    // Thread-safe.
    void record(std::size_t worker, double objective, char source = kUnknownSource,
                std::shared_ptr<const std::vector<double>> solution = {});

    // Whether `record` hands its solutions to files: a caller holding only a
    // pointer to its vector need copy it otherwise.
    [[nodiscard]] bool keeps_solutions() const { return files_ != nullptr; }

    // Copies of the entries from the `first`-th on, so far; empty when there
    // are none.  Thread-safe.  An entry's time is read under the lock this
    // takes, so one a later call returns is no earlier than a clock read
    // before this call.
    [[nodiscard]] std::vector<Incumbent> since(std::size_t first) const;

    // The trace, once no thread records any more.  `objective` and `winner`
    // are the race's reported result.  When the reported objective beats the
    // last entry, by the margin `record` takes, it is appended at the current
    // time: the race may report a worker's own final solution that no publish
    // ranked, a pool refusal or a solution HiGHS never passed through its
    // callback, so its source is unknown.  `solution`, the reported one, goes
    // to the solution files with that entry, as in `record`.  Otherwise
    // nothing is appended and no file written: with exchange the last entry
    // is then the reported objective up to the margin, found again perhaps
    // as another vector; without it, the entry can also be better, one the
    // race's check refused.  Without a winner nothing is appended.
    [[nodiscard]] std::vector<Incumbent> finish(double objective, std::optional<std::size_t> winner,
                                                std::span<const double> solution = {});

private:
    // Minimisation form, so lower is better in either sense.
    [[nodiscard]] double key(double objective) const { return sense_ * objective; }
    // Appends under `mutex_`, which the caller holds, then `notify` and
    // posts `solution` to `files_`.
    void append_locked(std::size_t worker, double objective, char source,
                       std::shared_ptr<const std::vector<double>> solution);
    // Calls `on_record_` with `entry`; a throwing callback terminates rather
    // than unwinding through a worker's publish.
    void notify(const Incumbent& entry) const;

    const double sense_;
    const Clock::time_point start_;
    const OnRecord on_record_;
    SolutionFiles* const files_;
    mutable std::mutex mutex_;
    std::vector<Incumbent> entries_;
};

}  // namespace mip_concurrent
