// Microbenchmark of the bound pool's publish and pull, the original model's
// feasibility check and the race board's per-callback calls, on a large
// synthetic model (mip-concurrent #49).  Not part of ctest: built on request
// (`cmake --build build --target mip_concurrent_bound_bench`) and driven by
// `bench/bound_bench.py`, which interleaves two builds and computes the
// ratios.
//
// Every thread runs a fixed number of operations, never a wall-clock time,
// and each operation is timed with `steady_clock`.  One run measures, in
// turn:
//
// - `seq_publish`, `seq_pull`: one thread alternates a publish of `--batch`
//   scattered columns (drawn uniformly, so they land in most shards) and a
//   pull of them, the cost of a pull after scattered tightenings.
// - `publish`, `pull`: `--threads` / 2 publishers do the same publishes and
//   as many pullers pull in a loop, each with its own cursor; `pull` counts
//   only pulls that handed something out, the fast path's misses are not
//   timed.
// - `check`: `checked_objective` of one feasible point, `--checks` times.
//   The model has `--cols` columns in [0, 10] and `--cols` / 10 rows of 10
//   random coefficients each, wide enough that the point is feasible, so the
//   check walks every nonzero.
// - `board`: `--threads` threads each call `report_dual` and `check_gap`, as
//   a HiGHS worker's callback does, raising the dual bound every 1000th call.
//
// The source compiles against the code before #49 too, so the same file
// measures both sides of the change.
#include "bound_pool.h"
#include "exchange_pool.h"
#include "original_model.h"
#include "race.h"
#include "race_board.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <numeric>
#include <optional>
#include <random>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using mip_concurrent::BoundChange;
using mip_concurrent::BoundCursor;
using mip_concurrent::BoundPool;
using mip_concurrent::OriginalModel;
using Clock = std::chrono::steady_clock;

constexpr int kRowLength = 10;
constexpr int kBoardRaiseEvery = 1000;
constexpr double kColUpper = 10.0;

struct Options {
    int cols = 200'000;
    int threads = 8;
    int batch = 20;        // columns per publish
    int publishes = 2000;  // per publisher, and of the sequential run
    int pulls = 20000;     // per puller
    int checks = 200;
    int board_calls = 2'000'000;  // per thread
    std::uint64_t seed = 0;
};

double ns(Clock::time_point a, Clock::time_point b) {
    return std::chrono::duration<double, std::nano>(b - a).count();
}

void report(std::string_view name, std::vector<double> v) {
    if (v.empty()) {
        std::printf("%-15s %8d %12s %12s %12s\n", std::string(name).c_str(), 0, "-", "-", "-");
        return;
    }
    std::ranges::sort(v);
    const double mean = std::accumulate(v.begin(), v.end(), 0.0) / static_cast<double>(v.size());
    const auto at = [&](double q) {
        return v[std::min(v.size() - 1,
                          static_cast<std::size_t>(q * static_cast<double>(v.size())))];
    };
    std::printf("%-15s %8zu %12.3f %12.3f %12.3f\n", std::string(name).c_str(), v.size(),
                mean / 1e3, at(0.5) / 1e3, at(0.95) / 1e3);
}

// Publishes and pulls draw the columns from one generator per thread; each
// publish raises the lower bound of its columns past every earlier publish,
// so every change tightens.
struct Publisher {
    std::mt19937_64 rng;
    std::uniform_int_distribution<int> col;
    std::vector<BoundChange> batch;
    double level = 0.0;

    Publisher(std::uint64_t seed, int cols, int size) : rng(seed), col(0, cols - 1) {
        batch.resize(static_cast<std::size_t>(size));
    }

    // One publish's duration in nanoseconds.
    double publish(BoundPool& pool, double step) {
        level += step;
        for (BoundChange& c : batch) {
            c = {.col = col(rng), .lower = level, .upper = std::numeric_limits<double>::infinity()};
        }
        const auto t0 = Clock::now();
        pool.publish(batch);
        return ns(t0, Clock::now());
    }
};

std::vector<double> seq_publish, seq_pull, publish, pull, check, board;
std::size_t pulled = 0;

void run_sequential(const Options& o) {
    BoundPool pool(std::vector<double>(o.cols, 0.0),
                   std::vector<double>(o.cols, std::numeric_limits<double>::infinity()));
    Publisher p(o.seed, o.cols, o.batch);
    BoundCursor cursor;
    std::vector<BoundChange> out;
    out.reserve(static_cast<std::size_t>(o.batch));
    for (int i = 0; i < o.publishes; ++i) {
        seq_publish.push_back(p.publish(pool, 1.0));
        out.clear();
        const auto t0 = Clock::now();
        pool.pull(cursor, out);
        seq_pull.push_back(ns(t0, Clock::now()));
        pulled += out.size();
    }
}

void run_contended(const Options& o) {
    BoundPool pool(std::vector<double>(o.cols, 0.0),
                   std::vector<double>(o.cols, std::numeric_limits<double>::infinity()));
    const int publishers = std::max(1, o.threads / 2);
    const int pullers = std::max(1, o.threads - publishers);
    std::vector<std::vector<double>> pub(publishers), pul(pullers);
    std::vector<std::size_t> got(pullers, 0);
    {
        std::vector<std::jthread> workers;
        for (int t = 0; t < publishers; ++t) {
            workers.emplace_back([&, t] {
                Publisher p(o.seed + 1 + t, o.cols, o.batch);
                pub[t].reserve(o.publishes);
                for (int i = 0; i < o.publishes; ++i) {
                    // Each publisher on its own levels, so all of them tighten.
                    pub[t].push_back(p.publish(pool, 1.0 + (1e-3 * t)));
                }
            });
        }
        for (int t = 0; t < pullers; ++t) {
            workers.emplace_back([&, t] {
                BoundCursor cursor;
                std::vector<BoundChange> out;
                out.reserve(static_cast<std::size_t>(o.cols));
                pul[t].reserve(o.pulls);
                for (int i = 0; i < o.pulls; ++i) {
                    out.clear();
                    const auto t0 = Clock::now();
                    const bool any = pool.pull(cursor, out);
                    const auto t1 = Clock::now();
                    if (any) {
                        pul[t].push_back(ns(t0, t1));
                        got[t] += out.size();
                    }
                }
            });
        }
    }
    for (auto& v : pub) {
        publish.insert(publish.end(), v.begin(), v.end());
    }
    for (auto& v : pul) {
        pull.insert(pull.end(), v.begin(), v.end());
    }
    pulled += std::accumulate(got.begin(), got.end(), std::size_t{0});
}

OriginalModel make_model(const Options& o, std::mt19937_64& rng) {
    OriginalModel m;
    m.num_col = o.cols;
    m.num_row = o.cols / kRowLength;
    std::uniform_real_distribution<double> coef(-1.0, 1.0);
    m.col_cost.resize(o.cols);
    for (double& c : m.col_cost) {
        c = coef(rng);
    }
    m.col_lower.assign(o.cols, 0.0);
    m.col_upper.assign(o.cols, kColUpper);
    m.is_integer.assign(o.cols, false);
    for (int j = 0; j < o.cols; j += 2) {
        m.is_integer[j] = true;
    }
    std::vector<int> perm(o.cols);
    std::ranges::iota(perm, 0);
    std::ranges::shuffle(perm, rng);
    m.row_start.push_back(0);
    for (int i = 0; i < m.num_row; ++i) {
        for (int k = 0; k < kRowLength; ++k) {
            m.col_index.push_back(perm[(i * kRowLength) + k]);
            m.value.push_back(coef(rng));
        }
        m.row_start.push_back(static_cast<int>(m.col_index.size()));
    }
    m.row_lower.assign(m.num_row, -kRowLength * kColUpper);
    m.row_upper.assign(m.num_row, kRowLength * kColUpper);
    return m;
}

double run_check(const Options& o, const OriginalModel& m, std::mt19937_64& rng) {
    std::vector<double> x(o.cols);
    std::uniform_int_distribution<int> value(0, static_cast<int>(kColUpper));
    std::uniform_real_distribution<double> real(0.0, kColUpper);
    for (int j = 0; j < o.cols; ++j) {
        x[j] = m.is_integer[j] ? value(rng) : real(rng);
    }
    double objective = 0.0;
    for (int i = 0; i < o.checks; ++i) {
        const auto t0 = Clock::now();
        const std::optional<double> z = m.checked_objective(x);
        check.push_back(ns(t0, Clock::now()));
        objective = z.value_or(std::numeric_limits<double>::quiet_NaN());
    }
    return objective;
}

void run_board(const Options& o, const OriginalModel& m) {
    mip_concurrent::ExchangePool pool(m, 10);
    std::stop_source stop;
    mip_concurrent::RaceBoard rb(&pool, OriginalModel::Sense::kMinimize, stop,
                                 mip_concurrent::GapLimits{}, static_cast<std::size_t>(o.threads));
    std::vector<double> per(o.threads);
    {
        std::vector<std::jthread> workers;
        for (int t = 0; t < o.threads; ++t) {
            workers.emplace_back([&, t] {
                const auto t0 = Clock::now();
                for (int i = 0; i < o.board_calls; ++i) {
                    rb.report_dual(-1e9 + static_cast<double>(i / kBoardRaiseEvery) + (1e-3 * t));
                    rb.check_gap();
                }
                per[t] = ns(t0, Clock::now()) / o.board_calls;
            });
        }
    }
    board = std::move(per);
}

std::optional<Options> parse(int argc, char** argv) {
    Options o;
    bool ok = argc % 2 == 1;
    for (int i = 1; ok && i + 1 < argc; i += 2) {
        const std::string_view flag = argv[i];
        const std::string_view text = argv[i + 1];
        long long value = 0;
        const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
        ok = error == std::errc() && end == text.data() + text.size() && value >= 0 &&
             value <= std::numeric_limits<int>::max();
        if (flag == "--cols") {
            o.cols = static_cast<int>(value);
        } else if (flag == "--threads") {
            o.threads = static_cast<int>(value);
        } else if (flag == "--batch") {
            o.batch = static_cast<int>(value);
        } else if (flag == "--publishes") {
            o.publishes = static_cast<int>(value);
        } else if (flag == "--pulls") {
            o.pulls = static_cast<int>(value);
        } else if (flag == "--checks") {
            o.checks = static_cast<int>(value);
        } else if (flag == "--board-calls") {
            o.board_calls = static_cast<int>(value);
        } else if (flag == "--seed") {
            o.seed = static_cast<std::uint64_t>(value);
        } else {
            ok = false;
        }
    }
    if (!ok || o.cols < 2 * kRowLength || o.threads < 2 || o.batch < 1 || o.board_calls < 1) {
        std::fprintf(stderr,
                     "usage: bound_bench [--cols N] [--threads T] [--batch B] [--publishes N] "
                     "[--pulls N] [--checks N] [--board-calls N] [--seed S]\n");
        return std::nullopt;
    }
    return o;
}

}  // namespace

int main(int argc, char** argv) {
    const std::optional<Options> parsed = parse(argc, argv);
    if (!parsed) {
        return 2;
    }
    const Options& o = *parsed;
    std::mt19937_64 rng(o.seed);
    run_sequential(o);
    run_contended(o);
    const OriginalModel model = make_model(o, rng);
    const double objective = run_check(o, model, rng);
    run_board(o, model);
    std::printf("# cols %d threads %d batch %d pulled %zu objective %.17g\n", o.cols, o.threads,
                o.batch, pulled, objective);
    std::printf("%-15s %8s %12s %12s %12s\n", "op", "count", "mean_us", "median_us", "p95_us");
    report("seq_publish", std::move(seq_publish));
    report("seq_pull", std::move(seq_pull));
    report("publish", std::move(publish));
    report("pull", std::move(pull));
    report("check", std::move(check));
    report("board", std::move(board));
    return 0;
}
