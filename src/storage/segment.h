// src/storage/segment.h
//
// Immutable on-disk file holding the points of one time partition, stored
// column-wise per series:
//
//   "PSEG0001"
//   per series: [timestamps block][values block]          (see encoding.h)
//   footer:     series directory (key, count, min/max ts, offset, sizes, CRC),
//               partition index
//   trailer:    [u32 footer length][u32 footer CRC]["PSEGEND1"]
//
// A reader loads only the footer; blocks are read with pread() on demand, so
// many threads can read one segment at once.

#pragma once

#include "file_util.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace pulse::storage {

struct SeriesData {
    std::string key;              // encoded SeriesKey
    std::vector<int64_t> ts;      // sorted
    std::vector<double> values;
};

struct SeriesEntry {
    std::string key;
    uint64_t count = 0;
    int64_t min_ts = 0, max_ts = 0;
    uint64_t offset = 0;
    uint64_t ts_len = 0, val_len = 0;
    uint32_t crc = 0;
};

void write_segment(const fs::path& path, int64_t partition, const std::vector<SeriesData>& series);

class Segment {
public:
    // Throws if the file is truncated or its footer fails the CRC.
    static std::shared_ptr<const Segment> open(const fs::path& path);
    ~Segment();
    Segment(const Segment&) = delete;
    Segment& operator=(const Segment&) = delete;

    const std::vector<SeriesEntry>& series() const { return entries_; }
    int64_t partition() const { return partition_; }
    uint64_t file_size() const { return size_; }
    const fs::path& path() const { return path_; }

    // Decodes series i, checking its CRC.
    void read(std::size_t i, std::vector<int64_t>& ts, std::vector<double>& values) const;

private:
    Segment() = default;
    fs::path path_;
    int fd_ = -1;
    uint64_t size_ = 0;
    int64_t partition_ = 0;
    std::vector<SeriesEntry> entries_;
};

}  // namespace pulse::storage
