#include "version.h"

#include <catch2/catch_test_macros.hpp>

TEST_CASE("version string is set", "[version]") {
    REQUIRE_FALSE(mip_concurrent::kVersion.empty());
}
