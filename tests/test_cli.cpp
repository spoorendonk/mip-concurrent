// The command line and the options file: what each accepts and refuses.

#include "cli.h"
#include "options_file.h"

#include <catch2/catch_test_macros.hpp>
#include <filesystem>
#include <format>
#include <fstream>
#include <initializer_list>
#include <limits>
#include <string>
#include <string_view>
#include <unistd.h>
#include <vector>

using mip_concurrent::parse_args;
using mip_concurrent::parse_options;

namespace {

auto parse(std::initializer_list<std::string_view> args) {
    const std::vector<std::string_view> list(args);
    return parse_args(list);
}

}  // namespace

TEST_CASE("parse_args takes the documented options", "[cli]") {
    const auto cli = parse({"m.mps", "--time-limit", "2.5", "--workers", "8", "--seed", "7",
                            "--config", "c.opt", "--log-dir", "logs"});
    REQUIRE(cli.has_value());
    CHECK(cli->model_path == "m.mps");
    CHECK(cli->time_limit_s == 2.5);
    CHECK(cli->workers == 8);
    CHECK(cli->seed == 7);
    CHECK(cli->config_path == "c.opt");
    CHECK(cli->log_dir == "logs");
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
}

TEST_CASE("parse_args answers --help without a model", "[cli]") {
    const auto cli = parse({"--help"});
    REQUIRE(cli.has_value());
    CHECK(cli->help);
}

TEST_CASE("parse_options reads the engine's options-file format", "[cli]") {
    const auto options = parse_options(
        "# a comment\n"
        "\n"
        "mip_rel_gap = 0.01\n"
        "  presolve=off  \r\n"
        "solution_file = \"out.sol\"\n"
        "mip_max_nodes = 10");
    REQUIRE(options.has_value());
    REQUIRE(options->size() == 4);
    CHECK((*options)[0].name == "mip_rel_gap");
    CHECK((*options)[0].value == "0.01");
    CHECK((*options)[1].name == "presolve");
    CHECK((*options)[1].value == "off");
    CHECK((*options)[2].value == "out.sol");
    CHECK((*options)[3].name == "mip_max_nodes");
    CHECK((*options)[3].value == "10");

    // The engine's reader refuses these too: a line with no `=`, one with
    // nothing after it, and a blank line holding anything but spaces.
    CHECK_FALSE(parse_options("mip_rel_gap 0.01\n").has_value());
    CHECK_FALSE(parse_options("mip_rel_gap =\n").has_value());
    CHECK_FALSE(parse_options("\t\n").has_value());
    CHECK_FALSE(parse_options("\r\n").has_value());
    CHECK_FALSE(parse_options(" = 0.01\n").has_value());
    // ...and accepts these: a line of spaces, and a value that trims to empty.
    const auto lenient = parse_options("   \nsolution_file = \n");
    REQUIRE(lenient.has_value());
    REQUIRE(lenient->size() == 1);
    CHECK(lenient->front().value.empty());
}

TEST_CASE("read_options_file loads a config file", "[cli]") {
    const std::filesystem::path path =
        std::filesystem::temp_directory_path() / std::format("mip_concurrent_{}.opt", ::getpid());
    {
        std::ofstream file(path);
        file << "mip_rel_gap = 0.01\npresolve = off\n";
    }
    const auto options = mip_concurrent::read_options_file(path.string());
    std::filesystem::remove(path);
    REQUIRE(options.has_value());
    REQUIRE(options->size() == 2);
    CHECK((*options)[1].name == "presolve");

    CHECK_FALSE(mip_concurrent::read_options_file(path.string()).has_value());
}
