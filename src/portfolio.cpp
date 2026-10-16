#include "portfolio.h"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <format>
#include <fstream>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace mip_concurrent {

namespace {

constexpr std::size_t kNpos = std::string_view::npos;

// The characters the engine's reader trims around a name and a value.
constexpr std::string_view kTrimmed = "\t\n\v\f\r\"' ";

constexpr std::string_view kSeedKey = "seed";

std::string_view trim(std::string_view text, std::string_view chars = kTrimmed) {
    const std::size_t first = text.find_first_not_of(chars);
    if (first == kNpos) {
        return {};
    }
    return text.substr(first, text.find_last_not_of(chars) - first + 1);
}

// The seat name if `line` is a `[name]` header, whitespace around it allowed.
std::optional<std::string_view> seat_header(std::string_view line) {
    const std::string_view bare = trim(line, " \t\r");
    if (bare.size() < 2 || bare.front() != '[' || bare.back() != ']') {
        return std::nullopt;
    }
    return trim(bare.substr(1, bare.size() - 2));
}

// A `name = value` line by the engine reader's rules.
std::optional<OptionSetting> setting(std::string_view line) {
    const std::size_t equals = line.find('=');
    if (equals == kNpos || equals + 1 == line.size() || trim(line.substr(0, equals)).empty()) {
        return std::nullopt;
    }
    return OptionSetting{.name = std::string(trim(line.substr(0, equals))),
                         .value = std::string(trim(line.substr(equals + 1)))};
}

// `line` for an error message: a CRLF file's blank line is a lone '\r',
// which would print as nothing.
std::string printable(std::string_view line) {
    std::string out;
    out.reserve(line.size());
    for (const char c : line) {
        if (c == '\r') {
            out += "\\r";
        } else {
            out += c;
        }
    }
    return out;
}

// A new seat called `name`, seed offset its index; refused when the name is
// empty or already taken.
std::expected<void, std::string> add_seat(Portfolio& portfolio, std::string_view name) {
    if (name.empty()) {
        return std::unexpected("a seat needs a name");
    }
    if (std::ranges::any_of(portfolio.seats,
                            [&](const WorkerConfig& seat) { return seat.name == name; })) {
        return std::unexpected(std::format("seat '{}' is already defined", name));
    }
    portfolio.seats.push_back(
        {.name = std::string(name), .seed = static_cast<int>(portfolio.seats.size())});
    return {};
}

std::optional<int> parse_seed(std::string_view text) {
    int seed = 0;
    const char* first = std::to_address(text.begin());
    const char* last = std::to_address(text.end());
    const auto [ptr, ec] = std::from_chars(first, last, seed);
    if (ec != std::errc{} || ptr != last || seed < 0 || seed >= kMaxSeedOffset) {
        return std::nullopt;
    }
    return seed;
}

// The newest seat's seed offset from `value`, refused outside a seat, out
// of range, or a second time in one seat (`already_set`).
std::expected<void, std::string> set_seed(Portfolio& portfolio, std::string_view value,
                                          bool already_set) {
    if (portfolio.seats.empty()) {
        return std::unexpected("'seed' belongs to a seat: put it after a '[seat]' header");
    }
    if (already_set) {
        return std::unexpected(
            std::format("seat '{}' has 'seed' twice", portfolio.seats.back().name));
    }
    const auto seed = parse_seed(value);
    if (!seed) {
        return std::unexpected(
            std::format("'seed' takes an integer from 0 to {}", kMaxSeedOffset - 1));
    }
    portfolio.seats.back().seed = *seed;
    return {};
}

// `seed` in the engine's seed range, [0, 2^31); `%` alone keeps a negative
// sign.
int wrap_seed(std::int64_t seed) {
    constexpr std::int64_t kSeedRange = std::int64_t{std::numeric_limits<int>::max()} + 1;
    return static_cast<int>(((seed % kSeedRange) + kSeedRange) % kSeedRange);
}

}  // namespace

std::expected<Portfolio, std::string> parse_portfolio(std::string_view text) {
    Portfolio portfolio;
    // Where the next setting goes: the common options, then the newest seat's.
    std::vector<OptionSetting>* target = &portfolio.common;
    bool seat_has_seed = false;
    for (std::size_t line_number = 1; !text.empty(); ++line_number) {
        const std::size_t end = text.find('\n');
        const std::string_view line = text.substr(0, end);
        text = end == kNpos ? std::string_view{} : text.substr(end + 1);
        const auto error = [&](std::string_view what) {
            return std::unexpected(
                std::format("line {}: {}, got '{}'", line_number, what, printable(line)));
        };
        if (line.empty() || line.front() == '#' || line.find_first_not_of(' ') == kNpos) {
            continue;
        }
        if (const auto name = seat_header(line)) {
            if (auto added = add_seat(portfolio, *name); !added) {
                return error(added.error());
            }
            target = &portfolio.seats.back().options;
            seat_has_seed = false;
            continue;
        }
        auto parsed = setting(line);
        if (!parsed) {
            return error("expected 'name = value' or '[seat]'");
        }
        if (parsed->name == kSeedKey) {
            if (auto set = set_seed(portfolio, parsed->value, seat_has_seed); !set) {
                return error(set.error());
            }
            seat_has_seed = true;
            continue;
        }
        target->push_back(std::move(*parsed));
    }
    return portfolio;
}

std::expected<Portfolio, std::string> read_portfolio_file(const std::string& path) {
    std::ifstream file(path);
    if (!file) {
        return std::unexpected(std::format("cannot open config file '{}'", path));
    }
    std::ostringstream text;
    text << file.rdbuf();
    auto portfolio = parse_portfolio(text.str());
    if (!portfolio) {
        return std::unexpected(std::format("config file '{}', {}", path, portfolio.error()));
    }
    return portfolio;
}

Portfolio with_config(Portfolio defaults, const Portfolio& config) {
    if (!config.seats.empty()) {
        defaults.seats = config.seats;
        defaults.common.insert(defaults.common.end(), config.common.begin(), config.common.end());
        return defaults;
    }
    // After each seat's own options, so they win over a seat's setting.
    for (WorkerConfig& seat : defaults.seats) {
        seat.options.insert(seat.options.end(), config.common.begin(), config.common.end());
    }
    if (defaults.seats.empty()) {
        defaults.common.insert(defaults.common.end(), config.common.begin(), config.common.end());
    }
    return defaults;
}

std::vector<WorkerConfig> assign_seats(const Portfolio& portfolio, std::size_t workers,
                                       int base_seed) {
    const WorkerConfig plain;
    const std::span<const WorkerConfig> seats =
        portfolio.seats.empty() ? std::span(&plain, 1) : std::span(portfolio.seats);
    // Past every seat's offset, so no cycled copy lands on another seat's seed.
    const std::int64_t stride =
        std::max(static_cast<std::int64_t>(seats.size()),
                 std::int64_t{std::ranges::max(seats, {}, &WorkerConfig::seed).seed} + 1);
    std::vector<WorkerConfig> configs(workers);
    for (std::size_t i = 0; i < workers; ++i) {
        const WorkerConfig& seat = seats[i % seats.size()];
        const auto cycle = static_cast<std::int64_t>(i / seats.size());
        const std::int64_t seed = std::int64_t{base_seed} + seat.seed + (stride * cycle);
        configs[i].name = seat.name;
        configs[i].seed = wrap_seed(seed);
        configs[i].row_permutation = static_cast<std::uint32_t>(i);
        configs[i].options.reserve(portfolio.common.size() + seat.options.size());
        configs[i].options.assign(portfolio.common.begin(), portfolio.common.end());
        configs[i].options.insert(configs[i].options.end(), seat.options.begin(),
                                  seat.options.end());
    }
    if (!configs.empty()) {
        configs.front().dual_worker = true;
    }
    return configs;
}

void add_lns_workers(std::vector<WorkerConfig>& configs, std::size_t lns) {
    for (WorkerConfig& config : std::span(configs).last(std::min(lns, configs.size()))) {
        config.name = "lns";
        config.kind = WorkerKind::kLns;
        config.options.clear();
        config.dual_worker = false;
    }
}

void add_default_seats(std::vector<WorkerConfig>& configs, std::size_t seats) {
    if (configs.empty()) {
        return;
    }
    const WorkerConfig& first = configs.front();
    for (WorkerConfig& config :
         std::span(configs).subspan(1).last(std::min(seats, configs.size() - 1))) {
        config.name = first.name;
        config.kind = first.kind;
        config.options = first.options;
        config.dual_worker = false;
    }
}

void add_heuristic_workers(std::vector<WorkerConfig>& configs, std::size_t local_mip,
                           std::size_t fj, int base_seed) {
    configs.reserve(configs.size() + local_mip + fj);
    const auto add = [&](std::size_t count, WorkerKind kind, std::string_view name) {
        for (std::size_t k = 0; k < count; ++k) {
            const std::int64_t seed =
                std::int64_t{base_seed} + static_cast<std::int64_t>(configs.size());
            configs.push_back({.name = std::string(name), .kind = kind, .seed = wrap_seed(seed)});
        }
    };
    add(local_mip, WorkerKind::kLocalMip, "local-mip");
    add(fj, WorkerKind::kFj, "fj");
}

}  // namespace mip_concurrent
