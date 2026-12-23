// src/storage/encoding.h
//
// Byte-level helpers shared by the WAL, segments and manifest, plus the two
// column codecs used in segments (after Facebook's Gorilla, VLDB 2015):
//   timestamps: delta-of-delta, bit-packed into variable-size buckets
//   values:     XOR with the previous value, storing only the meaningful bits

#pragma once

#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace pulse::storage::enc {

class DecodeError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

inline uint64_t zigzag(int64_t v) {
    return (static_cast<uint64_t>(v) << 1) ^ static_cast<uint64_t>(v >> 63);
}
inline int64_t unzigzag(uint64_t v) {
    return static_cast<int64_t>(v >> 1) ^ -static_cast<int64_t>(v & 1);
}

void put_varint(std::string& out, uint64_t v);
inline void put_svarint(std::string& out, int64_t v) { put_varint(out, zigzag(v)); }
void put_u32(std::string& out, uint32_t v);
void put_u64(std::string& out, uint64_t v);
void put_bytes(std::string& out, std::string_view s);  // varint length + bytes

uint32_t load_u32(const char* p);

// Sequential reader over a byte range; throws DecodeError instead of reading past the end.
class Reader {
public:
    explicit Reader(std::string_view s) : s_(s) {}

    uint64_t varint();
    int64_t svarint() { return unzigzag(varint()); }
    uint32_t u32();
    uint64_t u64();
    std::string_view bytes();
    std::string_view raw(std::size_t n);

    bool done() const { return pos_ == s_.size(); }

private:
    std::string_view s_;
    std::size_t pos_ = 0;
};

std::string encode_timestamps(const std::vector<int64_t>& ts);
std::vector<int64_t> decode_timestamps(std::string_view data, std::size_t n);

std::string encode_values(const std::vector<double>& values);
std::vector<double> decode_values(std::string_view data, std::size_t n);

}  // namespace pulse::storage::enc
