#include "highs_root_lp_race.h"

#include "highs_run.h"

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
                                    const std::function<bool()>& stop, RootLpSlot& slot) {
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
        point.dual_valid = false;
        (void)highs.crossover(point);
        status = highs.getModelStatus();
        // Crossover from a primal point alone ends imprecise (kUnknown) with
        // a valid basis: the simplex cleans it up from there, as HiGHS does
        // after an imprecise IPM.
        if (status != HighsModelStatus::kOptimal && highs.getBasis().valid && !poll() &&
            set_option(highs, "solver", kSimplexString)) {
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
                            .solver = solver == RootLpSolver::kIpx ? "ipx" : "pdlp"});
    }
    return status;
}

RootLpRaceEnd race_root_lp(const HighsLp& model, std::stop_token stop, RootLpSlot& slot) {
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
    {
        const std::jthread ipx(
            [&] { end.ipx = solve_root_lp_side(relaxation, RootLpSolver::kIpx, stopped, slot); });
        const std::jthread pdlp(
            [&] { end.pdlp = solve_root_lp_side(relaxation, RootLpSolver::kPdlp, stopped, slot); });
    }
    return end;
}

}  // namespace mip_concurrent
