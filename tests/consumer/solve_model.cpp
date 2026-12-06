// Races a model file with mip-concurrent from C++:
//
//   solve_model <model.mps>
//
// HiGHS reads the model, and `mip_concurrent::solve` races it on four
// threads, printing each new incumbent as the race finds it and the result
// at the end.

#include "Highs.h"
#include "highs_api.h"

#include <cstdlib>
#include <exception>
#include <iostream>

int main(int argc, char** argv) try {
    if (argc != 2) {
        std::cerr << "usage: solve_model <model.mps>\n";
        return EXIT_FAILURE;
    }

    Highs highs;
    highs.setOptionValue("output_flag", false);
    if (highs.readModel(argv[1]) == HighsStatus::kError) {
        std::cerr << "cannot read " << argv[1] << '\n';
        return EXIT_FAILURE;
    }

    mip_concurrent::Options options;  // the command line's defaults
    options.threads = 4;
    options.time_limit_s = 60.0;
    options.gaps.relative = 0.0;  // prove optimality

    // Runs on the thread that found the incumbent, under the race's locks:
    // keep it quick.
    mip_concurrent::Callbacks callbacks;
    callbacks.on_incumbent = [](const mip_concurrent::Incumbent& incumbent) {
        std::cout << "incumbent " << incumbent.objective << " at " << incumbent.time_s << " s\n";
    };

    const auto result = mip_concurrent::solve(highs, options, {}, callbacks);
    if (!result) {
        std::cerr << result.error() << '\n';
        return EXIT_FAILURE;
    }
    std::cout.precision(15);
    std::cout << "status " << mip_concurrent::to_string(result->status) << '\n'
              << "objective " << result->objective << '\n'
              << "winner " << result->winner_seat.value_or("none") << '\n';
    return EXIT_SUCCESS;
} catch (const std::exception& error) {  // out of memory, in HiGHS or the race
    std::cerr << error.what() << '\n';
    return EXIT_FAILURE;
}
