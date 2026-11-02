#pragma once

// Worker-adapter side: the side race of the root LP (#96, after cuOpt's root
// race; #93's plan).  IPX with crossover and CPU PDLP followed by IPX
// crossover each solve the original model's LP relaxation, LP presolve on, on
// a thread of its own, beside the seats' own dual simplex; the first to reach
// an optimal basis publishes it, in the original model's space, and the other
// stops.  Includes HiGHS.

#include "Highs.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <stop_token>
#include <string>
#include <vector>

namespace mip_concurrent {

// An optimal basis of the original model's LP relaxation and the solve that
// found it.
struct RootLpBasis {
    std::vector<HighsBasisStatus> col_status;
    std::vector<HighsBasisStatus> row_status;
    double objective = 0.0;
    std::string solver;  // "ipx" or "pdlp"
};

// The side race's result, published at most once.  Owner: whoever runs the race; it outlives the
// race and every reader.  Writer: the side solve whose `publish` moves `state_` from kOpen to
// kClaimed (an acq_rel compare-exchange, so exactly one wins), which then fills `basis_` and
// stores kReady (release); or the race's runner, whose `close` moves kOpen to kEmpty (acq_rel
// compare-exchange) once both solves have ended without one.  Readers, on any thread: `state` loads
// acquire, so after kReady `basis_` is complete and never written again.
class RootLpSlot {
public:
    enum class State : std::uint8_t {
        kOpen,     // no solve has finished yet
        kClaimed,  // a solve is writing its basis
        kReady,    // `basis()` is the result
        kEmpty,    // the race ended without one
    };

    [[nodiscard]] State state() const noexcept { return state_.load(std::memory_order_acquire); }
    // True once a solve has claimed the slot: the other stops.
    [[nodiscard]] bool claimed() const noexcept { return state() != State::kOpen; }
    // The result; only after `state()` returned kReady.
    [[nodiscard]] const RootLpBasis& basis() const noexcept { return basis_; }

    // Publishes `basis` if no solve has claimed the slot; false, and nothing changed, otherwise.
    bool publish(RootLpBasis basis);
    // Marks the race ended: kEmpty unless a basis was published.
    void close() noexcept;

private:
    std::atomic<State> state_{State::kOpen};
    RootLpBasis basis_;
};

enum class RootLpSolver : std::uint8_t { kIpx, kPdlp };

// One side solve of `relaxation` (an LP) by `solver`, one thread, LP presolve on: IPX with
// crossover, or PDLP and then IPX crossover from its point.  `stop` and `slot.claimed()` are polled
// at the solver's bailout checks (not in presolve or postsolve); the solve publishes its basis to
// `slot` if it reaches an optimal model status with a valid basis and `stop` is false at its end.
// Returns its model status, kInterrupt when either poll ended it or `stop` held at its end.
HighsModelStatus solve_root_lp_side(const HighsLp& relaxation, RootLpSolver solver,
                                    const std::function<bool()>& stop, RootLpSlot& slot);

// How each side solve of a race ended.  Each field is written by its side's thread alone and read
// by the race's caller after `race_root_lp` has joined both, which orders the two.
struct RootLpRaceEnd {
    HighsModelStatus ipx = HighsModelStatus::kNotset;
    HighsModelStatus pdlp = HighsModelStatus::kNotset;
};

// The side race on `model`'s LP relaxation: both side solves, each on a thread of its own, until
// both have ended; then `slot` is closed.  `stop` ends both; the caller requests it when the race
// is over for it (the MIP's own stop, or every seat past its root).  `model` has no semi-continuous
// or semi-integer column (`to_original_model` refuses them): dropping its integrality would turn
// such a column's {0} ∪ [l, u] into [l, u], which is no relaxation.
RootLpRaceEnd race_root_lp(const HighsLp& model, std::stop_token stop, RootLpSlot& slot);

}  // namespace mip_concurrent
