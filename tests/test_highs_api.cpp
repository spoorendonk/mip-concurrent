// The C++ entry points (`highs_api.h`): `solve` on a `HighsModel` and on a
// `Highs` reaches a bundled model's optimum and leaves the `Highs` as it was,
// a default `Options` is the parsed command line's, a stop from another
// thread reaches the race, the callbacks hear the trace and the setup's
// warnings, and nothing is written without them.

#include "api.h"
#include "cli.h"
#include "exchange_pool.h"
#include "Highs.h"
#include "highs_api.h"
#include "instances.h"
#include "small_models.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <expected>
#include <mutex>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <unistd.h>
#include <vector>

using mip_concurrent::Callbacks;
using mip_concurrent::Incumbent;
using mip_concurrent::Options;
using mip_concurrent::RaceStatus;
using mip_concurrent::Result;

namespace {

const std::string kInstancesDir = kInstancesPath;

// flugpl's optimal objective (MIPLIB 3).
constexpr double kFlugplOptimum = 1201500.0;

// So little memory that the guard keeps one thread of any number and warns.
constexpr double kTooLittleMemoryMb = 1e-3;

// A small race, proving optimality: four threads, gap 0.
Options small_race() {
    Options options;
    options.threads = 4;
    options.gaps = {.relative = 0.0, .absolute = 0.0};
    return options;
}

// A `Highs` holding `path`'s model, silent.
void read_into(Highs& highs, const std::string& path) {
    highs.setOptionValue("output_flag", false);
    REQUIRE(highs.readModel(path) != HighsStatus::kError);
}

void check_flugpl(const std::expected<Result, std::string>& result) {
    REQUIRE(result.has_value());
    CHECK(result->status == RaceStatus::kOptimal);
    CHECK(result->objective == Catch::Approx(kFlugplOptimum));
    CHECK(result->winner.has_value());
    CHECK(result->winner_seat.has_value());
    CHECK(result->workers.size() == 4);
    REQUIRE_FALSE(result->trace.empty());
    // Within the margin the trace records an improvement by: the race may
    // report a worker's own copy of the last entry, an ulp off.
    CHECK(std::abs(result->trace.back().objective - result->objective) <=
          mip_concurrent::kImportMargin * std::max(1.0, std::abs(result->objective)));
}

}  // namespace

TEST_CASE("solve on a HighsModel reaches flugpl's optimum", "[highs][api]") {
    Highs highs;
    read_into(highs, kInstancesDir + "/flugpl.mps");
    check_flugpl(mip_concurrent::solve(highs.getModel(), small_race()));
}

TEST_CASE("solve on a Highs reaches flugpl's optimum and leaves it as it was", "[highs][api]") {
    Highs highs;
    read_into(highs, kInstancesDir + "/flugpl.mps");
    const HighsModel before = highs.getModel();
    const HighsOptions options_before = highs.getOptions();
    check_flugpl(mip_concurrent::solve(highs, small_race()));
    CHECK(highs.getModel() == before);
    CHECK(highs.getModelStatus() == HighsModelStatus::kNotset);
    CHECK_FALSE(highs.getSolution().value_valid);
    CHECK_FALSE(highs.getInfo().valid);
    bool output = true;
    highs.getOptionValue("output_flag", output);
    CHECK_FALSE(output);
    CHECK(highs.getOptions().records.size() == options_before.records.size());
}

TEST_CASE("a default Options is the parsed command line's", "[api]") {
    const std::vector<std::string_view> args{"model.mps"};
    const auto cli = mip_concurrent::parse_args(args);
    REQUIRE(cli.has_value());
    CHECK(static_cast<const Options&>(*cli) == Options{});
}

TEST_CASE("solve refuses options the command line refuses", "[api]") {
    Highs highs;
    read_into(highs, kInstancesDir + "/flugpl.mps");
    Options zero_seat = small_race();
    zero_seat.seat_threads = 0;
    CHECK_FALSE(mip_concurrent::solve(highs, zero_seat).has_value());
    Options confined = small_race();
    confined.bound_sharing = mip_concurrent::BoundSharing::kOff;
    confined.dual_confinement = mip_concurrent::DualConfinement::kAll;
    CHECK_FALSE(mip_concurrent::solve(highs, confined).has_value());
}

TEST_CASE("solve refuses a model without integers or with a quadratic objective", "[api]") {
    HighsModel lp;
    lp.lp_ = two_integer_mip(ObjSense::kMinimize, 1.0, 2.0, 3.0);
    lp.lp_.integrality_.clear();
    const auto continuous = mip_concurrent::solve(lp, small_race());
    REQUIRE_FALSE(continuous.has_value());
    CHECK_THAT(continuous.error(), Catch::Matchers::ContainsSubstring("no integer"));

    HighsModel qp;
    qp.lp_ = two_integer_mip(ObjSense::kMinimize, 1.0, 2.0, 3.0);
    qp.hessian_.dim_ = 2;
    qp.hessian_.format_ = HessianFormat::kTriangular;
    qp.hessian_.start_ = {0, 1, 2};
    qp.hessian_.index_ = {0, 1};
    qp.hessian_.value_ = {1.0, 1.0};
    const auto quadratic = mip_concurrent::solve(qp, small_race());
    REQUIRE_FALSE(quadratic.has_value());
    CHECK_THAT(quadratic.error(), Catch::Matchers::ContainsSubstring("quadratic"));
}

TEST_CASE("a stop requested before solve starts no race", "[highs][api][race]") {
    Highs highs;
    read_into(highs, kInstancesDir + "/flugpl.mps");
    std::stop_source stop;
    std::jthread([&stop] { stop.request_stop(); }).join();
    const auto result = mip_concurrent::solve(highs, small_race(), stop.get_token());
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error() == "stopped before the race");
}

TEST_CASE("a stop requested from another thread during the setup reaches the race",
          "[highs][api][race]") {
    // The memory guard's warning comes on the caller's thread before the race
    // starts; another thread requests the stop from there, so the race's own
    // stop, which only the caller's token sets, is requested by the time the
    // setup checks it.  Without the forwarding the race would run.
    Highs highs;
    read_into(highs, kInstancesDir + "/flugpl.mps");
    std::stop_source stop;
    const Callbacks callbacks{.on_incumbent = {}, .on_log = [&](std::string_view) {
                                  std::jthread([&stop] { stop.request_stop(); }).join();
                              }};
    Options options = small_race();
    options.memory_limit_mb = kTooLittleMemoryMb;
    const auto result = mip_concurrent::solve(highs, options, stop.get_token(), callbacks);
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error() == "stopped before the race");
}

TEST_CASE("a stop requested from another thread mid-race ends the race", "[highs][api][race]") {
    // dcmulti's race takes hundreds of milliseconds to prove optimality
    // after its first incumbent.  The worker that records that incumbent
    // waits in `on_incumbent` until another thread's request has returned,
    // so the race is stopped before it goes on, and only a proof each other
    // worker completes before its next check of the stop could still end it.
    // No time limit: a stop that never arrived would leave the race to its
    // proof, which this test refuses.  Under ThreadSanitizer, the request
    // crosses threads without a race.
    Highs highs;
    read_into(highs, kInstancesDir + "/dcmulti.mps");
    std::stop_source stop;
    std::atomic_flag requested;
    const Callbacks callbacks{.on_incumbent =
                                  [&](const Incumbent&) {
                                      if (!requested.test_and_set()) {
                                          std::jthread([&stop] { stop.request_stop(); }).join();
                                      }
                                  },
                              .on_log = {}};
    const auto result = mip_concurrent::solve(highs, small_race(), stop.get_token(), callbacks);
    REQUIRE(result.has_value());
    CHECK(requested.test());
    CHECK(result->status == RaceStatus::kInterrupted);
}

TEST_CASE("solve on a Highs with rows added since its model was passed", "[highs][api]") {
    // `addRows` with more nonzeros than the matrix holds leaves it row-wise,
    // which HiGHS fixes only at its next run.
    Highs highs;
    highs.setOptionValue("output_flag", false);
    const std::vector<double> lower{0.0, 0.0};
    const std::vector<double> upper{3.0, 3.0};
    REQUIRE(highs.addVars(2, lower.data(), upper.data()) == HighsStatus::kOk);
    const std::vector<HighsInt> columns{0, 1};
    const std::vector<double> costs{1.0, 1.0};
    REQUIRE(highs.changeColsCost(2, columns.data(), costs.data()) == HighsStatus::kOk);
    const std::vector<HighsVarType> integer{HighsVarType::kInteger, HighsVarType::kInteger};
    REQUIRE(highs.changeColsIntegrality(2, columns.data(), integer.data()) == HighsStatus::kOk);
    const std::vector<HighsInt> starts{0};
    const std::vector<double> values{1.0, 1.0};
    const double row_lower = 1.0;
    const double row_upper = 2.0;
    REQUIRE(highs.addRows(1, &row_lower, &row_upper, 2, starts.data(), columns.data(),
                          values.data()) == HighsStatus::kOk);
    REQUIRE_FALSE(highs.getModel().lp_.a_matrix_.isColwise());
    const HighsModel before = highs.getModel();

    // The portfolio's first ten entries hold its LocalMIP worker, whose
    // model copy, unpresolved, refuses a row-wise matrix.
    Options options = small_race();
    options.threads = 10;
    options.heuristics.local_search_presolve = false;
    const auto result = mip_concurrent::solve(highs, options);
    REQUIRE(result.has_value());
    CHECK(result->status == RaceStatus::kOptimal);
    CHECK(result->objective == Catch::Approx(1.0));
    for (const mip_concurrent::WorkerRow& row : result->workers) {
        INFO(row.seat << ": " << row.detail);
        CHECK_THAT(row.detail, !Catch::Matchers::ContainsSubstring("column-wise"));
    }
    CHECK(highs.getModel() == before);
}

TEST_CASE("on_incumbent hears exactly the result's trace, in order", "[highs][api][race]") {
    Highs highs;
    read_into(highs, kInstancesDir + "/flugpl.mps");
    std::mutex mutex;
    std::vector<Incumbent> heard;
    const Callbacks callbacks{.on_incumbent =
                                  [&](const Incumbent& incumbent) {
                                      const std::scoped_lock lock(mutex);
                                      heard.push_back(incumbent);
                                  },
                              .on_log = {}};
    const auto result = mip_concurrent::solve(highs, small_race(), {}, callbacks);
    REQUIRE(result.has_value());
    REQUIRE(heard.size() == result->trace.size());
    for (std::size_t i = 0; i < heard.size(); ++i) {
        CHECK(heard[i].time_s == result->trace[i].time_s);
        CHECK(heard[i].objective == result->trace[i].objective);
        CHECK(heard[i].worker == result->trace[i].worker);
        CHECK(heard[i].source == result->trace[i].source);
    }
}

namespace {

// What `run` writes to file descriptors 1 and 2, which are pointed at a
// temporary file while it runs.
template <typename Run>
std::string captured_output(Run run) {
    std::fflush(stdout);
    std::fflush(stderr);
    std::FILE* sink = std::tmpfile();
    REQUIRE(sink != nullptr);
    const int saved_out = ::dup(STDOUT_FILENO);
    const int saved_err = ::dup(STDERR_FILENO);
    ::dup2(::fileno(sink), STDOUT_FILENO);
    ::dup2(::fileno(sink), STDERR_FILENO);
    run();
    std::fflush(stdout);
    std::fflush(stderr);
    ::dup2(saved_out, STDOUT_FILENO);
    ::dup2(saved_err, STDERR_FILENO);
    ::close(saved_out);
    ::close(saved_err);
    std::string text;
    REQUIRE(std::fseek(sink, 0, SEEK_SET) == 0);
    std::array<char, 4096> buffer{};
    for (std::size_t n = std::fread(buffer.data(), 1, buffer.size(), sink); n > 0;
         n = std::fread(buffer.data(), 1, buffer.size(), sink)) {
        text.append(buffer.data(), n);
    }
    std::fclose(sink);
    return text;
}

}  // namespace

TEST_CASE("on_log hears the setup's warnings, and nothing else is written", "[highs][api]") {
    Highs highs;
    read_into(highs, kInstancesDir + "/flugpl.mps");
    Options options = small_race();
    options.memory_limit_mb = kTooLittleMemoryMb;
    std::vector<std::string> logged;
    const Callbacks callbacks{.on_incumbent = {}, .on_log = [&](std::string_view message) {
                                  logged.emplace_back(message);
                              }};
    std::expected<Result, std::string> result;
    const std::string heard =
        captured_output([&] { result = mip_concurrent::solve(highs, options, {}, callbacks); });
    CHECK(heard.empty());
    REQUIRE(result.has_value());
    CHECK(result->workers.size() == 1);
    REQUIRE_FALSE(logged.empty());
    CHECK_THAT(logged.front(), Catch::Matchers::ContainsSubstring("threads fit"));
}

TEST_CASE("without on_log the setup's warnings are written nowhere", "[highs][api]") {
    Highs highs;
    read_into(highs, kInstancesDir + "/flugpl.mps");
    Options options = small_race();
    options.memory_limit_mb = kTooLittleMemoryMb;
    std::expected<Result, std::string> result;
    const std::string silent =
        captured_output([&] { result = mip_concurrent::solve(highs, options); });
    CHECK(silent.empty());
    REQUIRE(result.has_value());
    CHECK(result->workers.size() == 1);
}
