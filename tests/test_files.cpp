#include "storage/manifest.h"
#include "storage/segment.h"
#include "storage/series_key.h"
#include "storage/wal.h"
#include "test_util.h"

#include <gtest/gtest.h>

#include <fstream>

using namespace pulse::storage;

TEST(SeriesKey, TagOrderDoesNotMatter) {
    auto a = point("cpu", "j1", 0, 0, {{"node", "n1"}, {"rack", "r2"}, {"gpu", "0"}});
    auto b = point("cpu", "j1", 0, 0, {{"gpu", "0"}, {"rack", "r2"}, {"node", "n1"}});
    EXPECT_EQ(encode_series_key(a), encode_series_key(b));
    const SeriesKey k = decode_series_key(encode_series_key(a));
    EXPECT_EQ(k.metric, "cpu");
    EXPECT_EQ(k.job_id, "j1");
    ASSERT_EQ(k.tags.size(), 3u);
    EXPECT_EQ(k.tags[0].first, "gpu");
}

TEST(Wal, ReplayStopsAtTornTail) {
    TempDir d;
    const auto path = d.path / "wal.log";
    {
        WalWriter w(path, true);
        w.append("first");
        w.append("second");
        w.append("third");
    }
    fs::resize_file(path, fs::file_size(path) - 2);
    std::vector<std::string> seen;
    const auto r = replay_wal(path, [&](std::string_view s) { seen.emplace_back(s); });
    EXPECT_EQ(seen, (std::vector<std::string>{"first", "second"}));
    EXPECT_TRUE(r.torn_tail);
}

TEST(Wal, ReplayStopsAtBadChecksum) {
    TempDir d;
    const auto path = d.path / "wal.log";
    {
        WalWriter w(path, false);
        w.append("aaaa");
        w.append("bbbb");
    }
    {
        std::fstream f(path, std::ios::in | std::ios::out | std::ios::binary);
        f.seekp(8 + 4 + 8 + 1);  // inside the second payload
        f.put('X');
    }
    std::size_t n = 0;
    EXPECT_TRUE(replay_wal(path, [&](std::string_view) { ++n; }).torn_tail);
    EXPECT_EQ(n, 1u);
}

TEST(Segment, RoundTrip) {
    TempDir d;
    std::vector<SeriesData> s(2);
    s[0].key = encode_series_key(point("a", "j", 0, 0));
    s[1].key = encode_series_key(point("b", "", 0, 0, {{"node", "n1"}}));
    for (int i = 0; i < 1000; ++i) {
        s[0].ts.push_back(i * 1000);
        s[0].values.push_back(i * 0.5);
    }
    s[1].ts = {-5, 7};
    s[1].values = {1.0, 2.0};
    write_segment(d.path / "seg", 42, s);
    const auto seg = Segment::open(d.path / "seg");
    EXPECT_EQ(seg->partition(), 42);
    ASSERT_EQ(seg->series().size(), 2u);
    EXPECT_EQ(seg->series()[0].min_ts, 0);
    EXPECT_EQ(seg->series()[0].max_ts, 999000);
    std::vector<int64_t> ts;
    std::vector<double> v;
    seg->read(0, ts, v);
    EXPECT_EQ(ts, s[0].ts);
    EXPECT_EQ(v, s[0].values);
    seg->read(1, ts, v);
    EXPECT_EQ(ts, s[1].ts);
}

TEST(Segment, CorruptionIsDetected) {
    TempDir d;
    std::vector<SeriesData> s(1);
    s[0].key = encode_series_key(point("a", "j", 0, 0));
    s[0].ts = {1, 2, 3};
    s[0].values = {1, 2, 3};
    write_segment(d.path / "seg", 0, s);
    {
        std::fstream f(d.path / "seg", std::ios::in | std::ios::out | std::ios::binary);
        f.seekp(9);  // first data block
        f.put('\xff');
    }
    const auto seg = Segment::open(d.path / "seg");
    std::vector<int64_t> ts;
    std::vector<double> v;
    EXPECT_THROW(seg->read(0, ts, v), std::runtime_error);

    fs::resize_file(d.path / "seg", fs::file_size(d.path / "seg") - 1);
    EXPECT_THROW(Segment::open(d.path / "seg"), std::runtime_error);
}

TEST(Manifest, RoundTripAndCorruption) {
    TempDir d;
    EXPECT_FALSE(read_manifest(d.path).has_value());
    write_manifest(d.path, {7, 12, {"seg-1", "seg-2"}});
    const auto m = read_manifest(d.path);
    ASSERT_TRUE(m.has_value());
    EXPECT_EQ(m->flushed_wal, 7u);
    EXPECT_EQ(m->next_file, 12u);
    EXPECT_EQ(m->segments, (std::vector<std::string>{"seg-1", "seg-2"}));
    {
        std::fstream f(d.path / "MANIFEST", std::ios::in | std::ios::out | std::ios::binary);
        f.seekp(9);
        f.put('\x55');
    }
    EXPECT_THROW(read_manifest(d.path), std::runtime_error);
}
