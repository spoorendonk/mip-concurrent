// The C++ entry points (`highs_api.h`): `solve` on a `HighsModel` and on a
// `Highs` reaches a bundled model's optimum and leaves the `Highs` as it was,
// a default `Options` is the parsed command line's, a stop from another
// thread reaches the race, the callbacks hear the trace and the setup's
// warnings, and nothing is written without them.

#include "api.h"
#include "cli.h"
#include "Highs.h"
#include "highs_api.h"
#include "instances.h"
#include "small_models.h"

#include <array>
#include <atomic>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <cstddef>
#include <cstdio>
#include <expected>
#include <latch>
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
    CHECK(result->trace.back().objective == result->objective);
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

TEST_CASE("a stop requested from another thread ends the race", "[highs][api][race]") {
    // dcmulti takes seconds per worker; the stop comes from another thread
    // once the race has recorded its first incumbent.  A race that still
    // proved optimality first reports it, so the check is one-sided: the
    // point is that the caller's request reaches the race, which returns,
    // and, under ThreadSanitizer, that it crosses threads without a race.
    Highs highs;
    read_into(highs, kInstancesDir + "/dcmulti.mps");
    std::stop_source stop;
    std::latch found(1);
    std::atomic_flag counted;
    const auto count_once = [&] {
        if (!counted.test_and_set()) {
            found.count_down();
        }
    };
    const Callbacks callbacks{.on_incumbent = [&](const Incumbent&) { count_once(); },
                              .on_log = {}};
    std::jthread requester([&] {
        found.wait();
        stop.request_stop();
    });
    Options options = small_race();
    // A hang guard only: a race that found nothing still releases the
    // requester once it returns.
    options.time_limit_s = 60.0;
    const auto result = mip_concurrent::solve(highs, options, stop.get_token(), callbacks);
    count_once();
    requester.join();
    REQUIRE(result.has_value());
    CHECK((result->status == RaceStatus::kInterrupted || result->status == RaceStatus::kOptimal));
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

TEST_CASE("on_log hears the setup's warnings, and nothing is written without it", "[highs][api]") {
    Highs highs;
    read_into(highs, kInstancesDir + "/flugpl.mps");
    // So little memory that the guard drops threads: a warning either way,
    // whether the race then runs or no HiGHS seat is left.
    Options options = small_race();
    options.memory_limit_mb = 1e-3;
    std::vector<std::string> logged;
    const Callbacks callbacks{.on_incumbent = {}, .on_log = [&](std::string_view message) {
                                  logged.emplace_back(message);
                              }};
    // The race may run or find no HiGHS seat left; either way, it warned.
    std::expected<Result, std::string> heard_result;
    const std::string heard = captured_output(
        [&] { heard_result = mip_concurrent::solve(highs, options, {}, callbacks); });
    CHECK(heard.empty());
    REQUIRE_FALSE(logged.empty());
    CHECK_THAT(logged.front(), Catch::Matchers::ContainsSubstring("threads fit"));

    std::expected<Result, std::string> silent_result;
    const std::string silent =
        captured_output([&] { silent_result = mip_concurrent::solve(highs, options); });
    CHECK(silent.empty());
    CHECK(silent_result.has_value() == heard_result.has_value());
}
