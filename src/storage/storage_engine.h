// src/storage/storage_engine.h
//


#pragma once

#include "point.h"

#include <string>
#include <vector>
#include <optional>
#include <unordered_map>
#include <cstdint>
#include <utility>

namespace pulse::storage {

struct Result {
    bool ok;
    std::string error_message;

    static Result success() {
        return Result{true, ""};
    }
    static Result failure(std::string message) {
        return Result{false, std::move(message)};
    }
};

class StorageEngine {
public:
    virtual ~StorageEngine() = default;

    virtual Result write(const Point& point) = 0;

    // RFC-001 3.2: batching as a pure performance overload. The default just
    // loops; engines that can do better (one WAL record, all-or-nothing) override it.
    virtual Result write_batch(const std::vector<Point>& points) {
        for (const auto& p : points) {
            Result r = write(p);
            if (!r.ok) return r;
        }
        return Result::success();
    }

    virtual std::vector<Point> read(
        const std::string& metric,
        const std::optional<std::string>& job_id,
        const std::unordered_map<std::string, std::string>& tags_filter,
        int64_t start_ts,
        int64_t end_ts
    ) = 0;
};

}  // namespace pulse::storage