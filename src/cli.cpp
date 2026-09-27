#include "cli.h"

#include <charconv>
#include <cmath>
#include <cstddef>
#include <expected>
#include <format>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace mip_concurrent {

namespace {

// The whole of `text` as a T, or nothing.
template <typename T>
std::optional<T> parse_number(std::string_view text) {
    T value{};
    const char* first = std::to_address(text.begin());
    const char* last = std::to_address(text.end());
    const auto [ptr, ec] = std::from_chars(first, last, value);
    if (ec != std::errc{} || ptr != last) {
        return std::nullopt;
    }
    return value;
}

// Sets the field of `cli` that option `arg` names from its `value`.
std::expected<void, std::string> set_option(CliArgs& cli, std::string_view arg,
                                            std::string_view value) {
    if (arg == "--time-limit") {
        const auto limit = parse_number<double>(value);
        if (!limit || std::isnan(*limit) || *limit <= 0.0) {
            return std::unexpected(
                std::format("--time-limit must be a positive number, got '{}'", value));
        }
        cli.time_limit_s = *limit;
    } else if (arg == "--workers") {
        const auto workers = parse_number<std::size_t>(value);
        if (!workers || *workers == 0) {
            return std::unexpected(
                std::format("--workers must be a positive integer, got '{}'", value));
        }
        cli.workers = *workers;
    } else if (arg == "--seed") {
        const auto seed = parse_number<int>(value);
        if (!seed || *seed < 0) {
            return std::unexpected(
                std::format("--seed must be an integer from 0 to 2147483647, got '{}'", value));
        }
        cli.seed = *seed;
    } else if (arg == "--mip-rel-gap" || arg == "--mip-abs-gap") {
        const auto gap = parse_number<double>(value);
        if (!gap || !std::isfinite(*gap) || *gap < 0.0) {
            return std::unexpected(
                std::format("{} must be a non-negative number, got '{}'", arg, value));
        }
        (arg == "--mip-rel-gap" ? cli.gaps.relative : cli.gaps.absolute) = *gap;
    } else if (arg == "--config") {
        cli.config_path = value;
    } else if (arg == "--log-dir") {
        cli.log_dir = value;
    } else {
        return std::unexpected(std::format("unknown option '{}'", arg));
    }
    return {};
}

}  // namespace

std::expected<CliArgs, std::string> parse_args(std::span<const std::string_view> args) {
    CliArgs cli;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view arg = args[i];
        if (arg == "-h" || arg == "--help") {
            cli.help = true;
            return cli;
        }
        if (!arg.starts_with("-")) {
            if (!cli.model_path.empty()) {
                return std::unexpected(std::format("more than one model: '{}'", arg));
            }
            cli.model_path = arg;
            continue;
        }
        if (i + 1 == args.size()) {
            return std::unexpected(std::format("{} needs a value", arg));
        }
        if (auto set = set_option(cli, arg, args[++i]); !set) {
            return std::unexpected(std::move(set.error()));
        }
    }
    if (cli.model_path.empty()) {
        return std::unexpected("no model given");
    }
    return cli;
}

}  // namespace mip_concurrent
