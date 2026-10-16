// The command line: what it accepts and refuses.

#include "cli.h"
#include "race.h"

#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <expected>
#include <format>
#include <initializer_list>
#include <limits>
#include <string>
#include <string_view>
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
        parse({"m.mps", "--time-limit", "2.5", "--workers", "8", "--seed", "7", "--config", "c.opt",
               "--log-dir", "logs", "--mip-rel-gap", "0.01", "--mip-abs-gap", "0"});
    REQUIRE(cli.has_value());
    CHECK(cli->model_path == "m.mps");
    CHECK(cli->time_limit_s == 2.5);
    CHECK(cli->workers == 8);
    CHECK(cli->seed == 7);
    CHECK(cli->config_path == "c.opt");
    CHECK(cli->log_dir == "logs");
    CHECK(cli->gaps.relative == 0.01);
    CHECK(cli->gaps.absolute == 0.0);
    CHECK_FALSE(cli->help);
}

TEST_CASE("parse_args defaults", "[cli]") {
    const auto cli = parse({"m.mps"});
    REQUIRE(cli.has_value());
    CHECK(cli->time_limit_s == std::numeric_limits<double>::infinity());
    CHECK(cli->workers == 0);  // resolved by the caller
    CHECK(cli->seed == 0);
    CHECK(cli->config_path.empty());
    CHECK(cli->log_dir.empty());
    // HiGHS's own defaults.
    CHECK(cli->gaps.relative == 1e-4);
    CHECK(cli->gaps.absolute == 1e-6);
}

TEST_CASE("parse_args refuses bad input", "[cli]") {
    CHECK_FALSE(parse({}).has_value());
    CHECK_FALSE(parse({"a.mps", "b.mps"}).has_value());
    CHECK_FALSE(parse({"m.mps", "--workers"}).has_value());
    CHECK_FALSE(parse({"m.mps", "--workers", "0"}).has_value());
    CHECK_FALSE(parse({"m.mps", "--workers", "-1"}).has_value());
    CHECK_FALSE(parse({"m.mps", "--workers", "4x"}).has_value());
    CHECK_FALSE(parse({"m.mps", "--time-limit", "0"}).has_value());
    CHECK_FALSE(parse({"m.mps", "--time-limit", "nan"}).has_value());
    CHECK_FALSE(parse({"m.mps", "--seed", "-1"}).has_value());
    CHECK_FALSE(parse({"m.mps", "--seed", "2147483648"}).has_value());
    CHECK_FALSE(parse({"m.mps", "--threads", "4"}).has_value());
    CHECK_FALSE(parse({"m.mps", "--mip-rel-gap", "-0.1"}).has_value());
    CHECK_FALSE(parse({"m.mps", "--mip-abs-gap", "inf"}).has_value());
    CHECK_FALSE(parse({"m.mps", "--mip-abs-gap", "nan"}).has_value());
}

TEST_CASE("parse_args takes the heuristic worker counts", "[cli]") {
    const auto defaults = parse({"m.mps"});
    REQUIRE(defaults.has_value());
    CHECK(defaults->local_mip == 1);
    CHECK(defaults->fj == 1);

    const auto counts = parse({"m.mps", "--local-mip", "2", "--fj", "0"});
    REQUIRE(counts.has_value());
    CHECK(counts->local_mip == 2);
    CHECK(counts->fj == 0);

    // A switch without a value that wins over the counts wherever it
    // stands, and needs no time limit, having no heuristic workers left.
    for (const auto& none :
         {parse({"m.mps", "--local-mip", "2", "--fj", "1", "--no-heuristics"}),
          parse({"--no-heuristics", "m.mps", "--local-mip", "2", "--fj", "1"}),
          parse({"m.mps", "--local-mip", "2", "--no-heuristics", "--fj", "1"})}) {
        REQUIRE(none.has_value());
        CHECK(none->local_mip == 0);
        CHECK(none->fj == 0);
    }

    // No time limit needed: the race ends when its last MIP worker returns.
    CHECK(parse({"m.mps", "--local-mip", "3"}).has_value());

    CHECK_FALSE(parse({"m.mps", "--local-mip", "-1"}).has_value());
    CHECK_FALSE(parse({"m.mps", "--fj", "x"}).has_value());
    CHECK_FALSE(parse({"m.mps", "--fj"}).has_value());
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
    CHECK(no_solutions->local_mip == 1);
    CHECK(no_solutions->fj == 1);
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
    CHECK(neither->local_mip == 1);
    const auto alone = parse({"m.mps", "--no-exchange", "--no-heuristics"});
    REQUIRE(alone.has_value());
    CHECK(alone->local_mip == 0);
    CHECK(alone->fj == 0);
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
    const auto set = parse({"--no-permute-rows", "m.mps", "--import-tries", "3"});
    REQUIRE(set.has_value());
    CHECK(set->import_tries == 3);
    CHECK_FALSE(set->permute_rows);
    CHECK_FALSE(parse({"m.mps", "--import-tries", "-1"}).has_value());
}

TEST_CASE("parse_args takes the LNS cutoff and pool-bound options at SCIP's defaults", "[cli]") {
    const auto defaults = parse({"m.mps"});
    REQUIRE(defaults.has_value());
    CHECK(defaults->heuristics.lns_min_improve == 0.01);
    CHECK_FALSE(defaults->heuristics.lns_live_cutoff);
    CHECK(defaults->heuristics.lns_pool_bounds);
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

TEST_CASE("parse_args answers --help without a model", "[cli]") {
    const auto cli = parse({"--help"});
    REQUIRE(cli.has_value());
    CHECK(cli->help);
}

namespace {

// `parse`, then `resolve_counts` on `hardware` threads.
std::expected<mip_concurrent::CliArgs, std::string> resolve(
    std::initializer_list<std::string_view> args, unsigned hardware = 16) {
    auto cli = parse(args);
    REQUIRE(cli.has_value());
    return mip_concurrent::resolve_counts(*cli, hardware).transform([&] { return *cli; });
}

}  // namespace

TEST_CASE("resolve_counts defaults the workers and the LNS seat", "[cli]") {
    CHECK_FALSE(parse({"m.mps"})->lns.has_value());  // resolved by the caller

    const auto half = resolve({"m.mps"}, 16);
    REQUIRE(half.has_value());
    CHECK(half->workers == 8);
    CHECK(half->lns == 1);
    CHECK(resolve({"m.mps"}, 3)->workers == 2);
    CHECK(resolve({"m.mps"}, 0)->workers == 1);

    // One seat stays a HiGHS worker, and without solution exchange the LNS
    // seat is a default seat: the paper's ablation at equal threads.
    CHECK(resolve({"m.mps", "--workers", "1"})->lns == 0);
    CHECK(resolve({"m.mps"}, 1)->lns == 0);
    CHECK(resolve({"m.mps", "--workers", "2"})->lns == 1);
    CHECK(resolve({"m.mps", "--workers", "2"})->default_seats == 0);
    for (const char* const flag : {"--no-solution-exchange", "--no-exchange"}) {
        INFO(flag);
        const auto ablation = resolve({"m.mps", flag});
        REQUIRE(ablation.has_value());
        CHECK(ablation->lns == 0);
        CHECK(ablation->default_seats == 1);
        CHECK(resolve({"m.mps", flag, "--workers", "1"})->default_seats == 0);
        // An explicit --lns 0 leaves the last seat as the portfolio has it.
        CHECK(resolve({"m.mps", flag, "--lns", "0"})->default_seats == 0);
    }
    // LNS is its own switch: --no-heuristics drops LocalMIP and FJ only.
    CHECK(resolve({"m.mps", "--no-heuristics"})->lns == 1);
}

TEST_CASE("LNS workers take seats and leave at least one HiGHS worker", "[cli]") {
    CHECK(parse({"m.mps", "--lns", "3"})->lns == 3);
    CHECK(resolve({"m.mps", "--workers", "4", "--lns", "3"})->lns == 3);
    CHECK(resolve({"m.mps", "--workers", "4", "--lns", "0"})->lns == 0);
    CHECK(resolve({"m.mps", "--no-exchange", "--no-heuristics", "--lns", "0"})->lns == 0);

    for (const auto& none : {resolve({"m.mps", "--workers", "4", "--lns", "4"}),
                             resolve({"m.mps", "--workers", "1", "--lns", "1"}),
                             resolve({"m.mps", "--lns", "8"}, 16)}) {
        REQUIRE_FALSE(none.has_value());
        CHECK(none.error().contains("at least one must remain"));
    }

    CHECK_FALSE(parse({"m.mps", "--lns", "-1"}).has_value());
    CHECK_FALSE(parse({"m.mps", "--lns"}).has_value());
    // Refused, not dropped: LNS works on the pool's solutions.
    for (const char* const flag : {"--no-solution-exchange", "--no-exchange"}) {
        const auto refused = parse({"m.mps", flag, "--lns", "1"});
        REQUIRE_FALSE(refused.has_value());
        CHECK(refused.error().contains("--lns"));
    }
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
