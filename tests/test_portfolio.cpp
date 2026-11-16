// The portfolio file and seat assignment: what the parser accepts and
// refuses, how a config combines with the built-in seats, and which seat and
// seed each of K workers gets.

#include "portfolio.h"
#include "race.h"

#include <algorithm>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <filesystem>
#include <format>
#include <fstream>
#include <limits>
#include <string>
#include <string_view>
#include <unistd.h>
#include <utility>
#include <vector>

using mip_concurrent::OptionSetting;
using mip_concurrent::parse_portfolio;
using mip_concurrent::Portfolio;
using mip_concurrent::TreeLocalSearch;
using mip_concurrent::WorkerConfig;
using mip_concurrent::WorkerKind;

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

TEST_CASE("a seat says what worker it runs", "[portfolio]") {
    const auto portfolio = parse_portfolio(
        "presolve = off\n"
        "[a]\n"
        "[l]\n"
        "worker = lns\n"
        "[m]\n"
        "worker = local-mip\n"
        "[f]\n"
        "worker = fj\n"
        "[h]\n"
        "worker = highs\n"
        "tree_local_search = local-mip\n");
    REQUIRE(portfolio.has_value());
    const std::vector<WorkerConfig> configs = mip_concurrent::assign_seats(*portfolio, 5, 0);
    CHECK(configs[0].kind == WorkerKind::kMip);
    CHECK(configs[1].kind == WorkerKind::kLns);
    CHECK(configs[2].kind == WorkerKind::kLocalMip);
    CHECK(configs[3].kind == WorkerKind::kFj);
    CHECK(configs[4].kind == WorkerKind::kMip);
    // The common options are the HiGHS seats' only.
    CHECK(names(configs[0].options) == std::vector<std::string>{"presolve"});
    for (std::size_t i = 1; i < 4; ++i) {
        CHECK(configs[i].options.empty());
        CHECK(std::cmp_equal(configs[i].seed, i));
    }
    CHECK(configs[0].tree_local_search == TreeLocalSearch::kBoth);
    CHECK(configs[4].tree_local_search == TreeLocalSearch::kLocalMip);
}

TEST_CASE("'like' starts a seat from an earlier one", "[portfolio]") {
    const auto portfolio = parse_portfolio(
        "[a]\n"
        "seed = 7\n"
        "presolve = off\n"
        "tree_local_search = fj\n"
        "[b]\n"
        "like = a\n"
        "mip_max_nodes = 5\n"
        "[l]\n"
        "worker = lns\n"
        "[l2]\n"
        "like = l\n");
    REQUIRE(portfolio.has_value());
    const WorkerConfig& b = portfolio->seats[1];
    CHECK(names(b.options) == std::vector<std::string>{"presolve", "mip_max_nodes"});
    CHECK(b.tree_local_search == TreeLocalSearch::kFj);
    // Its own seed: the seat's index, not a's.
    CHECK(b.seed == 1);
    CHECK(portfolio->seats[3].kind == WorkerKind::kLns);
    // `like` copies; it does not alias.
    CHECK(names(portfolio->seats[0].options) == std::vector<std::string>{"presolve"});
}

TEST_CASE("the worker keys are checked", "[portfolio]") {
    const auto refused = [](std::string_view text, std::string_view what) {
        const auto parsed = parse_portfolio(text);
        INFO(text);
        REQUIRE_FALSE(parsed.has_value());
        CHECK(parsed.error().contains(what));
    };
    refused("worker = lns\n", "belongs to a seat");
    refused("[a]\nworker = cplex\n", "'worker' takes");
    refused("[a]\nworker = lns\nworker = lns\n", "twice");
    refused("[a]\nworker = lns\npresolve = off\n", "takes no engine options");
    refused("[a]\npresolve = off\nworker = lns\n", "only a highs seat");
    refused("[a]\ntree_local_search = fj\nworker = lns\n", "only a highs seat");
    refused("[a]\nworker = local-mip\ntree_local_search = fj\n", "only a highs seat");
    // A mode taken through `like` is the seat's too.
    refused("[a]\ntree_local_search = fj\n[b]\nlike = a\nworker = lns\n", "only a highs seat");
    refused("[a]\ntree_local_search = all\n", "takes both, fj or local-mip");
    refused("[a]\ntree_local_search = fj\ntree_local_search = fj\n", "twice");
    refused("[a]\nlike = a\n", "names no earlier seat");
    refused("[a]\nlike = b\n[b]\n", "names no earlier seat");
    refused("[a]\n[b]\nseed = 3\nlike = a\n", "first line");
    // A `like` seat's kind may be set again, and its mode.
    CHECK(parse_portfolio("[a]\n[b]\nlike = a\nworker = lns\n").has_value());
    CHECK(parse_portfolio("[a]\ntree_local_search = fj\n[b]\nlike = a\n"
                          "tree_local_search = local-mip\n")
              .has_value());
}

TEST_CASE("a plain config overrides only the HiGHS seats", "[portfolio]") {
    const Portfolio tuned = mip_concurrent::with_config(
        *parse_portfolio("[a]\n[l]\nworker = lns\n"), *parse_portfolio("presolve = on\n"));
    REQUIRE(tuned.seats.size() == 2);
    CHECK(names(tuned.seats[0].options) == std::vector<std::string>{"presolve"});
    CHECK(tuned.seats[1].options.empty());
}

TEST_CASE("without solution exchange each LNS entry is a default seat", "[portfolio]") {
    // mip-concurrent #68: as in the paper's Table 2, the LNS seat becomes a
    // default branch-and-bound seat, the first HiGHS seat's settings.
    const auto portfolio = parse_portfolio(
        "[l]\nworker = lns\n[a]\npresolve = off\ntree_local_search = fj\n[b]\n"
        "[m]\nworker = local-mip\n");
    REQUIRE(portfolio.has_value());
    std::vector<WorkerConfig> configs = mip_concurrent::assign_seats(*portfolio, 5, 100);
    configs[4].log_file = "worker_4.log";
    const std::vector<WorkerConfig> seats = configs;
    mip_concurrent::lns_to_default_seats(configs);
    for (const std::size_t i : {std::size_t{0}, std::size_t{4}}) {
        INFO(i);
        CHECK(configs[i].name == "a");
        CHECK(configs[i].kind == WorkerKind::kMip);
        CHECK(names(configs[i].options) == names(seats[1].options));
        CHECK(configs[i].tree_local_search == TreeLocalSearch::kFj);
        CHECK(configs[i].seed == seats[i].seed);
        CHECK(configs[i].row_permutation == seats[i].row_permutation);
        CHECK_FALSE(configs[i].dual_worker);
    }
    CHECK(configs[4].log_file == "worker_4.log");
    CHECK(configs[1].dual_worker);
    CHECK(configs[3].kind == WorkerKind::kLocalMip);

    std::vector<WorkerConfig> lns_only = mip_concurrent::assign_seats(*portfolio, 1, 0);
    mip_concurrent::lns_to_default_seats(lns_only);
    CHECK(lns_only.front().kind == WorkerKind::kLns);
    CHECK_FALSE(mip_concurrent::has_mip_worker(lns_only));
}

TEST_CASE("dropping the heuristic workers keeps the others in order", "[portfolio]") {
    const auto portfolio =
        parse_portfolio("[a]\n[m]\nworker = local-mip\n[l]\nworker = lns\n[f]\nworker = fj\n[b]\n");
    REQUIRE(portfolio.has_value());
    std::vector<WorkerConfig> configs = mip_concurrent::assign_seats(*portfolio, 5, 0);
    mip_concurrent::drop_heuristic_workers(configs);
    REQUIRE(configs.size() == 3);
    CHECK(configs[0].name == "a");
    CHECK(configs[1].name == "l");
    CHECK(configs[2].name == "b");
}

TEST_CASE("seat threads go to the first HiGHS seats, the other workers kept", "[portfolio]") {
    // #118: seven entries, five of them HiGHS seats.
    const auto portfolio =
        parse_portfolio("[a]\n[b]\n[m]\nworker = local-mip\n[c]\n[l]\nworker = lns\n[d]\n[e]\n");
    REQUIRE(portfolio.has_value());
    const std::vector<WorkerConfig> seats = mip_concurrent::assign_seats(*portfolio, 7, 3);
    const auto shared = [&](std::size_t seat_threads) {
        std::vector<WorkerConfig> configs = seats;
        mip_concurrent::share_seat_threads(configs, seat_threads);
        std::string layout;
        std::size_t total = 0;
        for (const WorkerConfig& config : configs) {
            layout += std::format("{}{} ", config.name, config.threads);
            total += config.threads;
            // Each kept worker is its seat's, seed and row order included.
            const auto seat = std::ranges::find(seats, config.name, &WorkerConfig::name);
            REQUIRE(seat != seats.end());
            CHECK(config.seed == seat->seed);
            CHECK(config.row_permutation == seat->row_permutation);
        }
        CHECK(total == seats.size());
        CHECK(configs.front().dual_worker);
        return layout;
    };
    CHECK(shared(1) == "a1 b1 m1 c1 l1 d1 e1 ");
    CHECK(shared(0) == "a1 b1 m1 c1 l1 d1 e1 ");
    CHECK(shared(2) == "a2 b2 m1 c1 l1 ");
    CHECK(shared(4) == "a4 b1 m1 l1 ");
    CHECK(shared(9) == "a5 m1 l1 ");
}

TEST_CASE("early FJ turns the first LocalMIP worker alone into an FJ worker", "[portfolio]") {
    // mip-concurrent #92: FJ on the original model while the seats presolve.
    const auto portfolio = parse_portfolio(
        "[a]\n[l]\nworker = lns\n[m]\nworker = local-mip\n[n]\nworker = local-mip\n");
    REQUIRE(portfolio.has_value());
    std::vector<WorkerConfig> configs = mip_concurrent::assign_seats(*portfolio, 6, 7);
    const std::vector<WorkerConfig> seats = configs;
    CHECK(mip_concurrent::early_fj_worker(configs));
    REQUIRE(configs.size() == seats.size());
    CHECK(configs[2].kind == WorkerKind::kFj);
    CHECK(configs[2].name == "m");
    CHECK(configs[2].seed == seats[2].seed);
    for (const std::size_t i :
         {std::size_t{0}, std::size_t{1}, std::size_t{3}, std::size_t{4}, std::size_t{5}}) {
        INFO(i);
        CHECK(configs[i].kind == seats[i].kind);
    }

    std::vector<WorkerConfig> none = mip_concurrent::assign_seats(*portfolio, 2, 0);
    CHECK_FALSE(mip_concurrent::early_fj_worker(none));
    CHECK(none[0].kind == WorkerKind::kMip);
    CHECK(none[1].kind == WorkerKind::kLns);
}

TEST_CASE("the memory guard keeps the threads that fit, at least one", "[portfolio]") {
    // SCIP's estimate: supportcase12's size gives about 834 MB a thread.
    CHECK(mip_concurrent::thread_memory_mb(166782, 799616, 2417197) ==
          Catch::Approx(834.0).epsilon(1e-3));
    CHECK(mip_concurrent::thread_memory_mb(1, 1, 1) == 1.0);
    using mip_concurrent::threads_within_memory;
    CHECK(threads_within_memory(10, 834.0, 7000.0) == 8);
    CHECK(threads_within_memory(10, 834.0, 8340.0) == 10);
    CHECK(threads_within_memory(10, 834.0, 1e9) == 10);
    CHECK(threads_within_memory(10, 834.0, 100.0) == 1);
    CHECK(threads_within_memory(10, 834.0, 0.0) == 1);
}

TEST_CASE("the side root LP race starts only when its threads fit beside the seats",
          "[portfolio]") {
    using mip_concurrent::root_lp_race_fits;
    STATIC_REQUIRE(mip_concurrent::kRootLpRaceThreads == 2);
    CHECK(root_lp_race_fits(10, 834.0, 12 * 834.0));
    CHECK_FALSE(root_lp_race_fits(10, 834.0, (12 * 834.0) - 1.0));
    // Exactly the seats fit: the side race is off, no seat is dropped for it.
    CHECK_FALSE(root_lp_race_fits(10, 834.0, 10 * 834.0));
    CHECK_FALSE(root_lp_race_fits(1, 834.0, 0.0));
}
