// src/line_format.h
//
// Text format for getting points in and out of the CLI and the benchmark:
//
//   metric job_id timestamp_ns value [tag=value ...]
//
// One point per line, whitespace separated, "-" for no job, "#" starts a comment.

#pragma once

#include "storage/point.h"

#include <optional>
#include <string>
#include <string_view>

namespace pulse {

// nullopt for blank and comment lines; throws std::invalid_argument on bad input.
std::optional<storage::Point> parse_line(std::string_view line);
std::string format_line(const storage::Point& p);

}  // namespace pulse
