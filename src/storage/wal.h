// src/storage/wal.h
//
// Write-ahead log. One record per write() or write_batch() call:
//
//   [u32 payload length][u32 CRC-32 of payload][payload]
//
// A batch is one record, so after a crash it is either fully there or not at
// all. Replay stops at the first record that is cut short or fails its CRC
// (a torn write from the crash) and ignores everything after it.

#pragma once

#include "file_util.h"

#include <cstdint>
#include <functional>
#include <string_view>

namespace pulse::storage {

class WalWriter {
public:
    WalWriter(fs::path path, bool sync);
    ~WalWriter();
    WalWriter(const WalWriter&) = delete;
    WalWriter& operator=(const WalWriter&) = delete;

    // Returns once the record is written (and fdatasync'ed if sync is on).
    void append(std::string_view payload);
    void close();

private:
    fs::path path_;
    int fd_ = -1;
    bool sync_;
};

struct WalReplay {
    std::size_t records = 0;
    bool torn_tail = false;
};

WalReplay replay_wal(const fs::path& path, const std::function<void(std::string_view)>& apply);

}  // namespace pulse::storage
