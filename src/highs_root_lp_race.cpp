#include "highs_root_lp_race.h"

#include "highs_run.h"

#include <algorithm>
#include <thread>
#include <utility>

namespace mip_concurrent {

bool RootLpSlot::publish(RootLpBasis basis) {
    State open = State::kOpen;
    if (!state_.compare_exchange_strong(open, State::kClaimed, std::memory_order_acq_rel)) {
        return false;
    }
    basis_ = std::move(basis);
    state_.store(State::kReady, std::memory_order_release);
    return true;
}

void RootLpSlot::close() noexcept {
    State open = State::kOpen;
    (void)state_.compare_exchange_strong(open, State::kEmpty, std::memory_order_acq_rel);
}

namespace {

// What is left of `deadline` as `highs`' time limit; nothing for none.
bool limit_to(Highs& highs, std::chrono::steady_clock::time_point deadline) {
    if (deadline == std::chrono::steady_clock::time_point::max()) {
        return true;
    }
    const double left =
        std::chrono::duration<double>(deadline - std::chrono::steady_clock::now()).count();
    return set_option(highs, "time_limit", std::max(left, 0.0)).has_value();
}

std::expected<void, std::string> configure(Highs& highs, RootLpSolver solver) {
    return set_option(highs, "output_flag", false)
        .and_then([&] { return set_option(highs, "threads", HighsInt{1}); })
        .and_then([&] { return set_option(highs, "parallel", kHighsOffString); })
        .and_then([&] { return set_option(highs, "presolve", kHighsOnString); })
        .and_then([&] {
            return set_option(highs, "solver",
                              solver == RootLpSolver::kIpx ? kIpxString : kPdlpString);
        })
        .and_then([&] { return set_option(highs, "run_crossover", kHighsOnString); });
}

}  // namespace

HighsModelStatus solve_root_lp_side(const HighsLp& relaxation, RootLpSolver solver,
                                    const std::function<bool()>& stop, RootLpSlot& slot,
                                    std::chrono::steady_clock::time_point deadline) {
    // Latched: HiGHS polls once more after a true answer on some paths, and
    // the status below must know whether a poll ended the solve.
    bool stopped = false;
    const std::function<bool()> poll = [&] {
        stopped = stopped || stop() || slot.claimed();
        return stopped;
    };
    Highs highs;
    if (!configure(highs, solver) || highs.passModel(relaxation) == HighsStatus::kError) {
        return HighsModelStatus::kSolveError;
    }
    if (!limit_to(highs, deadline)) {
        return HighsModelStatus::kSolveError;
    }
    highs.setStopPoll(&poll);
    (void)highs.run();
    HighsModelStatus status = highs.getModelStatus();
    // PDLP gives no basis (unless presolve solved the LP): IPX crossover
    // from its point does, polling the same stop.  From the primal point
    // alone: IPX refuses a starting point whose duals break their sign
    // conditions (its error 105), which PDLP's, optimal only to its
    // tolerance, do (egout's do).  PDLP's kUnknown, an optimal answer HiGHS
    // demotes on its own tolerance check (gesa2's large costs), is a point
    // as good to start from.
    // Polled afresh before each further step: presolve and postsolve are not
    // polled, and a slot claimed meanwhile makes the step wasted work.
    if (solver == RootLpSolver::kPdlp &&
        (status == HighsModelStatus::kOptimal || status == HighsModelStatus::kUnknown) &&
        highs.getSolution().value_valid && !highs.getBasis().valid && !poll()) {
        HighsSolution point = highs.getSolution();
        (void)limit_to(highs, deadline);
        point.dual_valid = false;
        (void)highs.crossover(point);
        status = highs.getModelStatus();
        // Crossover from a primal point alone ends imprecise (kUnknown) with
        // a valid basis: the simplex cleans it up from there, as HiGHS does
        // after an imprecise IPM.
        if (status != HighsModelStatus::kOptimal && highs.getBasis().valid && !poll() &&
            set_option(highs, "solver", kSimplexString) && limit_to(highs, deadline)) {
            (void)highs.run();
            status = highs.getModelStatus();
        }
    }
    highs.setStopPoll(nullptr);
    if (stopped || stop()) {
        return HighsModelStatus::kInterrupt;
    }
    const HighsBasis& basis = highs.getBasis();
    if (status == HighsModelStatus::kOptimal && basis.valid) {
        (void)slot.publish({.col_status = basis.col_status,
                            .row_status = basis.row_status,
                            .objective = highs.getInfo().objective_function_value,
                            .solver = solver == RootLpSolver::kIpx ? "ipx" : "pdlp",
                            .at = std::chrono::steady_clock::now()});
    }
    return status;
}

RootLpRaceEnd race_root_lp(const HighsLp& model, std::stop_token stop, RootLpSlot& slot,
                           std::chrono::steady_clock::time_point deadline) {
    HighsLp relaxation = model;
    relaxation.integrality_.clear();
    const std::function<bool()> stopped = [&stop] { return stop.stop_requested(); };
    // Closes the slot on every way out, a thread that failed to start included,
    // after both solves are joined (the block below ends first).
    struct Closer {
        RootLpSlot& slot;
        ~Closer() { slot.close(); }
    } const closer{slot};
    RootLpRaceEnd end;
    // A side solve that throws (bad_alloc on a model near the memory limit)
    // ends as a solve error: the seats solve their own root LP instead.
    const auto side = [&](RootLpSolver solver) noexcept {
        try {
            return solve_root_lp_side(relaxation, solver, stopped, slot, deadline);
        } catch (...) {
            return HighsModelStatus::kSolveError;
        }
    };
    {
        const std::jthread ipx([&] { end.ipx = side(RootLpSolver::kIpx); });
        const std::jthread pdlp([&] { end.pdlp = side(RootLpSolver::kPdlp); });
    }
    return end;
}

RootLpSides::RootLpSides(const HighsLp& model, std::size_t seats,
                         std::chrono::steady_clock::time_point deadline)
    : waiting_(seats), thread_([this, &model, deadline](std::stop_token stop) noexcept {
          // The side race is optional: a copy of the model or a thread that
          // fails to start closes the slot instead of ending the process.
          try {
              race_root_lp(model, std::move(stop), slot_, deadline);
          } catch (...) {
              slot_.close();
          }
      }) {}

void RootLpSides::seat_past_root() noexcept {
    if (waiting_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        thread_.request_stop();
    }
}

void RootLpSides::finish() noexcept {
    if (thread_.joinable()) {
        thread_.request_stop();
        thread_.join();
    }
}

void SeatRootLp::arm(Highs& highs) const {
    const RootLpSlot& slot = sides_.slot();
    highs.setRootBasisHook({.ready = [&slot] { return slot.state() == RootLpSlot::State::kReady; },
                            .take =
                                [&slot, this](std::vector<HighsBasisStatus>& col_status,
                                              std::vector<HighsBasisStatus>& row_status) {
                                    // The patch calls `take` only after `ready`; checked
                                    // again so a later caller cannot read a basis still
                                    // being written.
                                    if (slot.state() != RootLpSlot::State::kReady) {
                                        return false;
                                    }
                                    const RootLpBasis& basis = slot.basis();
                                    col_status = basis.col_status;
                                    if (order_.empty()) {
                                        row_status = basis.row_status;
                                        return true;
                                    }
                                    row_status.clear();
                                    row_status.reserve(order_.size());
                                    for (const HighsInt r : order_) {
                                        row_status.push_back(
                                            basis.row_status[static_cast<std::size_t>(r)]);
                                    }
                                    return true;
                                }});
}

void SeatRootLp::pass() noexcept {
    if (!passed_) {
        passed_ = std::chrono::steady_clock::now();
        sides_.seat_past_root();
    }
}

void SeatRootLp::report(const Highs& highs, std::optional<bool>& taken,
                        std::optional<std::int64_t>& iterations,
                        std::optional<std::chrono::steady_clock::time_point>& passed) {
    pass();
    passed = passed_;
    if (const HighsRootBasisHook& hook = highs.getRootBasisHook(); hook.armed > 0) {
        taken = hook.taken > 0;
        iterations = hook.lp_iterations;
    }
}

}  // namespace mip_concurrent
