// The command line: what it accepts and refuses.

#include "cli.h"
#include "race.h"

#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <filesystem>
#include <format>
#include <fstream>
#include <initializer_list>
#include <limits>
#include <string>
#include <string_view>
#include <unistd.h>
#include <utility>
#include <vector>

using mip_concurrent::BoundSharing;
using mip_concurrent::DualConfinement;
using mip_concurrent::parse_args;

namespace {

auto parse(std::initializer_list<std::string_view> args) {
    const std::vector<std::string_view> list(args);
    return parse_args(list);
}

}  // namespace

TEST_CASE("parse_args takes the documented options", "[cli]") {
    const auto cli =
        parse({"m.mps", "--time-limit", "2.5", "--threads", "8", "--seed", "7", "--config", "c.opt",
               "--log-dir", "logs", "--solution-file", "m.sol", "--solution-dir", "sols",
               "--mip-rel-gap", "0.01", "--mip-abs-gap", "0"});
    REQUIRE(cli.has_value());
    CHECK(cli->model_path == "m.mps");
    CHECK(cli->time_limit_s == 2.5);
    CHECK(cli->threads == 8);
    CHECK(cli->seed == 7);
    CHECK(cli->config_path == "c.opt");
    CHECK(cli->log_dir == "logs");
    CHECK(cli->solution_file == "m.sol");
    CHECK(cli->solution_dir == "sols");
    CHECK(cli->gaps.relative == 0.01);
    CHECK(cli->gaps.absolute == 0.0);
    CHECK_FALSE(cli->help);
}

TEST_CASE("parse_args defaults", "[cli]") {
    const auto cli = parse({"m.mps"});
    REQUIRE(cli.has_value());
    CHECK(cli->time_limit_s == std::numeric_limits<double>::infinity());
    CHECK(cli->threads == 0);  // resolved by the caller
    CHECK_FALSE(cli->memory_limit_mb.has_value());
    CHECK_FALSE(cli->no_heuristics);
    CHECK_FALSE(cli->early_fj);
    CHECK(cli->seed == 0);
    CHECK(cli->config_path.empty());
    CHECK(cli->log_dir.empty());
    CHECK(cli->solution_file.empty());
    CHECK(cli->solution_dir.empty());
    // HiGHS's own defaults.
    CHECK(cli->gaps.relative == 1e-4);
    CHECK(cli->gaps.absolute == 1e-6);
}

TEST_CASE("parse_args refuses bad input", "[cli]") {
    CHECK_FALSE(parse({}).has_value());
    CHECK_FALSE(parse({"a.mps", "b.mps"}).has_value());
    CHECK_FALSE(parse({"m.mps", "--threads"}).has_value());
    // A flag is never an option's value: `--log-dir --no-heuristics` lost both.
    CHECK_FALSE(parse({"m.mps", "--log-dir", "--no-heuristics"}).has_value());
    CHECK_FALSE(parse({"m.mps", "--threads", "0"}).has_value());
    CHECK_FALSE(parse({"m.mps", "--threads", "-1"}).has_value());
    CHECK_FALSE(parse({"m.mps", "--threads", "4x"}).has_value());
    CHECK_FALSE(parse({"m.mps", "--memory-limit", "0"}).has_value());
    CHECK_FALSE(parse({"m.mps", "--memory-limit", "inf"}).has_value());
    CHECK_FALSE(parse({"m.mps", "--memory-limit", "x"}).has_value());
    CHECK_FALSE(parse({"m.mps", "--time-limit", "0"}).has_value());
    CHECK_FALSE(parse({"m.mps", "--time-limit", "nan"}).has_value());
    CHECK_FALSE(parse({"m.mps", "--seed", "-1"}).has_value());
    CHECK_FALSE(parse({"m.mps", "--seed", "2147483648"}).has_value());
    CHECK_FALSE(parse({"m.mps", "--mip-rel-gap", "-0.1"}).has_value());
    CHECK_FALSE(parse({"m.mps", "--mip-abs-gap", "inf"}).has_value());
    CHECK_FALSE(parse({"m.mps", "--mip-abs-gap", "nan"}).has_value());
}

TEST_CASE("parse_args takes the thread count, the memory limit, --no-heuristics and --early-fj",
          "[cli]") {
    const auto set = parse({"m.mps", "--threads", "24", "--memory-limit", "4096.5"});
    REQUIRE(set.has_value());
    CHECK(set->threads == 24);
    CHECK(set->memory_limit_mb == 4096.5);
    for (const auto& none :
         {parse({"m.mps", "--no-heuristics"}), parse({"--no-heuristics", "m.mps"})}) {
        REQUIRE(none.has_value());
        CHECK(none->no_heuristics);
    }
    const auto early = parse({"m.mps", "--early-fj"});
    REQUIRE(early.has_value());
    CHECK(early->early_fj);
    CHECK_FALSE(early->no_heuristics);
}

TEST_CASE("parse_args takes the seats' threads, one by default", "[cli]") {
    const auto defaults = parse({"m.mps"});
    REQUIRE(defaults.has_value());
    CHECK(defaults->seat_threads == 1);
    const auto set = parse({"m.mps", "--seat-threads", "4"});
    REQUIRE(set.has_value());
    CHECK(set->seat_threads == 4);
    CHECK_FALSE(parse({"m.mps", "--seat-threads", "0"}).has_value());
    CHECK_FALSE(parse({"m.mps", "--seat-threads"}).has_value());
}

TEST_CASE("the per-kind counts are gone, pointing at --threads", "[cli]") {
    for (const char* const flag : {"--workers", "--lns", "--local-mip", "--fj"}) {
        INFO(flag);
        const auto gone = parse({"m.mps", flag, "1"});
        REQUIRE_FALSE(gone.has_value());
        CHECK(gone.error().contains("--threads"));
        // Last on the line too, where it has no value.
        const auto trailing = parse({"m.mps", flag});
        REQUIRE_FALSE(trailing.has_value());
        CHECK(trailing.error().contains("--threads"));
    }
}

TEST_CASE("resolve_threads defaults the threads to the physical cores", "[cli]") {
    auto cli = parse({"m.mps"});
    REQUIRE(cli.has_value());
    mip_concurrent::resolve_threads(*cli, 6);
    CHECK(cli->threads == 6);
    auto none = parse({"m.mps"});
    mip_concurrent::resolve_threads(*none, 0);
    CHECK(none->threads == 1);
    auto given = parse({"m.mps", "--threads", "10"});
    mip_concurrent::resolve_threads(*given, 6);
    CHECK(given->threads == 10);
    CHECK(mip_concurrent::physical_cores() >= 1);
}

TEST_CASE("sysfs_cores counts a hybrid arm64 part's cores, performance and efficiency alike",
          "[cli]") {
    // Like a DGX Spark's: 20 CPUs, no SMT, two clusters of 5 efficiency
    // then 5 performance cores, core_id restarting on each cluster; and
    // beside the CPUs, what else Linux keeps in that directory.
    const auto cpus =
        std::filesystem::temp_directory_path() / std::format("mip_concurrent_sysfs_{}", ::getpid());
    const auto write = [&](const std::string& file, std::size_t value) {
        std::filesystem::create_directories((cpus / file).parent_path());
        std::ofstream(cpus / file) << value << '\n';
    };
    for (std::size_t cpu = 0; cpu < 20; ++cpu) {
        const std::string dir = std::format("cpu{}/", cpu);
        write(dir + "topology/core_id", cpu % 10);
        write(dir + "topology/cluster_id", cpu / 10);
        write(dir + "topology/thread_siblings_list", cpu);
        write(dir + "cpu_capacity", cpu % 10 < 5 ? 718 : 1024);
    }
    std::filesystem::create_directories(cpus / "cpufreq");
    std::filesystem::create_directories(cpus / "cpuidle");
    const auto any = [](std::size_t) { return true; };
    const std::size_t all = mip_concurrent::sysfs_cores(cpus, any);
    const std::size_t performance =
        mip_concurrent::sysfs_cores(cpus, [](std::size_t cpu) { return cpu % 10 >= 5; });
    // An offline CPU keeps its directory and loses its topology.
    std::filesystem::remove_all(cpus / "cpu19/topology");
    const std::size_t online = mip_concurrent::sysfs_cores(cpus, any);
    std::filesystem::remove_all(cpus);

    CHECK(all == 20);
    CHECK(performance == 10);
    CHECK(online == 19);
    CHECK(mip_concurrent::sysfs_cores(cpus, any) == 0);
    auto cli = parse({"m.mps"});
    REQUIRE(cli.has_value());
    mip_concurrent::resolve_threads(*cli, all);
    CHECK(cli->threads == 20);
}

TEST_CASE("parse_args takes the LNS time limit and the heuristic budgets", "[cli]") {
    const mip_concurrent::HeuristicSettings shipped;
    const auto defaults = parse({"m.mps"});
    REQUIRE(defaults.has_value());
    CHECK(defaults->heuristics.lns_time_limit_s == shipped.lns_time_limit_s);
    CHECK(defaults->heuristics.fj_effort == shipped.fj_effort);
    CHECK(defaults->heuristics.fj_patience == shipped.fj_patience);
    CHECK(defaults->heuristics.local_mip_effort == shipped.local_mip_effort);
    CHECK(defaults->heuristics.local_mip_patience == shipped.local_mip_patience);
    // The usage documents each default as the race runs it, in that
    // option's own entry: from its name to the next option's.
    const std::string_view usage = mip_concurrent::kUsage;
    for (const auto& [option, value] :
         {std::pair{"--lns-time-limit s\n", shipped.lns_time_limit_s},
          std::pair{"--fj-effort e ", shipped.fj_effort},
          std::pair{"--fj-patience p ", shipped.fj_patience},
          std::pair{"--local-mip-effort e\n", shipped.local_mip_effort},
          std::pair{"--local-mip-patience p\n", shipped.local_mip_patience}}) {
        INFO(option);
        const std::size_t begin = usage.find(std::string_view(option));
        REQUIRE(begin != std::string_view::npos);
        const std::string_view entry = usage.substr(begin, usage.find("\n  --", begin) - begin);
        CHECK(entry.contains(std::format("(default: {})", value)));
    }

    const auto set = parse({"m.mps", "--lns-time-limit", "2.5", "--fj-effort", "1", "--fj-patience",
                            "0.5", "--local-mip-effort", "6", "--local-mip-patience", "0"});
    REQUIRE(set.has_value());
    CHECK(set->heuristics.lns_time_limit_s == 2.5);
    CHECK(set->heuristics.fj_effort == 1.0);
    CHECK(set->heuristics.fj_patience == 0.5);
    CHECK(set->heuristics.local_mip_effort == 6.0);
    CHECK(set->heuristics.local_mip_patience == 0.0);

    // No neighbourhood time limit: the node limit alone.
    const auto unlimited = parse({"m.mps", "--lns-time-limit", "inf"});
    REQUIRE(unlimited.has_value());
    CHECK(unlimited->heuristics.lns_time_limit_s == std::numeric_limits<double>::infinity());

    // A zero effort is no budget at all; a zero patience is no restart.
    // Both stay within HiGHS's own options' range.
    for (const auto* bad : {"0", "-1", "nan", "inf", "1e7", "x"}) {
        CHECK_FALSE(parse({"m.mps", "--fj-effort", bad}).has_value());
        CHECK_FALSE(parse({"m.mps", "--local-mip-effort", bad}).has_value());
    }
    for (const auto* bad : {"-1", "nan", "inf", "1e7", "x"}) {
        CHECK_FALSE(parse({"m.mps", "--fj-patience", bad}).has_value());
        CHECK_FALSE(parse({"m.mps", "--local-mip-patience", bad}).has_value());
    }
    for (const auto* bad : {"0", "-1", "nan", "x"}) {
        CHECK_FALSE(parse({"m.mps", "--lns-time-limit", bad}).has_value());
    }
    CHECK_FALSE(parse({"m.mps", "--fj-effort"}).has_value());
}

TEST_CASE("parse_args takes the paper's exchange ablations at equal threads", "[cli]") {
    const auto defaults = parse({"m.mps"});
    REQUIRE(defaults.has_value());
    CHECK(defaults->solution_exchange);
    CHECK(defaults->bound_sharing == BoundSharing::kAll);

    // Without solution exchange the heuristic workers stay, bounds too.
    const auto no_solutions = parse({"m.mps", "--no-solution-exchange"});
    REQUIRE(no_solutions.has_value());
    CHECK_FALSE(no_solutions->solution_exchange);
    CHECK(no_solutions->bound_sharing == BoundSharing::kAll);
    CHECK_FALSE(no_solutions->no_heuristics);
    // Without bound exchange, under either name, solutions stay.
    for (const char* const flag : {"--no-bound-sharing", "--no-bound-exchange"}) {
        const auto no_bounds = parse({"m.mps", flag});
        REQUIRE(no_bounds.has_value());
        CHECK(no_bounds->solution_exchange);
        CHECK(no_bounds->bound_sharing == BoundSharing::kOff);
    }
    // Both, the heuristic workers kept unless dropped by hand.
    const auto neither = parse({"--no-exchange", "m.mps"});
    REQUIRE(neither.has_value());
    CHECK_FALSE(neither->solution_exchange);
    CHECK(neither->bound_sharing == BoundSharing::kOff);
    CHECK_FALSE(neither->no_heuristics);
    const auto alone = parse({"m.mps", "--no-exchange", "--no-heuristics"});
    REQUIRE(alone.has_value());
    CHECK(alone->no_heuristics);
}

TEST_CASE("parse_args turns bound sharing off on request and without the exchange", "[cli]") {
    const auto defaults = parse({"m.mps"});
    REQUIRE(defaults.has_value());
    CHECK(defaults->bound_sharing == BoundSharing::kAll);
    CHECK_FALSE(defaults->bound_import_any);

    const auto off = parse({"--no-bound-sharing", "m.mps"});
    REQUIRE(off.has_value());
    CHECK(off->bound_sharing == BoundSharing::kOff);
    CHECK(off->solution_exchange);
}

TEST_CASE("parse_args shares integer bounds only, or every tightening, on request", "[cli]") {
    const auto integers = parse({"--integer-bounds-only", "m.mps", "--bound-import-any"});
    REQUIRE(integers.has_value());
    CHECK(integers->bound_sharing == BoundSharing::kIntegers);
    CHECK(integers->bound_import_any);

    for (const char* const flag : {"--integer-bounds-only", "--bound-import-any"}) {
        INFO(flag);
        const auto unshared = parse({"m.mps", flag, "--no-bound-sharing"});
        REQUIRE_FALSE(unshared.has_value());
        CHECK(unshared.error().contains(flag));
        const auto alone = parse({flag, "m.mps", "--no-exchange", "--no-heuristics"});
        REQUIRE_FALSE(alone.has_value());
        CHECK(alone.error().contains(flag));
    }
}

TEST_CASE("parse_args confines every dual reduction on request, never without bound sharing",
          "[cli]") {
    // The default confines only the strong ones, as SCIP does.
    const auto defaults = parse({"m.mps"});
    REQUIRE(defaults.has_value());
    CHECK(defaults->dual_confinement == DualConfinement::kStrong);
    // Without bound sharing the default stands: nothing is confined.
    const auto none = parse({"m.mps", "--no-bound-sharing"});
    REQUIRE(none.has_value());
    CHECK(none->dual_confinement == DualConfinement::kStrong);

    const auto all = parse({"--confine-dual-reductions", "m.mps"});
    REQUIRE(all.has_value());
    CHECK(all->dual_confinement == DualConfinement::kAll);
    CHECK(all->bound_sharing == BoundSharing::kAll);

    const auto unshared = parse({"m.mps", "--confine-dual-reductions", "--no-bound-sharing"});
    REQUIRE_FALSE(unshared.has_value());
    CHECK(unshared.error().contains("--confine-dual-reductions"));
    const auto alone =
        parse({"--confine-dual-reductions", "m.mps", "--no-exchange", "--no-heuristics"});
    REQUIRE_FALSE(alone.has_value());
    CHECK(alone.error().contains("--confine-dual-reductions"));
}

TEST_CASE("parse_args lets the dual worker export unless asked, with bound sharing only", "[cli]") {
    const auto defaults = parse({"m.mps"});
    REQUIRE(defaults.has_value());
    CHECK(defaults->dual_worker_exports);
    const auto set = parse({"--dual-worker-import-only", "m.mps"});
    REQUIRE(set.has_value());
    CHECK_FALSE(set->dual_worker_exports);
    const auto unshared = parse({"m.mps", "--dual-worker-import-only", "--no-bound-sharing"});
    REQUIRE_FALSE(unshared.has_value());
    CHECK(unshared.error().contains("--dual-worker-import-only"));
}

TEST_CASE("parse_args takes the import cap and row permutation at SCIP's defaults", "[cli]") {
    const auto defaults = parse({"m.mps"});
    REQUIRE(defaults.has_value());
    CHECK(defaults->import_tries == 0);
    CHECK(defaults->permute_rows);
    CHECK_FALSE(defaults->repair_imports);
    const auto set =
        parse({"--no-permute-rows", "m.mps", "--import-tries", "3", "--repair-imports"});
    REQUIRE(set.has_value());
    CHECK(set->import_tries == 3);
    CHECK_FALSE(set->permute_rows);
    CHECK(set->repair_imports);
    CHECK_FALSE(parse({"m.mps", "--import-tries", "-1"}).has_value());
}

TEST_CASE("parse_args takes the paper's restart and LNS start by default", "[cli]") {
    const auto defaults = parse({"m.mps"});
    REQUIRE(defaults.has_value());
    CHECK_FALSE(defaults->heuristics.crossover_restarts);
    CHECK(defaults->heuristics.lns_least_violated_start);
    const auto set = parse({"--crossover-restarts", "m.mps", "--no-lns-least-violated-start"});
    REQUIRE(set.has_value());
    CHECK(set->heuristics.crossover_restarts);
    CHECK_FALSE(set->heuristics.lns_least_violated_start);
}

TEST_CASE("parse_args takes the LocalMIP restart at mip-heuristics' defaults", "[cli]") {
    using mip_concurrent::HeuristicRestart;
    const auto defaults = parse({"m.mps"});
    REQUIRE(defaults.has_value());
    CHECK(defaults->heuristics.local_mip_restart == HeuristicRestart::kDefault);
    CHECK_FALSE(defaults->heuristics.local_mip_restart_weights);
    const std::string_view usage = mip_concurrent::kUsage;
    const std::size_t begin = usage.find("--local-mip-restart r\n");
    REQUIRE(begin != std::string_view::npos);
    const std::string_view entry = usage.substr(begin, usage.find("\n  --", begin) - begin);
    CHECK(entry.contains("(default: default)"));

    const auto set = parse({"m.mps", "--local-mip-restart-weights", "--local-mip-restart", "best"});
    REQUIRE(set.has_value());
    CHECK(set->heuristics.local_mip_restart == HeuristicRestart::kBest);
    CHECK(set->heuristics.local_mip_restart_weights);
    const auto last =
        parse({"m.mps", "--local-mip-restart", "best", "--local-mip-restart", "hybrid"});
    REQUIRE(last.has_value());
    CHECK(last->heuristics.local_mip_restart == HeuristicRestart::kHybrid);
    for (const auto* bad : {"Best", "1", "", "perturbed"}) {
        INFO(bad);
        const auto refused = parse({"m.mps", "--local-mip-restart", bad});
        REQUIRE_FALSE(refused.has_value());
        CHECK(refused.error().contains("--local-mip-restart"));
    }
    CHECK_FALSE(parse({"m.mps", "--local-mip-restart"}).has_value());
    // FJ's restart is not exposed: a stalled FJ has no point to restart from.
    CHECK_FALSE(parse({"m.mps", "--fj-restart", "best"}).has_value());
}

TEST_CASE("parse_args takes the LNS cutoff and pool-bound options at SCIP's defaults", "[cli]") {
    const auto defaults = parse({"m.mps"});
    REQUIRE(defaults.has_value());
    CHECK(defaults->heuristics.lns_min_improve == 0.01);
    CHECK_FALSE(defaults->heuristics.lns_live_cutoff);
    CHECK(defaults->heuristics.lns_pool_bounds);
    CHECK_FALSE(defaults->heuristics.lns_extended_operators);
    const auto extended = parse({"--lns-extended-operators", "m.mps"});
    REQUIRE(extended.has_value());
    CHECK(extended->heuristics.lns_extended_operators);
    const std::string_view usage = mip_concurrent::kUsage;
    const std::size_t begin = usage.find("--lns-min-improve r\n");
    REQUIRE(begin != std::string_view::npos);
    CHECK(usage.substr(begin, usage.find("\n  --", begin) - begin).contains("(default: 0.01)"));

    const auto set =
        parse({"--lns-live-cutoff", "m.mps", "--lns-min-improve", "0", "--no-lns-pool-bounds"});
    REQUIRE(set.has_value());
    CHECK(set->heuristics.lns_min_improve == 0.0);
    CHECK(set->heuristics.lns_live_cutoff);
    CHECK_FALSE(set->heuristics.lns_pool_bounds);

    for (const auto* bad : {"-0.1", "1", "nan", "inf", "x"}) {
        CHECK_FALSE(parse({"m.mps", "--lns-min-improve", bad}).has_value());
    }
    // Without bound sharing the default stands, with nothing to clamp to.
    CHECK(parse({"m.mps", "--no-bound-sharing"}).has_value());
}

TEST_CASE("parse_args takes the root LP race's mode and size threshold", "[cli]") {
    using mip_concurrent::RootLpRace;
    const auto defaults = parse({"m.mps"});
    REQUIRE(defaults.has_value());
    CHECK(defaults->heuristics.root_lp_race == RootLpRace::kOff);
    CHECK(defaults->heuristics.root_lp_race_min_nonzeros == 1e5);
    for (const auto& [mode, race] :
         {std::pair{"off", RootLpRace::kOff}, std::pair{"on", RootLpRace::kOn},
          std::pair{"auto", RootLpRace::kAuto}}) {
        const auto set = parse({"m.mps", "--root-lp-race", mode});
        REQUIRE(set.has_value());
        CHECK(set->heuristics.root_lp_race == race);
    }
    const auto threshold = parse({"m.mps", "--root-lp-race-min-nonzeros", "0"});
    REQUIRE(threshold.has_value());
    CHECK(threshold->heuristics.root_lp_race_min_nonzeros == 0.0);

    for (const auto* bad : {"yes", "", "ON"}) {
        const auto refused = parse({"m.mps", "--root-lp-race", bad});
        REQUIRE_FALSE(refused.has_value());
        CHECK(refused.error().contains("--root-lp-race"));
    }
    for (const auto* bad : {"-1", "nan", "inf", "x"}) {
        CHECK_FALSE(parse({"m.mps", "--root-lp-race-min-nonzeros", bad}).has_value());
    }
    CHECK_FALSE(parse({"m.mps", "--root-lp-race"}).has_value());
    CHECK(std::string_view(mip_concurrent::kUsage).contains("--root-lp-race-min-nonzeros"));
}

TEST_CASE("parse_args answers --help without a model", "[cli]") {
    const auto cli = parse({"--help"});
    REQUIRE(cli.has_value());
    CHECK(cli->help);
}

TEST_CASE("parse_args answers --version without a model", "[cli]") {
    const auto cli = parse({"--version"});
    REQUIRE(cli.has_value());
    CHECK(cli->version);
    CHECK_FALSE(cli->help);
    CHECK(std::string_view(mip_concurrent::kUsage).contains("--version"));
}

TEST_CASE("parse_args turns the seats' own local search off on request", "[cli]") {
    const auto defaults = parse({"m.mps"});
    REQUIRE(defaults.has_value());
    CHECK(defaults->seat_local_search);
    const auto off = parse({"--no-seat-local-search", "m.mps"});
    REQUIRE(off.has_value());
    CHECK_FALSE(off->seat_local_search);
    CHECK(std::string_view(mip_concurrent::kUsage).contains("--no-seat-local-search"));
}

TEST_CASE("parse_args restores LocalMIP's best-only patience on request", "[cli]") {
    const auto defaults = parse({"m.mps"});
    REQUIRE(defaults.has_value());
    CHECK(defaults->local_mip_violation_patience);
    const auto off = parse({"--no-local-mip-violation-patience", "m.mps"});
    REQUIRE(off.has_value());
    CHECK_FALSE(off->local_mip_violation_patience);
    CHECK(std::string_view(mip_concurrent::kUsage).contains("--no-local-mip-violation-patience"));
}

TEST_CASE("parse_args makes the depth-first seats on request", "[cli]") {
    const auto defaults = parse({"m.mps"});
    REQUIRE(defaults.has_value());
    CHECK_FALSE(defaults->dfs_seats);
    const auto on = parse({"--dfs-seats", "m.mps"});
    REQUIRE(on.has_value());
    CHECK(on->dfs_seats);
    CHECK(std::string_view(mip_concurrent::kUsage).contains("--dfs-seats"));
}
