// mip-concurrent: races single-threaded HiGHS workers on one model and prints
// each worker's outcome.

#include "cli.h"
#include "highs_worker.h"
#include "lp_data/HighsLp.h"
#include "options_file.h"
#include "race.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <format>
#include <limits>
#include <print>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace {

using mip_concurrent::CliArgs;
using mip_concurrent::OptionSetting;
using mip_concurrent::WorkerConfig;

// The same options for every worker, worker i seeded with `seed + i` (wrapped
// to the engine's non-negative seed range).
std::vector<WorkerConfig> uniform_configs(const CliArgs& cli,
                                          const std::vector<OptionSetting>& options) {
    constexpr std::int64_t kSeedRange = std::int64_t{std::numeric_limits<int>::max()} + 1;
    std::vector<WorkerConfig> configs(cli.workers);
    for (std::size_t i = 0; i < configs.size(); ++i) {
        configs[i].seed =
            static_cast<int>((std::int64_t{cli.seed} + static_cast<std::int64_t>(i)) % kSeedRange);
        configs[i].options = options;
        if (!cli.log_dir.empty()) {
            configs[i].log_file =
                (std::filesystem::path(cli.log_dir) / std::format("worker_{}.log", i)).string();
        }
    }
    return configs;
}

int fail(std::string_view message) {
    std::println(stderr, "mip-concurrent: {}", message);
    return 1;
}

int run(std::span<const std::string_view> args) {
    auto cli = mip_concurrent::parse_args(args);
    if (!cli) {
        std::print(stderr, "mip-concurrent: {}\n\n{}", cli.error(), mip_concurrent::kUsage);
        return 2;
    }
    if (cli->help) {
        std::print("{}", mip_concurrent::kUsage);
        return 0;
    }
    if (cli->workers == 0) {
        cli->workers = std::max(1U, (std::thread::hardware_concurrency() + 1) / 2);
    }

    std::vector<OptionSetting> options;
    if (!cli->config_path.empty()) {
        auto read = mip_concurrent::read_options_file(cli->config_path);
        if (!read) {
            return fail(read.error());
        }
        options = std::move(*read);
    }
    if (auto checked = mip_concurrent::check_options(options); !checked) {
        return fail(checked.error());
    }
    if (!cli->log_dir.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(cli->log_dir, ec);
        if (ec) {
            return fail(
                std::format("cannot create log directory '{}': {}", cli->log_dir, ec.message()));
        }
    }
    const auto model = mip_concurrent::read_model(cli->model_path);
    if (!model) {
        return fail(model.error());
    }

    const std::vector<WorkerConfig> configs = uniform_configs(*cli, options);
    const std::vector<mip_concurrent::WorkerResult> results =
        mip_concurrent::race_highs(*model, configs, cli->time_limit_s, std::stop_source{});

    std::println("{:>6}  {:<24}  {:>16}  {:>16}  {:>9}", "worker", "status", "primal bound",
                 "dual bound", "time (s)");
    for (std::size_t i = 0; i < results.size(); ++i) {
        const mip_concurrent::WorkerResult& r = results[i];
        std::println("{:>6}  {:<24}  {:>16.10g}  {:>16.10g}  {:>9.2f}", i,
                     mip_concurrent::to_string(r.status), r.primal_bound, r.dual_bound,
                     r.run_time_s);
        if (r.status == mip_concurrent::WorkerStatus::kError) {
            std::println(stderr, "worker {}: {}", i, r.detail);
        }
    }
    const bool all_failed = std::ranges::all_of(
        results, [](const auto& r) { return r.status == mip_concurrent::WorkerStatus::kError; });
    return all_failed ? 1 : 0;
}

}  // namespace

int main(int argc, char** argv) {
    // A worker's exception reaches here through the race, after every worker
    // has stopped.
    try {
        const std::vector<std::string_view> args(argv + 1, argv + argc);
        return run(args);
    } catch (const std::exception& error) {
        // stdio, not std::print, which could throw again.
        std::fprintf(stderr, "mip-concurrent: %s\n", error.what());
    } catch (...) {
        std::fputs("mip-concurrent: unknown exception\n", stderr);
    }
    return 1;
}
