#include "solution_files.h"

#include "api.h"
#include "original_model.h"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <expected>
#include <filesystem>
#include <format>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace mip_concurrent {

namespace {

// Files queued before the writer allocates, so a race's posts do not
// allocate under the trace's lock; one that improves more often grows it,
// still only on an improvement.
constexpr std::size_t kReservedFiles = 64;

constexpr std::string_view kFilePrefix = "sol-";
constexpr std::string_view kFileSuffix = ".sol";

// Appends `name value` lines, one per entry of `values`, the names from
// `names` or, without them, `prefix` and the index.
void append_values(std::string& out, std::span<const std::string> names, char prefix,
                   std::span<const double> values) {
    for (std::size_t i = 0; i < values.size(); ++i) {
        if (names.size() == values.size()) {
            std::format_to(std::back_inserter(out), "{} {}\n", names[i], values[i]);
        } else {
            std::format_to(std::back_inserter(out), "{}{} {}\n", prefix, i, values[i]);
        }
    }
}

// `model`'s row activities at `x`.
std::vector<double> row_activities(const OriginalModel& model, std::span<const double> x) {
    std::vector<double> activity(static_cast<std::size_t>(model.num_row));
    for (std::size_t i = 0; i < activity.size(); ++i) {
        long double sum = 0.0L;
        for (int k = model.row_start[i]; k < model.row_start[i + 1]; ++k) {
            const auto k_index = static_cast<std::size_t>(k);
            sum += static_cast<long double>(model.value[k_index]) *
                   x[static_cast<std::size_t>(model.col_index[k_index])];
        }
        activity[i] = static_cast<double>(sum);
    }
    return activity;
}

// The file's text, laid out as HiGHS's `writeModelSolution` lays out the
// raw style: what its `readSolutionFile` expects line by line.
std::string solution_text(const OriginalModel& model, const SolutionNames& names,
                          std::span<const double> x, const SolutionText& text) {
    std::string out;
    out.reserve(((x.size() + static_cast<std::size_t>(model.num_row)) * 32) + 256);
    std::format_to(std::back_inserter(out), "Model status\n{}\n{}\n# Primal solution values\n",
                   text.status, text.comment);
    if (x.empty()) {
        out += "None\n";
    } else {
        std::format_to(std::back_inserter(out), "Feasible\nObjective {}\n", text.objective);
        if (std::isfinite(text.gap)) {
            std::format_to(std::back_inserter(out), "Objective_bound {}\nMIP_rel_gap {}\n",
                           text.dual_bound, text.gap);
        }
        std::format_to(std::back_inserter(out), "# Columns {}\n", x.size());
        append_values(out, names.columns, 'c', x);
        std::format_to(std::back_inserter(out), "# Rows {}\n", model.num_row);
        append_values(out, names.rows, 'r', row_activities(model, x));
    }
    out += "\n# Dual solution values\nNone\n";
    return out;
}

// "cannot write '<path>': <reason>", the reason `errno`'s as the failed call
// left it; `std::error_code`'s text, unlike `strerror`'s, is thread-safe.
std::string cannot_write(const std::filesystem::path& path) {
    return std::format("cannot write '{}': {}", path.string(),
                       std::error_code(errno, std::generic_category()).message());
}

// The file `write_solution_file` writes before renaming it to `path`.
std::filesystem::path partial_of(const std::filesystem::path& path) {
    std::filesystem::path partial = path;
    partial += ".tmp";
    return partial;
}

// Writes `body` to `partial`; on failure removes what it wrote.
std::expected<void, std::string> write_partial(const std::filesystem::path& partial,
                                               std::string_view body) {
    std::FILE* file = std::fopen(partial.c_str(), "wb");
    if (file == nullptr) {
        return std::unexpected(cannot_write(partial));
    }
    const bool written = std::fwrite(body.data(), 1, body.size(), file) == body.size();
    if (std::fclose(file) != 0 || !written) {
        std::string error = cannot_write(partial);
        std::error_code ec;
        std::filesystem::remove(partial, ec);
        return std::unexpected(std::move(error));
    }
    return {};
}

}  // namespace

std::expected<void, std::string> write_solution_file(const std::filesystem::path& path,
                                                     const OriginalModel& model,
                                                     const SolutionNames& names,
                                                     std::span<const double> x,
                                                     const SolutionText& text) {
    const std::filesystem::path partial = partial_of(path);
    if (auto written = write_partial(partial, solution_text(model, names, x, text)); !written) {
        return written;
    }
    std::error_code ec;
    std::filesystem::rename(partial, path, ec);
    if (ec) {
        std::error_code ignored;
        std::filesystem::remove(partial, ignored);
        return std::unexpected(std::format("cannot rename '{}' to '{}': {}", partial.string(),
                                           path.string(), ec.message()));
    }
    return {};
}

std::expected<void, std::string> probe_solution_file(const std::filesystem::path& path) {
    // The rename would not replace a directory, so that is refused here.
    std::error_code ec;
    if (std::filesystem::is_directory(path, ec)) {
        return std::unexpected(std::format("cannot write '{}': a directory", path.string()));
    }
    const std::filesystem::path partial = partial_of(path);
    if (auto written = write_partial(partial, {}); !written) {
        return written;
    }
    std::filesystem::remove(partial, ec);
    return {};
}

std::string solution_file_name(std::size_t number) {
    return std::format("{}{:04}{}", kFilePrefix, number, kFileSuffix);
}

bool holds_solution_files(const std::filesystem::path& dir) {
    std::error_code ec;
    return std::ranges::any_of(std::filesystem::directory_iterator(dir, ec), [](const auto& entry) {
        const std::string name = entry.path().filename().string();
        return name.starts_with(kFilePrefix) && name.ends_with(kFileSuffix);
    });
}

SolutionFiles::SolutionFiles(std::filesystem::path dir, const OriginalModel& model,
                             SolutionNames names)
    : dir_(std::move(dir)), model_(model), names_(names) {
    queue_.reserve(kReservedFiles);
    writing_.reserve(kReservedFiles);
    writer_ = std::thread([this] { write_queued(); });
}

SolutionFiles::~SolutionFiles() {
    stop_writer();
}

void SolutionFiles::push_locked(std::size_t number, const Incumbent& entry,
                                std::shared_ptr<const std::vector<double>> solution) {
    last_ = solution;
    last_objective_ = entry.objective;
    last_number_ = number;
    queue_.push_back({.number = number, .entry = entry, .solution = std::move(solution)});
}

void SolutionFiles::post(std::size_t number, const Incumbent& entry,
                         std::shared_ptr<const std::vector<double>> solution) {
    {
        const std::scoped_lock lock(mutex_);
        push_locked(number, entry, std::move(solution));
    }
    ready_.notify_one();
}

void SolutionFiles::post_reported(double time_s, double objective, std::size_t worker,
                                  std::span<const double> solution) {
    if (solution.empty()) {
        return;
    }
    {
        const std::scoped_lock lock(mutex_);
        if (last_ != nullptr && last_objective_ == objective &&
            std::ranges::equal(*last_, solution)) {
            return;
        }
        push_locked(
            last_number_ + 1,
            {.time_s = time_s, .objective = objective, .worker = worker, .source = kUnknownSource},
            std::make_shared<const std::vector<double>>(solution.begin(), solution.end()));
    }
    ready_.notify_one();
}

std::optional<std::string> SolutionFiles::finish() {
    stop_writer();
    if (thrown_) {
        try {
            std::rethrow_exception(thrown_);
        } catch (const std::exception& failed) {
            error_ = std::format("cannot write solution file {}: {}",
                                 solution_file_name(thrown_number_), failed.what());
        } catch (...) {
            error_ =
                std::format("cannot write solution file {}", solution_file_name(thrown_number_));
        }
    }
    if (failures_ > 1 && error_) {
        return std::format("{} ({} solution files failed)", *error_, failures_);
    }
    return error_;
}

void SolutionFiles::stop_writer() {
    if (!writer_.joinable()) {
        return;
    }
    {
        const std::scoped_lock lock(mutex_);
        closed_ = true;
    }
    ready_.notify_one();
    writer_.join();
}

void SolutionFiles::write_queued() {
    for (;;) {
        {
            std::unique_lock lock(mutex_);
            ready_.wait(lock, [this] { return !queue_.empty() || closed_; });
            if (queue_.empty()) {
                return;
            }
            // `writing_` was cleared after its last batch, so the queue gets
            // its storage back.
            queue_.swap(writing_);
        }
        for (const Queued& queued : writing_) {
            write(queued);
        }
        writing_.clear();
    }
}

void SolutionFiles::write(const Queued& queued) {
    const Incumbent& entry = queued.entry;
    // HiGHS's reader skips at most 80 characters of the line, newline
    // included (its `kMaxLineLength`), and reads the rest as the next line:
    // so no objective here, which the "Objective" line has, and no longer
    // keys.  The longest a race writes, a six-digit number, a 23-character
    // time and a three-digit worker, is 68.
    std::expected<void, std::string> written;
    // Nothing may escape the writer's thread: a model too large to format
    // under memory pressure fails its file, not the race.  The handler only
    // keeps the exception, which cannot throw; `finish` formats it.
    try {
        const std::string comment =
            std::format("# sequence={} time_s={} worker={} source={}", queued.number, entry.time_s,
                        entry.worker, entry.source);
        written = write_solution_file(
            dir_ / solution_file_name(queued.number), model_, names_, *queued.solution,
            {.status = "Unknown", .comment = comment, .objective = entry.objective});
    } catch (...) {
        ++failures_;
        if (!error_ && !thrown_) {
            thrown_ = std::current_exception();
            thrown_number_ = queued.number;
        }
        return;
    }
    if (!written) {
        ++failures_;
        if (!error_ && !thrown_) {
            error_ = std::move(written.error());
        }
    }
}

}  // namespace mip_concurrent
