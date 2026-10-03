#pragma once

// Worker-adapter side: what every HiGHS run of the adapter sets up, the race
// workers' and the LNS worker's sub-solves alike.  Includes HiGHS.

#include "Highs.h"

#include <atomic>
#include <expected>
#include <format>
#include <stop_token>
#include <string>
#include <utility>

namespace mip_concurrent {

// Sets one HiGHS option, naming it in the error.
template <typename T>
std::expected<void, std::string> set_option(Highs& highs, const std::string& name, const T& value) {
    if (highs.setOptionValue(name, value) == HighsStatus::kError) {
        return std::unexpected(std::format("HiGHS rejected option '{}'", name));
    }
    return {};
}

// The race's stop, as `highs`'s MIP terminator: HiGHS polls it at every limit
// check, in sub-MIPs, RINS/RENS and strong branching too, and in its LP
// relaxations' simplex (not in presolve, IPM LPs or mip-heuristics' own HiGHS
// instances: see `run_highs_worker`; HiGHS's time limit covers those).  The terminator is owned
// here, so the bridge must outlive the run; it is not movable, since HiGHS holds its address.
// Written by the stop callback, on whichever thread requests the stop (a release store; at
// construction, on this thread, if the stop came first), and by HiGHS itself as the run ends; read
// by HiGHS on the running thread (acquire).  The stop carries no data, so the ordering only makes
// the store visible at the next poll.  The callback's destructor, run first
// since it is declared last, waits for a store in flight on another thread.
class MipStopBridge {
public:
    MipStopBridge(Highs& highs, std::stop_token stop)
        : stop_(std::move(stop), Interrupt{&terminator_}) {
        highs.setMipTerminator(&terminator_);
    }

    MipStopBridge(const MipStopBridge&) = delete;
    MipStopBridge& operator=(const MipStopBridge&) = delete;
    MipStopBridge(MipStopBridge&&) = delete;
    MipStopBridge& operator=(MipStopBridge&&) = delete;

private:
    struct Interrupt {
        std::atomic<HighsModelStatus>* terminator;
        void operator()() const {
            terminator->store(HighsModelStatus::kHighsInterrupt, std::memory_order_release);
        }
    };

    std::atomic<HighsModelStatus> terminator_{HighsModelStatus::kNotset};
    std::stop_callback<Interrupt> stop_;
};

}  // namespace mip_concurrent
