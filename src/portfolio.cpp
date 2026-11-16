#include "portfolio.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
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
constexpr std::string_view kLikeKey = "like";
constexpr std::string_view kWorkerKey = "worker";
constexpr std::string_view kTreeKey = "tree_local_search";

// The `worker` and `tree_local_search` values, as `WorkerKind` and
// `TreeLocalSearch` hold them.
constexpr std::array<std::pair<std::string_view, WorkerKind>, 4> kWorkerKinds{{
    {"highs", WorkerKind::kMip},
    {"lns", WorkerKind::kLns},
    {"local-mip", WorkerKind::kLocalMip},
    {"fj", WorkerKind::kFj},
}};
constexpr std::array<std::pair<std::string_view, TreeLocalSearch>, 3> kTreeModes{{
    {"both", TreeLocalSearch::kBoth},
    {"fj", TreeLocalSearch::kFj},
    {"local-mip", TreeLocalSearch::kLocalMip},
}};

// The value `text` names in `table`, if any.
template <typename T, std::size_t N>
std::optional<T> lookup(const std::array<std::pair<std::string_view, T>, N>& table,
                        std::string_view text) {
    for (const auto& [name, value] : table) {
        if (name == text) {
            return value;
        }
    }
    return std::nullopt;
}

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

// Which of a seat's own lines it has had, so each comes at most once and
// `like` first.
struct SeatLines {
    bool any = false;
    bool seed = false;
    bool worker = false;
    bool tree = false;
};

// `seat`'s seed offset from `value`.
std::expected<void, std::string> set_seed(WorkerConfig& seat, std::string_view value) {
    const auto seed = parse_seed(value);
    if (!seed) {
        return std::unexpected(
            std::format("'seed' takes an integer from 0 to {}", kMaxSeedOffset - 1));
    }
    seat.seed = *seed;
    return {};
}

// The newest seat of `portfolio` as the earlier seat `value` names: its
// worker kind, options and tree local search.
std::expected<void, std::string> set_like(Portfolio& portfolio, std::string_view value) {
    WorkerConfig& seat = portfolio.seats.back();
    const auto earlier = std::span(portfolio.seats).first(portfolio.seats.size() - 1);
    const auto base = std::ranges::find(earlier, value, &WorkerConfig::name);
    if (base == earlier.end()) {
        return std::unexpected(
            std::format("seat '{}': 'like' names no earlier seat, got '{}'", seat.name, value));
    }
    seat.kind = base->kind;
    seat.options = base->options;
    seat.tree_local_search = base->tree_local_search;
    return {};
}

// `seat`'s worker kind from `value`; only a HiGHS seat keeps engine options
// or a tree local search, its own or one taken through `like`.
std::expected<void, std::string> set_worker(WorkerConfig& seat, std::string_view value) {
    const auto kind = lookup(kWorkerKinds, value);
    if (!kind) {
        return std::unexpected("'worker' takes highs, lns, local-mip or fj");
    }
    if (*kind != WorkerKind::kMip &&
        (!seat.options.empty() || seat.tree_local_search != TreeLocalSearch::kBoth)) {
        return std::unexpected(std::format(
            "seat '{}': only a highs seat takes engine options and '{}'", seat.name, kTreeKey));
    }
    seat.kind = *kind;
    return {};
}

// A HiGHS `seat`'s tree local search from `value`.
std::expected<void, std::string> set_tree(WorkerConfig& seat, std::string_view value) {
    const auto tree = lookup(kTreeModes, value);
    if (!tree) {
        return std::unexpected(std::format("'{}' takes both, fj or local-mip", kTreeKey));
    }
    if (seat.kind != WorkerKind::kMip) {
        return std::unexpected(
            std::format("seat '{}': only a highs seat takes '{}'", seat.name, kTreeKey));
    }
    seat.tree_local_search = *tree;
    return {};
}

// One of the portfolio's own lines (`seed`, `like`, `worker`,
// `tree_local_search`) for the newest seat; refused outside a seat, twice in
// one seat, `like` after another line, or as its setter refuses it.
std::expected<void, std::string> set_seat_key(Portfolio& portfolio, const OptionSetting& line,
                                              SeatLines& seen) {
    if (portfolio.seats.empty()) {
        return std::unexpected(
            std::format("'{}' belongs to a seat: put it after a '[seat]' header", line.name));
    }
    WorkerConfig& seat = portfolio.seats.back();
    // The flag of a key that may come once; `like` is held to the first line.
    bool* once = nullptr;
    if (line.name == kSeedKey) {
        once = &seen.seed;
    } else if (line.name == kWorkerKey) {
        once = &seen.worker;
    } else if (line.name == kTreeKey) {
        once = &seen.tree;
    } else if (seen.any) {
        return std::unexpected(
            std::format("seat '{}': 'like' must be the seat's first line", seat.name));
    }
    if (once != nullptr && *once) {
        return std::unexpected(std::format("seat '{}' has '{}' twice", seat.name, line.name));
    }
    std::expected<void, std::string> set;
    if (line.name == kSeedKey) {
        set = set_seed(seat, line.value);
    } else if (line.name == kWorkerKey) {
        set = set_worker(seat, line.value);
    } else if (line.name == kTreeKey) {
        set = set_tree(seat, line.value);
    } else {
        set = set_like(portfolio, line.value);
    }
    if (!set) {
        return set;
    }
    if (once != nullptr) {
        *once = true;
    }
    seen.any = true;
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
    SeatLines seen;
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
            seen = {};
            continue;
        }
        auto parsed = setting(line);
        if (!parsed) {
            return error("expected 'name = value' or '[seat]'");
        }
        if (parsed->name == kSeedKey || parsed->name == kLikeKey || parsed->name == kWorkerKey ||
            parsed->name == kTreeKey) {
            if (auto set = set_seat_key(portfolio, *parsed, seen); !set) {
                return error(set.error());
            }
            continue;
        }
        if (!portfolio.seats.empty() && portfolio.seats.back().kind != WorkerKind::kMip) {
            return error(std::format("seat '{}' is not a highs seat and takes no engine options",
                                     portfolio.seats.back().name));
        }
        target->push_back(std::move(*parsed));
        seen.any = true;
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
        if (seat.kind == WorkerKind::kMip) {
            seat.options.insert(seat.options.end(), config.common.begin(), config.common.end());
        }
    }
    if (defaults.seats.empty()) {
        defaults.common.insert(defaults.common.end(), config.common.begin(), config.common.end());
    }
    return defaults;
}

std::vector<WorkerConfig> assign_seats(const Portfolio& portfolio, std::size_t threads,
                                       int base_seed) {
    const WorkerConfig plain;
    const std::span<const WorkerConfig> seats =
        portfolio.seats.empty() ? std::span(&plain, 1) : std::span(portfolio.seats);
    // Past every seat's offset, so no cycled copy lands on another seat's seed.
    const std::int64_t stride =
        std::max(static_cast<std::int64_t>(seats.size()),
                 std::int64_t{std::ranges::max(seats, {}, &WorkerConfig::seed).seed} + 1);
    std::vector<WorkerConfig> configs(threads);
    bool dual_assigned = false;
    for (std::size_t i = 0; i < threads; ++i) {
        const WorkerConfig& seat = seats[i % seats.size()];
        const auto cycle = static_cast<std::int64_t>(i / seats.size());
        const std::int64_t seed = std::int64_t{base_seed} + seat.seed + (stride * cycle);
        WorkerConfig& config = configs[i];
        config.name = seat.name;
        config.kind = seat.kind;
        config.tree_local_search = seat.tree_local_search;
        config.seed = wrap_seed(seed);
        config.row_permutation = static_cast<std::uint32_t>(i);
        if (seat.kind != WorkerKind::kMip) {
            continue;
        }
        config.options.reserve(portfolio.common.size() + seat.options.size());
        config.options.assign(portfolio.common.begin(), portfolio.common.end());
        config.options.insert(config.options.end(), seat.options.begin(), seat.options.end());
        config.dual_worker = !dual_assigned;
        dual_assigned = true;
    }
    return configs;
}

bool has_mip_worker(std::span<const WorkerConfig> configs) {
    return std::ranges::any_of(
        configs, [](const WorkerConfig& config) { return config.kind == WorkerKind::kMip; });
}

void lns_to_default_seats(std::vector<WorkerConfig>& configs) {
    const auto first = std::ranges::find(configs, WorkerKind::kMip, &WorkerConfig::kind);
    if (first == configs.end()) {
        return;
    }
    for (WorkerConfig& config : configs) {
        if (config.kind == WorkerKind::kLns) {
            config.name = first->name;
            config.kind = WorkerKind::kMip;
            config.options = first->options;
            config.tree_local_search = first->tree_local_search;
            config.dual_worker = false;
        }
    }
}

void drop_heuristic_workers(std::vector<WorkerConfig>& configs) {
    std::erase_if(configs, [](const WorkerConfig& config) {
        return config.kind == WorkerKind::kLocalMip || config.kind == WorkerKind::kFj;
    });
}

void share_seat_threads(std::vector<WorkerConfig>& configs, std::size_t seat_threads) {
    if (seat_threads <= 1) {
        return;
    }
    auto budget = static_cast<std::size_t>(
        std::ranges::count(configs, WorkerKind::kMip, &WorkerConfig::kind));
    std::size_t kept = 0;
    for (std::size_t i = 0; i < configs.size(); ++i) {
        if (configs[i].kind == WorkerKind::kMip) {
            if (budget == 0) {
                continue;
            }
            configs[i].threads = std::min(seat_threads, budget);
            budget -= configs[i].threads;
        }
        if (kept != i) {
            configs[kept] = std::move(configs[i]);
        }
        ++kept;
    }
    configs.resize(kept);
}

bool early_fj_worker(std::vector<WorkerConfig>& configs) {
    const auto first = std::ranges::find(configs, WorkerKind::kLocalMip, &WorkerConfig::kind);
    if (first == configs.end()) {
        return false;
    }
    first->kind = WorkerKind::kFj;
    return true;
}

double thread_memory_mb(double rows, double cols, double nonzeros) {
    return std::max(1.0, (8.5e-4 * rows) + (7.6e-4 * cols) + (3.5e-5 * nonzeros));
}

std::size_t threads_within_memory(std::size_t threads, double per_thread_mb, double budget_mb) {
    const double fit = std::floor(budget_mb / per_thread_mb);
    if (!(fit >= 1.0)) {
        return std::min<std::size_t>(threads, 1);
    }
    return fit >= static_cast<double>(threads) ? threads : static_cast<std::size_t>(fit);
}

bool root_lp_race_fits(std::size_t threads, double per_thread_mb, double budget_mb) {
    const std::size_t with_sides = threads + kRootLpRaceThreads;
    return threads_within_memory(with_sides, per_thread_mb, budget_mb) == with_sides;
}

}  // namespace mip_concurrent
