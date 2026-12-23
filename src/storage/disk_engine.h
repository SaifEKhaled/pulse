// src/storage/disk_engine.h
//
// Durable StorageEngine (Track A in RFC-001). Write path: WAL record ->
// in-memory memtable -> when the memtable is full, one immutable segment per
// time partition touched. See docs/storage.md for the full design.

#pragma once

#include "storage_engine.h"

#include <filesystem>
#include <memory>
#include <utility>

namespace pulse::storage {

struct DiskEngineOptions {
    std::filesystem::path dir;
    int64_t partition_ns = 2LL * 3600 * 1'000'000'000;  // segments cover 2 h windows
    std::size_t memtable_bytes = 64u << 20;             // flush threshold
    bool sync_wal = true;                               // fdatasync every WAL record
};

struct DiskEngineStats {
    std::size_t series = 0, jobs = 0, partitions = 0, segments = 0;
    uint64_t points_on_disk = 0, points_in_memtable = 0, bytes_on_disk = 0;
    uint64_t timestamp_bytes = 0, value_bytes = 0;  // compressed column sizes
};

class DiskEngine final : public StorageEngine {
public:
    // Opens or creates `options.dir`, replaying any WAL left by a crash.
    explicit DiskEngine(DiskEngineOptions options);
    ~DiskEngine() override;

    Result write(const Point& point) override;
    // One WAL record: after a crash the whole batch is there or none of it is.
    Result write_batch(const std::vector<Point>& points) override;

    // Sorted by timestamp. Throws if a segment turns out to be corrupt.
    std::vector<Point> read(
        const std::string& metric,
        const std::optional<std::string>& job_id,
        const std::unordered_map<std::string, std::string>& tags_filter,
        int64_t start_ts,
        int64_t end_ts
    ) override;

    void flush();
    // Merges each partition's segments into one; returns partitions compacted.
    std::size_t compact();
    // Drops whole partitions that end at or before ts; returns partitions dropped.
    std::size_t drop_before(int64_t ts);

    // First and last timestamp written for a job: the start of job-relative queries.
    std::optional<std::pair<int64_t, int64_t>> job_time_range(const std::string& job_id) const;
    DiskEngineStats stats() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace pulse::storage
