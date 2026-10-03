// The command line: what it accepts and refuses.

#include "cli.h"

#include <catch2/catch_test_macros.hpp>
#include <expected>
#include <initializer_list>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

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

TEST_CASE("parse_args takes --no-exchange only without heuristic workers", "[cli]") {
    const auto defaults = parse({"m.mps"});
    REQUIRE(defaults.has_value());
    CHECK(defaults->exchange);

    // Wherever either switch stands, and with the counts set to zero by hand.
    for (const auto& alone : {parse({"m.mps", "--no-exchange", "--no-heuristics"}),
                              parse({"--no-heuristics", "m.mps", "--fj", "2", "--no-exchange"}),
                              parse({"m.mps", "--no-exchange", "--local-mip", "0", "--fj", "0"})}) {
        REQUIRE(alone.has_value());
        CHECK_FALSE(alone->exchange);
        CHECK(alone->local_mip == 0);
        CHECK(alone->fj == 0);
    }

    // Heuristic workers only work through the exchange: refused, not
    // dropped, and the error says how to race without them.
    for (const auto& refused :
         {parse({"m.mps", "--no-exchange"}), parse({"m.mps", "--no-exchange", "--fj", "0"}),
          parse({"m.mps", "--no-exchange", "--local-mip", "0"})}) {
        REQUIRE_FALSE(refused.has_value());
        CHECK(refused.error().contains("--no-heuristics"));
    }
}

TEST_CASE("parse_args turns bound sharing off on request and without the exchange", "[cli]") {
    const auto defaults = parse({"m.mps"});
    REQUIRE(defaults.has_value());
    CHECK(defaults->bound_sharing);

    const auto off = parse({"--no-bound-sharing", "m.mps"});
    REQUIRE(off.has_value());
    CHECK_FALSE(off->bound_sharing);
    CHECK(off->exchange);

    // Bounds travel through the exchange: implied off, not refused.
    const auto alone = parse({"m.mps", "--no-exchange", "--no-heuristics"});
    REQUIRE(alone.has_value());
    CHECK_FALSE(alone->bound_sharing);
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

    // One seat stays a HiGHS worker, and without the exchange LNS has no
    // pool to work through.
    CHECK(resolve({"m.mps", "--workers", "1"})->lns == 0);
    CHECK(resolve({"m.mps"}, 1)->lns == 0);
    CHECK(resolve({"m.mps", "--workers", "2"})->lns == 1);
    CHECK(resolve({"m.mps", "--no-exchange", "--no-heuristics"})->lns == 0);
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
    // Refused, not dropped, as the heuristic workers are.
    const auto refused = parse({"m.mps", "--no-exchange", "--no-heuristics", "--lns", "1"});
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().contains("--lns"));
}
