// Solution files (`solution_files.h`, `--solution-file`, `--solution-dir`):
// HiGHS's own reader reads them back exactly; a race with several seats
// writes a file per trace entry, each feasible, in the trace's order and
// objectives, dated no earlier than its time; the last incumbent found again
// gets no second file, a better reported solution its own; a directory
// holding an earlier race's files is refused; and files posted from several
// threads through a trace are numbered in its order.

#include "api.h"
#include "exchange_pool.h"
#include "feasibility.h"
#include "Highs.h"
#include "highs_api.h"
#include "highs_original_model.h"
#include "highs_worker.h"
#include "incumbent_trace.h"
#include "instances.h"
#include "original_model.h"
#include "solution_files.h"

#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <filesystem>
#include <format>
#include <fstream>
#include <latch>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <unistd.h>
#include <vector>

using mip_concurrent::Incumbent;
using mip_concurrent::IncumbentTrace;
using mip_concurrent::Options;
using mip_concurrent::OriginalModel;
using mip_concurrent::SolutionFiles;
using mip_concurrent::SolutionNames;

namespace {

const std::string kInstancesDir = kInstancesPath;

// dcmulti's optimum (MIPLIB 3).  Four seats prove it in about a second
// alone, finding some twenty-five incumbents from several seats over the
// first few hundred milliseconds, so the later files' dates are well past
// the clock slack below.
constexpr double kDcmultiOptimum = 188182.0;

// The slack below a file's expected date: Linux dates a file by its coarse
// clock, which reads up to one tick (at most 10 ms, HZ=100) behind the
// precise one the trace's time comes from.
constexpr auto kFileClockSlack = std::chrono::milliseconds(20);

HighsLp read(const std::string& path) {
    auto model = mip_concurrent::read_model(path);
    REQUIRE(model.has_value());
    return *model;
}

OriginalModel original_of(const HighsLp& model) {
    auto original = mip_concurrent::to_original_model(model, kFeasTol);
    REQUIRE(original.has_value());
    return *original;
}

SolutionNames names_of(const HighsLp& model) {
    return {.columns = model.col_names_, .rows = model.row_names_};
}

// An empty directory of this test's own under the system's temporary one.
std::filesystem::path fresh_dir(std::string_view name) {
    const std::filesystem::path dir = std::filesystem::temp_directory_path() /
                                      std::format("mip_concurrent_{}_{}", name, ::getpid());
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    return dir;
}

// What HiGHS's reader takes from `path` over `model`.
HighsSolution read_solution(const HighsLp& model, const std::filesystem::path& path) {
    Highs highs;
    highs.setOptionValue("output_flag", false);
    REQUIRE(highs.passModel(model) == HighsStatus::kOk);
    REQUIRE(highs.readSolution(path.string()) != HighsStatus::kError);
    return highs.getSolution();
}

// The column values HiGHS's reader takes from `path`, which holds some.
std::vector<double> read_back(const HighsLp& model, const std::filesystem::path& path) {
    HighsSolution solution = read_solution(model, path);
    REQUIRE(solution.value_valid);
    return std::move(solution.col_value);
}

std::vector<std::string> lines_of(const std::filesystem::path& path) {
    std::ifstream file(path);
    std::vector<std::string> lines;
    for (std::string line; std::getline(file, line);) {
        lines.push_back(line);
    }
    return lines;
}

// The value of `key=` in a solution file's comment line.
std::string_view field(std::string_view comment, std::string_view key) {
    const std::string tag = std::format(" {}=", key);
    const std::size_t at = comment.find(tag);
    REQUIRE(at != std::string_view::npos);
    std::string_view value = comment.substr(at + tag.size());
    return value.substr(0, value.find(' '));
}

double number(std::string_view text) {
    double value = 0.0;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    REQUIRE(parsed.ec == std::errc{});
    REQUIRE(parsed.ptr == text.data() + text.size());
    return value;
}

std::size_t count(std::string_view text) {
    std::size_t value = 0;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    REQUIRE(parsed.ec == std::errc{});
    return value;
}

}  // namespace

TEST_CASE("HiGHS reads a solution file back exactly", "[solution_files]") {
    const HighsLp model = read(kInstancesDir + "/egout.mps");
    const OriginalModel original = original_of(model);
    // Values no short decimal holds, so only a round trip reads them back.
    std::vector<double> x(static_cast<std::size_t>(model.num_col_));
    for (std::size_t j = 0; j < x.size(); ++j) {
        x[j] = 1.0 / static_cast<double>(j + 3);
    }
    const std::filesystem::path path = fresh_dir("round_trip") / "x.sol";
    REQUIRE(mip_concurrent::write_solution_file(path, original, names_of(model), x,
                                                {.status = "Optimal",
                                                 .comment = "# a comment",
                                                 .objective = 1.0 / 3.0,
                                                 .dual_bound = 0.25,
                                                 .gap = 0.5}));
    CHECK_FALSE(std::filesystem::exists(path.string() + ".tmp"));
    CHECK(read_back(model, path) == x);
    const std::vector<std::string> lines = lines_of(path);
    REQUIRE(lines.size() > 3);
    CHECK(lines[1] == "Optimal");
    CHECK(lines[2] == "# a comment");
}

TEST_CASE("a model without names reads its file back in order", "[solution_files]") {
    HighsLp model = read(kInstancesDir + "/egout.mps");
    model.col_names_.clear();
    model.row_names_.clear();
    const OriginalModel original = original_of(model);
    std::vector<double> x(static_cast<std::size_t>(model.num_col_));
    for (std::size_t j = 0; j < x.size(); ++j) {
        x[j] = static_cast<double>(j);
    }
    const std::filesystem::path path = fresh_dir("no_names") / "x.sol";
    REQUIRE(mip_concurrent::write_solution_file(path, original, names_of(model), x,
                                                {.status = "Unknown", .comment = {}}));
    CHECK(read_back(model, path) == x);
}

TEST_CASE("a file without a solution says None, as HiGHS's does", "[solution_files]") {
    const HighsLp model = read(kInstancesDir + "/egout.mps");
    const OriginalModel original = original_of(model);
    const std::filesystem::path path = fresh_dir("none") / "x.sol";
    REQUIRE(mip_concurrent::write_solution_file(path, original, names_of(model), {},
                                                {.status = "Infeasible", .comment = {}}));
    CHECK_FALSE(read_solution(model, path).value_valid);
    const std::vector<std::string> lines = lines_of(path);
    REQUIRE(lines.size() > 4);
    CHECK(lines[3] == "# Primal solution values");
    CHECK(lines[4] == "None");
}

TEST_CASE("a race writes a file per trace entry and no other", "[solution_files][highs][race]") {
    const std::string model_path = kInstancesDir + "/dcmulti.mps";
    const HighsLp model = read(model_path);
    const std::filesystem::path dir = fresh_dir("race") / "sols";
    const std::filesystem::path final_file = dir.parent_path() / "final.sol";
    Options options;
    options.threads = 4;
    options.gaps = {.relative = 0.0, .absolute = 0.0};
    // A hang guard only.
    options.time_limit_s = 60.0;
    options.solution_dir = dir.string();
    options.solution_file = final_file.string();
    Highs highs;
    highs.setOptionValue("output_flag", false);
    REQUIRE(highs.readModel(model_path) != HighsStatus::kError);
    // No later than the race's start, which the trace's times count from.
    const auto before = std::chrono::system_clock::now();
    const auto result = mip_concurrent::solve(highs, options);
    REQUIRE(result.has_value());
    REQUIRE(result->status == mip_concurrent::RaceStatus::kOptimal);
    CHECK(std::abs(result->objective - kDcmultiOptimum) < 1e-4);
    const std::vector<Incumbent>& trace = result->trace;
    REQUIRE_FALSE(trace.empty());

    std::size_t files = 0;
    while (std::filesystem::exists(dir / mip_concurrent::solution_file_name(files + 1))) {
        ++files;
    }
    REQUIRE(files == trace.size());
    CHECK_FALSE(mip_concurrent::holds_solution_files(dir / "missing"));

    double previous = std::numeric_limits<double>::infinity();
    auto previous_date = std::filesystem::file_time_type::min();
    for (std::size_t n = 1; n <= files; ++n) {
        const std::filesystem::path path = dir / mip_concurrent::solution_file_name(n);
        INFO(path.string());
        const std::vector<double> x = read_back(model, path);
        CHECK(is_feasible(model, x));
        const std::vector<std::string> lines = lines_of(path);
        REQUIRE(lines.size() > 6);
        const std::string_view comment = lines[2];
        // HiGHS's reader skips no more of it, newline included (its
        // `kMaxLineLength`).
        CHECK(comment.size() < 80);
        CHECK(comment.starts_with("# sequence="));
        CHECK(count(field(comment, "sequence")) == n);
        REQUIRE(lines[5].starts_with("Objective "));
        const double objective = number(std::string_view(lines[5]).substr(10));
        const double time_s = number(field(comment, "time_s"));
        // Exact: the file's text reads back as the trace's double.
        CHECK(objective == trace[n - 1].objective);
        CHECK(time_s == trace[n - 1].time_s);
        CHECK(count(field(comment, "worker")) == trace[n - 1].worker);
        CHECK(field(comment, "source") == std::string(1, trace[n - 1].source));
        // dcmulti minimises.
        CHECK(objective <= previous);
        previous = objective;
        // Dated in order, and no earlier than the time it records.  In double
        // parentheses, so that Catch2 prints no date: libc++'s file clock
        // counts in __int128, which it cannot print.
        const auto date = std::filesystem::last_write_time(path);
        CHECK((date >= previous_date));
        previous_date = date;
        const auto recorded =
            before + std::chrono::duration_cast<std::chrono::system_clock::duration>(
                         std::chrono::duration<double>(time_s));
        CHECK((std::chrono::file_clock::to_sys(date) + kFileClockSlack >= recorded));
    }
    // The reported solution can be the last entry found again, within the
    // trace's margin: only `solution_file` has that vector.
    CHECK(std::abs(previous - result->objective) <=
          mip_concurrent::kImportMargin * std::max(1.0, std::abs(result->objective)));
    CHECK(read_back(model, final_file) == result->solution);
    const std::vector<std::string> final_lines = lines_of(final_file);
    REQUIRE(final_lines.size() > 1);
    CHECK(final_lines[1] == "Optimal");

    SECTION("a directory holding an earlier race's files is refused") {
        const auto again = mip_concurrent::solve(highs, options);
        REQUIRE_FALSE(again.has_value());
        CHECK_THAT(again.error(), Catch::Matchers::ContainsSubstring("already holds"));
    }
}

TEST_CASE("an unwritable solution file is refused before the race", "[solution_files][highs]") {
    Highs highs;
    highs.setOptionValue("output_flag", false);
    REQUIRE(highs.readModel(kInstancesDir + "/flugpl.mps") != HighsStatus::kError);
    Options options;
    options.threads = 1;
    const std::filesystem::path dir = fresh_dir("unwritable");
    options.solution_file = (dir / "missing" / "x.sol").string();
    const auto result = mip_concurrent::solve(highs, options);
    REQUIRE_FALSE(result.has_value());
    CHECK_THAT(result.error(), Catch::Matchers::ContainsSubstring("cannot write"));
    CHECK_THAT(result.error(), Catch::Matchers::ContainsSubstring("No such file"));
}

TEST_CASE("the probe touches neither the file nor leaves its temporary", "[solution_files]") {
    const std::filesystem::path dir = fresh_dir("probe");
    const std::filesystem::path path = dir / "kept.sol";
    {
        std::ofstream out(path);
        out << "earlier\n";
    }
    REQUIRE(mip_concurrent::probe_solution_file(path).has_value());
    CHECK(lines_of(path) == std::vector<std::string>{"earlier"});
    CHECK_FALSE(std::filesystem::exists(dir / "kept.sol.tmp"));
    REQUIRE(mip_concurrent::probe_solution_file(dir / "new.sol").has_value());
    CHECK_FALSE(std::filesystem::exists(dir / "new.sol"));
    CHECK_FALSE(std::filesystem::exists(dir / "new.sol.tmp"));
    // A directory there is refused: the rename could not replace it.
    const auto refused = mip_concurrent::probe_solution_file(dir);
    REQUIRE_FALSE(refused.has_value());
    CHECK_THAT(refused.error(), Catch::Matchers::ContainsSubstring("a directory"));
}

TEST_CASE("the last incumbent found again gets no second file", "[solution_files][highs]") {
    const HighsLp model = read(kInstancesDir + "/egout.mps");
    const OriginalModel original = original_of(model);
    const std::filesystem::path dir = fresh_dir("found_again");
    const std::vector<double> x(static_cast<std::size_t>(model.num_col_), 0.0);
    std::vector<double> other = x;
    other.front() = 1.0;
    // The race reports the last entry as another worker has it: the same
    // vector an ulp better, or another vector of the same objective.
    const bool ulp_better = GENERATE(true, false);
    INFO("ulp better " << ulp_better);
    const double reported = ulp_better ? std::nextafter(2.0, 0.0) : 2.0;
    std::vector<Incumbent> entries;
    {
        SolutionFiles files(dir, original, names_of(model));
        IncumbentTrace trace(OriginalModel::Sense::kMinimize, IncumbentTrace::Clock::now(), {},
                             &files);
        trace.record(1, 2.0, 'T', std::make_shared<const std::vector<double>>(x));
        entries = trace.finish(reported, 3, ulp_better ? x : other);
        REQUIRE_FALSE(files.finish().has_value());
    }
    REQUIRE(entries.size() == 1);
    CHECK_FALSE(std::filesystem::exists(dir / mip_concurrent::solution_file_name(2)));
    const std::filesystem::path path = dir / mip_concurrent::solution_file_name(1);
    CHECK(read_back(model, path) == x);
    CHECK(lines_of(path).at(5) == "Objective 2");
}

TEST_CASE("a better reported solution gets its entry's file", "[solution_files][highs]") {
    const HighsLp model = read(kInstancesDir + "/egout.mps");
    const OriginalModel original = original_of(model);
    const std::filesystem::path dir = fresh_dir("reported_better");
    const std::vector<double> x(static_cast<std::size_t>(model.num_col_), 0.0);
    std::vector<double> better = x;
    better.front() = 1.0;
    std::vector<Incumbent> entries;
    {
        SolutionFiles files(dir, original, names_of(model));
        IncumbentTrace trace(OriginalModel::Sense::kMinimize, IncumbentTrace::Clock::now(), {},
                             &files);
        trace.record(1, 2.0, 'T', std::make_shared<const std::vector<double>>(x));
        entries = trace.finish(1.0, 3, better);
        REQUIRE_FALSE(files.finish().has_value());
    }
    REQUIRE(entries.size() == 2);
    CHECK_FALSE(std::filesystem::exists(dir / mip_concurrent::solution_file_name(3)));
    const std::filesystem::path path = dir / mip_concurrent::solution_file_name(2);
    CHECK(read_back(model, path) == better);
    const std::vector<std::string> lines = lines_of(path);
    CHECK(lines.at(2) ==
          std::format("# sequence=2 time_s={} worker=3 source=*", entries.back().time_s));
    CHECK(lines.at(5) == "Objective 1");
}

TEST_CASE("files posted from several threads are numbered in the trace's order",
          "[solution_files][highs][race]") {
    const HighsLp model = read(kInstancesDir + "/egout.mps");
    const OriginalModel original = original_of(model);
    const std::filesystem::path dir = fresh_dir("posts");
    constexpr std::size_t kThreads = 4;
    constexpr std::size_t kPosts = 25;
    const auto start = IncumbentTrace::Clock::now();
    std::vector<Incumbent> trace_entries;
    {
        SolutionFiles files(dir, original, names_of(model));
        IncumbentTrace trace(OriginalModel::Sense::kMinimize, start, {}, &files);
        // Written as posted, not batched for `finish`: the first file
        // appears while the writer is still open.  The wait is a hang guard.
        trace.record(0, 2000.0, 'T',
                     std::make_shared<const std::vector<double>>(
                         static_cast<std::size_t>(model.num_col_), 2000.0));
        const auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        while (!std::filesystem::exists(dir / mip_concurrent::solution_file_name(1)) &&
               std::chrono::steady_clock::now() < give_up) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        REQUIRE(std::filesystem::exists(dir / mip_concurrent::solution_file_name(1)));
        std::latch go(kThreads);
        {
            std::vector<std::jthread> threads;
            threads.reserve(kThreads);
            for (std::size_t t = 0; t < kThreads; ++t) {
                threads.emplace_back([&, t] {
                    go.arrive_and_wait();
                    for (std::size_t k = 0; k < kPosts; ++k) {
                        // Interleaved objectives, so the threads' improvements
                        // race each other; the vector names its objective.
                        const double objective = 1000.0 - static_cast<double>((k * kThreads) + t);
                        auto x = std::make_shared<std::vector<double>>(
                            static_cast<std::size_t>(model.num_col_), 0.0);
                        (*x)[0] = objective;
                        trace.record(t, objective, 'T', std::move(x));
                    }
                });
            }
        }
        trace_entries = trace.finish(trace.since(0).back().objective, 0);
        REQUIRE_FALSE(files.finish().has_value());
    }
    REQUIRE_FALSE(trace_entries.empty());
    std::size_t files = 0;
    while (std::filesystem::exists(dir / mip_concurrent::solution_file_name(files + 1))) {
        ++files;
    }
    REQUIRE(files == trace_entries.size());
    for (std::size_t n = 1; n <= files; ++n) {
        const std::filesystem::path path = dir / mip_concurrent::solution_file_name(n);
        const std::vector<std::string> lines = lines_of(path);
        REQUIRE(lines.size() > 5);
        CHECK(count(field(lines[2], "sequence")) == n);
        CHECK(lines[5] == std::format("Objective {}", trace_entries[n - 1].objective));
        CHECK(read_back(model, path).front() == trace_entries[n - 1].objective);
    }
}
