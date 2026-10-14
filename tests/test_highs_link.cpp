// The linked engine is mip-heuristics' patched HiGHS, not a stock one: a
// bundled instance solves through `Highs::run`, and the log carries the
// line mip-heuristics' patch script inserts after HiGHS's version banner.
// The banner alone is identical between patched and unpatched builds of
// the same tag, so that line is the only thing that tells them apart.

#include "Highs.h"
#include "instances.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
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
    REQUIRE(highs.readModel(kInstancesDir + "/flugpl.mps") == HighsStatus::kOk);
    REQUIRE(highs.run() == HighsStatus::kOk);
    REQUIRE(highs.getModelStatus() == HighsModelStatus::kOptimal);
    REQUIRE(highs.getInfo().objective_function_value == Catch::Approx(kFlugplOptimum));
}

TEST_CASE("patched HiGHS names both patches in its log", "[highs]") {
    std::string log;
    Highs highs;
    highs.setOptionValue("log_to_console", false);
    REQUIRE(highs.setCallback([&log](int /*callback_type*/, const std::string& message,
                                     const HighsCallbackOutput* /*data_out*/,
                                     HighsCallbackInput* /*data_in*/,
                                     void* /*user_data*/) { log += message; }) == HighsStatus::kOk);
    REQUIRE(highs.startCallback(kCallbackLogging) == HighsStatus::kOk);
    // The header is logged once, by the first call that logs anything.
    REQUIRE(highs.readModel(kInstancesDir + "/flugpl.mps") == HighsStatus::kOk);
    REQUIRE(highs.run() == HighsStatus::kOk);
    INFO(log);
    REQUIRE(log.contains("Running HiGHS"));
    REQUIRE(log.contains(kPatchMarker));
    REQUIRE(log.contains(kOwnPatchMarker));
}
