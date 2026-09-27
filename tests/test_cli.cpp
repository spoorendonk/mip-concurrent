// The command line: what it accepts and refuses.

#include "cli.h"

#include <catch2/catch_test_macros.hpp>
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

TEST_CASE("parse_args answers --help without a model", "[cli]") {
    const auto cli = parse({"--help"});
    REQUIRE(cli.has_value());
    CHECK(cli->help);
}
