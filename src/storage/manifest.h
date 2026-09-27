// src/storage/manifest.h
//
// The MANIFEST names the live segment files and the last WAL file whose
// points are all in segments. It is replaced atomically (write_file_atomic),
// which makes flush, compaction and retention all-or-nothing: a crash leaves
// either the old file set or the new one. Files not listed are leftovers and
// are deleted on open.

#pragma once

#include "file_util.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace pulse::storage {

struct Manifest {
    uint64_t flushed_wal = 0;  // WAL files <= this are fully in segments
    uint64_t next_file = 1;    // number for the next segment file
    std::vector<std::string> segments;
};

void write_manifest(const fs::path& dir, const Manifest& m);
std::optional<Manifest> read_manifest(const fs::path& dir);  // nullopt: new directory

}  // namespace pulse::storage
