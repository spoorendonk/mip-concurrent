#include "highs_heuristic_worker.h"

#include "exchange_pool.h"
#include "fj.h"
#include "heuristic_common.h"
#include "heuristic_context.h"
#include "highs_exchange.h"
#include "least_violated.h"
#include "local_mip.h"
#include "lp_data/HighsLp.h"
#include "lp_data/HighsOptions.h"
#include "original_model.h"
#include "race.h"
#include "rng.h"
#include "solution_sink.h"
#include "util/HighsUtils.h"
#include "worker_base.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <format>
#include <functional>
#include <limits>
#include <numeric>
#include <optional>
#include <span>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mip_concurrent {

namespace {

// The heuristic's own solution sink, publishing to the race's pool.
//
// `on_accept` runs on the worker's thread for every solution the
// heuristic's own pool accepts, outside that pool's lock, and nowhere else:
// one worker runs one slot on one thread.  So the fields below are written
// and read on that thread only.
class PoolSink final : public SolutionSink {
public:
    PoolSink(const HeuristicModel& model, ExchangePool& pool, int worker, char letter,
             const std::function<void()>& on_new_best)
        : SolutionSink(*model.view().integrality, worker),
          model_(model),
          pool_(pool),
          sense_(model.sense()),
          worker_(worker),
          letter_(letter),
          on_new_best_(on_new_best) {}

    // The best solution, by the view's objective, it published that the pool
    // did not refuse as invalid, in the original model's columns; empty for
    // none.
    [[nodiscard]] std::vector<double>& best() { return best_; }
    // Its publishes, counted as a HiGHS worker's are; a heuristic imports
    // nothing, it restarts from the pool instead.
    [[nodiscard]] const ExchangeCounts& counts() const { return counts_; }
    // Whether the heuristic's own pool has accepted any solution.
    [[nodiscard]] bool found() const { return found_; }

protected:
    void on_accept(double objective, const std::vector<double>& solution, int /*source*/,
                   const WorkerTrace& /*trace*/, size_t /*effort_at*/) override {
        found_ = true;
        // Only a solution better than the pool's best is published, as the
        // paper's perpetual local search publishes (section 2.3: "better than
        // the current best one in the pool").  The pool has something better
        // than any other, and its check is an O(nnz) pass for nothing.
        if (!improves_on_pool(pool_, sense_, objective)) {
            return;
        }
        // The pool checks the vector, put back into the original model's
        // columns, against that model and computes its objective there;
        // `objective` is the view's, in minimisation form, and serves only to
        // rank this worker's own best.
        const PublishResult result = [&] {
            const ExchangeTimer timer(counts_.publish_s);
            model_.to_original(solution, original_);
            return pool_.publish(worker_, original_, letter_);
        }();
        counts_.published += static_cast<std::size_t>(result == PublishResult::kAccepted ||
                                                      result == PublishResult::kNewBest);
        counts_.new_best += static_cast<std::size_t>(result == PublishResult::kNewBest);
        counts_.publish_refused += static_cast<std::size_t>(result == PublishResult::kInvalid);
        if (result == PublishResult::kInvalid) {
            return;
        }
        if (objective < best_objective_) {
            best_objective_ = objective;
            best_ = original_;
        }
        if (result == PublishResult::kNewBest && on_new_best_) {
            on_new_best_();
        }
    }

private:
    const HeuristicModel& model_;
    ExchangePool& pool_;
    const double sense_;
    const int worker_;
    // The worker kind's `Incumbent::source`.
    const char letter_;
    const std::function<void()>& on_new_best_;
    double best_objective_ = std::numeric_limits<double>::infinity();
    bool found_ = false;
    std::vector<double> best_;
    // The solution being published, in the original model's columns.
    std::vector<double> original_;
    ExchangeCounts counts_;
};

// A `run_until_stopped` budget from a heuristic's effort and patience
// options, sized as the presolve dispatch sizes one worker's: both in
// multiples of `nnz << 10`, patience clamped by the effort, and an attempt a
// tenth of the effort.  Only the stop ends the run; the effort is the
// attempt granularity, the patience when a stalled worker restarts.  An
// effort whose budget truncates to no work on this model is refused: the
// heuristic would end at once, as if it could not search the model.
std::expected<HeuristicBudget, std::string> until_stopped_budget(const ProblemView& view,
                                                                 std::string_view name,
                                                                 double effort, double patience) {
    const auto nnz = static_cast<size_t>(view.model->a_matrix_.numNz());
    const size_t total = heuristic_effort_budget(nnz, effort);
    if (total == 0) {
        return std::unexpected(std::format(
            "{} effort {:g} gives no work on this model of {} nonzeros", name, effort, nnz));
    }
    const size_t stale = patience_threshold(nnz, patience, total);
    return make_until_stopped_budget(make_budget(total, 1, stale).attempt_cap, stale);
}

// mip-heuristics' name for `restart`, which names the same three points.
RestartPoint restart_point(HeuristicRestart restart) {
    switch (restart) {
        case HeuristicRestart::kDefault:
            return RestartPoint::kDefault;
        case HeuristicRestart::kBest:
            return RestartPoint::kBest;
        case HeuristicRestart::kHybrid:
            return RestartPoint::kHybrid;
    }
    std::unreachable();
}

// A model, reduced or not, and how its columns map onto the original's.
struct Reduced {
    HighsLp model;
    std::vector<HighsInt> kept;
    std::vector<double> values;
};

// mip-heuristics' infinity: `make_problem` reads a bound this large as
// none.
constexpr double kInfiniteBound = 1e20;

Reduced unreduced(const HighsLp& model) {
    Reduced reduced{.model = model,
                    .kept = std::vector<HighsInt>(static_cast<std::size_t>(model.num_col_)),
                    .values = std::vector<double>(static_cast<std::size_t>(model.num_col_), 0.0)};
    std::ranges::iota(reduced.kept, HighsInt{0});
    return reduced;
}

[[noreturn]] void refuse_infeasible(std::string_view what) {
    throw std::invalid_argument(std::format(
        "heuristic workers cannot search this model: its minimal presolve finds {}", what));
}

// The reductions of `HeuristicModel`, in two queues: columns whose bounds
// have met, and rows with at most one column left.  A fixed column's value
// moves into its rows' bounds; an empty row is checked at `feastol` and
// dropped; a singleton row's bounds move onto its column, rounded inward on
// an integer one, and the row is dropped, which may fix the column.  Each
// column is fixed once and each row dropped once, so the whole is O(nnz).
// A semi-continuous or semi-integer column is never fixed and keeps its rows
// (`make_problem` refuses it).  Bounds at or beyond mip-heuristics' infinity
// (1e20) are infinite from the start, as `make_problem` reads them.
//
// Each column bound carries an allowance, on the column's scale: how far a
// point may pass the bound and still hold every source it absorbed, at the
// source's own tolerance (`feastol` for the column's own bound,
// `feastol / |coef|` for a row's), the minimum over them.  Our readings:
// crossed bounds meet at the lower one when the upper one's allowance covers
// the gap, else at the upper one when the lower one's does, else the model
// is infeasible; a continuous column counts as fixed only when its bounds
// are equal; an integer one's bounds are rounded inward at the smaller of
// `feastol` and the bound's allowance, as `make_problem` rounds them at
// `feastol`.  Shifting a row's bounds by a fixed column's activity is exact
// only up to the bounds' magnitude, as in HiGHS's presolve; the pool checks
// every point against the original model.
class Reduction {
public:
    Reduction(const HighsLp& original, double feastol)
        : original_(original),
          feastol_(feastol),
          a_(original.a_matrix_),
          lower_(original.col_lower_),
          upper_(original.col_upper_),
          row_lower_(original.row_lower_),
          row_upper_(original.row_upper_) {
        a_.ensureColwise();
    }

    // Whether the arrays have the sizes the dimensions give; only then can
    // the reductions run.  Indices within them are not checked: a model read
    // through HiGHS has valid ones.
    [[nodiscard]] bool shaped() const {
        const auto cols = static_cast<std::size_t>(original_.num_col_);
        const auto rows = static_cast<std::size_t>(original_.num_row_);
        return original_.col_cost_.size() == cols && lower_.size() == cols &&
               upper_.size() == cols && row_lower_.size() == rows && row_upper_.size() == rows &&
               (original_.integrality_.empty() || original_.integrality_.size() == cols) &&
               a_.start_.size() == cols + 1;
    }

    void run() {
        start();
        while (!fix_queue_.empty() || !row_queue_.empty()) {
            while (!fix_queue_.empty()) {
                const HighsInt j = fix_queue_.back();
                fix_queue_.pop_back();
                remove_column(j);
            }
            while (!row_queue_.empty() && fix_queue_.empty()) {
                const HighsInt i = row_queue_.back();
                row_queue_.pop_back();
                remove_row(i);
            }
        }
    }

    // The reduced model and its column map.
    [[nodiscard]] Reduced result() const;

private:
    [[nodiscard]] HighsVarType type(HighsInt j) const {
        return original_.integrality_.empty() ? HighsVarType::kContinuous
                                              : original_.integrality_[j];
    }
    [[nodiscard]] bool semi(HighsInt j) const {
        return type(j) == HighsVarType::kSemiContinuous || type(j) == HighsVarType::kSemiInteger;
    }

    void start() {
        const HighsInt ncol = original_.num_col_;
        const HighsInt nrow = original_.num_row_;
        const auto cols = static_cast<std::size_t>(ncol);
        const auto rows = static_cast<std::size_t>(nrow);
        const auto infinite = [](std::vector<double>& bounds) {
            for (double& b : bounds) {
                if (std::abs(b) >= kInfiniteBound) {
                    b = std::copysign(kHighsInf, b);
                }
            }
        };
        for (std::vector<double>* bounds : {&lower_, &upper_, &row_lower_, &row_upper_}) {
            if (std::ranges::any_of(*bounds, [](double b) { return std::isnan(b); })) {
                refuse_infeasible("a bound that is not a number");
            }
            infinite(*bounds);
        }
        lower_allowance_.assign(cols, feastol_);
        upper_allowance_.assign(cols, feastol_);
        highsSparseTranspose(nrow, ncol, a_.start_, a_.index_, a_.value_, ar_start_, ar_index_,
                             ar_value_);
        col_gone_.assign(cols, 0);
        row_gone_.assign(rows, 0);
        row_count_.assign(rows, 0);
        fix_queue_.reserve(cols);
        row_queue_.reserve(rows);
        for (HighsInt i = 0; i < nrow; ++i) {
            for (HighsInt k = ar_start_[i]; k < ar_start_[i + 1]; ++k) {
                row_count_[i] += static_cast<HighsInt>(ar_value_[k] != 0.0);
            }
            if (row_count_[i] <= 1) {
                row_queue_.push_back(i);
            }
        }
        for (HighsInt j = 0; j < ncol; ++j) {
            settle(j);
        }
    }

    // Rounds `j`'s bounds inward if it is integer, meets or refuses crossed
    // ones, and queues `j` once they meet.  `+ 0.0` turns a `ceil` of -0.0
    // into 0.0, as `make_problem` does.
    void settle(HighsInt j) {
        if (semi(j)) {
            return;
        }
        if (type(j) != HighsVarType::kContinuous) {
            // A bound moved inward widens its allowance by the move, one
            // moved out within it narrows it as much.
            const double lower =
                std::ceil(lower_[j] - std::min(feastol_, lower_allowance_[j])) + 0.0;
            const double upper =
                std::floor(upper_[j] + std::min(feastol_, upper_allowance_[j])) + 0.0;
            if (std::isfinite(lower)) {
                lower_allowance_[j] += lower - lower_[j];
            }
            if (std::isfinite(upper)) {
                upper_allowance_[j] += upper_[j] - upper;
            }
            lower_[j] = lower;
            upper_[j] = upper;
        }
        if (lower_[j] > upper_[j]) {
            const double gap = lower_[j] - upper_[j];
            if (gap <= upper_allowance_[j]) {
                upper_[j] = lower_[j];
            } else if (gap <= lower_allowance_[j]) {
                lower_[j] = upper_[j];
            } else {
                refuse_infeasible(std::format("column {}'s bounds crossed", j));
            }
        }
        if (lower_[j] == upper_[j] && std::isfinite(lower_[j])) {
            fix_queue_.push_back(j);
        }
    }

    // Moves fixed column `j`'s value into its rows' bounds.
    void remove_column(HighsInt j) {
        if (col_gone_[j] != 0) {
            return;
        }
        col_gone_[j] = 1;
        const double value = lower_[j];
        for (HighsInt k = a_.start_[j]; k < a_.start_[j + 1]; ++k) {
            const HighsInt i = a_.index_[k];
            if (row_gone_[i] != 0 || a_.value_[k] == 0.0) {
                continue;
            }
            // inf - finite stays inf.
            row_lower_[i] -= a_.value_[k] * value;
            row_upper_[i] -= a_.value_[k] * value;
            if (--row_count_[i] <= 1) {
                row_queue_.push_back(i);
            }
        }
    }

    // Drops row `i`, empty or a singleton, its bounds checked or moved onto
    // its one column.
    void remove_row(HighsInt i) {
        if (row_gone_[i] != 0) {
            return;
        }
        if (row_count_[i] == 0) {
            if (row_lower_[i] > feastol_ || row_upper_[i] < -feastol_) {
                refuse_infeasible(std::format("row {} empty and violated", i));
            }
            row_gone_[i] = 1;
            return;
        }
        HighsInt k = ar_start_[i];
        while (col_gone_[ar_index_[k]] != 0 || ar_value_[k] == 0.0) {
            ++k;
        }
        const HighsInt j = ar_index_[k];
        if (semi(j)) {
            return;
        }
        const double coef = ar_value_[k];
        // The row's own tolerance, on the column's scale.
        const double tol = feastol_ / std::abs(coef);
        const double from_lower = row_lower_[i] / coef;
        const double from_upper = row_upper_[i] / coef;
        const double new_lower = coef > 0.0 ? from_lower : from_upper;
        const double new_upper = coef > 0.0 ? from_upper : from_lower;
        // A source tighter than the bound replaces it, its allowance capped
        // by the old bound's plus the move; a looser one caps the allowance
        // at its own plus its slack.
        if (std::isfinite(new_lower)) {
            if (new_lower > lower_[j]) {
                lower_allowance_[j] = std::min(tol, lower_allowance_[j] + (new_lower - lower_[j]));
                lower_[j] = new_lower;
            } else {
                lower_allowance_[j] = std::min(lower_allowance_[j], tol + (lower_[j] - new_lower));
            }
        }
        if (std::isfinite(new_upper)) {
            if (new_upper < upper_[j]) {
                upper_allowance_[j] = std::min(tol, upper_allowance_[j] + (upper_[j] - new_upper));
                upper_[j] = new_upper;
            } else {
                upper_allowance_[j] = std::min(upper_allowance_[j], tol + (new_upper - upper_[j]));
            }
        }
        row_gone_[i] = 1;
        settle(j);
    }

    const HighsLp& original_;
    const double feastol_;
    HighsSparseMatrix a_;
    std::vector<double> lower_;
    std::vector<double> upper_;
    std::vector<double> lower_allowance_;
    std::vector<double> upper_allowance_;
    std::vector<double> row_lower_;
    std::vector<double> row_upper_;
    // The row-wise copy, for a singleton row's one column.
    std::vector<HighsInt> ar_start_;
    std::vector<HighsInt> ar_index_;
    std::vector<double> ar_value_;
    std::vector<uint8_t> col_gone_;
    std::vector<uint8_t> row_gone_;
    std::vector<HighsInt> row_count_;
    std::vector<HighsInt> fix_queue_;
    std::vector<HighsInt> row_queue_;
};

Reduced Reduction::result() const {
    const HighsInt ncol = original_.num_col_;
    const HighsInt nrow = original_.num_row_;
    Reduced reduced;
    reduced.values.assign(static_cast<std::size_t>(ncol), 0.0);
    std::vector<HighsInt> row_map(static_cast<std::size_t>(nrow), -1);
    HighsLp& model = reduced.model;
    model.sense_ = original_.sense_;
    model.offset_ = original_.offset_;
    for (HighsInt i = 0; i < nrow; ++i) {
        if (row_gone_[i] == 0) {
            row_map[i] = static_cast<HighsInt>(model.row_lower_.size());
            model.row_lower_.push_back(row_lower_[i]);
            model.row_upper_.push_back(row_upper_[i]);
        }
    }
    model.num_row_ = static_cast<HighsInt>(model.row_lower_.size());
    model.a_matrix_.format_ = MatrixFormat::kColwise;
    model.a_matrix_.num_row_ = model.num_row_;
    model.a_matrix_.start_.assign(1, 0);
    for (HighsInt j = 0; j < ncol; ++j) {
        if (col_gone_[j] != 0) {
            reduced.values[j] = lower_[j];
            model.offset_ += original_.col_cost_[j] * lower_[j];
            continue;
        }
        reduced.kept.push_back(j);
        model.col_cost_.push_back(original_.col_cost_[j]);
        model.col_lower_.push_back(lower_[j]);
        model.col_upper_.push_back(upper_[j]);
        if (!original_.integrality_.empty()) {
            model.integrality_.push_back(original_.integrality_[j]);
        }
        for (HighsInt k = a_.start_[j]; k < a_.start_[j + 1]; ++k) {
            if (row_map[a_.index_[k]] >= 0) {
                model.a_matrix_.index_.push_back(row_map[a_.index_[k]]);
                model.a_matrix_.value_.push_back(a_.value_[k]);
            }
        }
        model.a_matrix_.start_.push_back(static_cast<HighsInt>(model.a_matrix_.index_.size()));
    }
    model.num_col_ = static_cast<HighsInt>(reduced.kept.size());
    model.a_matrix_.num_col_ = model.num_col_;
    return reduced;
}

Reduced minimal_presolve(const HighsLp& original, double feastol) {
    Reduction reduction(original, feastol);
    if (!reduction.shaped()) {
        return unreduced(original);
    }
    reduction.run();
    return reduction.result();
}

}  // namespace

RestartSource pool_restart_source(const HeuristicModel& model, ExchangePool& pool, double& seconds,
                                  bool best_only) {
    // The pooled point, in the original model's columns, reused from call to
    // call.
    return [&model, &pool, &seconds, best_only, original = std::vector<double>()](
               Rng& rng, std::vector<double>& out) mutable {
        const ExchangeTimer timer(seconds);
        if (best_only) {
            const SharedSolution best = pool.best_solution();
            if (!best) {
                return false;
            }
            model.to_view(*best, out);
            return true;
        }
        if (!pool.get_restart(rng, original)) {
            return false;
        }
        model.to_view(original, out);
        return true;
    };
}

std::function<bool(std::vector<double>&)> least_violated_start(const HeuristicModel& model,
                                                               const LeastViolatedPoint& point) {
    return [&model, &point](std::vector<double>& out) {
        const std::optional<LeastViolatedPoint::Point> retained = point.best();
        if (!retained) {
            return false;
        }
        model.to_original(*retained->x, out);
        return true;
    };
}

bool improves_on_pool(const ExchangePool& pool, double sense, double view_objective) {
    // The fast lane in the view's minimisation form: +inf while the pool is
    // empty, in either sense.  A stale read, from another worker publishing
    // meanwhile, at worst publishes one solution the pool then ranks below
    // its best.
    // By more than rounding: the heuristic's objective is updated
    // incrementally, so the pool's own best, found again, can come back an
    // ulp or so lower.  The margin is the one imports use.
    return view_objective < tightened(sense * pool.best_objective());
}

HeuristicModel::HeuristicModel(const HighsLp& model, double feastol, double epsilon, bool presolve)
    : sense_(model.sense_ == ObjSense::kMaximize ? -1.0 : 1.0) {
    Reduced reduced = presolve ? minimal_presolve(model, feastol) : unreduced(model);
    model_ = std::move(reduced.model);
    kept_ = std::move(reduced.kept);
    values_ = std::move(reduced.values);
    auto made = make_problem(model_, storage_, feastol, epsilon);
    if (!made) {
        throw std::invalid_argument(
            std::format("heuristic workers cannot search this model: {}", made.error().message));
    }
    view_ = *made;
}

void HeuristicModel::to_original(std::span<const double> view_x, std::vector<double>& out) const {
    out = values_;
    for (std::size_t j = 0; j < kept_.size(); ++j) {
        out[kept_[j]] = view_x[j];
    }
}

void HeuristicModel::to_view(std::span<const double> original_x, std::vector<double>& out) const {
    out.resize(kept_.size());
    for (std::size_t j = 0; j < kept_.size(); ++j) {
        out[j] = original_x[kept_[j]];
    }
}

WorkerResult run_heuristic_worker(const HeuristicModel& model, const WorkerConfig& config,
                                  const std::stop_token& stop, ExchangePool& pool, int worker,
                                  const std::function<void()>& on_new_best,
                                  const HeuristicSettings& settings,
                                  LeastViolatedPoint* least_violated) {
    const auto start = std::chrono::steady_clock::now();
    // The race's stop as the flag mip-heuristics polls.  The callback runs
    // inside `request_stop`, on the requesting thread, or here if the stop
    // is already requested.  Relaxed: the flag only ends the run and
    // publishes nothing a reader would need to see with it.
    std::atomic<bool> stopped{false};
    const std::stop_callback bridge(stop,
                                    [&stopped] { stopped.store(true, std::memory_order_relaxed); });

    // The options object gives a log sink with output off.
    HighsOptions options;
    options.output_flag = false;
    const ProblemView& view = model.view();
    PoolSink sink(model, pool, worker, config.kind == WorkerKind::kFj ? 'J' : 'M', on_new_best);
    // Both run on this thread: mip-heuristics runs the one slot on its
    // caller's thread.
    double pool_read_s = 0.0;
    // Without solution exchange (#68) the worker restarts as with an empty
    // pool: from its heuristic's own pool, its own best solutions.
    const RestartSource from_pool =
        config.reads_pool
            ? pool_restart_source(model, pool, pool_read_s, !settings.crossover_restarts)
            : [](Rng& /*rng*/, std::vector<double>& /*out*/) { return false; };
    const uint32_t base_seed = heuristic_base_seed(config.seed);
    // A model without nonzeros gives every effort a budget of no work: no
    // effort is at fault, so the worker ends as one that cannot search the
    // model, not with an effort's refusal.
    if (view.model->a_matrix_.numNz() == 0) {
        WorkerResult result = error_result(config.kind, model.sense(), "no nonzeros to search");
        result.status = WorkerStatus::kOtherLimit;
        return result;
    }
    // Both budgets before either search runs, so a refused one ends the
    // worker before it searches at all.  The FJ worker's LocalMIP follows
    // its FJ, so every worker needs LocalMIP's.
    const bool fj_first = config.kind == WorkerKind::kFj;
    const auto fj_budget =
        fj_first ? until_stopped_budget(view, "FJ", settings.fj_effort, settings.fj_patience)
                 : std::expected<HeuristicBudget, std::string>{};
    const auto local_mip_budget =
        until_stopped_budget(view, "LocalMIP", settings.local_mip_effort,
                             settings.local_mip_patience)
            .transform([&settings](HeuristicBudget budget) {
                budget.restart = restart_point(settings.local_mip_restart);
                budget.randomize_restart_weights = settings.local_mip_restart_weights;
                return budget;
            });
    for (const auto* budget : {&fj_budget, &local_mip_budget}) {
        if (!budget->has_value()) {
            return error_result(config.kind, model.sense(), budget->error());
        }
    }

    bool ran_fj = false;
    if (fj_first) {
        // FJ until the pool holds a solution, from any worker, or without
        // solution exchange until FJ found one itself: the terminator is
        // polled between attempts.
        // Each equality row whole, or split in two, as the HiGHS option's
        // default has it (the core's own default is the split).  A heuristic
        // worker takes no seat options, so a portfolio that sets the option
        // moves its seats' FJ, not this one.
        const bool reads_pool = config.reads_pool;
        const ExecutionContext fj_exec{
            .num_workers = 1,
            .base_seed = base_seed,
            .deadline = {},
            .log_options = options.log_options,
            .terminator = [&pool, &sink,
                           reads_pool] { return reads_pool ? pool.version() > 0 : sink.found(); },
            .stop = &stopped,
            .fj_native_equal = options.mip_heuristic_fj_native_equal};
        static_cast<void>(
            fj::run_until_stopped(view, *fj_budget, fj_exec, /*worker=*/0, from_pool, sink));
        ran_fj = true;
    }
    bool ran_local_mip = false;
    if (!stop.stop_requested()) {
        const ExecutionContext exec{.num_workers = 1,
                                    .base_seed = base_seed,
                                    .deadline = {},
                                    .log_options = options.log_options,
                                    .terminator = {},
                                    .stop = &stopped,
                                    .least_violated = least_violated};
        // After FJ, slot 1, whose first start is perturbed: the pool's best
        // is then likely FJ's own point, and slot 0 would start on it as is.
        static_cast<void>(local_mip::run_until_stopped(view, *local_mip_budget, exec,
                                                       /*worker=*/ran_fj ? 1 : 0, from_pool, sink));
        ran_local_mip = true;
    }

    WorkerResult result;
    result.kind = config.kind;
    // Only the race's stop ends a heuristic that can search; one that
    // returned without it had a model its workers could not search at all.
    result.status = stop.stop_requested() ? WorkerStatus::kStopped : WorkerStatus::kOtherLimit;
    if (ran_fj) {
        result.detail = ran_local_mip ? "fj, then local-mip" : "fj";
    } else {
        result.detail = "local-mip";
    }
    const double sense = model.sense();
    result.solution = std::move(sink.best());
    // Its objective recomputed here on the pool's original model, as the
    // pool's check computed it on taking the solution, not the view's: the
    // search keeps that one incrementally, and the race reports a worker's
    // solution only with a bound that agrees with its point's.
    result.primal_bound = pool.model()
                              .checked_objective(result.solution)
                              .value_or(sense * std::numeric_limits<double>::infinity());
    result.dual_bound = -sense * std::numeric_limits<double>::infinity();
    result.exchange = sink.counts();
    result.exchange.pool_read_s = pool_read_s;
    result.run_time_s =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    return result;
}

}  // namespace mip_concurrent
