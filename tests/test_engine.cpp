#include "storage/disk_engine.h"
#include "storage/storage_engine_stub.h"
#include "test_util.h"

#include <gtest/gtest.h>

#include <atomic>
#include <fstream>
#include <thread>

using namespace pulse::storage;

namespace {

constexpr int64_t kHour = 3600LL * 1'000'000'000;

DiskEngineOptions opts(const fs::path& dir, std::size_t memtable = 1 << 20) {
    DiskEngineOptions o;
    o.dir = dir;
    o.partition_ns = kHour;
    o.memtable_bytes = memtable;
    o.sync_wal = false;  // tests don't need the fdatasync, only the write ordering
    return o;
}

std::vector<Point> all(StorageEngine& e, const std::string& metric) {
    return e.read(metric, std::nullopt, {}, INT64_MIN, INT64_MAX);
}

}  // namespace

TEST(DiskEngine, ReadBackSortedWithFilters) {
    TempDir d;
    DiskEngine e(opts(d.path));
    ASSERT_TRUE(e.write(point("gpu_temp", "job-1", 30, 68.5, {{"node", "n1"}})).ok);
    ASSERT_TRUE(e.write(point("gpu_temp", "job-1", 10, 67.0, {{"node", "n2"}})).ok);
    ASSERT_TRUE(e.write(point("gpu_temp", "job-2", 20, 70.0, {{"node", "n1"}})).ok);
    ASSERT_TRUE(e.write(point("cpu_util", "job-1", 15, 0.9)).ok);

    auto r = e.read("gpu_temp", std::nullopt, {}, 0, 100);
    ASSERT_EQ(r.size(), 3u);
    EXPECT_EQ(r[0].timestamp, 10);
    EXPECT_EQ(r[1].timestamp, 20);
    EXPECT_EQ(r[2].timestamp, 30);
    EXPECT_EQ(e.read("gpu_temp", "job-1", {}, 0, 100).size(), 2u);
    EXPECT_EQ(e.read("gpu_temp", "job-1", {{"node", "n1"}}, 0, 100).size(), 1u);
    EXPECT_EQ(e.read("gpu_temp", std::nullopt, {{"node", "n3"}}, 0, 100).size(), 0u);
    EXPECT_EQ(e.read("gpu_temp", std::nullopt, {}, 11, 29).size(), 1u);
    EXPECT_EQ(e.read("nope", std::nullopt, {}, 0, 100).size(), 0u);
    EXPECT_FALSE(e.write(point("", "job-1", 0, 0)).ok);
}

TEST(DiskEngine, MatchesStubUnderFlushReopenCompactAndRetention) {
    TempDir d;
    std::mt19937_64 rng(7);
    StorageEngineStub stub;
    auto engine = std::make_unique<DiskEngine>(opts(d.path, 32 << 10));
    const std::vector<std::string> metrics{"gpu_temp", "cpu_util", "node_power"};
    const std::vector<std::string> jobs{"", "job-1", "job-2", "job-3"};
    const std::vector<std::string> nodes{"n1", "n2", "n3"};
    auto pick = [&](const auto& v) { return v[rng() % v.size()]; };

    auto check = [&](int round) {
        for (int q = 0; q < 30; ++q) {
            const std::string m = pick(metrics);
            std::optional<std::string> job;
            if (rng() % 2) job = pick(jobs);
            std::unordered_map<std::string, std::string> tags;
            if (rng() % 3 == 0) tags["node"] = pick(nodes);
            int64_t a = static_cast<int64_t>(rng() % (12 * kHour)) - 2 * kHour;
            int64_t b = a + static_cast<int64_t>(rng() % (4 * kHour));
            auto want = stub.read(m, job, tags, a, b);
            auto got = engine->read(m, job, tags, a, b);
            ASSERT_EQ(canon(got), canon(want)) << "round " << round << " query " << q;
            ASSERT_TRUE(std::is_sorted(got.begin(), got.end(), [](auto& x, auto& y) {
                return x.timestamp < y.timestamp;
            }));
        }
    };

    for (int round = 0; round < 12; ++round) {
        std::vector<Point> batch;
        for (int i = 0; i < 1500; ++i) {
            Point p = point(pick(metrics), pick(jobs),
                            static_cast<int64_t>(rng() % (10 * kHour)) - kHour,
                            std::round(std::normal_distribution<>(500, 80)(rng)),
                            {{"node", pick(nodes)}});
            if (rng() % 10 == 0) p.tags["gpu"] = std::to_string(rng() % 4);
            batch.push_back(p);
            stub.write(p);
        }
        ASSERT_TRUE(engine->write_batch(batch).ok);
        check(round);
        if (round % 3 == 1) {
            engine.reset();
            engine = std::make_unique<DiskEngine>(opts(d.path, 32 << 10));
            check(round);
        }
        if (round % 4 == 2) {
            EXPECT_GT(engine->compact(), 0u);
            check(round);
        }
    }

    // retention: drop everything before hour 3 in both
    engine->drop_before(3 * kHour);
    StorageEngineStub kept;
    for (const auto& m : metrics)
        for (const auto& p : stub.read(m, std::nullopt, {}, 3 * kHour, INT64_MAX)) kept.write(p);
    stub = std::move(kept);
    check(100);
    engine.reset();
    engine = std::make_unique<DiskEngine>(opts(d.path, 32 << 10));
    check(101);
}

TEST(DiskEngine, RecoversUnflushedWritesFromTheWal) {
    TempDir d;
    {
        DiskEngine e(opts(d.path));
        for (int i = 0; i < 100; ++i) ASSERT_TRUE(e.write(point("m", "j", i, i * 1.5)).ok);
        EXPECT_EQ(e.stats().points_in_memtable, 100u);
    }  // no flush: only the WAL has them
    DiskEngine e(opts(d.path));
    const auto r = all(e, "m");
    ASSERT_EQ(r.size(), 100u);
    EXPECT_EQ(r[99].value, 99 * 1.5);
    EXPECT_EQ(e.stats().points_on_disk, 100u);  // recovery flushes
}

TEST(DiskEngine, TornBatchIsAllOrNothing) {
    TempDir d;
    {
        DiskEngine e(opts(d.path));
        ASSERT_TRUE(e.write(point("m", "j", 1, 1)).ok);
        std::vector<Point> batch;
        for (int i = 0; i < 50; ++i) batch.push_back(point("m", "j", 100 + i, i));
        ASSERT_TRUE(e.write_batch(batch).ok);
    }
    // simulate a crash in the middle of writing the batch record
    for (const auto& f : fs::directory_iterator(d.path))
        if (f.path().extension() == ".log" && fs::file_size(f.path()) > 0)
            fs::resize_file(f.path(), fs::file_size(f.path()) - 7);
    DiskEngine e(opts(d.path));
    const auto r = all(e, "m");
    ASSERT_EQ(r.size(), 1u);
    EXPECT_EQ(r[0].timestamp, 1);
}

TEST(DiskEngine, LeftoversOfAnInterruptedFlushAreIgnored) {
    TempDir d;
    {
        DiskEngine e(opts(d.path));
        ASSERT_TRUE(e.write(point("m", "j", 1, 1)).ok);
        e.flush();
    }
    // a crash after writing a segment but before the manifest named it
    fs::copy_file(d.path / "seg-00000001.pulse", d.path / "seg-00000099.pulse");
    std::ofstream(d.path / "MANIFEST.tmp") << "half written";
    DiskEngine e(opts(d.path));
    EXPECT_EQ(all(e, "m").size(), 1u);
    EXPECT_FALSE(fs::exists(d.path / "seg-00000099.pulse"));
    EXPECT_FALSE(fs::exists(d.path / "MANIFEST.tmp"));
}

TEST(DiskEngine, FlushSplitsByPartitionAndCompactionMerges) {
    TempDir d;
    DiskEngine e(opts(d.path));
    for (int round = 0; round < 3; ++round) {
        for (int h = 0; h < 4; ++h) ASSERT_TRUE(e.write(point("m", "j", h * kHour + round, h)).ok);
        e.flush();
    }
    auto s = e.stats();
    EXPECT_EQ(s.partitions, 4u);
    EXPECT_EQ(s.segments, 12u);
    EXPECT_EQ(e.compact(), 4u);
    s = e.stats();
    EXPECT_EQ(s.segments, 4u);
    EXPECT_EQ(s.points_on_disk, 12u);
    EXPECT_EQ(all(e, "m").size(), 12u);
    std::size_t files = 0;
    for (const auto& f : fs::directory_iterator(d.path)) files += f.path().extension() == ".pulse";
    EXPECT_EQ(files, 4u);
}

TEST(DiskEngine, JobTimeRangeSurvivesReopen) {
    TempDir d;
    {
        DiskEngine e(opts(d.path));
        ASSERT_TRUE(e.write(point("m", "job-7", 500, 1)).ok);
        ASSERT_TRUE(e.write(point("m", "job-7", 200, 1)).ok);
        ASSERT_TRUE(e.write(point("x", "job-7", 900, 1)).ok);
        ASSERT_TRUE(e.write(point("m", "", 5, 1)).ok);
        EXPECT_EQ(e.job_time_range("job-7"), std::make_pair(int64_t{200}, int64_t{900}));
        e.flush();
    }
    DiskEngine e(opts(d.path));
    EXPECT_EQ(e.job_time_range("job-7"), std::make_pair(int64_t{200}, int64_t{900}));
    EXPECT_FALSE(e.job_time_range("job-8").has_value());
    EXPECT_EQ(e.stats().jobs, 1u);
    EXPECT_EQ(e.read("m", std::string(""), {}, 0, 1000).size(), 1u);  // points without a job
}

TEST(DiskEngine, ConcurrentWritersReadersAndCompaction) {
    TempDir d;
    DiskEngine e(opts(d.path, 64 << 10));
    constexpr int kWriters = 3, kPerWriter = 4000;
    std::atomic<bool> done{false};
    std::atomic<int> failures{0};

    std::vector<std::thread> threads;
    for (int w = 0; w < kWriters; ++w)
        threads.emplace_back([&, w] {
            for (int i = 0; i < kPerWriter; ++i) {
                const int64_t ts = static_cast<int64_t>(i) * (kHour / 1000);
                if (!e.write(point("m", "job-" + std::to_string(w), ts, i)).ok) ++failures;
            }
        });
    std::thread reader([&] {
        while (!done) {
            const auto r = e.read("m", "job-0", {}, INT64_MIN, INT64_MAX);
            // each writer writes in time order, so any prefix seen must be sorted and gap-free
            for (std::size_t i = 0; i < r.size(); ++i)
                if (r[i].value != static_cast<double>(i)) {
                    ++failures;
                    break;
                }
        }
    });
    std::thread compactor([&] {
        while (!done) e.compact();
    });
    for (auto& t : threads) t.join();
    done = true;
    reader.join();
    compactor.join();

    EXPECT_EQ(failures.load(), 0);
    for (int w = 0; w < kWriters; ++w)
        EXPECT_EQ(e.read("m", "job-" + std::to_string(w), {}, INT64_MIN, INT64_MAX).size(),
                  static_cast<std::size_t>(kPerWriter));
}
