#pragma once

#include <string_view>

namespace mip_concurrent {

// The project's one version: CMakeLists.txt's project(), the wheel
// (pyproject.toml) and the docs site without git (docs/conf.py) read it from
// this line, so keep its spelling.
inline constexpr std::string_view kVersion = "0.1.0";

}  // namespace mip_concurrent
