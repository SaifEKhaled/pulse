// src/storage/series_key.h
//
// A series is one (metric, job_id, tags) combination. Its key is a canonical
// byte string (tags sorted by name), so equal series always get equal keys.

#pragma once

#include "encoding.h"
#include "point.h"

#include <string>
#include <utility>
#include <vector>

namespace pulse::storage {

struct SeriesKey {
    std::string metric;
    std::string job_id;
    std::vector<std::pair<std::string, std::string>> tags;  // sorted by name
};

std::string encode_series_key(const Point& p);
SeriesKey decode_series_key(std::string_view key);

}  // namespace pulse::storage
