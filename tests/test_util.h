#pragma once

#include "storage/point.h"

#include <algorithm>
#include <bit>
#include <filesystem>
#include <random>
#include <string>
#include <tuple>
#include <vector>

namespace fs = std::filesystem;

// A fresh directory, removed again at the end of the test.
struct TempDir {
    fs::path path;
    TempDir() {
        std::random_device rd;
        path = fs::temp_directory_path() / ("pulse-test-" + std::to_string(rd()) + std::to_string(rd()));
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

// Order-insensitive comparison: ties in timestamp may come back in any series order.
inline std::vector<std::tuple<int64_t, std::string, std::string, uint64_t>> canon(
    const std::vector<pulse::storage::Point>& pts) {
    std::vector<std::tuple<int64_t, std::string, std::string, uint64_t>> out;
    for (const auto& p : pts) {
        std::vector<std::pair<std::string, std::string>> tags(p.tags.begin(), p.tags.end());
        std::sort(tags.begin(), tags.end());
        std::string t;
        for (const auto& [k, v] : tags) t += k + "=" + v + ";";
        out.emplace_back(p.timestamp, p.metric + "|" + p.job_id + "|" + t, "",
                         std::bit_cast<uint64_t>(p.value));
    }
    std::sort(out.begin(), out.end());
    return out;
}

inline pulse::storage::Point point(std::string metric, std::string job, int64_t ts, double v,
                                   std::unordered_map<std::string, std::string> tags = {}) {
    return pulse::storage::Point{std::move(metric), std::move(job), std::move(tags), ts, v};
}
