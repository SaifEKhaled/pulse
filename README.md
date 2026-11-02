# PULSE

**A purpose-built, embeddable time-series storage and query engine for HPC cluster telemetry, with job-native queries.**

[![ci](https://github.com/SaifEKhaled/pulse/actions/workflows/ci.yml/badge.svg)](https://github.com/SaifEKhaled/pulse/actions/workflows/ci.yml)

> Status: the storage engine works (durable, crash-safe, compressed, tested);
> the query engine (PULSE-QL) is in design.

## What this is

Most time-series databases (InfluxDB, TimescaleDB, Prometheus) and most existing HPC
monitoring stacks (ClusterCockpit, DCDB, MetricQ) are built for large, centrally-run
HPC computing centers with dedicated ops teams. PULSE targets the opposite end: a
single-binary, zero-external-dependency engine for small clusters, department labs,
or individual research groups — where a job (not a raw timestamp) is the natural
unit of query.

## Why it exists

Ask a TSDB "what did job 4821 draw on each node, aligned to when it started" and
you get a tag filter plus application code that finds the job's start and shifts
every timestamp. PULSE makes `job_id` a first-class field of every point
([RFC-001](docs/rfcs/001-storage-api.md)) with its own index and time range, so
the storage layer can answer that directly.

## Storage engine

[`docs/storage.md`](docs/storage.md) has the full design. In short:

- **write-ahead log** with a CRC per record; a batch is one record, so it's
  all-or-nothing after a crash
- **memtable → immutable segments**, one per 2-hour time partition, column-wise per series
- **Gorilla compression**: delta-of-delta timestamps, XOR-encoded values
- **indexes** by metric, tag and job, plus each job's time range
- **atomic MANIFEST**: flush, compaction and retention are all-or-nothing;
  recovery replays the WAL and drops half-written files
- **concurrency**: readers aren't blocked by WAL syncs; compaction merges
  without blocking reads or writes

On one week of real telemetry from the Marconi100 supercomputer (PM100
dataset: 4.24M power samples, 7,977 jobs) it stores **1.84 bytes per point**,
8.7x less than raw timestamp + value, and ingests 140k points/s with a synced
WAL (630k/s without) on a laptop.

Tests: 21, including a randomized test that checks every read against the
in-memory reference engine through flushes, reopens, compactions and retention,
crash-recovery cases (torn WAL, torn batch, leftover files), corruption
detection, and a multi-threaded stress test. CI builds Release, ASan+UBSan and
TSan.

## Build and run

C++20 compiler (GCC 11+ or Clang 14+), CMake 3.20+. GoogleTest is fetched at configure time.

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build

# one point per line: metric job_id timestamp_ns value [tag=value ...]
echo "gpu_temp job-4821 1755280000123456789 68.2 node=n03 gpu=0" | ./build/bin/pulse ingest data/
./build/bin/pulse read data/ gpu_temp --job job-4821 --relative
./build/bin/pulse stats data/

# real data: PM100 (https://doi.org/10.5281/zenodo.10127767), one week
python tools/pm100_to_lines.py job_table.parquet pm100.txt --from 2020-09-01 --to 2020-09-08
./build/bin/pulse_bench --file pm100.txt
```

In code:

```cpp
pulse::storage::DiskEngine db({.dir = "data"});
db.write({"gpu_temp", "job-4821", {{"node", "n03"}}, 1755280000123456789, 68.2});
auto points = db.read("gpu_temp", "job-4821", {}, start_ns, end_ns);  // sorted by time
auto [first, last] = *db.job_time_range("job-4821");
```

## Status

This project is under joint development by two contributors:
- **Storage engine** (WAL, on-disk format, compaction, concurrency): working, see above
- **Query engine** (PULSE-QL parser, planner, parallel executor): in design, builds
  against the same `StorageEngine` interface

Next on the storage side: group commit, streaming reads (RFC-001 open question 1).

## Layout

```
src/storage/   point.h, storage_engine.h (the RFC-001 contract), storage_engine_stub (in-memory),
               disk_engine (durable engine), wal, segment, manifest, encoding (Gorilla codecs)
src/main.cpp   pulse CLI
bench/         pulse_bench: ingest throughput, bytes per point, read latency
tools/         pm100_to_lines.py: real Marconi100 telemetry to line format
tests/         GoogleTest suite + CLI smoke test
docs/          RFCs and the storage design
```

## License

See [`LICENSE`](LICENSE).