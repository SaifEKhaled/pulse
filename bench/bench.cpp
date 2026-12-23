// bench/bench.cpp
//
// Ingest throughput, on-disk size and read latency of DiskEngine, on a
// synthetic cluster or on a line-format file (tools/pm100_to_lines.py).
//
//   pulse_bench [--dir D] [--nodes 64] [--hours 6] [--file points.txt]

#include "line_format.h"
#include "storage/disk_engine.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <random>
#include <string>
#include <unordered_map>
#include <vector>

using namespace pulse::storage;
namespace fs = std::filesystem;
using clk = std::chrono::steady_clock;

namespace {

struct Workload {
    std::vector<Point> series;  // metric/job/tags of each series; ts and value unused
    struct Sample {
        uint32_t series;
        int64_t ts;
        double value;
    };
    std::vector<Sample> samples;  // in arrival order
    uint64_t text_bytes = 0;
};

// 1 Hz samples with up to 2 ms of jitter, the way a node agent reports them.
Workload synthetic(int nodes, int hours) {
    Workload w;
    std::mt19937_64 rng(1);
    const std::vector<std::string> metrics{"node_power", "cpu_power", "mem_power",
                                           "cpu_util", "gpu0_temp", "gpu1_temp"};
    const int64_t t0 = 1'600'000'000'000'000'000;
    const int seconds = hours * 3600;
    int next_job = 1000;
    struct NodeState {
        std::string job;
        int job_left = 0;
        std::vector<double> level;
        std::vector<uint32_t> ids;
    };
    std::vector<NodeState> state(nodes);
    for (int n = 0; n < nodes; ++n) state[n].level = {600, 200, 40, 50, 45, 45};

    std::unordered_map<std::string, uint32_t> ids;
    auto series_id = [&](int n, int m, const std::string& job) {
        char node[16], rack[16];
        std::snprintf(node, sizeof node, "n%03d", n);
        std::snprintf(rack, sizeof rack, "r%02d", n / 16);
        const std::string key = metrics[m] + "|" + job + "|" + node;
        auto [it, fresh] = ids.try_emplace(key, static_cast<uint32_t>(w.series.size()));
        if (fresh) w.series.push_back(Point{metrics[m], job, {{"node", node}, {"rack", rack}}, 0, 0});
        return it->second;
    };

    std::normal_distribution<double> step(0, 1);
    std::uniform_int_distribution<int64_t> jitter(0, 2'000'000);
    for (int s = 0; s < seconds; ++s) {
        for (int n = 0; n < nodes; ++n) {
            NodeState& st = state[n];
            if (st.job_left-- <= 0) {
                st.job = "job-" + std::to_string(next_job++);
                st.job_left = 300 + static_cast<int>(rng() % 3300);
                st.ids.clear();
                for (int m = 0; m < 6; ++m) st.ids.push_back(series_id(n, m, st.job));
            }
            const int64_t ts = t0 + int64_t(s) * 1'000'000'000 + jitter(rng);
            for (int m = 0; m < 6; ++m) {
                double& v = st.level[m];
                v = std::max(0.0, v + step(rng) * (m < 3 ? 5.0 : 0.3));
                // sensors report integer watts and tenths of a percent or degree
                const double reported = m < 3 ? std::round(v) : std::round(v * 10) / 10;
                w.samples.push_back({st.ids[m], ts, reported});
            }
        }
    }
    return w;
}

Workload from_file(const std::string& path) {
    Workload w;
    std::ifstream in(path);
    if (!in) throw std::runtime_error("cannot open " + path);
    std::unordered_map<std::string, uint32_t> ids;
    std::string line;
    while (std::getline(in, line)) {
        w.text_bytes += line.size() + 1;
        auto p = pulse::parse_line(line);
        if (!p) continue;
        std::string key = p->metric + "|" + p->job_id;
        std::map<std::string, std::string> sorted(p->tags.begin(), p->tags.end());
        for (const auto& [k, v] : sorted) key += "|" + k + "=" + v;
        auto [it, fresh] = ids.try_emplace(key, static_cast<uint32_t>(w.series.size()));
        if (fresh) w.series.push_back(*p);
        w.samples.push_back({it->second, p->timestamp, p->value});
    }
    return w;
}

double ingest(const Workload& w, const fs::path& dir, std::size_t batch, bool sync,
              std::size_t limit) {
    fs::remove_all(dir);
    DiskEngineOptions o;
    o.dir = dir;
    o.sync_wal = sync;
    DiskEngine e(o);
    const std::size_t n = std::min(limit, w.samples.size());
    std::vector<Point> buf;
    const auto t0 = clk::now();
    for (std::size_t i = 0; i < n; i += batch) {
        buf.clear();
        for (std::size_t j = i; j < std::min(n, i + batch); ++j) {
            const auto& s = w.samples[j];
            Point p = w.series[s.series];
            p.timestamp = s.ts;
            p.value = s.value;
            buf.push_back(std::move(p));
        }
        const Result r = batch == 1 ? e.write(buf[0]) : e.write_batch(buf);
        if (!r.ok) throw std::runtime_error(r.error_message);
    }
    e.flush();
    return double(n) / std::chrono::duration<double>(clk::now() - t0).count();
}

template <typename F>
double median_ms(F&& f, int reps = 7) {
    std::vector<double> t;
    for (int i = 0; i < reps; ++i) {
        const auto t0 = clk::now();
        f();
        t.push_back(std::chrono::duration<double, std::milli>(clk::now() - t0).count());
    }
    std::sort(t.begin(), t.end());
    return t[t.size() / 2];
}

}  // namespace

int main(int argc, char** argv) {
    fs::path dir = fs::temp_directory_path() / "pulse-bench";
    int nodes = 64, hours = 6;
    std::string file;
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::string k = argv[i], v = argv[i + 1];
        if (k == "--dir") dir = v;
        else if (k == "--nodes") nodes = std::stoi(v);
        else if (k == "--hours") hours = std::stoi(v);
        else if (k == "--file") file = v;
    }

    const auto t0 = clk::now();
    const Workload w = file.empty() ? synthetic(nodes, hours) : from_file(file);
    std::printf("workload: %zu points, %zu series (%s), prepared in %.1f s\n\n",
                w.samples.size(), w.series.size(), file.empty() ? "synthetic" : file.c_str(),
                std::chrono::duration<double>(clk::now() - t0).count());

    std::printf("| writes | WAL sync | points | points/s |\n|---|---|---|---|\n");
    struct Run {
        std::size_t batch;
        bool sync;
        std::size_t limit;
    };
    const Run runs[] = {{1, true, 20'000}, {1, false, 2'000'000},
                        {1000, true, SIZE_MAX}, {1000, false, SIZE_MAX}};
    for (const Run& r : runs) {
        const double rate = ingest(w, dir, r.batch, r.sync, r.limit);
        std::printf("| %s | %s | %zu | %.0f |\n",
                    r.batch == 1 ? "write()" : "write_batch(1000)", r.sync ? "every write" : "off",
                    std::min(r.limit, w.samples.size()), rate);
    }

    DiskEngineOptions o;
    o.dir = dir;
    DiskEngine e(o);
    const auto before = e.stats();
    e.compact();
    const auto s = e.stats();
    std::printf("\non disk: %llu bytes for %llu points = %.2f bytes/point "
                "(%zu segments before compaction, %zu after; raw ts+value is 16)\n",
                static_cast<unsigned long long>(s.bytes_on_disk),
                static_cast<unsigned long long>(s.points_on_disk),
                double(s.bytes_on_disk) / double(s.points_on_disk), before.segments, s.segments);
    std::printf("  timestamps %.2f bytes/point, values %.2f bytes/point\n",
                double(s.timestamp_bytes) / double(s.points_on_disk),
                double(s.value_bytes) / double(s.points_on_disk));
    if (w.text_bytes)
        std::printf("input text: %.2f bytes/point\n", double(w.text_bytes) / w.samples.size());

    // query targets: the longest job's first series, its node over one hour, a metric-wide window
    const Point& first = w.series[w.samples.front().series];
    const auto range = e.job_time_range(first.job_id);
    const int64_t start = w.samples.front().ts;
    std::size_t n1 = 0, n2 = 0, n3 = 0;
    const double q1 = median_ms([&] {
        n1 = e.read(first.metric, first.job_id, {}, range->first, range->second).size();
    });
    const auto node = first.tags.begin();
    const double q2 = median_ms([&] {
        n2 = e.read(first.metric, std::nullopt, {{node->first, node->second}}, start,
                    start + 3600LL * 1'000'000'000).size();
    });
    const double q3 = median_ms([&] {
        n3 = e.read(first.metric, std::nullopt, {}, start, start + 600LL * 1'000'000'000).size();
    }, 3);
    std::printf("\n| read | points | median ms |\n|---|---|---|\n");
    std::printf("| one job, one metric | %zu | %.2f |\n", n1, q1);
    std::printf("| one tag value (%s=%s), one metric, 1 h | %zu | %.2f |\n", node->first.c_str(),
                node->second.c_str(), n2, q2);
    std::printf("| one metric, all series, 10 min | %zu | %.2f |\n", n3, q3);
    fs::remove_all(dir);
    return 0;
}
