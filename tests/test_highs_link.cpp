// The linked engine is mip-heuristics' patched HiGHS, not a stock one: a
// bundled instance solves through `Highs::run`, and the log carries the
// line mip-heuristics' patch script inserts after HiGHS's version banner.
// The banner alone is identical between patched and unpatched builds of
// the same tag, so that line is the only thing that tells them apart.

#include "Highs.h"
#include "highs_run.h"
#include "instances.h"

#include <array>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <cstdio>
#include <string>

namespace {

const std::string kInstancesDir = kInstancesPath;

// flugpl's optimal objective (MIPLIB 3).
constexpr double kFlugplOptimum = 1201500.0;

// The line mip-heuristics' apply_patch.cmake inserts after the version
// banner.  Its bench scripts match this same "mip-heuristics patch active"
// prefix, and the script keeps the leading "mip-heuristics patch" fixed.
constexpr const char* kPatchMarker = "mip-heuristics patch active";
// This repository's own patch banner (cmake/highs_patch/apply_patch.cmake),
// one line after it: the linked engine carries our patch, not only the tree.
constexpr const char* kOwnPatchMarker = "mip-concurrent patch version";

}  // namespace

TEST_CASE("patched HiGHS solves flugpl to optimality", "[highs]") {
    Highs highs;
    highs.setOptionValue("output_flag", false);
    mip_concurrent::cpu_long_lived(highs).value();
    REQUIRE(highs.readModel(kInstancesDir + "/flugpl.mps") == HighsStatus::kOk);
    REQUIRE(highs.run() == HighsStatus::kOk);
    REQUIRE(highs.getModelStatus() == HighsModelStatus::kOptimal);
    REQUIRE(highs.getInfo().objective_function_value == Catch::Approx(kFlugplOptimum));
}

TEST_CASE("patched HiGHS names both patches in its log", "[highs]") {
    // HiGHS logs its header once per process (`Highs::logHeader` is a
    // `std::call_once`, first reached by calls such as `setCallback`, before
    // any callback is installed), so the test writes the header itself
    // rather than catching it from a solve.
    std::FILE* stream = std::tmpfile();
    REQUIRE(stream != nullptr);
    bool output_flag = true;
    bool log_to_console = false;
    HighsInt log_dev_level = 0;
    HighsLogOptions log_options;
    log_options.log_stream = stream;
    log_options.output_flag = &output_flag;
    log_options.log_to_console = &log_to_console;
    log_options.log_dev_level = &log_dev_level;
    highsLogHeader(log_options, false);
    REQUIRE(std::fseek(stream, 0, SEEK_SET) == 0);
    std::string log;
    std::array<char, 512> buffer{};
    for (std::size_t n = 0; (n = std::fread(buffer.data(), 1, buffer.size(), stream)) > 0;) {
        log.append(buffer.data(), n);
    }
    std::fclose(stream);
    INFO(log);
    REQUIRE(log.contains("Running HiGHS"));
    REQUIRE(log.contains(kPatchMarker));
    REQUIRE(log.contains(kOwnPatchMarker));
}
