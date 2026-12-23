// src/storage/disk_engine.cpp
//
// Locking:
//   wal_mu  serialises writers and makes WAL order equal memtable order;
//           held across the WAL append (and fdatasync).
//   mu      shared_mutex over the memtable, indexes and segment list. Writers
//           take it exclusively only to apply a batch, so readers are not
//           blocked while a WAL record is synced.
//   maint   one compaction or retention pass at a time. Compaction merges
//           without holding mu and only swaps the result in under it.
// Lock order is maint -> wal_mu -> mu.

#include "disk_engine.h"

#include "manifest.h"
#include "segment.h"
#include "series_key.h"
#include "wal.h"

#include <algorithm>
#include <bit>
#include <cstdio>
#include <map>
#include <mutex>
#include <numeric>
#include <set>
#include <shared_mutex>

namespace pulse::storage {
namespace {

using SeriesId = uint32_t;

int64_t partition_of(int64_t ts, int64_t width) {
    int64_t q = ts / width;
    if (ts % width != 0 && ts < 0) --q;  // floor, not truncation
    return q;
}

std::string numbered(const char* prefix, uint64_t n, const char* suffix) {
    char buf[64];
    std::snprintf(buf, sizeof buf, "%s%08llu%s", prefix, static_cast<unsigned long long>(n),
                  suffix);
    return buf;
}

bool parse_numbered(const std::string& name, std::string_view prefix, std::string_view suffix,
                    uint64_t& n) {
    if (name.size() <= prefix.size() + suffix.size() || !name.starts_with(prefix) ||
        !name.ends_with(suffix))
        return false;
    const auto digits = name.substr(prefix.size(), name.size() - prefix.size() - suffix.size());
    if (!std::all_of(digits.begin(), digits.end(), [](char c) { return c >= '0' && c <= '9'; }))
        return false;
    n = std::stoull(digits);
    return true;
}

std::string wal_name(uint64_t n) { return numbered("wal-", n, ".log"); }
std::string seg_name(uint64_t n) { return numbered("seg-", n, ".pulse"); }

std::string tag_posting(const std::string& k, const std::string& v) {
    std::string s = k;
    s.push_back('\0');
    s += v;
    return s;
}

std::vector<SeriesId> intersect(const std::vector<SeriesId>& a, const std::vector<SeriesId>& b) {
    std::vector<SeriesId> out;
    std::set_intersection(a.begin(), a.end(), b.begin(), b.end(), std::back_inserter(out));
    return out;
}

// Sorts ts (and values alongside) by time; equal timestamps keep write order.
void sort_by_time(std::vector<int64_t>& ts, std::vector<double>& values) {
    if (std::is_sorted(ts.begin(), ts.end())) return;
    std::vector<std::size_t> order(ts.size());
    std::iota(order.begin(), order.end(), 0);
    std::stable_sort(order.begin(), order.end(), [&](auto a, auto b) { return ts[a] < ts[b]; });
    std::vector<int64_t> t2(ts.size());
    std::vector<double> v2(ts.size());
    for (std::size_t i = 0; i < order.size(); ++i) {
        t2[i] = ts[order[i]];
        v2[i] = values[order[i]];
    }
    ts.swap(t2);
    values.swap(v2);
}

struct MemSeries {
    std::vector<int64_t> ts;
    std::vector<double> values;
};

struct SeriesMeta {
    std::string key;
    Point proto;  // metric, job_id and tags of every point in the series
};

struct SegRef {
    std::shared_ptr<const Segment> seg;
    std::string name;
    std::unordered_map<SeriesId, std::size_t> by_id;  // series -> entry index
    uint64_t points = 0;
};

}  // namespace

struct DiskEngine::Impl {
    DiskEngineOptions opt;
    std::mutex maint;
    std::mutex wal_mu;
    mutable std::shared_mutex mu;

    // guarded by mu
    std::vector<SeriesMeta> series;
    std::unordered_map<std::string, SeriesId> by_key;
    std::unordered_map<std::string, std::vector<SeriesId>> by_metric, by_job, by_tag;
    std::unordered_map<std::string, std::pair<int64_t, int64_t>> job_range;
    std::unordered_map<SeriesId, MemSeries> mem;
    std::size_t mem_bytes = 0;
    uint64_t mem_points = 0;
    std::map<int64_t, std::vector<SegRef>> parts;  // partition -> segments, oldest first
    Manifest manifest;

    // guarded by wal_mu
    std::unique_ptr<WalWriter> wal;
    uint64_t wal_seq = 0;
    std::string wal_error;  // set when an append failed: the tail may be torn

    explicit Impl(DiskEngineOptions o) : opt(std::move(o)) {
        if (opt.partition_ns <= 0) throw std::invalid_argument("partition_ns must be > 0");
        fs::create_directories(opt.dir);
        if (auto m = read_manifest(opt.dir)) manifest = std::move(*m);
        else write_manifest(opt.dir, manifest);

        for (const auto& name : manifest.segments) {
            SegRef ref = register_segment(Segment::open(opt.dir / name), name);
            parts[ref.seg->partition()].push_back(std::move(ref));
        }

        // Leftovers of interrupted flushes or compactions, and already flushed WALs.
        const std::set<std::string> live(manifest.segments.begin(), manifest.segments.end());
        std::vector<uint64_t> wals;
        for (const auto& entry : fs::directory_iterator(opt.dir)) {
            const std::string name = entry.path().filename().string();
            uint64_t n = 0;
            if (name.ends_with(".tmp") ||
                (parse_numbered(name, "seg-", ".pulse", n) && !live.contains(name)) ||
                (parse_numbered(name, "wal-", ".log", n) && n <= manifest.flushed_wal))
                fs::remove(entry.path());
            else if (parse_numbered(name, "wal-", ".log", n))
                wals.push_back(n);
        }
        std::sort(wals.begin(), wals.end());
        for (uint64_t n : wals)
            replay_wal(opt.dir / wal_name(n), [&](std::string_view rec) { apply_record(rec); });

        wal_seq = std::max(manifest.flushed_wal, wals.empty() ? 0 : wals.back());
        open_wal(wal_seq + 1);
        // Recovered points go straight to segments, so the old WALs can go.
        flush_locked();
    }

    void open_wal(uint64_t n) {
        wal.reset();
        wal = std::make_unique<WalWriter>(opt.dir / wal_name(n), opt.sync_wal);
        wal_seq = n;
    }

    SeriesId intern(const std::string& key) {
        if (auto it = by_key.find(key); it != by_key.end()) return it->second;
        const SeriesKey k = decode_series_key(key);
        const auto id = static_cast<SeriesId>(series.size());
        Point proto{k.metric, k.job_id, {k.tags.begin(), k.tags.end()}, 0, 0.0};
        series.push_back({key, std::move(proto)});
        by_key.emplace(key, id);
        by_metric[k.metric].push_back(id);
        if (!k.job_id.empty()) by_job[k.job_id].push_back(id);
        for (const auto& [tk, tv] : k.tags) by_tag[tag_posting(tk, tv)].push_back(id);
        return id;
    }

    void note_job(const std::string& job, int64_t lo, int64_t hi) {
        if (job.empty()) return;
        auto [it, fresh] = job_range.try_emplace(job, lo, hi);
        if (!fresh) {
            it->second.first = std::min(it->second.first, lo);
            it->second.second = std::max(it->second.second, hi);
        }
    }

    SegRef register_segment(std::shared_ptr<const Segment> seg, std::string name) {
        SegRef ref{std::move(seg), std::move(name), {}, 0};
        const auto& entries = ref.seg->series();
        for (std::size_t i = 0; i < entries.size(); ++i) {
            const SeriesId id = intern(entries[i].key);
            ref.by_id[id] = i;
            ref.points += entries[i].count;
            note_job(series[id].proto.job_id, entries[i].min_ts, entries[i].max_ts);
        }
        return ref;
    }

    void apply(const std::string& key, int64_t ts, double value) {
        const SeriesId id = intern(key);
        MemSeries& m = mem[id];
        if (m.ts.empty()) mem_bytes += key.size() + 64;
        m.ts.push_back(ts);
        m.values.push_back(value);
        mem_bytes += 16;
        ++mem_points;
        note_job(series[id].proto.job_id, ts, ts);
    }

    void apply_record(std::string_view rec) {
        enc::Reader r(rec);
        const uint64_t n = r.varint();
        for (uint64_t i = 0; i < n; ++i) {
            const std::string key(r.bytes());
            const int64_t ts = r.svarint();
            apply(key, ts, std::bit_cast<double>(r.u64()));
        }
    }

    Result write(const Point* pts, std::size_t n) {
        if (n == 0) return Result::success();
        std::string rec;
        enc::put_varint(rec, n);
        std::vector<std::string> keys;
        keys.reserve(n);
        for (std::size_t i = 0; i < n; ++i) {
            if (pts[i].metric.empty()) return Result::failure("metric must not be empty");
            keys.push_back(encode_series_key(pts[i]));
            enc::put_bytes(rec, keys.back());
            enc::put_svarint(rec, pts[i].timestamp);
            enc::put_u64(rec, std::bit_cast<uint64_t>(pts[i].value));
        }

        std::lock_guard wl(wal_mu);
        if (!wal_error.empty())
            return Result::failure("WAL unusable after an earlier error, reopen: " + wal_error);
        try {
            wal->append(rec);
        } catch (const std::exception& e) {
            wal_error = e.what();
            return Result::failure(std::string("WAL append failed: ") + e.what());
        }
        std::unique_lock lk(mu);
        for (std::size_t i = 0; i < n; ++i) apply(keys[i], pts[i].timestamp, pts[i].value);
        if (mem_bytes >= opt.memtable_bytes) {
            try {
                flush_locked();
            } catch (const std::exception& e) {
                return Result::failure(std::string("in the WAL, but flush failed: ") + e.what());
            }
        }
        return Result::success();
    }

    // Caller holds wal_mu and mu (or is the constructor).
    void flush_locked() {
        if (mem.empty()) return;
        const uint64_t covered = wal_seq;
        open_wal(wal_seq + 1);

        std::vector<SeriesId> ids;
        for (const auto& [id, m] : mem) ids.push_back(id);
        std::sort(ids.begin(), ids.end());
        std::map<int64_t, std::vector<SeriesData>> out;
        for (SeriesId id : ids) {
            MemSeries& m = mem[id];
            sort_by_time(m.ts, m.values);
            SeriesData* sd = nullptr;
            int64_t cur = 0;
            for (std::size_t i = 0; i < m.ts.size(); ++i) {
                const int64_t p = partition_of(m.ts[i], opt.partition_ns);
                if (!sd || p != cur) {
                    sd = &out[p].emplace_back();
                    sd->key = series[id].key;
                    cur = p;
                }
                sd->ts.push_back(m.ts[i]);
                sd->values.push_back(m.values[i]);
            }
        }

        Manifest next = manifest;
        std::vector<SegRef> refs;
        for (const auto& [p, list] : out) {
            const std::string name = seg_name(next.next_file++);
            write_segment(opt.dir / name, p, list);
            refs.push_back(register_segment(Segment::open(opt.dir / name), name));
            next.segments.push_back(name);
        }
        next.flushed_wal = covered;
        write_manifest(opt.dir, next);
        manifest = std::move(next);

        for (auto& ref : refs) parts[ref.seg->partition()].push_back(std::move(ref));
        mem.clear();
        mem_bytes = 0;
        mem_points = 0;
        remove_wals_upto(covered);
    }

    void remove_wals_upto(uint64_t covered) {
        for (const auto& entry : fs::directory_iterator(opt.dir)) {
            uint64_t n = 0;
            if (parse_numbered(entry.path().filename().string(), "wal-", ".log", n) && n <= covered) {
                std::error_code ec;
                fs::remove(entry.path(), ec);  // a leftover is removed on the next open
            }
        }
    }

    std::vector<Point> read(const std::string& metric, const std::optional<std::string>& job_id,
                            const std::unordered_map<std::string, std::string>& tags,
                            int64_t start, int64_t end) const {
        if (start > end) return {};
        std::shared_lock lk(mu);
        const auto m = by_metric.find(metric);
        if (m == by_metric.end()) return {};
        std::vector<SeriesId> cand = m->second;
        if (job_id) {
            if (job_id->empty()) {
                std::erase_if(cand, [&](SeriesId id) { return !series[id].proto.job_id.empty(); });
            } else {
                const auto j = by_job.find(*job_id);
                if (j == by_job.end()) return {};
                cand = intersect(cand, j->second);
            }
        }
        for (const auto& [k, v] : tags) {
            const auto t = by_tag.find(tag_posting(k, v));
            if (t == by_tag.end()) return {};
            cand = intersect(cand, t->second);
        }

        struct Hit {
            int64_t ts;
            double value;
            SeriesId id;
        };
        std::vector<Hit> hits;
        std::vector<int64_t> ts;
        std::vector<double> vals;
        auto take = [&](SeriesId id, const std::vector<int64_t>& t, const std::vector<double>& v,
                        bool sorted) {
            std::size_t i = sorted ? static_cast<std::size_t>(
                                         std::lower_bound(t.begin(), t.end(), start) - t.begin())
                                   : 0;
            for (; i < t.size(); ++i) {
                if (t[i] > end) {
                    if (sorted) break;
                    continue;
                }
                if (t[i] >= start) hits.push_back({t[i], v[i], id});
            }
        };

        const int64_t pa = partition_of(start, opt.partition_ns);
        const int64_t pb = partition_of(end, opt.partition_ns);
        for (auto it = parts.lower_bound(pa); it != parts.end() && it->first <= pb; ++it) {
            for (const SegRef& ref : it->second) {
                for (SeriesId id : cand) {
                    const auto f = ref.by_id.find(id);
                    if (f == ref.by_id.end()) continue;
                    const SeriesEntry& e = ref.seg->series()[f->second];
                    if (e.max_ts < start || e.min_ts > end) continue;
                    ref.seg->read(f->second, ts, vals);
                    take(id, ts, vals, true);
                }
            }
        }
        for (SeriesId id : cand)
            if (const auto f = mem.find(id); f != mem.end())
                take(id, f->second.ts, f->second.values, false);

        // RFC-001 open question 2: storage returns points sorted by time.
        std::stable_sort(hits.begin(), hits.end(),
                         [](const Hit& a, const Hit& b) { return a.ts < b.ts; });
        std::vector<Point> out;
        out.reserve(hits.size());
        for (const Hit& h : hits) {
            Point p = series[h.id].proto;
            p.timestamp = h.ts;
            p.value = h.value;
            out.push_back(std::move(p));
        }
        return out;
    }

    std::size_t compact() {
        std::lock_guard ml(maint);
        std::vector<std::pair<int64_t, std::vector<SegRef>>> todo;
        {
            std::shared_lock lk(mu);
            for (const auto& [p, refs] : parts)
                if (refs.size() >= 2) todo.emplace_back(p, refs);
        }
        for (const auto& [p, inputs] : todo) {
            // Segments are immutable, so the merge needs no lock. Inputs are
            // concatenated oldest first and stable-sorted, which keeps the
            // write order of points with equal timestamps.
            std::map<std::string, SeriesData> merged;
            std::vector<int64_t> ts;
            std::vector<double> vals;
            for (const SegRef& ref : inputs) {
                const auto& entries = ref.seg->series();
                for (std::size_t i = 0; i < entries.size(); ++i) {
                    ref.seg->read(i, ts, vals);
                    SeriesData& sd = merged[entries[i].key];
                    sd.key = entries[i].key;
                    sd.ts.insert(sd.ts.end(), ts.begin(), ts.end());
                    sd.values.insert(sd.values.end(), vals.begin(), vals.end());
                }
            }
            std::vector<SeriesData> list;
            for (auto& [k, sd] : merged) {
                sort_by_time(sd.ts, sd.values);
                list.push_back(std::move(sd));
            }

            std::string name;
            {
                std::unique_lock lk(mu);
                name = seg_name(manifest.next_file++);
            }
            write_segment(opt.dir / name, p, list);
            auto seg = Segment::open(opt.dir / name);

            std::set<std::string> gone;
            for (const SegRef& r : inputs) gone.insert(r.name);
            {
                std::unique_lock lk(mu);
                Manifest next = manifest;
                next.segments.clear();
                bool placed = false;
                for (const auto& s : manifest.segments) {
                    if (!gone.contains(s)) next.segments.push_back(s);
                    else if (!placed) {
                        next.segments.push_back(name);
                        placed = true;
                    }
                }
                write_manifest(opt.dir, next);
                manifest = std::move(next);
                // Only compaction and retention remove segments, and both hold
                // maint, so the inputs are still the first refs of the partition.
                auto& cur = parts[p];
                cur.erase(cur.begin(), cur.begin() + static_cast<std::ptrdiff_t>(inputs.size()));
                cur.insert(cur.begin(), register_segment(std::move(seg), name));
            }
            for (const auto& g : gone) {
                std::error_code ec;
                fs::remove(opt.dir / g, ec);
            }
        }
        return todo.size();
    }

    std::size_t drop_before(int64_t ts) {
        std::lock_guard ml(maint);
        std::lock_guard wl(wal_mu);
        std::unique_lock lk(mu);
        // Flush first so dropped points can't come back from a WAL replay.
        flush_locked();
        const int64_t cut = partition_of(ts, opt.partition_ns);
        std::set<std::string> gone;
        std::size_t dropped = 0;
        for (auto it = parts.begin(); it != parts.end() && it->first < cut; ++dropped) {
            for (const SegRef& r : it->second) gone.insert(r.name);
            it = parts.erase(it);
        }
        if (gone.empty()) return 0;
        Manifest next = manifest;
        std::erase_if(next.segments, [&](const std::string& s) { return gone.contains(s); });
        write_manifest(opt.dir, next);
        manifest = std::move(next);
        for (const auto& g : gone) {
            std::error_code ec;
            fs::remove(opt.dir / g, ec);
        }
        return dropped;
    }
};

DiskEngine::DiskEngine(DiskEngineOptions options)
    : impl_(std::make_unique<Impl>(std::move(options))) {}

DiskEngine::~DiskEngine() = default;

Result DiskEngine::write(const Point& point) { return impl_->write(&point, 1); }

Result DiskEngine::write_batch(const std::vector<Point>& points) {
    return impl_->write(points.data(), points.size());
}

std::vector<Point> DiskEngine::read(const std::string& metric,
                                    const std::optional<std::string>& job_id,
                                    const std::unordered_map<std::string, std::string>& tags_filter,
                                    int64_t start_ts, int64_t end_ts) {
    return impl_->read(metric, job_id, tags_filter, start_ts, end_ts);
}

void DiskEngine::flush() {
    std::lock_guard wl(impl_->wal_mu);
    std::unique_lock lk(impl_->mu);
    impl_->flush_locked();
}

std::size_t DiskEngine::compact() { return impl_->compact(); }

std::size_t DiskEngine::drop_before(int64_t ts) { return impl_->drop_before(ts); }

std::optional<std::pair<int64_t, int64_t>> DiskEngine::job_time_range(
    const std::string& job_id) const {
    std::shared_lock lk(impl_->mu);
    const auto it = impl_->job_range.find(job_id);
    if (it == impl_->job_range.end()) return std::nullopt;
    return it->second;
}

DiskEngineStats DiskEngine::stats() const {
    std::shared_lock lk(impl_->mu);
    DiskEngineStats s;
    s.series = impl_->series.size();
    s.jobs = impl_->job_range.size();
    s.partitions = impl_->parts.size();
    for (const auto& [p, refs] : impl_->parts) {
        s.segments += refs.size();
        for (const auto& r : refs) {
            s.points_on_disk += r.points;
            s.bytes_on_disk += r.seg->file_size();
            for (const auto& e : r.seg->series()) {
                s.timestamp_bytes += e.ts_len;
                s.value_bytes += e.val_len;
            }
        }
    }
    s.points_in_memtable = impl_->mem_points;
    return s;
}

}  // namespace pulse::storage
