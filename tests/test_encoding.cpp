#include "storage/crc32.h"
#include "storage/encoding.h"

#include <gtest/gtest.h>

#include <cmath>
#include <cstring>
#include <limits>
#include <random>

using namespace pulse::storage;

TEST(Crc32, KnownValue) {
    EXPECT_EQ(crc32("123456789"), 0xCBF43926u);
    EXPECT_EQ(crc32(""), 0u);
}

TEST(Varint, RoundTripAndTruncation) {
    std::string s;
    const uint64_t vals[] = {0, 1, 127, 128, 300, 1ull << 35, ~0ull};
    for (auto v : vals) enc::put_varint(s, v);
    enc::put_svarint(s, -5);
    enc::put_bytes(s, "abc");
    enc::Reader r(s);
    for (auto v : vals) EXPECT_EQ(r.varint(), v);
    EXPECT_EQ(r.svarint(), -5);
    EXPECT_EQ(r.bytes(), "abc");
    EXPECT_TRUE(r.done());
    enc::Reader cut(std::string_view(s).substr(0, 9));
    cut.varint(); cut.varint(); cut.varint(); cut.varint(); cut.varint();
    EXPECT_THROW(cut.varint(), enc::DecodeError);
}

namespace {

void expect_same_bits(const std::vector<double>& a, const std::vector<double>& b) {
    ASSERT_EQ(a.size(), b.size());
    for (std::size_t i = 0; i < a.size(); ++i)
        EXPECT_EQ(std::memcmp(&a[i], &b[i], sizeof(double)), 0) << "at " << i;
}

}  // namespace

TEST(Timestamps, RegularSamplingIsOneBitPerPoint) {
    std::vector<int64_t> ts;
    for (int i = 0; i < 8000; ++i) ts.push_back(1'755'280'000'000'000'000 + i * 1'000'000'000LL);
    const auto e = enc::encode_timestamps(ts);
    EXPECT_LE(e.size(), 8 + 5 + 8000 / 8 + 1);  // first delta takes 37 bits
    EXPECT_EQ(enc::decode_timestamps(e, ts.size()), ts);
}

TEST(Timestamps, JitterExtremesAndUnsorted) {
    std::mt19937_64 rng(1);
    std::vector<int64_t> ts{0};
    for (int i = 0; i < 5000; ++i) {
        const int64_t jitter = static_cast<int64_t>(rng() % 2'000'000'000) - 1'000'000'000;
        ts.push_back(ts.back() + 1'000'000'000 + jitter);
    }
    ts.push_back(std::numeric_limits<int64_t>::max());
    ts.push_back(std::numeric_limits<int64_t>::min());
    ts.push_back(-42);
    EXPECT_EQ(enc::decode_timestamps(enc::encode_timestamps(ts), ts.size()), ts);
}

TEST(Values, RoundTripIsBitExact) {
    std::mt19937_64 rng(2);
    std::vector<double> v{68.2, 68.2, 68.3, 0.0, -0.0, 1e300, -1e-300,
                          std::numeric_limits<double>::infinity(), std::nan(""), 5.0};
    std::normal_distribution<double> d(500, 50);
    for (int i = 0; i < 5000; ++i) v.push_back(std::round(d(rng)));
    for (int i = 0; i < 5000; ++i) v.push_back(d(rng));
    expect_same_bits(enc::decode_values(enc::encode_values(v), v.size()), v);
}

TEST(Values, ConstantSeriesIsOneBitPerPoint) {
    std::vector<double> v(8000, 42.5);
    EXPECT_LE(enc::encode_values(v).size(), 8 + 8000 / 8 + 1);
}

TEST(Values, TruncatedInputThrows) {
    std::vector<double> v{1.0, 2.0, 3.5, 7.25};
    auto e = enc::encode_values(v);
    e.resize(e.size() - 2);
    EXPECT_THROW(enc::decode_values(e, v.size()), enc::DecodeError);
}
