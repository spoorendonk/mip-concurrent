// The live table's text, on hand-made values: the header, the rows'
// columns, and when a heartbeat is due.  No clock and no race; a real race's
// rows are checked against its trace in test_highs_race.cpp.

#include "api.h"
#include "live_table.h"
#include "original_model.h"
#include "race.h"

#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

namespace {

using mip_concurrent::Incumbent;
using mip_concurrent::LiveTable;
using mip_concurrent::ModelSummary;
using mip_concurrent::Options;
using mip_concurrent::WorkerConfig;
using mip_concurrent::WorkerKind;
using Sense = mip_concurrent::OriginalModel::Sense;

constexpr double kInf = std::numeric_limits<double>::infinity();

// A table of four workers, one of each kind, whose output `text` collects
// after the header.
struct Table {
    explicit Table(Sense sense = Sense::kMinimize)
        : live([this](std::string_view lines) { text += lines; }) {
        live.header({.name = "m", .sense = sense}, {}, configs());
        text.clear();
    }

    static std::vector<WorkerConfig> configs() {
        return {{.name = "default"},
                {.name = "lns", .kind = WorkerKind::kLns},
                {.name = "local mip", .kind = WorkerKind::kLocalMip},
                {.name = "", .kind = WorkerKind::kFj}};
    }

    std::string text;
    LiveTable live;
};

}  // namespace

TEST_CASE("the header names the model, the race and its limits", "[live]") {
    std::string text;
    LiveTable live([&text](std::string_view lines) { text += lines; });
    const ModelSummary model{.name = "toy", .rows = 3, .columns = 5, .integers = 4, .nonzeros = 9};
    std::vector<WorkerConfig> configs = Table::configs();
    configs.push_back({.name = "second", .threads = 2});
    Options options;
    options.time_limit_s = 600.0;
    options.gaps.relative = 0.0;
    options.seed = 7;
    live.header(model, options, configs);
    CHECK(text.starts_with("mip-concurrent "));
    CHECK(text.contains("\nmodel    toy: 3 rows, 5 columns (4 integer), 9 nonzeros, minimize\n"));
    CHECK(
        text.contains("\nrace     6 threads: 2 HiGHS seats, 1 LNS, 1 LocalMIP, 1 FJ; "
                      "exchange on, bound sharing on\n"));
    CHECK(text.contains("\nlimits   time 600 s, relative gap 0, seed 7\nletters  LNS worker L, "));
    CHECK(text.ends_with(
        "\n\n      time           objective   dual bound      gap    nodes  found by\n"));
    CHECK(live.rows() == 0);
}

TEST_CASE("the header names a maximising race without a time limit", "[live]") {
    std::string text;
    LiveTable live([&text](std::string_view lines) { text += lines; });
    live.header({.sense = Sense::kMaximize}, {}, std::vector<WorkerConfig>(1));
    CHECK(text.contains("\nmodel    unnamed: "));
    CHECK(text.contains(", maximize\n"));
    CHECK(text.contains("1 threads: 1 HiGHS seat; "));
    CHECK(text.contains("\nlimits   time none, "));
}

TEST_CASE("a row per incumbent names its finder", "[live]") {
    Table table;
    table.live.update(
        17.0,
        std::vector<Incumbent>{{.time_s = 16.094, .objective = 2961.6, .worker = 1, .source = 'L'}},
        1958.1, 0);
    table.live.update(
        60.0,
        std::vector<Incumbent>{
            {.time_s = 34.601, .objective = 2012.0, .worker = 0, .source = 'T'},
            {.time_s = 58.266, .objective = 2008.1999999999998, .worker = 2, .source = 'M'},
            {.time_s = 59.0, .objective = 2007.5, .worker = 3, .source = 'J'}},
        2004.9, 410);
    CHECK(table.text ==
          "L   16.094              2961.6       1958.1   33.88%        0  1 lns\n"
          "T   34.601                2012       2004.9    0.35%      410  0 default\n"
          "M   58.266  2008.1999999999998       2004.9    0.16%      410  2 local mip\n"
          "J   59.000              2007.5       2004.9    0.13%      410  3 -\n");
    CHECK(table.live.rows() == 4);
}

TEST_CASE("a value not known yet is a dash", "[live]") {
    Table table;
    table.live.incumbents(std::vector<Incumbent>{{.time_s = 1.0, .objective = 5.0, .worker = 0}},
                          -kInf, 0);
    CHECK(table.text ==
          "*    1.000                   5            -        -        0  0 default\n");
}

TEST_CASE("a maximising row's gap reads the bounds in the model's sense", "[live]") {
    Table table(Sense::kMaximize);
    table.live.incumbents(std::vector<Incumbent>{{.time_s = 1.0, .objective = 80.0, .worker = 0}},
                          100.0, 3);
    CHECK(table.text ==
          "*    1.000                  80          100   25.00%        3  0 default\n");
}

TEST_CASE("a row's columns stay apart whatever their width", "[live]") {
    // Five-digit seconds fill the time's column, and the dual bound and the
    // gap overrun theirs: the letter, the values and the finder stay tokens.
    Table table;
    table.live.incumbents(
        std::vector<Incumbent>{{.time_s = 123456.789, .objective = 1e-7, .worker = 0}},
        -1.23456789e+100, 12345678901);
    CHECK(table.text.starts_with("* 123456.789  "));
    CHECK(table.text.contains("  -1.2345679e+100  1.2e+109%  12345678901  0 default\n"));
}

TEST_CASE("a heartbeat comes only after ten seconds without a row", "[live]") {
    Table table;
    table.live.update(9.9, {}, -kInf, 0);
    CHECK(table.text.empty());
    table.live.update(10.0, {}, 1958.1, 0);
    CHECK(table.text == "    10.000                   -       1958.1        -        0\n");
    table.text.clear();
    // The heartbeat counts as a row, and so does an incumbent, from its own
    // time.
    table.live.update(19.9, {}, 1958.1, 0);
    CHECK(table.text.empty());
    table.live.update(20.1,
                      std::vector<Incumbent>{{.time_s = 20.0, .objective = 2000.0, .worker = 0}},
                      1958.1, 5);
    table.text.clear();
    table.live.update(29.9, {}, 1958.1, 5);
    CHECK(table.text.empty());
    table.live.update(30.0, {}, 1960.0, 6);
    CHECK(table.text == "    30.000                2000         1960    2.00%        6\n");
    // Heartbeats are not incumbent rows.
    CHECK(table.live.rows() == 1);
}
