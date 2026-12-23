# Storage engine (Track A)

`DiskEngine` implements the RFC-001 `StorageEngine` interface durably. This page
describes the write path, the files on disk, recovery, concurrency, and what is
left to do.

## Write path

```
write() / write_batch()
   │
   ├─ 1. one WAL record (CRC-32, fdatasync)     wal-00000007.log
   ├─ 2. memtable: per series, append (ts, value)
   └─ 3. memtable over 64 MB → flush:
          split each series by 2 h time partition,
          write one segment per partition         seg-00000042.pulse
          swap in a new MANIFEST                  MANIFEST
          delete the WAL files now covered
```

A *series* is one `(metric, job_id, tags)` combination. Its key is a canonical
byte string with tags sorted by name, so `{node=n1, rack=r2}` and
`{rack=r2, node=n1}` are the same series.

## Files

**WAL** (`wal-N.log`): `[u32 length][u32 CRC-32][payload]` per record. A
`write_batch()` call is a single record, so after a crash the batch is either
all there or not there at all. That settles the partial-batch question in
RFC-001 3.2. Replay stops at the first record that is cut short or fails its CRC.

**Segments** (`seg-N.pulse`) are immutable and cover one time partition. They're
column-wise per series, compressed as in Gorilla (Pelkonen et al., VLDB 2015):

- timestamps: delta-of-delta, zigzag, bit-packed into 1, 9, 15, 24, 37 or 69
  bit buckets. Regular sampling costs 1 bit per point.
- values: XOR with the previous value, storing only the bits between the
  leading and trailing zeros (and reusing the previous window when it fits).

The footer is a directory of series: key, point count, min/max timestamp,
offset, block sizes, and a CRC per series block. The trailer holds the footer
length, its CRC and a magic number. Opening a segment reads only the footer;
series blocks are read with `pread()` when a query needs them.

**MANIFEST**: the list of live segments and the highest WAL number whose points
are all in segments. It is replaced with write-to-temp, `fsync`, `rename`,
`fsync(dir)`, so every change to the set of files (flush, compaction, retention)
is atomic.

## Recovery

On open:

1. read the MANIFEST, open the segments it lists, rebuild the indexes from
   their footers;
2. delete files the MANIFEST doesn't list (segments from an interrupted flush or
   compaction, `*.tmp`) and WAL files it says are already flushed;
3. replay the remaining WAL files in order into the memtable, then flush.

A crash at any point leaves either the old MANIFEST or the new one, and the WAL
still holds everything that isn't in a segment listed in it. The tests simulate
each case: torn WAL tails, a torn batch, leftover segment and temp files.

## Indexes

All in memory, rebuilt on open:

- metric → series, tag `k=v` → series, **job_id → series** (sorted id lists,
  intersected for a query);
- job_id → first and last timestamp (`job_time_range()`), so a query can align a
  job's data to its start without scanning it. This is the storage side of
  the job-native queries RFC-001 asks for. The CLI's `read --relative` uses it.

Points with an empty `job_id` are accepted as "not part of a job" (RFC-001 open
question 4). They're never in the job index, and `read(metric, "")` returns
exactly them.

## Reads

`read()` intersects the posting lists, visits only the partitions that overlap
`[start, end]`, skips series blocks whose min/max timestamps fall outside the
range, adds memtable points, and returns everything sorted by timestamp
(RFC-001 open question 2). Points with equal timestamps keep their write order.

## Concurrency

| lock | protects | held during |
|---|---|---|
| `wal_mu` | WAL file, write order | WAL append + fdatasync |
| `mu` (shared) | memtable, indexes, segment list | readers: whole read; writers: applying a batch |
| `maint` | one compaction or retention pass at a time | the pass |

Writers sync the WAL before taking `mu`, so readers are not blocked by
fdatasync. Compaction reads and merges its input segments without `mu` (they
are immutable and reference-counted), then swaps the result in under `mu`.
Readers holding an old segment keep using it, since an unlinked file stays
readable while it's open. Lock order is `maint → wal_mu → mu`. The stress test
runs 3 writers, a reader checking that it only ever sees a gap-free prefix of
each series, and continuous compaction, under ThreadSanitizer in CI.

## Compaction and retention

`compact()` merges each partition's segments into one, stable-sorted by time.
`drop_before(ts)` deletes whole partitions that end at or before `ts`. It
flushes first, so dropped points can't come back from a WAL replay.

## Numbers

From `pulse_bench` on a laptop (Intel i7-12700H, NVMe SSD), Release build.

**Real telemetry**: one week of CINECA Marconi100 job power (PM100 dataset,
node/CPU/memory power per job every 20 s; `tools/pm100_to_lines.py`):
4.24M points, 22,665 series, 7,977 jobs.

| | |
|---|---|
| on disk | **1.84 bytes/point**: timestamps 0.26, values 1.05, rest is the series directory |
| vs. raw (8 B timestamp + 8 B value) | 8.7x smaller |
| vs. the text input | 32x smaller (59 bytes/point) |

**Synthetic**: 64 nodes × 6 metrics at 1 Hz for 6 h, 2 ms of jitter on
every timestamp, random-walk values (8.3M points).

| writes | WAL sync | points/s |
|---|---|---|
| `write()` | every write | 200 |
| `write()` | off | 375,000 |
| `write_batch(1000)` | every write | 149,000 |
| `write_batch(1000)` | off | 660,000 |

Here a point takes 7.9 bytes: 4.2 for timestamps, 3.7 for values. The jitter
is the reason. 2 ms of random jitter at nanosecond resolution is about 21 bits of
entropy that no delta encoding removes, while the PM100 timestamps are regular
and cost 2 bits. Agents that report on a fixed grid, or a coarser timestamp
precision, get the regular-sampling cost.

With a sync per point, throughput is bounded by fdatasync latency (~5 ms here);
batching amortises it.

## Not done yet

- **Group commit**: concurrent `write()` calls could share one fdatasync.
- **Streaming reads** (RFC-001 open question 1): `read()` still materialises a
  `std::vector<Point>`, and building a `Point` (strings and a tag map) per
  result costs most of a large read.
- The indexes live in memory and are rebuilt from segment footers on open;
  retention doesn't shrink them.
- Segments are built in memory before being written, so a compaction needs
  memory for one whole partition.
