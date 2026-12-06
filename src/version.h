#pragma once

#include <string_view>

namespace mip_concurrent {

// The project's one version: CMakeLists.txt's project() and the wheel
// (pyproject.toml) read it from this line, so keep its spelling.
inline constexpr std::string_view kVersion = "0.0.0";

}  // namespace mip_concurrent
