#pragma once

#include "race.h"

#include <expected>
#include <string>
#include <string_view>
#include <vector>

namespace mip_concurrent {

// An options file in the engine's own `name = value` format, one setting per
// line, read by the rules of the engine's own reader: a line that is empty,
// starts with `#` or holds only spaces is skipped; any other line needs an `=`
// with something after it; whitespace and quotes around the name and the value
// are trimmed.  The value may trim to empty, as there.  A name that trims to
// empty is refused here rather than by the engine.  Nothing is checked against
// the engine; the worker adapter does that.
std::expected<std::vector<OptionSetting>, std::string> parse_options(std::string_view text);

std::expected<std::vector<OptionSetting>, std::string> read_options_file(const std::string& path);

}  // namespace mip_concurrent
