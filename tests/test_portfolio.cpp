// The portfolio file and seat assignment: what the parser accepts and
// refuses, how a config combines with the built-in seats, and which seat and
// seed each of K workers gets.

#include "portfolio.h"
#include "race.h"

#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <filesystem>
#include <format>
#include <fstream>
#include <limits>
#include <string>
#include <unistd.h>
#include <vector>

using mip_concurrent::OptionSetting;
using mip_concurrent::parse_portfolio;
using mip_concurrent::Portfolio;
using mip_concurrent::WorkerConfig;

namespace {

// Two seats, `a` with one option and seed offset 10, `b` with none.
Portfolio two_seats() {
    auto portfolio = parse_portfolio(
        "mip_rel_gap = 0.01\n"
        "[a]\n"
        "seed = 10\n"
        "presolve = off\n"
        "[b]\n");
    REQUIRE(portfolio.has_value());
    return *portfolio;
}

std::vector<std::string> names(const std::vector<OptionSetting>& options) {
    std::vector<std::string> out;
    out.reserve(options.size());
    for (const OptionSetting& option : options) {
        out.push_back(option.name);
    }
    return out;
}

// The value option `name` ends up with for a worker: the engine applies the
// options in order, so the last setting wins.
std::string last_value(const WorkerConfig& worker, const std::string& name) {
    std::string value;
    for (const OptionSetting& option : worker.options) {
        if (option.name == name) {
            value = option.value;
        }
    }
    return value;
}

}  // namespace

TEST_CASE("a file without seats is an engine options file", "[portfolio]") {
    const auto portfolio = parse_portfolio(
        "# a comment\n"
        "\n"
        "mip_rel_gap = 0.01\n"
        "  presolve=off  \r\n"
        "solution_file = \"out.sol\"\n"
        "mip_max_nodes = 10");
    REQUIRE(portfolio.has_value());
    CHECK(portfolio->seats.empty());
    const std::vector<OptionSetting>& options = portfolio->common;
    REQUIRE(options.size() == 4);
    CHECK(options[0].name == "mip_rel_gap");
    CHECK(options[0].value == "0.01");
    CHECK(options[1].name == "presolve");
    CHECK(options[1].value == "off");
    CHECK(options[2].value == "out.sol");
    CHECK(options[3].name == "mip_max_nodes");
    CHECK(options[3].value == "10");
}

TEST_CASE("portfolio lines follow the engine reader's rules", "[portfolio]") {
    // The engine's reader refuses these too: a line with no `=`, one with
    // nothing after it, and a blank line holding anything but spaces.
    CHECK_FALSE(parse_portfolio("mip_rel_gap 0.01\n").has_value());
    CHECK_FALSE(parse_portfolio("mip_rel_gap =\n").has_value());
    CHECK_FALSE(parse_portfolio("\t\n").has_value());
    CHECK_FALSE(parse_portfolio("\r\n").has_value());
    CHECK_FALSE(parse_portfolio(" = 0.01\n").has_value());
    // ...and accepts these: a line of spaces, and a value that trims to empty.
    const auto lenient = parse_portfolio("   \nsolution_file = \n");
    REQUIRE(lenient.has_value());
    REQUIRE(lenient->common.size() == 1);
    CHECK(lenient->common.front().value.empty());
}

TEST_CASE("seats take the settings below their header", "[portfolio]") {
    const Portfolio portfolio = two_seats();
    CHECK(names(portfolio.common) == std::vector<std::string>{"mip_rel_gap"});
    REQUIRE(portfolio.seats.size() == 2);
    CHECK(portfolio.seats[0].name == "a");
    CHECK(portfolio.seats[0].seed == 10);
    CHECK(names(portfolio.seats[0].options) == std::vector<std::string>{"presolve"});
    CHECK(portfolio.seats[1].name == "b");
    CHECK(portfolio.seats[1].seed == 1);  // its index
    CHECK(portfolio.seats[1].options.empty());

    const auto spaced = parse_portfolio("  [ spaced name ]  \r\n");
    REQUIRE(spaced.has_value());
    CHECK(spaced->seats.front().name == "spaced name");
}

TEST_CASE("the portfolio's own lines are checked", "[portfolio]") {
    CHECK_FALSE(parse_portfolio("[]\n").has_value());
    const auto outside = parse_portfolio("seed = 1\n");
    REQUIRE_FALSE(outside.has_value());
    CHECK(outside.error().contains("belongs to a seat"));
    CHECK_FALSE(parse_portfolio("[a]\nseed = -1\n").has_value());
    CHECK_FALSE(parse_portfolio("[a]\nseed = x\n").has_value());
    CHECK_FALSE(parse_portfolio("[a]\nseed = 2147483648\n").has_value());
    CHECK_FALSE(parse_portfolio("[a]\nseed = 1048576\n").has_value());  // kMaxSeedOffset
    CHECK(parse_portfolio("[a]\nseed = 1048575\n").has_value());
    CHECK_FALSE(parse_portfolio("[a\n").has_value());
    CHECK_FALSE(parse_portfolio("[a]\n[b]\n[a]\n").has_value());  // a name twice
    CHECK_FALSE(parse_portfolio("[a]\nseed = 1\nseed = 2\n").has_value());
    CHECK(parse_portfolio("[a]\nseed = 1\n[b]\nseed = 2\n").has_value());
}

TEST_CASE("a parse error shows a carriage return", "[portfolio]") {
    const auto crlf = parse_portfolio("mip_rel_gap = 0.01\r\n\r\n");
    REQUIRE_FALSE(crlf.has_value());
    CHECK(crlf.error().contains("line 2"));
    CHECK(crlf.error().contains("'\\r'"));
}

TEST_CASE("read_portfolio_file loads a config file", "[portfolio]") {
    const std::filesystem::path path =
        std::filesystem::temp_directory_path() / std::format("mip_concurrent_{}.cfg", ::getpid());
    {
        std::ofstream file(path);
        file << "mip_rel_gap = 0.01\n[fast]\nseed = 3\npresolve = off\n";
    }
    const auto portfolio = mip_concurrent::read_portfolio_file(path.string());
    std::filesystem::remove(path);
    REQUIRE(portfolio.has_value());
    CHECK(names(portfolio->common) == std::vector<std::string>{"mip_rel_gap"});
    REQUIRE(portfolio->seats.size() == 1);
    CHECK(portfolio->seats.front().name == "fast");
    CHECK(portfolio->seats.front().seed == 3);

    CHECK_FALSE(mip_concurrent::read_portfolio_file(path.string()).has_value());
}

TEST_CASE("a seat overrides its own file's common options", "[portfolio]") {
    const auto portfolio = parse_portfolio("presolve = on\n[a]\npresolve = off\n[b]\n");
    REQUIRE(portfolio.has_value());
    const std::vector<WorkerConfig> workers = mip_concurrent::assign_seats(*portfolio, 2, 0);
    CHECK(last_value(workers[0], "presolve") == "off");
    CHECK(last_value(workers[1], "presolve") == "on");
}

TEST_CASE("a config's seats replace the defaults' and its options add to them", "[portfolio]") {
    const Portfolio defaults = two_seats();

    // A plain options file overrides every default seat, even one that sets
    // the same option.
    const Portfolio tuned = mip_concurrent::with_config(
        defaults, *parse_portfolio("mip_max_nodes = 5\npresolve = on\n"));
    REQUIRE(tuned.seats.size() == 2);
    for (const WorkerConfig& worker : mip_concurrent::assign_seats(tuned, 2, 0)) {
        INFO(worker.name);
        CHECK(last_value(worker, "mip_max_nodes") == "5");
        CHECK(last_value(worker, "presolve") == "on");
        CHECK(last_value(worker, "mip_rel_gap") == "0.01");
    }

    const Portfolio replaced =
        mip_concurrent::with_config(defaults, *parse_portfolio("[only]\npresolve = on\n"));
    CHECK(names(replaced.common) == std::vector<std::string>{"mip_rel_gap"});
    REQUIRE(replaced.seats.size() == 1);
    CHECK(replaced.seats.front().name == "only");
}

TEST_CASE("K workers take the first K seats, then cycle", "[portfolio]") {
    const Portfolio portfolio = two_seats();

    const std::vector<WorkerConfig> one = mip_concurrent::assign_seats(portfolio, 1, 100);
    REQUIRE(one.size() == 1);
    CHECK(one[0].name == "a");
    CHECK(one[0].seed == 110);
    CHECK(names(one[0].options) == std::vector<std::string>{"mip_rel_gap", "presolve"});

    const std::vector<WorkerConfig> five = mip_concurrent::assign_seats(portfolio, 5, 100);
    REQUIRE(five.size() == 5);
    const std::vector<std::string> seats = {five[0].name, five[1].name, five[2].name, five[3].name,
                                            five[4].name};
    CHECK(seats == std::vector<std::string>{"a", "b", "a", "b", "a"});
    // Base + the seat's offset + 11 per completed cycle: the largest offset,
    // 10, plus one, which is more than the two seats.
    CHECK(five[0].seed == 110);
    CHECK(five[1].seed == 101);
    CHECK(five[2].seed == 121);
    CHECK(five[3].seed == 112);
    CHECK(five[4].seed == 132);
    // Rows permuted by the worker's index alone, whatever the base seed.
    for (std::size_t i = 0; i < five.size(); ++i) {
        CHECK(five[i].row_permutation == i);
    }
    CHECK(five[2].options.size() == five[0].options.size());
}

TEST_CASE("cycled seeds stay distinct under custom offsets", "[portfolio]") {
    // Two seats with the same options, offsets 0 and 2: a stride of S = 2
    // would give workers 1 and 2 the same seed.
    const auto portfolio = parse_portfolio("[x]\nseed = 0\n[y]\nseed = 2\n");
    REQUIRE(portfolio.has_value());
    const std::vector<WorkerConfig> configs = mip_concurrent::assign_seats(*portfolio, 6, 0);
    std::vector<int> seeds;
    seeds.reserve(configs.size());
    for (const WorkerConfig& config : configs) {
        seeds.push_back(config.seed);
    }
    CHECK(seeds == std::vector<int>{0, 2, 3, 5, 6, 8});
}

TEST_CASE("seeds stay distinct across the wrap at the offset bound", "[portfolio]") {
    // The largest offset, a base seed at the top of the range, and enough
    // workers to wrap: without the bound on offsets an offset of 2^31 - 1
    // gave every worker one seed.
    const auto portfolio =
        parse_portfolio(std::format("[a]\nseed = {}\n", mip_concurrent::kMaxSeedOffset - 1));
    REQUIRE(portfolio.has_value());
    const std::vector<WorkerConfig> configs =
        mip_concurrent::assign_seats(*portfolio, 64, std::numeric_limits<int>::max());
    std::vector<int> seeds;
    seeds.reserve(configs.size());
    for (const WorkerConfig& config : configs) {
        CHECK(config.seed >= 0);
        seeds.push_back(config.seed);
    }
    std::ranges::sort(seeds);
    CHECK(std::ranges::adjacent_find(seeds) == seeds.end());
}

TEST_CASE("seat seeds wrap to the non-negative int range", "[portfolio]") {
    const std::vector<WorkerConfig> high =
        mip_concurrent::assign_seats(two_seats(), 1, std::numeric_limits<int>::max());
    CHECK(high[0].seed == 9);  // 2^31 - 1 + 10, wrapped
    const std::vector<WorkerConfig> low = mip_concurrent::assign_seats(two_seats(), 2, -5);
    CHECK(low[0].seed == 5);                                    // -5 + 10
    CHECK(low[1].seed == std::numeric_limits<int>::max() - 3);  // -5 + 1 = -4, wrapped
}

TEST_CASE("a portfolio without seats seeds workers in turn", "[portfolio]") {
    const std::vector<WorkerConfig> configs =
        mip_concurrent::assign_seats(*parse_portfolio("mip_rel_gap = 0.01\n"), 3, 5);
    REQUIRE(configs.size() == 3);
    for (std::size_t i = 0; i < configs.size(); ++i) {
        CHECK(configs[i].seed == 5 + static_cast<int>(i));
        CHECK(names(configs[i].options) == std::vector<std::string>{"mip_rel_gap"});
    }
}

TEST_CASE("heuristic workers follow the HiGHS workers", "[portfolio]") {
    std::vector<WorkerConfig> configs = mip_concurrent::assign_seats(two_seats(), 2, 100);
    mip_concurrent::add_heuristic_workers(configs, 2, 1, 100);
    REQUIRE(configs.size() == 5);
    CHECK(configs[0].kind == mip_concurrent::WorkerKind::kMip);
    CHECK(configs[1].kind == mip_concurrent::WorkerKind::kMip);
    for (std::size_t i = 2; i < 4; ++i) {
        CHECK(configs[i].kind == mip_concurrent::WorkerKind::kLocalMip);
        CHECK(configs[i].name == "local-mip");
        CHECK(configs[i].options.empty());
    }
    CHECK(configs[4].kind == mip_concurrent::WorkerKind::kFj);
    CHECK(configs[4].name == "fj");
    CHECK(configs[2].seed == 102);
    CHECK(configs[4].seed == 104);

    std::vector<WorkerConfig> none;
    mip_concurrent::add_heuristic_workers(none, 0, 0, 0);
    CHECK(none.empty());
}

TEST_CASE("default seats take the last seats' places, never the first", "[portfolio]") {
    // mip-concurrent #68: without solution exchange the LNS seat becomes a
    // default branch-and-bound seat, as in the paper's Table 2.
    // Seats a and b; b's options are a's less `presolve`.
    std::vector<WorkerConfig> configs = mip_concurrent::assign_seats(two_seats(), 2, 100);
    configs[1].log_file = "worker_1.log";
    const std::vector<WorkerConfig> seats = configs;
    REQUIRE(names(seats[1].options) != names(seats[0].options));
    mip_concurrent::add_default_seats(configs, 1);
    CHECK(configs[0].name == seats[0].name);
    CHECK(configs[1].name == seats[0].name);
    CHECK(configs[1].kind == mip_concurrent::WorkerKind::kMip);
    CHECK(names(configs[1].options) == names(seats[0].options));
    CHECK(configs[1].seed == seats[1].seed);
    CHECK(configs[1].row_permutation == seats[1].row_permutation);
    CHECK(configs[1].log_file == "worker_1.log");
    CHECK(configs.front().dual_worker);
    CHECK_FALSE(configs[1].dual_worker);

    std::vector<WorkerConfig> all = seats;
    mip_concurrent::add_default_seats(all, 5);
    CHECK(all.front().dual_worker);
    for (std::size_t i = 1; i < all.size(); ++i) {
        CHECK(all[i].name == seats[0].name);
        CHECK_FALSE(all[i].dual_worker);
    }
    std::vector<WorkerConfig> none;
    mip_concurrent::add_default_seats(none, 1);
    CHECK(none.empty());
}

TEST_CASE("LNS workers take the last seats' places", "[portfolio]") {
    std::vector<WorkerConfig> configs = mip_concurrent::assign_seats(two_seats(), 3, 100);
    configs[2].log_file = "worker_2.log";
    const std::vector<WorkerConfig> seats = configs;
    REQUIRE_FALSE(seats[2].options.empty());
    mip_concurrent::add_lns_workers(configs, 1);
    mip_concurrent::add_heuristic_workers(configs, 1, 1, 100);
    REQUIRE(configs.size() == 5);
    for (std::size_t i = 0; i < 2; ++i) {
        CHECK(configs[i].kind == mip_concurrent::WorkerKind::kMip);
        CHECK(configs[i].name == seats[i].name);
        CHECK(names(configs[i].options) == names(seats[i].options));
    }
    // Its seat's seed and log file, no options: a sub-solve takes none.
    CHECK(configs[2].kind == mip_concurrent::WorkerKind::kLns);
    CHECK(configs[2].name == "lns");
    CHECK(configs[2].seed == seats[2].seed);
    CHECK(configs[2].log_file == "worker_2.log");
    CHECK(configs[2].options.empty());
    CHECK(configs[3].kind == mip_concurrent::WorkerKind::kLocalMip);
    CHECK(configs[4].kind == mip_concurrent::WorkerKind::kFj);

    const auto is_lns = [](const WorkerConfig& c) {
        return c.kind == mip_concurrent::WorkerKind::kLns;
    };
    std::vector<WorkerConfig> unchanged = seats;
    mip_concurrent::add_lns_workers(unchanged, 0);
    CHECK(std::ranges::none_of(unchanged, is_lns));
    std::vector<WorkerConfig> all = seats;
    mip_concurrent::add_lns_workers(all, 5);
    CHECK(std::ranges::all_of(all, is_lns));
}
