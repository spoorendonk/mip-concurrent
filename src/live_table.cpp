#include "live_table.h"

#include "race_board.h"
#include "version.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <format>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace mip_concurrent {

namespace {

// The letters a row may open with (`Incumbent::source`), the header's last
// lines.  A HiGHS seat's are the ones HiGHS's log prints for its solution
// sources, in its words; a test holds them to the key that log opens with.
constexpr std::string_view kLetters =
    "letters  LNS worker L, LocalMIP worker M, FJ worker J; a HiGHS seat's as in its log:\n"
    "         B branching, C central rounding, F feasibility pump, H heuristic,\n"
    "         I shifting, J feasibility jump, L sub-MIP, P empty MIP,\n"
    "         R randomized rounding, S solve LP, T evaluate node, U unbounded,\n"
    "         X user solution, Y HiGHS solution, Z ZI round, l trivial lower,\n"
    "         p trivial point, u trivial upper, z trivial zero, A FPR, D FPR LP,\n"
    "         G Scylla, M local MIP, N ruin, O recombine; * unknown\n";

// "12 HiGHS seats, 2 LNS, 2 LocalMIP": the kinds that run, with their
// workers.
std::string worker_mix(std::span<const WorkerConfig> configs) {
    constexpr std::array<std::pair<WorkerKind, std::string_view>, 4> kNames{{
        {WorkerKind::kMip, "HiGHS seat"},
        {WorkerKind::kLns, "LNS"},
        {WorkerKind::kLocalMip, "LocalMIP"},
        {WorkerKind::kFj, "FJ"},
    }};
    std::string mix;
    for (const auto& [kind, name] : kNames) {
        const auto count = std::ranges::count(configs, kind, &WorkerConfig::kind);
        if (count > 0) {
            mix += std::format("{}{} {}{}", mix.empty() ? "" : ", ", count, name,
                               kind == WorkerKind::kMip && count > 1 ? "s" : "");
        }
    }
    return mix;
}

// The relative gap in percent, one token; "-" when it is infinite, as before
// both bounds are known or against an objective of zero.
std::string gap_text(double primal_key, double dual_key) {
    const double percent = 100.0 * relative_gap(primal_key, dual_key);
    if (!std::isfinite(percent)) {
        return "-";
    }
    // Two decimals up to a width the column holds, then in short form.
    return percent < 1e4 ? std::format("{:.2f}%", percent) : std::format("{:.2g}%", percent);
}

}  // namespace

std::string_view bound_sharing_name(BoundSharing sharing) {
    switch (sharing) {
        case BoundSharing::kOff:
            return "off";
        case BoundSharing::kIntegers:
            return "on, integers only";
        case BoundSharing::kAll:
            return "on";
    }
    return "?";
}

void LiveTable::header(const ModelSummary& model, const Options& options,
                       std::span<const WorkerConfig> configs) {
    sense_ = static_cast<double>(model.sense);
    seats_.clear();
    seats_.reserve(configs.size());
    std::size_t threads = 0;
    for (const WorkerConfig& config : configs) {
        seats_.push_back(config.name);
        threads += config.threads;
    }
    write_(std::format(
        "mip-concurrent {}\n"
        "model    {}: {} rows, {} columns ({} integer), {} nonzeros, {}\n"
        "race     {} threads: {}; exchange {}, bound sharing {}\n"
        "limits   time {}, relative gap {:g}, seed {}\n"
        "{}"
        "\n"
        "{:>10}  {:>18}  {:>11}  {:>7}  {:>7}  found by\n",
        kVersion, model.name.empty() ? "unnamed" : model.name, model.rows, model.columns,
        model.integers, model.nonzeros,
        model.sense == OriginalModel::Sense::kMinimize ? "minimize" : "maximize", threads,
        worker_mix(configs), options.solution_exchange ? "on" : "off",
        bound_sharing_name(options.bound_sharing),
        options.time_limit_s < kNoTimeLimit ? std::format("{} s", options.time_limit_s) : "none",
        options.gaps.relative, options.seed, kLetters, "time", "objective", "dual bound", "gap",
        "nodes"));
}

void LiveTable::row(double time_s, const Incumbent* finder, double dual_bound, std::int64_t nodes) {
    const std::string objective = objective_ ? std::format("{}", *objective_) : "-";
    const std::string dual = std::isfinite(dual_bound) ? std::format("{:.8g}", dual_bound) : "-";
    const std::string gap =
        objective_ ? gap_text(sense_ * *objective_, sense_ * dual_bound) : std::string("-");
    char who = ' ';
    std::string found_by;
    if (finder != nullptr) {
        const std::size_t i = finder->worker;
        who = finder->source;
        found_by = std::format("  {} {}", i,
                               i < seats_.size() && !seats_[i].empty() ? seats_[i].c_str() : "-");
    }
    write_(std::format("{} {:>8.3f}  {:>18}  {:>11}  {:>7}  {:>7}{}\n", who, time_s, objective,
                       dual, gap, nodes, found_by));
    last_row_s_ = time_s;
}

void LiveTable::incumbents(std::span<const Incumbent> found, double dual_bound,
                           std::int64_t nodes) {
    for (const Incumbent& incumbent : found) {
        objective_ = incumbent.objective;
        row(incumbent.time_s, &incumbent, dual_bound, nodes);
        ++rows_;
    }
}

void LiveTable::update(double now_s, std::span<const Incumbent> found, double dual_bound,
                       std::int64_t nodes) {
    incumbents(found, dual_bound, nodes);
    if (now_s - last_row_s_ >= kHeartbeatS) {
        row(now_s, nullptr, dual_bound, nodes);
    }
}

}  // namespace mip_concurrent
