#pragma once

#include "race.h"

#include <expected>
#include <string>
#include <string_view>
#include <vector>

namespace mip_concurrent {

// An options file in the engine's own `name = value` format, one setting per
// line.  Blank lines and lines whose first character is `#` are skipped;
// whitespace and quotes around the name and the value are trimmed.  Every file
// the engine's own reader accepts parses to the same settings here.  Nothing is
// checked against the engine; the worker adapter does that.
std::expected<std::vector<OptionSetting>, std::string> parse_options(std::string_view text);

std::expected<std::vector<OptionSetting>, std::string> read_options_file(const std::string& path);

}  // namespace mip_concurrent
