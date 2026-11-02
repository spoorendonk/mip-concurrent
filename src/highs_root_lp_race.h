#pragma once

// Worker-adapter side: the side race of the root LP (#96, after cuOpt's root
// race; #93's plan).  IPX with crossover and CPU PDLP followed by IPX
// crossover each solve the original model's LP relaxation, LP presolve on, on
// a thread of its own, beside the seats' own dual simplex; the first to reach
// an optimal basis publishes it, in the original model's space, and the other
// stops.  Includes HiGHS.

#include "Highs.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace mip_concurrent {

// An optimal basis of the original model's LP relaxation and the solve that
// found it.
struct RootLpBasis {
    std::vector<HighsBasisStatus> col_status;
    std::vector<HighsBasisStatus> row_status;
    double objective = 0.0;
    std::string solver;  // "ipx" or "pdlp"
    // When the solve that found it ended.
    std::chrono::steady_clock::time_point at;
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
// `deadline` is each HiGHS run's time limit (presolve honours it, where the
// polls do not reach); max is none.
HighsModelStatus solve_root_lp_side(
    const HighsLp& relaxation, RootLpSolver solver, const std::function<bool()>& stop,
    RootLpSlot& slot,
    std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::time_point::max());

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
RootLpRaceEnd race_root_lp(
    const HighsLp& model, std::stop_token stop, RootLpSlot& slot,
    std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::time_point::max());

// The side race as a race runs it (#97): started on construction, on a thread
// of its own, over `model` (which must outlive it), for `seats` HiGHS seats;
// stopped once every seat is past its root, or by `finish`.  Owner: the race
// driver, whose thread alone constructs it and calls `finish`.  `slot` and
// `seat_past_root` are for any seat's thread: `waiting_` counts down with
// acq_rel, and the seat that takes it to zero requests the stop (jthread's
// stop request is thread-safe).
class RootLpSides {
public:
    // `deadline`: the race's, which the side solves' own time limits count
    // down to, so joining them never runs past it by more than a check.
    RootLpSides(const HighsLp& model, std::size_t seats,
                std::chrono::steady_clock::time_point deadline);
    RootLpSides(const RootLpSides&) = delete;
    RootLpSides& operator=(const RootLpSides&) = delete;
    RootLpSides(RootLpSides&&) = delete;
    RootLpSides& operator=(RootLpSides&&) = delete;
    ~RootLpSides() { finish(); }

    [[nodiscard]] const RootLpSlot& slot() const noexcept { return slot_; }
    // A seat is past its root; call once per seat.
    void seat_past_root() noexcept;
    // Stops the side race and joins it; the slot is then kReady or kEmpty.
    void finish() noexcept;

private:
    RootLpSlot slot_;
    std::atomic<std::size_t> waiting_;
    std::jthread thread_;
};

// One HiGHS seat's side of the side race (#97), on the seat's thread alone:
// `arm` sets its root basis hook (ready on the slot's publish, the slot's
// basis in the seat's rows, `order[r]` the model's row that is the seat's row
// r, empty for the model's order); `pass` tells `sides` once that the seat is
// past its root, and the destructor does if nothing did; `report` reads the
// hook back into the seat's result once its run has returned.
class SeatRootLp {
public:
    SeatRootLp(RootLpSides& sides, std::vector<HighsInt> order)
        : sides_(sides), order_(std::move(order)) {}
    SeatRootLp(const SeatRootLp&) = delete;
    SeatRootLp& operator=(const SeatRootLp&) = delete;
    SeatRootLp(SeatRootLp&&) = delete;
    SeatRootLp& operator=(SeatRootLp&&) = delete;
    ~SeatRootLp() { pass(); }

    void arm(Highs& highs) const;
    void pass() noexcept;
    // Whether the seat took the basis and its root LP's iterations (when a
    // root LP polled the hook), and when it passed its root.
    void report(const Highs& highs, std::optional<bool>& taken,
                std::optional<std::int64_t>& iterations,
                std::optional<std::chrono::steady_clock::time_point>& passed);

private:
    RootLpSides& sides_;
    std::vector<HighsInt> order_;
    std::optional<std::chrono::steady_clock::time_point> passed_;
};

}  // namespace mip_concurrent
