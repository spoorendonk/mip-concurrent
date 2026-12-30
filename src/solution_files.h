#pragma once

// Solution files: `--solution-file`'s, the race's reported solution, and
// `--solution-dir`'s, one per new incumbent.  Both in HiGHS's raw solution
// style over the original model's columns, so HiGHS's `readSolution` reads
// them back.  Engine-free, like the race.

#include "api.h"
#include "original_model.h"

#include <condition_variable>
#include <cstddef>
#include <exception>
#include <expected>
#include <filesystem>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace mip_concurrent {

// Where a race writes its solutions (`Options::solution_file` and
// `solution_dir`); an empty path writes none.
struct SolutionOutput {
    std::string file;
    std::string dir;
};

// The model's column and row names, as the engine read them; either may be
// empty, a model without names, whose file then names them `c<j>` and
// `r<i>` (HiGHS's reader takes such a model's values in order).
struct SolutionNames {
    std::span<const std::string> columns;
    std::span<const std::string> rows;
};

// What a solution file says beside the values.
struct SolutionText {
    // The second line, HiGHS's model status text ("Optimal", ...).
    std::string_view status;
    // The third line, which HiGHS writes blank and its reader skips: a
    // `#` comment, or empty for a blank line.
    std::string_view comment;
    // In the model's sense, offset included.
    double objective = 0.0;
    // Written, as HiGHS writes a MIP's, when `gap` is finite.
    double dual_bound = std::numeric_limits<double>::infinity();
    double gap = std::numeric_limits<double>::infinity();
};

// Writes `x` over `model`'s columns to `path` in HiGHS's raw solution style,
// with the row activities; an empty `x` writes HiGHS's "None" for the primal
// solution.  Every number is written in the shortest form that reads back as
// the same double.  Written to `path` with ".tmp" appended, then renamed, so
// the file appears whole and replaces whatever `path` was; a failed write
// removes its ".tmp" file.
std::expected<void, std::string> write_solution_file(const std::filesystem::path& path,
                                                     const OriginalModel& model,
                                                     const SolutionNames& names,
                                                     std::span<const double> x,
                                                     const SolutionText& text);

// Whether `write_solution_file` can write `path`: creates and removes the
// file it writes first, `path` with ".tmp" appended, so `path` itself is
// not touched; refuses a directory at `path`.  The error says why not.
std::expected<void, std::string> probe_solution_file(const std::filesystem::path& path);

// `--solution-dir`'s file number `number`: `sol-0001.sol` for 1.
std::string solution_file_name(std::size_t number);

// Whether `dir` holds a file named as `solution_file_name` names them; false
// when it does not exist.
bool holds_solution_files(const std::filesystem::path& dir);

// `--solution-dir`'s writer: one file per incumbent, written on a thread of
// its own, in order, so the hot path only queues.
//
// Shared state.  Owned by the race driver, declared before the trace that
// posts to it, so it outlives every post.  `post` is called by whichever
// thread records a trace entry, under the trace's lock, so the queue's order
// is the trace's; it holds `mutex_` for a push_back and a notify, no I/O.
// The writer thread takes the queue under `mutex_` and writes outside it,
// one file after another, so the files' dates are non-decreasing in their
// numbers.  Once the trace is finished, the driver calls `finish`, which
// waits for the writer.  A file is a trace entry's and nothing else: the
// reported solution can be the last entry found again, another vector or an
// ulp better (`IncumbentTrace::finish`), and is then `--solution-file`'s
// alone.  `error_` and `failures_` are the writer's alone until it is joined.
class SolutionFiles {
public:
    // `dir` exists.  `model` and `names` outlive this.
    SolutionFiles(std::filesystem::path dir, const OriginalModel& model, SolutionNames names);
    ~SolutionFiles();

    SolutionFiles(const SolutionFiles&) = delete;
    SolutionFiles& operator=(const SolutionFiles&) = delete;
    SolutionFiles(SolutionFiles&&) = delete;
    SolutionFiles& operator=(SolutionFiles&&) = delete;

    // Queues `solution`, the trace's `number`-th entry `entry` (from 1), as
    // file `number`.  Thread-safe.
    void post(std::size_t number, const Incumbent& entry,
              std::shared_ptr<const std::vector<double>> solution);

    // Waits until every queued file is written.  Why one failed, and how
    // many did, if any did.  Call once, after the last post.
    [[nodiscard]] std::optional<std::string> finish();

private:
    struct Queued {
        std::size_t number = 0;
        Incumbent entry;
        std::shared_ptr<const std::vector<double>> solution;
    };

    // The writer thread: writes what is queued until `finish` closes it.
    void write_queued();
    void write(const Queued& queued);
    // Closes the queue and joins the writer.
    void stop_writer();

    const std::filesystem::path dir_;
    const OriginalModel& model_;
    const SolutionNames names_;

    std::mutex mutex_;
    std::condition_variable ready_;
    std::vector<Queued> queue_;
    bool closed_ = false;

    // The writer's own: the batch it writes, the first error (or, when the
    // first failure threw, the exception and its file's number, which
    // `finish` formats) and how many files failed.
    std::vector<Queued> writing_;
    std::optional<std::string> error_;
    std::exception_ptr thrown_;
    std::size_t thrown_number_ = 0;
    std::size_t failures_ = 0;
    // Last: started once every member above exists.
    std::thread writer_;
};

}  // namespace mip_concurrent
