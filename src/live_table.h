#pragma once

// The race's progress as text: a header naming the model, the race and its
// limits, then a table row per new best objective and, when none has come for
// a while, a heartbeat row.  Engine-free, like the race.  The rows' format is
// described in bench/README.md, The race's log, and read back by
// bench/stages.py and bench/solve_trace.py.

#include "api.h"
#include "original_model.h"
#include "race.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mip_concurrent {

// What the header says of the model.
struct ModelSummary {
    std::string name;
    std::size_t rows = 0;
    std::size_t columns = 0;
    std::size_t integers = 0;
    std::size_t nonzeros = 0;
    OriginalModel::Sense sense = OriginalModel::Sense::kMinimize;
};

// The words of the header and of the result's `bound sharing` line.
std::string_view bound_sharing_name(BoundSharing sharing);

// Not shared: built and called by one thread, the one that waits on the race,
// with values it read off the race's shared state before the call.
class LiveTable {
public:
    // Writes one piece of output, whole lines each ending in a newline, and
    // flushes it, so a killed process has written every row before.
    using Write = std::function<void(std::string_view)>;

    explicit LiveTable(Write write) : write_(std::move(write)) {}

    // The header and the table's column names.  `configs` are the race's
    // workers, whose seats the rows name.  Called once, before any row.
    void header(const ModelSummary& model, const Options& options,
                std::span<const WorkerConfig> configs);

    // A row per entry of `found`, the trace's entries after the first
    // `rows()`, in its order.  `dual_bound` is the race's best in the model's
    // sense and `nodes` the HiGHS seats' together, both now: the rows show
    // them as they are when the row is made, not when the entry was found.
    void incumbents(std::span<const Incumbent> found, double dual_bound, std::int64_t nodes);

    // `incumbents`, then a heartbeat row at `now_s`, in seconds from the
    // race's start, when the last row is `kHeartbeatS` old.  Read the clock
    // before the trace: no later row is then earlier than the heartbeat.
    void update(double now_s, std::span<const Incumbent> found, double dual_bound,
                std::int64_t nodes);

    // The incumbent rows written so far.
    [[nodiscard]] std::size_t rows() const { return rows_; }

    static constexpr double kHeartbeatS = 10.0;

private:
    struct Worker {
        char letter;
        std::string seat;
    };

    // One row; `finder` is null for a heartbeat.
    void row(double time_s, const Incumbent* finder, double dual_bound, std::int64_t nodes);

    const Write write_;
    double sense_ = 1.0;
    std::vector<Worker> workers_;
    std::size_t rows_ = 0;
    // The best objective so far, the last incumbent row's, and the last
    // row's time, a heartbeat's included.
    std::optional<double> objective_;
    double last_row_s_ = 0.0;
};

}  // namespace mip_concurrent
