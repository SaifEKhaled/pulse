// src/storage/encoding.cpp

#include "encoding.h"

#include <algorithm>
#include <bit>

namespace pulse::storage::enc {

void put_varint(std::string& out, uint64_t v) {
    while (v >= 0x80) {
        out.push_back(static_cast<char>((v & 0x7f) | 0x80));
        v >>= 7;
    }
    out.push_back(static_cast<char>(v));
}

void put_u32(std::string& out, uint32_t v) {
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<char>(v >> (8 * i)));
}

void put_u64(std::string& out, uint64_t v) {
    for (int i = 0; i < 8; ++i) out.push_back(static_cast<char>(v >> (8 * i)));
}

void put_bytes(std::string& out, std::string_view s) {
    put_varint(out, s.size());
    out.append(s);
}

uint32_t load_u32(const char* p) {
    uint32_t v = 0;
    for (int i = 0; i < 4; ++i) v |= uint32_t(static_cast<uint8_t>(p[i])) << (8 * i);
    return v;
}

uint64_t Reader::varint() {
    uint64_t v = 0;
    for (int shift = 0; shift < 64; shift += 7) {
        if (pos_ >= s_.size()) throw DecodeError("truncated varint");
        const auto b = static_cast<uint8_t>(s_[pos_++]);
        v |= uint64_t(b & 0x7f) << shift;
        if (!(b & 0x80)) return v;
    }
    throw DecodeError("varint too long");
}

uint32_t Reader::u32() { return load_u32(raw(4).data()); }

uint64_t Reader::u64() {
    const auto r = raw(8);
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v |= uint64_t(static_cast<uint8_t>(r[i])) << (8 * i);
    return v;
}

std::string_view Reader::bytes() { return raw(varint()); }

std::string_view Reader::raw(std::size_t n) {
    if (n > s_.size() - pos_) throw DecodeError("truncated field");
    const auto r = s_.substr(pos_, n);
    pos_ += n;
    return r;
}

namespace {

class BitWriter {
public:
    // Appends the low n bits of `bits` (1 <= n <= 64), most significant first.
    void write(uint64_t bits, int n) {
        while (n > 0) {
            if (used_ == 0) buf_.push_back(0);
            const int room = 8 - used_;
            const int take = std::min(room, n);
            const auto chunk = static_cast<uint8_t>((bits >> (n - take)) & ((1u << take) - 1));
            buf_.back() = static_cast<char>(static_cast<uint8_t>(buf_.back()) |
                                            static_cast<uint8_t>(chunk << (room - take)));
            used_ = (used_ + take) % 8;
            n -= take;
        }
    }
    std::string finish() { return std::move(buf_); }

private:
    std::string buf_;
    int used_ = 0;  // bits used in the last byte
};

class BitReader {
public:
    explicit BitReader(std::string_view s) : s_(s) {}

    uint64_t read(int n) {
        uint64_t v = 0;
        while (n > 0) {
            if (byte_ >= s_.size()) throw DecodeError("truncated bit stream");
            const int room = 8 - bit_;
            const int take = std::min(room, n);
            const auto b = static_cast<uint8_t>(s_[byte_]);
            v = (v << take) | ((b >> (room - take)) & ((1u << take) - 1));
            bit_ += take;
            if (bit_ == 8) {
                bit_ = 0;
                ++byte_;
            }
            n -= take;
        }
        return v;
    }

private:
    std::string_view s_;
    std::size_t byte_ = 0;
    int bit_ = 0;
};

}  // namespace

// Delta-of-delta, zigzagged, in buckets: regular sampling costs 1 bit per point,
// and nanosecond jitter of up to ~2 s still fits in 37 bits.
std::string encode_timestamps(const std::vector<int64_t>& ts) {
    BitWriter w;
    uint64_t prev = 0, prev_delta = 0;
    for (std::size_t i = 0; i < ts.size(); ++i) {
        const auto t = static_cast<uint64_t>(ts[i]);
        if (i == 0) {
            w.write(t, 64);
        } else {
            // unsigned arithmetic wraps instead of overflowing
            const uint64_t delta = t - prev;
            const uint64_t z = zigzag(static_cast<int64_t>(delta - prev_delta));
            if (z == 0) w.write(0b0, 1);
            else if (z < (1u << 7)) { w.write(0b10, 2); w.write(z, 7); }
            else if (z < (1u << 12)) { w.write(0b110, 3); w.write(z, 12); }
            else if (z < (1ull << 20)) { w.write(0b1110, 4); w.write(z, 20); }
            else if (z < (1ull << 32)) { w.write(0b11110, 5); w.write(z, 32); }
            else { w.write(0b11111, 5); w.write(z, 64); }
            prev_delta = delta;
        }
        prev = t;
    }
    return w.finish();
}

std::vector<int64_t> decode_timestamps(std::string_view data, std::size_t n) {
    BitReader r(data);
    std::vector<int64_t> ts;
    ts.reserve(n);
    uint64_t prev = 0, prev_delta = 0;
    for (std::size_t i = 0; i < n; ++i) {
        if (i == 0) {
            prev = r.read(64);
        } else {
            int width = 64;
            if (r.read(1) == 0) width = 0;
            else if (r.read(1) == 0) width = 7;
            else if (r.read(1) == 0) width = 12;
            else if (r.read(1) == 0) width = 20;
            else if (r.read(1) == 0) width = 32;
            const uint64_t z = width ? r.read(width) : 0;
            prev_delta += static_cast<uint64_t>(unzigzag(z));
            prev += prev_delta;
        }
        ts.push_back(static_cast<int64_t>(prev));
    }
    return ts;
}

std::string encode_values(const std::vector<double>& values) {
    BitWriter w;
    uint64_t prev = 0;
    int prev_lz = -1, prev_tz = 0;
    for (std::size_t i = 0; i < values.size(); ++i) {
        const auto bits = std::bit_cast<uint64_t>(values[i]);
        if (i == 0) {
            w.write(bits, 64);
            prev = bits;
            continue;
        }
        const uint64_t x = bits ^ prev;
        prev = bits;
        if (x == 0) {
            w.write(0b0, 1);
            continue;
        }
        const int lz = std::min(std::countl_zero(x), 31);  // stored in 5 bits
        const int tz = std::countr_zero(x);
        if (prev_lz >= 0 && lz >= prev_lz && tz >= prev_tz) {
            // fits in the previous window
            w.write(0b10, 2);
            w.write(x >> prev_tz, 64 - prev_lz - prev_tz);
        } else {
            const int sig = 64 - lz - tz;
            w.write(0b11, 2);
            w.write(static_cast<uint64_t>(lz), 5);
            w.write(static_cast<uint64_t>(sig & 63), 6);  // 64 is stored as 0
            w.write(x >> tz, sig);
            prev_lz = lz;
            prev_tz = tz;
        }
    }
    return w.finish();
}

std::vector<double> decode_values(std::string_view data, std::size_t n) {
    BitReader r(data);
    std::vector<double> out;
    out.reserve(n);
    uint64_t prev = 0;
    int lz = -1, tz = 0;
    for (std::size_t i = 0; i < n; ++i) {
        if (i == 0) {
            prev = r.read(64);
        } else if (r.read(1) == 1) {
            if (r.read(1) == 0) {
                if (lz < 0) throw DecodeError("value window used before it was set");
            } else {
                lz = static_cast<int>(r.read(5));
                int sig = static_cast<int>(r.read(6));
                if (sig == 0) sig = 64;
                tz = 64 - lz - sig;
                if (tz < 0) throw DecodeError("bad value window");
            }
            prev ^= r.read(64 - lz - tz) << tz;
        }
        out.push_back(std::bit_cast<double>(prev));
    }
    return out;
}

}  // namespace pulse::storage::enc
