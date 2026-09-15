// src/storage/crc32.h

#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace pulse::storage {

// CRC-32 (IEEE, as in zlib). Pass the previous result as `crc` to continue.
uint32_t crc32(const void* data, std::size_t n, uint32_t crc = 0);

inline uint32_t crc32(std::string_view s) { return crc32(s.data(), s.size()); }

}  // namespace pulse::storage
