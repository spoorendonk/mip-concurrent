// Microbenchmark of the exchange pool's publish, pull and crossover-pair draw
// on a large synthetic model (mip-concurrent #62).  Not part of ctest: built
// on request (`cmake --build build --target mip_concurrent_pool_bench`) and
// driven by `bench/pool_bench.py`, which interleaves builds and computes the
// ratios.
//
// The model has `--cols` columns: all binary but the last, a free continuous
// column `z` with cost 1, and `--cols / 10` knapsack rows of 10 binaries each
// (sum <= 10, so every 0/1 vector is feasible; the check still walks every
// nonzero).  A publisher sets `z` so its solution lands on the objective it
// wants: alternately an improving one (below every earlier ticket, so it
// enters the pool as its new best) and a diverse one (at one fixed level 1%
// above the start, within the diversity band but never below the worst entry,
// earlier diverse ones included, so the pool decides every one by its Hamming
// scan, alone or contended).  The binaries come from a small bank of random
// vectors per publisher, 50% ones, so any two differ on half the integers;
// the untimed fill has a bank of its own.
//
// Every thread runs a fixed number of operations, never a wall-clock time:
// publishers publish, pullers alternate a pull (from version 0, so it always
// takes the pool path, with a primal bound every entry beats, taking every
// entry) and a crossover-pair draw.  Each operation is timed with
// `steady_clock`; after a pull or a draw, the puller reads every vector it
// got once (a sum), timed as part of `pull+read` and `crossover+read`, since
// a pool that hands out pointers moves that read out of the call and into
// the caller.
//
// The source compiles against the pool before #47 too (solutions by value,
// pin v0.1.1), so the same file measures both.
#include "exchange_pool.h"
#include "original_model.h"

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
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using mip_concurrent::ExchangePool;
using mip_concurrent::OriginalModel;
using Clock = std::chrono::steady_clock;
// The pool's solution handle: a vector before #47, a shared pointer after.
using Solution = decltype(ExchangePool::PooledEntry::solution);

constexpr int kRowLength = 10;
constexpr int kBankSize = 8;
constexpr int kPoolCapacity = 10;
// An improving publish lands this far below the previous ticket's.
constexpr double kImprovingStep = 1.0;
constexpr double kStartObjective = 1e6;
// Where every diverse publish lands: inside `SolutionPool`'s 10% diversity
// band while the best stays near the start (it moves by `kImprovingStep` per
// improving publish), and above every improving one.
constexpr double kDiverseObjective = kStartObjective * 1.01;

struct Options {
    int cols = 200'000;
    int publishers = 4;
    int pullers = 4;
    int publishes = 200;  // per publisher
    int pulls = 200;      // per puller, each followed by a crossover draw
    std::uint64_t seed = 0;
};

// A template, so the branch for the other build is discarded.
template <typename S>
const std::vector<double>& vector_of(const S& s) {
    if constexpr (requires { *s; }) {
        return *s;
    } else {
        return s;
    }
}

double sum(const std::vector<double>& v) {
    return std::accumulate(v.begin(), v.end(), 0.0);
}

OriginalModel make_model(int cols, std::mt19937_64& rng) {
    OriginalModel m;
    m.num_col = cols;
    const int binaries = cols - 1;
    m.num_row = binaries / kRowLength;
    // Integers, so every objective is exact in any summation order and
    // precision: a diverse publish lands on `kDiverseObjective` itself, not
    // an ulp off it, as `lands_exactly` checks.
    std::uniform_int_distribution<int> cost(0, 100);
    m.col_cost.resize(cols);
    for (int j = 0; j < binaries; ++j) {
        m.col_cost[j] = cost(rng);
    }
    m.col_cost[binaries] = 1.0;
    m.col_lower.assign(cols, 0.0);
    m.col_upper.assign(cols, 1.0);
    m.col_lower[binaries] = -std::numeric_limits<double>::infinity();
    m.col_upper[binaries] = std::numeric_limits<double>::infinity();
    m.is_integer.assign(cols, true);
    m.is_integer[binaries] = false;
    std::vector<int> perm(binaries);
    std::ranges::iota(perm, 0);
    std::ranges::shuffle(perm, rng);
    m.row_start.reserve(m.num_row + 1);
    m.row_start.push_back(0);
    for (int i = 0; i < m.num_row; ++i) {
        for (int k = 0; k < kRowLength; ++k) {
            m.col_index.push_back(perm[(i * kRowLength) + k]);
            m.value.push_back(1.0);
        }
        m.row_start.push_back(static_cast<int>(m.col_index.size()));
    }
    m.row_lower.assign(m.num_row, -std::numeric_limits<double>::infinity());
    m.row_upper.assign(m.num_row, kRowLength);
    return m;
}

// A publisher's bank: random binary vectors, `z` left at 0, with the cost of
// their binaries.
struct Bank {
    std::vector<std::vector<double>> x;
    std::vector<double> binary_cost;
};

Bank make_bank(const OriginalModel& m, std::mt19937_64& rng) {
    Bank bank;
    std::bernoulli_distribution coin(0.5);
    for (int b = 0; b < kBankSize; ++b) {
        std::vector<double> x(m.num_col, 0.0);
        double c = 0.0;
        for (int j = 0; j + 1 < m.num_col; ++j) {
            x[j] = coin(rng) ? 1.0 : 0.0;
            c += m.col_cost[j] * x[j];
        }
        bank.x.push_back(std::move(x));
        bank.binary_cost.push_back(c);
    }
    return bank;
}

// Whether every vector of `bank`, with `z` set for `objective`, is checked at
// exactly `objective`: the pool keys on the checked objective, so a level an
// ulp off would let one diverse publish beat another and skip the scan.
bool lands_exactly(const OriginalModel& m, const Bank& bank, double objective) {
    std::vector<double> x;
    for (int b = 0; b < kBankSize; ++b) {
        x = bank.x[b];
        x.back() = objective - bank.binary_cost[b];
        if (m.checked_objective(x) != objective) {
            return false;
        }
    }
    return true;
}

// Objective tickets, shared by every publisher: each improving publish takes
// the next one, so improving objectives decrease across threads.
std::atomic<std::uint64_t> next_ticket{0};

double improving_objective() {
    return kStartObjective - (kImprovingStep * static_cast<double>(next_ticket.fetch_add(1) + 1));
}

// Set by a publish refused as invalid, which a correct model and bank never
// give; `main` then fails.
std::atomic<bool> invalid_publish{false};

// Publishes `bank`'s vector `b` at `objective`, through `work`; returns the
// publish's duration in nanoseconds, the set-up excluded.
double timed_publish(ExchangePool& pool, int worker, const Bank& bank, int b, double objective,
                     std::vector<double>& work) {
    std::ranges::copy(bank.x[b], work.begin());
    work.back() = objective - bank.binary_cost[b];
    const auto t0 = Clock::now();
    const auto result = pool.publish(worker, work);
    const auto t1 = Clock::now();
    if (result == mip_concurrent::PublishResult::kInvalid) {
        invalid_publish.store(true, std::memory_order_relaxed);
    }
    return std::chrono::duration<double, std::nano>(t1 - t0).count();
}

struct Samples {
    std::vector<double> publish, pull, pull_read, crossover, crossover_read;
    std::size_t pulled = 0;  // entries taken by every pull
    double checksum = 0.0;   // keeps the reads from being optimised out
};

void run_publisher(ExchangePool& pool, int worker, const Bank& bank, int publishes, Samples& out) {
    std::vector<double> work(pool.model().num_col);
    out.publish.reserve(publishes);
    for (int i = 0; i < publishes; ++i) {
        const int b = i % kBankSize;
        const double objective = i % 2 == 0 ? improving_objective() : kDiverseObjective;
        out.publish.push_back(timed_publish(pool, worker, bank, b, objective, work));
    }
}

void run_puller(ExchangePool& pool, int worker, int pulls, std::uint64_t seed, Samples& out) {
    std::vector<ExchangePool::PooledEntry> taken;
    taken.reserve(kPoolCapacity);
    std::vector<ExchangePool::RefusedEntry> refused;
    std::mt19937_64 rng(seed);
    // Outside the loop, so each draw replaces the last one's inside the timed
    // call, as each pull does `taken`: the base build frees its copies there,
    // the head build drops its references.
    Solution a;
    Solution b;
    for (auto* v : {&out.pull, &out.pull_read, &out.crossover, &out.crossover_read}) {
        v->reserve(pulls);
    }
    const auto ns = [](Clock::time_point a, Clock::time_point b) {
        return std::chrono::duration<double, std::nano>(b - a).count();
    };
    for (int i = 0; i < pulls; ++i) {
        std::uint64_t seen = 0;
        const auto t0 = Clock::now();
        pool.pull(worker, seen, std::numeric_limits<double>::infinity(), refused,
                  std::numeric_limits<std::size_t>::max(), taken);
        const auto t1 = Clock::now();
        for (const auto& entry : taken) {
            out.checksum += sum(vector_of(entry.solution));
        }
        const auto t2 = Clock::now();
        out.pull.push_back(ns(t0, t1));
        out.pull_read.push_back(ns(t0, t2));
        out.pulled += taken.size();

        const auto t3 = Clock::now();
        const bool drawn = pool.crossover_pair(rng, a, b);
        const auto t4 = Clock::now();
        if (drawn) {
            out.checksum += sum(vector_of(a)) + sum(vector_of(b));
        }
        const auto t5 = Clock::now();
        out.crossover.push_back(ns(t3, t4));
        out.crossover_read.push_back(ns(t3, t5));
    }
}

void report(std::string_view name, std::vector<double> v) {
    if (v.empty()) {
        return;
    }
    std::ranges::sort(v);
    const double mean = std::accumulate(v.begin(), v.end(), 0.0) / static_cast<double>(v.size());
    const auto at = [&](double q) {
        return v[std::min(v.size() - 1,
                          static_cast<std::size_t>(q * static_cast<double>(v.size())))];
    };
    std::printf("%-15s %8zu %12.1f %12.1f %12.1f\n", std::string(name).c_str(), v.size(),
                mean / 1e3, at(0.5) / 1e3, at(0.95) / 1e3);
}

// The options, or nullopt after printing the usage.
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
        } else if (flag == "--publishers") {
            o.publishers = static_cast<int>(value);
        } else if (flag == "--pullers") {
            o.pullers = static_cast<int>(value);
        } else if (flag == "--publishes") {
            o.publishes = static_cast<int>(value);
        } else if (flag == "--pulls") {
            o.pulls = static_cast<int>(value);
        } else if (flag == "--seed") {
            o.seed = static_cast<std::uint64_t>(value);
        } else {
            ok = false;
        }
    }
    if (!ok || o.cols < 2 * kRowLength) {
        std::fprintf(stderr,
                     "usage: pool_bench [--cols N] [--publishers P] [--pullers R] "
                     "[--publishes N] [--pulls N] [--seed S]\n");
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
    const OriginalModel model = make_model(o.cols, rng);
    ExchangePool pool(model, kPoolCapacity);
    const int threads = o.publishers + o.pullers;
    std::vector<Bank> banks;
    for (int p = 0; p <= o.publishers; ++p) {
        banks.push_back(make_bank(model, rng));
    }
    if (!std::ranges::all_of(banks, [&](const Bank& bank) {
            return lands_exactly(model, bank, kDiverseObjective);
        })) {
        std::fprintf(stderr, "pool_bench: a diverse objective is not exact\n");
        return 1;
    }
    // Fill the pool from two workers, untimed, so pullers and draws find a
    // full pool from their first operation.
    {
        std::vector<double> work(model.num_col);
        for (int i = 0; i < 2 * kPoolCapacity; ++i) {
            timed_publish(pool, threads + (i % 2), banks.back(), i % kBankSize,
                          improving_objective(), work);
        }
    }
    std::vector<Samples> samples(threads);
    {
        std::vector<std::jthread> workers;
        workers.reserve(threads);
        for (int t = 0; t < threads; ++t) {
            if (t < o.publishers) {
                workers.emplace_back(
                    [&, t] { run_publisher(pool, t, banks[t], o.publishes, samples[t]); });
            } else {
                workers.emplace_back(
                    [&, t] { run_puller(pool, t, o.pulls, o.seed + 1 + t, samples[t]); });
            }
        }
    }
    Samples all;
    double checksum = 0.0;
    for (Samples& s : samples) {
        all.publish.insert(all.publish.end(), s.publish.begin(), s.publish.end());
        all.pull.insert(all.pull.end(), s.pull.begin(), s.pull.end());
        all.pull_read.insert(all.pull_read.end(), s.pull_read.begin(), s.pull_read.end());
        all.crossover.insert(all.crossover.end(), s.crossover.begin(), s.crossover.end());
        all.crossover_read.insert(all.crossover_read.end(), s.crossover_read.begin(),
                                  s.crossover_read.end());
        all.pulled += s.pulled;
        checksum += s.checksum;
    }
    std::printf("# cols %d publishers %d pullers %d version %llu pulled %zu checksum %.6g\n",
                o.cols, o.publishers, o.pullers, static_cast<unsigned long long>(pool.version()),
                all.pulled, checksum);
    std::printf("%-15s %8s %12s %12s %12s\n", "op", "count", "mean_us", "median_us", "p95_us");
    report("publish", std::move(all.publish));
    report("pull", std::move(all.pull));
    report("pull+read", std::move(all.pull_read));
    report("crossover", std::move(all.crossover));
    report("crossover+read", std::move(all.crossover_read));
    if (invalid_publish.load(std::memory_order_relaxed)) {
        std::fprintf(stderr, "pool_bench: a publish was refused as invalid\n");
        return 1;
    }
    return 0;
}
