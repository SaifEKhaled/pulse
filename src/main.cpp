// src/main.cpp
//
// Command-line front end to the storage engine (the query engine will get its
// own entry point once PULSE-QL lands).

#include "line_format.h"
#include "storage/disk_engine.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <limits>
#include <string>
#include <vector>

using namespace pulse;
using namespace pulse::storage;

namespace {

void usage() {
    std::fprintf(stderr,
        "usage: pulse <command> <dir> [options]\n"
        "\n"
        "  ingest <dir> [file]          read points (one per line) from file or stdin\n"
        "      --batch N                points per write_batch call (default 10000)\n"
        "      --no-sync                don't fdatasync the WAL after each batch\n"
        "  read <dir> <metric>          print points sorted by time\n"
        "      --job ID  --tag k=v  --from NS  --to NS\n"
        "      --relative               timestamps relative to the job's first point\n"
        "  stats <dir>\n"
        "  flush <dir>\n"
        "  compact <dir>\n"
        "  drop-before <dir> <ns>       retention: drop partitions ending before this time\n"
        "\n"
        "line format: metric job_id timestamp_ns value [tag=value ...]   (job_id - for none)\n");
}

struct Args {
    std::vector<std::string> pos;
    std::vector<std::pair<std::string, std::string>> opts;
    bool has(const std::string& k) const {
        for (const auto& o : opts) if (o.first == k) return true;
        return false;
    }
    std::string get(const std::string& k, const std::string& def = "") const {
        for (const auto& o : opts) if (o.first == k) return o.second;
        return def;
    }
};

Args parse_args(int argc, char** argv) {
    static const std::vector<std::string> flags{"no-sync", "relative"};
    Args a;
    for (int i = 1; i < argc; ++i) {
        std::string s = argv[i];
        if (s.rfind("--", 0) == 0) {
            s = s.substr(2);
            const bool flag = std::find(flags.begin(), flags.end(), s) != flags.end();
            if (flag) a.opts.emplace_back(s, "");
            else if (i + 1 < argc) a.opts.emplace_back(s, argv[++i]);
            else throw std::invalid_argument("--" + s + " needs a value");
        } else {
            a.pos.push_back(s);
        }
    }
    return a;
}

DiskEngineOptions engine_options(const Args& a) {
    DiskEngineOptions o;
    o.dir = a.pos.at(1);
    o.sync_wal = !a.has("no-sync");
    return o;
}

int cmd_ingest(const Args& a) {
    DiskEngine e(engine_options(a));
    const std::size_t batch_size = std::stoul(a.get("batch", "10000"));
    std::ifstream file;
    if (a.pos.size() > 2 && a.pos[2] != "-") {
        file.open(a.pos[2]);
        if (!file) throw std::runtime_error("cannot open " + a.pos[2]);
    }
    std::istream& in = file.is_open() ? file : std::cin;

    const auto t0 = std::chrono::steady_clock::now();
    std::vector<Point> batch;
    std::size_t total = 0, lineno = 0;
    std::string line;
    auto send = [&] {
        if (batch.empty()) return;
        const Result r = e.write_batch(batch);
        if (!r.ok) throw std::runtime_error(r.error_message);
        total += batch.size();
        batch.clear();
    };
    while (std::getline(in, line)) {
        ++lineno;
        try {
            if (auto p = parse_line(line)) batch.push_back(std::move(*p));
        } catch (const std::invalid_argument& err) {
            throw std::invalid_argument("line " + std::to_string(lineno) + ": " + err.what());
        }
        if (batch.size() >= batch_size) send();
    }
    send();
    e.flush();
    const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    std::printf("%zu points in %.2f s (%.0f points/s)\n", total, s, total / s);
    return 0;
}

int cmd_read(const Args& a) {
    if (a.pos.size() < 3) throw std::invalid_argument("read needs a metric");
    DiskEngine e(engine_options(a));
    std::optional<std::string> job;
    if (a.has("job")) job = a.get("job");
    std::unordered_map<std::string, std::string> tags;
    for (const auto& [k, v] : a.opts) {
        if (k != "tag") continue;
        const auto eq = v.find('=');
        if (eq == std::string::npos) throw std::invalid_argument("--tag needs k=v");
        tags[v.substr(0, eq)] = v.substr(eq + 1);
    }
    const int64_t from = a.has("from") ? std::stoll(a.get("from")) : std::numeric_limits<int64_t>::min();
    const int64_t to = a.has("to") ? std::stoll(a.get("to")) : std::numeric_limits<int64_t>::max();
    int64_t shift = 0;
    if (a.has("relative")) {
        if (!job) throw std::invalid_argument("--relative needs --job");
        const auto range = e.job_time_range(*job);
        if (!range) return 0;
        shift = range->first;
    }
    for (auto p : e.read(a.pos[2], job, tags, from, to)) {
        p.timestamp -= shift;
        std::cout << format_line(p) << '\n';
    }
    return 0;
}

int cmd_stats(const Args& a) {
    DiskEngine e(engine_options(a));
    const auto s = e.stats();
    auto per = [&](uint64_t b) {
        return s.points_on_disk ? double(b) / double(s.points_on_disk) : 0.0;
    };
    std::printf("series      %zu\njobs        %zu\npartitions  %zu\nsegments    %zu\n"
                "points      %llu on disk, %llu in memtable\nbytes       %llu (%.2f per point; "
                "timestamps %.2f, values %.2f)\n",
                s.series, s.jobs, s.partitions, s.segments,
                static_cast<unsigned long long>(s.points_on_disk),
                static_cast<unsigned long long>(s.points_in_memtable),
                static_cast<unsigned long long>(s.bytes_on_disk),
                per(s.bytes_on_disk), per(s.timestamp_bytes), per(s.value_bytes));
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    try {
        const Args a = parse_args(argc, argv);
        if (a.pos.size() < 2) {
            usage();
            return 1;
        }
        const std::string& cmd = a.pos[0];
        if (cmd == "ingest") return cmd_ingest(a);
        if (cmd == "read") return cmd_read(a);
        if (cmd == "stats") return cmd_stats(a);
        if (cmd == "flush") {
            DiskEngine(engine_options(a)).flush();
            return 0;
        }
        if (cmd == "compact") {
            DiskEngine e(engine_options(a));
            std::printf("compacted %zu partitions\n", e.compact());
            return 0;
        }
        if (cmd == "drop-before" && a.pos.size() > 2) {
            DiskEngine e(engine_options(a));
            std::printf("dropped %zu partitions\n", e.drop_before(std::stoll(a.pos[2])));
            return 0;
        }
        usage();
        return 1;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "pulse: %s\n", e.what());
        return 1;
    }
}
