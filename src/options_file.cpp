#include "options_file.h"

#include <cstddef>
#include <expected>
#include <format>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace mip_concurrent {

namespace {

constexpr std::size_t kNpos = std::string_view::npos;

// The characters the engine's reader trims around a name and a value.
constexpr std::string_view kTrimmed = "\t\n\v\f\r\"' ";

std::string_view trim(std::string_view text) {
    const std::size_t first = text.find_first_not_of(kTrimmed);
    if (first == kNpos) {
        return {};
    }
    return text.substr(first, text.find_last_not_of(kTrimmed) - first + 1);
}

}  // namespace

std::expected<std::vector<OptionSetting>, std::string> parse_options(std::string_view text) {
    std::vector<OptionSetting> settings;
    std::size_t line_number = 0;
    while (!text.empty()) {
        const std::size_t end = text.find('\n');
        const std::string_view line = text.substr(0, end);
        text = end == kNpos ? std::string_view{} : text.substr(end + 1);
        ++line_number;
        if (line.empty() || line.front() == '#' || line.find_first_not_of(' ') == kNpos) {
            continue;
        }
        const std::size_t equals = line.find('=');
        if (equals == kNpos || equals + 1 == line.size() || trim(line.substr(0, equals)).empty()) {
            return std::unexpected(
                std::format("line {}: expected 'name = value', got '{}'", line_number, line));
        }
        settings.push_back({.name = std::string(trim(line.substr(0, equals))),
                            .value = std::string(trim(line.substr(equals + 1)))});
    }
    return settings;
}

std::expected<std::vector<OptionSetting>, std::string> read_options_file(const std::string& path) {
    std::ifstream file(path);
    if (!file) {
        return std::unexpected(std::format("cannot open options file '{}'", path));
    }
    std::ostringstream text;
    text << file.rdbuf();
    auto settings = parse_options(text.str());
    if (!settings) {
        return std::unexpected(std::format("options file '{}', {}", path, settings.error()));
    }
    return settings;
}

}  // namespace mip_concurrent
