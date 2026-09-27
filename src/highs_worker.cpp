#include "highs_worker.h"

#include "Highs.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <expected>
#include <format>
#include <limits>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mip_concurrent {

namespace {

constexpr double kInf = std::numeric_limits<double>::infinity();

// Set by the worker itself (see `configure`), so a config may not name them.
constexpr std::array<std::string_view, 7> kWorkerOwnedOptions = {
    "threads",     "parallel",       "random_seed", "time_limit",
    "output_flag", "log_to_console", "log_file"};

template <typename T>
std::expected<void, std::string> set_option(Highs& highs, const std::string& name, const T& value) {
    if (highs.setOptionValue(name, value) == HighsStatus::kError) {
        return std::unexpected(std::format("HiGHS rejected option '{}'", name));
    }
    return {};
}

std::expected<void, std::string> apply_options(Highs& highs,
                                               std::span<const OptionSetting> options) {
    for (const OptionSetting& option : options) {
        if (highs.setOptionValue(option.name, option.value) == HighsStatus::kError) {
            return std::unexpected(
                std::format("option '{}' is unknown to HiGHS or cannot take the value '{}'",
                            option.name, option.value));
        }
    }
    return {};
}

// Everything a worker sets before its first run.  Output is off while the
// config's options are applied, and the worker-owned options come after them,
// so a config can neither log to the console nor override one.  `threads`
// must be set before the run: HiGHS's scheduler is thread-local and sized by
// the first run on its thread, and with `threads=0` that run starts a thread
// pool of its own.  Concurrent HiGHS instances must all use the same `threads`
// value, so it is 1 everywhere.
std::expected<void, std::string> configure(Highs& highs, const WorkerConfig& config,
                                           double time_limit_s) {
    auto set =
        set_option(highs, "output_flag", false)
            .and_then([&] { return apply_options(highs, config.options); })
            .and_then([&] { return set_option(highs, "threads", HighsInt{1}); })
            .and_then([&] { return set_option(highs, "parallel", kHighsOffString); })
            .and_then([&] { return set_option(highs, "random_seed", HighsInt{config.seed}); })
            .and_then([&] { return set_option(highs, "time_limit", std::max(time_limit_s, 0.0)); });
    if (set && !config.log_file.empty()) {
        set = set_option(highs, "log_to_console", false)
                  .and_then([&] { return set_option(highs, "log_file", config.log_file); })
                  .and_then([&] { return set_option(highs, "output_flag", true); });
    }
    return set;
}

WorkerStatus to_worker_status(HighsModelStatus status) {
    switch (status) {
        case HighsModelStatus::kOptimal:
            return WorkerStatus::kOptimal;
        case HighsModelStatus::kInfeasible:
            return WorkerStatus::kInfeasible;
        case HighsModelStatus::kUnbounded:
            return WorkerStatus::kUnbounded;
        case HighsModelStatus::kUnboundedOrInfeasible:
            return WorkerStatus::kUnboundedOrInfeasible;
        case HighsModelStatus::kTimeLimit:
        case HighsModelStatus::kInterrupt:
            return WorkerStatus::kStopped;
        case HighsModelStatus::kObjectiveBound:
        case HighsModelStatus::kObjectiveTarget:
        case HighsModelStatus::kIterationLimit:
        case HighsModelStatus::kSolutionLimit:
        case HighsModelStatus::kMemoryLimit:
            return WorkerStatus::kOtherLimit;
        case HighsModelStatus::kNotset:
        case HighsModelStatus::kLoadError:
        case HighsModelStatus::kModelError:
        case HighsModelStatus::kPresolveError:
        case HighsModelStatus::kSolveError:
        case HighsModelStatus::kPostsolveError:
        case HighsModelStatus::kModelEmpty:
        case HighsModelStatus::kUnknown:
        case HighsModelStatus::kHighsInterrupt:
            return WorkerStatus::kError;
    }
    return WorkerStatus::kError;
}

}  // namespace

std::expected<HighsLp, std::string> read_model(const std::string& path) {
    Highs highs;
    highs.setOptionValue("output_flag", false);
    if (highs.readModel(path) == HighsStatus::kError) {
        return std::unexpected(std::format("cannot read model '{}'", path));
    }
    const HighsModel& model = highs.getModel();
    if (model.isQp()) {
        return std::unexpected(std::format("model '{}' has a quadratic objective", path));
    }
    if (!model.isMip()) {
        return std::unexpected(std::format("model '{}' has no integer variables", path));
    }
    return model.lp_;
}

std::expected<void, std::string> check_options(std::span<const OptionSetting> options) {
    for (const OptionSetting& option : options) {
        if (std::ranges::contains(kWorkerOwnedOptions, option.name)) {
            return std::unexpected(
                std::format("option '{}' is set by the driver, not by a config", option.name));
        }
    }
    Highs highs;
    highs.setOptionValue("output_flag", false);
    return apply_options(highs, options);
}

WorkerResult run_highs_worker(const HighsLp& model, const WorkerConfig& config,
                              std::stop_token stop, double time_limit_s) {
    WorkerResult result;
    Highs highs;
    if (auto configured = configure(highs, config, time_limit_s); !configured) {
        result.detail = std::move(configured.error());
        return result;
    }
    HighsInt threads = 0;
    highs.getOptionValue("threads", threads);
    if (threads != 1) {
        result.detail = std::format("HiGHS has threads={}, not 1", threads);
        return result;
    }
    if (highs.passModel(model) == HighsStatus::kError) {
        result.detail = "HiGHS rejected the model";
        return result;
    }

    // The one callback: HiGHS polls the interrupt at its MIP limit checks and
    // this answers from the race's shared stop signal.
    highs.setCallback([&stop](int callback_type, const std::string& /*message*/,
                              const HighsCallbackOutput* /*data_out*/, HighsCallbackInput* data_in,
                              void* /*user_data*/) {
        if (callback_type == kCallbackMipInterrupt) {
            data_in->user_interrupt = stop.stop_requested();
        }
    });
    highs.startCallback(kCallbackMipInterrupt);

    const HighsStatus run_status = highs.run();
    const HighsModelStatus model_status = highs.getModelStatus();
    result.status =
        run_status == HighsStatus::kError ? WorkerStatus::kError : to_worker_status(model_status);
    result.detail = highs.modelStatusToString(model_status);
    result.run_time_s = highs.getRunTime();

    // HiGHS reports both bounds in the model's own sense; the infinities
    // standing in for missing ones are chosen here to match.
    const double sense = model.sense_ == ObjSense::kMinimize ? 1.0 : -1.0;
    const HighsInfo& info = highs.getInfo();
    const HighsSolution& solution = highs.getSolution();
    result.primal_bound = solution.value_valid ? info.objective_function_value : sense * kInf;
    result.dual_bound = info.valid ? info.mip_dual_bound : -sense * kInf;
    if (solution.value_valid) {
        result.solution = solution.col_value;
    }
    return result;
}

std::vector<WorkerResult> race_highs(const HighsLp& model, std::span<const WorkerConfig> configs,
                                     double time_limit_s, std::stop_source stop) {
    using Clock = std::chrono::steady_clock;
    const Clock::time_point start = Clock::now();
    return race(configs.size(), time_limit_s, std::move(stop),
                [&](std::size_t worker, std::stop_token token) {
                    // Each worker's own HiGHS limit is what is left of the
                    // race's, counted from the same start.
                    const double elapsed =
                        std::chrono::duration<double>(Clock::now() - start).count();
                    return run_highs_worker(model, configs[worker], std::move(token),
                                            time_limit_s - elapsed);
                });
}

}  // namespace mip_concurrent
