# SSD State-Aware Disk Selection for BucketStorageBackend

## Status

Design draft for the `state-aware-disk-selection` branch on
`ggboom12138/Mooncake` (fork of `kvcache-ai/Mooncake`).

## What already exists (verified in this codebase)

Everything below was confirmed by reading the actual source, not
inferred. Each fact cites its file.

**Multi-disk infrastructure** — `mooncake-store/include/storage_backend.h`:

- `FileStorageConfig::storage_filepath` accepts a comma-separated
  list of mount roots; `ResolveOffloadDiskPaths()` expands it into
  `storage_paths` (`storage_backend.h:316-325`, env var
  `MOONCAKE_OFFLOAD_FILE_STORAGE_PATH`, set in
  `src/config/file_storage_config.cpp:104-107`).
- `BucketStorageBackend` holds `disk_paths_` (immutable after
  construction) and `disks_` (a `std::vector<DiskState>`, one per
  root, guarded by `mutex_`) — `storage_backend.h:1625-1628`.
- `DiskState` tracks per-disk `max_total_size`, `total_size`,
  `pending_write_size`, `pending_eviction_size`,
  `physical_block_size`, a per-disk FIFO index and a per-disk LRU
  index — `storage_backend.h:964-987`.

**Per-disk eviction** — same file:

- `SelectEvictionCandidate(int disk_index, ...)` picks the next
  bucket to evict *on one specific disk* according to the configured
  policy (FIFO or LRU) — `storage_backend.h:1477-1479`.
- `PrepareEviction` runs the disk choice, the write reservation and
  the eviction inside one exclusive critical section, so a
  concurrent writer cannot observe stale free space —
  `storage_backend.h:1403-1432`.
- Watermark-based proactive eviction: `enable_disk_watermark_eviction`
  with `disk_eviction_high_watermark_ratio` (default 0.90) and
  `disk_eviction_low_watermark_ratio` (default 0.80) —
  `storage_backend.h:374-376`.

**Disk selection for writes** — round-robin only:

- `int rr_cursor_` is the entire selection policy: the disk to try
  first on the next write; if it lacks capacity the cursor walks to
  the next disk — `storage_backend.h:1629-1631`.

**Disk error handling** — reactive, not proactive:

- `DiskErrorObserver` fires on I/O errors
  (`storage_backend.h:494-495`), and the `ssd_disk_fenced` gauge
  reports "1 after a disk failure fenced the SSD tier"
  (`include/client_metric.h:533-534`). No SMART, no temperature, no
  wear monitoring anywhere in the codebase (searched: smartctl,
  percentage_used, available_spare, wear_leveling — zero matches).

**SSD metrics** — I/O throughput only:

- `SsdMetric` (`include/client_metric.h:499-574`) covers read/write
  bytes, ops, latency histograms/summaries, and the fenced gauge.
  It does not track disk health (wear, spare, temperature).

## The gap

`rr_cursor_` is a state-blind round-robin. A disk that is running
hot, nearly worn out, or currently degraded receives the same write
share as a healthy idle one. The reactive fence (post-error) is the
only safety net. This design adds the proactive layer that is
missing: a scoring model that reads SSD state before failures and
steers writes toward the disks that can best absorb them.

The model itself (15 sub-metrics, 4 dimensions, curve shapes,
median→EMA→step smoothing, beta-weighted selection, temperature gate,
unknown-disk trickle) has already been built and tested for the
LMCache `fs_multi` adapter (`lmcache/v1/distributed/scoring/` on
branch `fs-multi-ssd-state`). This design ports that model to
Mooncake's C++ `BucketStorageBackend`.

## What changes and what does not

**Does not change:**

- Per-disk capacity accounting (`DiskState`)
- Per-disk eviction (FIFO/LRU, watermark thresholds)
- The `PrepareEviction` critical-section discipline
- Multi-disk I/O parallelism (`RunDiskTasks`, `offload_write_workers`)
- The `SsdMetric` I/O throughput metrics

**Changes:**

- The write-admission disk choice inside `PrepareEviction` /
  `ReserveAndEvict`: instead of walking `rr_cursor_`, consult a
  `DiskScorer` that ranks disks by SSD state.
- One new config block (`MOONCAKE_SSD_STATE_*` env vars) to
  enable/tune the scoring.
- New Prometheus metrics (`mooncake_ssd_disk_score`,
  `mooncake_ssd_raw_temp_c`, etc.) exported through the existing
  `SsdMetric` plumbing.

## Architecture

Three new C++ compilation units under `mooncake-store/src/` with
headers under `mooncake-store/include/`:

```
mooncake-store/
├── include/disk_scorer/
│   ├── scorer.h          # curves, weights, aggregation, smoothing
│   ├── collector.h       # smartctl / sysfs / statvfs reader
│   └── router.h          # weighted selection + temperature gate
└── src/
    ├── scorer.cpp
    ├── collector.cpp
    └── router.cpp
```

### Scorer (scorer.h / scorer.cpp)

Pure functions and constants; no I/O; mirrors the LMCache Python
module `lmcache/v1/distributed/scoring/curves.py` and `scorer.py`.

**15 sub-metrics across 4 dimensions** (global weight = dimension
weight × sub-metric weight):

| Dimension | Weight | Sub-metrics (weight within dimension) |
|---|---|---|
| lifespan | 0.30 | wear 0.70, spare 0.30 |
| health | 0.30 | capacity 0.50, disk_temp 0.30, chassis_temp 0.10, cpu_temp 0.10 |
| load | 0.20 | aqu_sz 0.45, await 0.35, util 0.20 |
| perf | 0.20 | w_bw 0.24, w_iops 0.18, w_lat 0.18, r_bw 0.16, r_iops 0.12, r_lat 0.12 |

**Curves** (same shapes as the LMCache implementation, listed in
`docs/design/v1/distributed/l2_adapters/fs_multi.md` on the
`fs-multi-ssd-state` branch):

- `WearCurve(u)` = `1 - (u/95)^1.5`, zero at or above 95% used.
- `SpareCurve(s)` = linear 1.0 at 50% spare, 0.0 at 5%.
- `TempCurve(t, low, high)` = `1 - ((t-low)/(high-low))^1.5` with
  per-class bounds: disk 40–65°C, chassis 30–50°C, CPU 50–80°C.
- `CapacityCurve(r)` = 1.0 at or below 0.60 used, 0.0 at or above
  0.95, `((1-r)/0.4)^0.6` in between.
- `QueueCurve(q)` = 1.0 at or below 2, 0.0 at or above 16,
  `((16-q)/14)^1.5` in between.
- `UtilCurve(u)` = 1.0 at or below 0.50, 0.0 at or above 0.90,
  `1 - ((u-0.5)/0.4)^1.5` in between.
- `AwaitCurve(ms)` = `min(2.0/ms, 1.0)`.
- Six tier tables (w_bw, w_iops, w_lat, r_bw, r_iops, r_lat) with
  linear interpolation between tiers and clamping outside. Values
  sorted by descending value:

  - `W_BW_TIERS` (MB/s): (5000, 1.00) (3000, 0.85) (1500, 0.60)
    (800, 0.35) (300, 0.15) (50, 0.00)
  - `W_IOPS_TIERS`: (200000, 1.00) (100000, 0.85) (50000, 0.60)
    (20000, 0.35) (5000, 0.15) (500, 0.00)
  - `W_LAT_TIERS` (ms): (10.0, 0.00) (1.0, 0.15) (0.30, 0.35)
    (0.10, 0.60) (0.05, 0.85) (0.02, 1.00)
  - `R_BW_TIERS` (MB/s): same as W_BW
  - `R_IOPS_TIERS`: (200000, 1.00) (50000, 0.85) (20000, 0.60)
    (10000, 0.35) (2000, 0.15) (200, 0.00)
  - `R_LAT_TIERS` (ms): (10.0, 0.00) (2.0, 0.15) (0.50, 0.35)
    (0.15, 0.60) (0.05, 0.85) (0.02, 1.00)

- `blend_perf(abs, rel)` = `0.8 * abs + 0.2 * rel`
  (`PERF_ABS_SHARE = 0.8`, `PERF_REL_SHARE = 0.2`). In the
  pipeline `rel` is always `nullopt` (the parameter is retained
  for future use), so `blend_perf` resolves to `abs` — the tier
  table score. Both missing → `nullopt`; only one present → use
  that one.

**Aggregation**: a missing sub-metric drops from both the numerator
and the denominator; `coverage` is the fraction of weight still in
play. Score scales to [0, 10000]. Coverage below `MIN_COVERAGE` (0.5)
makes the disk "unknown".

**Smoothing** (per-disk chain, same constants):
- Median of last 3 (`MEDIAN_WINDOW = 3`)
- EMA (`ALPHA_EMA = 0.2`)
- Step limiter (`MAX_STEP = 500` in [0, 10000])

### Collector (collector.h / collector.cpp)

One instance per disk; reads raw metrics and returns
`std::optional<double>` per key. Unreadable → `std::nullopt`
(aggregation drops it; the operator sees the lower coverage, not a
guessed value).

- **SMART** (wear, spare, disk temperature): `smartctl -A --json
  /dev/<name>` subprocess, 5-second timeout. NVMe key:
  `nvme_smart_health_information_log.percentage_used` /
  `.available_spare` / `.temperature`. Parse the JSON regardless of
  the smartctl bitmask exit code (bit 2 is a benign warning).
- **I/O rates** (r_bw, w_bw, r_iops, w_iops, r_lat, w_lat, util,
  aqu_sz, await): two consecutive reads of
  `/sys/block/<dev>/stat`, deltas over the elapsed time. First read
  yields `nullopt` for all rate metrics.
- **Filesystem capacity** (`capacity`): `statvfs` on the mount
  point, used fraction = `1 - f_bavail/f_blocks` (`f_bavail`, not
  `f_bfree`, matching what `df` reports).
- **chassis/cpu temperature**: `hwmon` sensor scan by label.
- **Device discovery**: mount point → block device name via
  `/sys/dev/block/<major>:<minor>` (handles LVM and device-mapper
  by following symlinks to the underlying physical device).

**Active performance probe** (`ProbePerf`, optional, off by
default): 256 MB sequential write + fsync (bandwidth), sequential
read (bandwidth), 200 random 4 KB writes (IOPS), 1000 random 4 KB
reads (IOPS), 8 individually timed 4 KB I/Os each direction (minimum
latency). Uses `O_DIRECT` when the filesystem supports it (aligned
`mmap` buffers); falls back to buffered I/O + fsync.
`posix_fadvise(POSIX_FADV_DONTNEED)` evicts the page cache before
reads so they measure the disk, not the cache. Probe file
`.mooncake_probe` is deleted after each run. Schedule: once at
startup, then daily at 02:00 local time (a wall-clock comparison,
not per-collection-cycle, to avoid competing with business I/O).

### Router (router.h / router.cpp)

Owns one collector and one smoothing chain per disk; runs the
collection/scoring cycle in a background thread.

**Selection weights**:
- `weight_i = (score_i / 10000) ^ beta` for known disks.
- Temperature gate: disk temperature at or above
  `TEMP_REJECT_C` (75 °C) gets weight 0.
- Weight floor: every non-zero weight is lifted to at least
  `WEIGHT_FLOOR_RATIO` (0.03) × max weight.
- Unknown disk (coverage < 0.5): trickle weight
  `STATE_MIN_WEIGHT` (0.05). Unknown means "cannot see it", not "it
  is broken" — the trickle keeps the disk receiving enough writes
  to eventually collect enough data to become known.
- All disks gated (weight 0): fall back to round-robin; writing to
  a hot disk is better than crashing the backend.

**Integration point**: `BucketStorageBackend::PrepareEviction`
currently walks from `rr_cursor_`; the change replaces that walk
with `DiskRouter::SelectDisk(rng, required_size, disk_quotas)`
which draws `rng.next_double() * total_weight` and walks the
cumulative weights — identical to `StateRouter.pick()` in LMCache.
If the selected disk lacks capacity for the incoming write, the
selection retries among the remaining eligible disks (the same
weighted walk minus already-tried disks). The `rr_cursor_`
mechanism is retained as the disabled default so the change is
purely additive.

**Minimum disk count**: state-aware selection requires at least
2 paths — a single-disk set has nothing to choose between, and
`SelectDisk` rejects a 1-disk configuration with
`NO_AVAILABLE_DISK`.

**Background thread**: the router's collection/scoring thread is
started from `BucketStorageBackend::Init()` (or
`FileStorage::Init()`, wherever the backend's other background
threads are started), the same way LMCache's adapter calls
`self._router.start()` after constructing the router. The thread is
stopped in `~BucketStorageBackend()` before the disk I/O pool.

**enable_temp = false**: temperature sub-metrics (disk_temp,
chassis_temp, cpu_temp) are returned as `nullopt` by the collector
AND the temperature gate is disabled — without temperature data
there is nothing to gate on. This matches the LMCache settled
behavior.

**Configuration** (new env vars, parsed alongside the existing
`MOONCAKE_OFFLOAD_*` set in `src/config/file_storage_config.cpp`):

| Env var | Default | Meaning |
|---|---|---|
| `MOONCAKE_SSD_STATE_ENABLED` | `false` | Turn on state-aware selection |
| `MOONCAKE_SSD_STATE_INTERVAL` | `300` | Collection/scoring period (seconds) |
| `MOONCAKE_SSD_STATE_BETA` | `2.0` | Weight power; 2.0 gives ~10× preference for 9600 vs 3000 |
| `MOONCAKE_SSD_STATE_ENABLE_TEMP` | `true` | Collect temperatures and gate at 75 °C |
| `MOONCAKE_SSD_STATE_PROBE_ENABLED` | `false` | Turn on active bandwidth probing |

`MOONCAKE_SSD_STATE_ENABLED=false` (the default) leaves the
existing round-robin untouched — no behavioural change for anyone
who does not opt in.

## Metrics (new Prometheus gauges and counters)

**26 definitions (6 scoring + 19 raw sensor gauges + 1 counter),
25 always-output** (the counter only appears on failure). sub_score
produces 15 time series per disk via the metric label. All are
exported through the existing `ylt::metric` plumbing alongside the
current `SsdMetric` I/O throughput metrics (read/write bytes, ops,
latency histograms — those stay unchanged).

Labels: every metric carries `path` (mount root) and `device`
(block device name); `sub_score` additionally carries `metric` (one
of the 15 sub-metric names). This per-disk labeling is a new
dimension for `SsdMetric`, which currently exports only per-instance
totals.

### Scoring gauges (6)

| Name | Labels | Meaning |
|---|---|---|
| `mooncake_ssd_disk_score` | path, device | Smoothed score [0, 10000] |
| `mooncake_ssd_disk_unknown` | path, device | 1 = unknown (trickle weight); 0 = normal |
| `mooncake_ssd_disk_coverage` | path, device | Sub-metric coverage [0, 1] |
| `mooncake_ssd_disk_route_weight` | path, device | Raw (unsmoothed) aggregated score [0, 10000] |
| `mooncake_ssd_disk_pick_weight` | path, device | Actual selection weight after floor [0, 1] |
| `mooncake_ssd_disk_sub_score` | path, device, metric | Per-sub-metric score [0, 1]; -1 = not measured |

### Raw sensor gauges (19)

| Name | Labels | Meaning |
|---|---|---|
| `mooncake_ssd_raw_temp_c` | path, device | Disk temperature °C; -1 = unreadable |
| `mooncake_ssd_raw_available_spare_pct` | path, device | Available spare %; -1 = unreadable |
| `mooncake_ssd_probe_w_bw_mbps` | path, device | Probe write sequential bandwidth MB/s |
| `mooncake_ssd_probe_r_bw_mbps` | path, device | Probe read sequential bandwidth MB/s |
| `mooncake_ssd_probe_w_iops` | path, device | Probe write random IOPS |
| `mooncake_ssd_probe_r_iops` | path, device | Probe read random IOPS |
| `mooncake_ssd_probe_w_lat_ms` | path, device | Probe write min latency ms |
| `mooncake_ssd_probe_r_lat_ms` | path, device | Probe read min latency ms |
| `mooncake_ssd_probe_age_seconds` | path, device | Seconds since last probe; -1 = never probed |
| `mooncake_ssd_raw_write_latency_ms` | path, device | Average write latency ms (sysfs) |
| `mooncake_ssd_sys_chassis_temp_c` | path, device | Chassis temperature °C; -1 = unreadable |
| `mooncake_ssd_sys_cpu_temp_c` | path, device | CPU temperature °C; -1 = unreadable |
| `mooncake_ssd_raw_cap_ratio` | path, device | Disk used fraction [0, 1] (statvfs) |
| `mooncake_ssd_raw_aqu_sz` | path, device | Average queue depth; -1 = unreadable |
| `mooncake_ssd_raw_util_pct` | path, device | Device busy %; -1 = unreadable |
| `mooncake_ssd_allocated_gb` | path, device | Per-disk declared capacity limit (GB) |
| `mooncake_ssd_total_cache_gb` | path, device | Total capacity across all paths (GB) |
| `mooncake_ssd_used_gb` | path, device | Actual disk usage (GB, statvfs) |
| `mooncake_ssd_raw_pct_used` | path, device | SMART percentage_used (0-100); -1 = unreadable |

### Counter (1)

| Name | Labels | Meaning |
|---|---|---|
| `mooncake_ssd_probe_failed_total` | path, device | Probe failure count (only appears after a failure) |

**Readings that cannot be obtained are reported as -1, never 0**
(zero is a valid measurement; -1 means "we do not know"). This
matches the LMCache convention (`lmcache/v1/distributed/scoring/metrics.py`).

## Testing

**Unit tests** (new `mooncake-store/tests/test_disk_scorer.cpp`,
gtest, mirroring the LMCache test suite):

- Each curve function: boundary values, mid-curve values, clamping
  above/below thresholds, `nullopt` passthrough.
- Tier tables: exact tier points, interpolation between adjacent
  tiers, clamping outside, value ordering.
- Aggregation: full coverage scores 10000, missing metric
  renormalizes, coverage computation, empty input, unknown at
  coverage exactly `MIN_COVERAGE`.
- Smoothing: the exact median→EMA→step chain for a three-sample
  sequence (e.g. 8000 → 100 → 5000 produces 8000 → 7500 → 7000).
- Router: weight formula, floor, temperature gate, unknown
  trickle, all-gated fallback, minimum disk count.

**Integration tests** (new test case in the existing
`mooncake-store/tests/` suite):

- Multi-disk `BucketStorageBackend` with the scorer injected:
  a worn/hot disk receives measurably fewer writes than a healthy
  one over a large batch.
- `MOONCAKE_SSD_STATE_ENABLED=false` produces behaviour identical
  to the current round-robin (no regression).
- Collector with a mock device (unit-level): raw values map to the
  expected sub-metric scores through the full pipeline.

## Constraints

- **No new C++ dependencies**: smartctl is invoked as a subprocess
  (already a system tool on any Linux server with SMART drives);
  sysfs and statvfs are plain POSIX.
- **C++ standard**: the repo builds with C++20 (CMakeLists.txt);
  the new code uses `std::optional`, `std::expected` where
  available, `std::chrono`, and the repo's existing
  `tl::expected` (already used throughout `mooncake-store`).
- **Formatting**: clang-format (Google style, 80-col) via the
  repo's pre-commit hook.
- **DCO**: every commit `git commit -s`; the human author signs
  (AGENTS.md forbids AI agents from adding `Signed-off-by`).

## Relation to prior work

The scoring model, curve constants, and test strategy are a direct
port from the LMCache `fs_multi` adapter's `state_aware` selection
algorithm (branch `fs-multi-ssd-state`, files
`lmcache/v1/distributed/scoring/{curves,scorer,router,collector}.py`).
The LMCache RFC "fs_multi: a multi-disk filesystem L2 adapter"
(issue #7685) discusses the design questions; the answers here
(index-as-truth, probe-on-schedule, trickle-for-unknown) reflect the
community feedback on that RFC.

## Design decisions (settled, carried from the LMCache implementation)

1. **In-process scorer**: one background thread inside
   `BucketStorageBackend`, same pattern as LMCache's `StateRouter`
   and Mooncake's existing heartbeat/reclaim threads. A separate
   daemon adds IPC complexity for a need that does not exist yet.

2. **Beta-weighted random sampling**: `SelectDisk(rng,
   required_size)` draws `rng.next_double() * total_weight` and
   walks the cumulative weights — identical to
   `StateRouter.pick()` in LMCache. Random
   sampling (rather than deterministic highest-weight-first) is
   what makes the weight floor and the unknown-disk trickle
   effective: a deterministic walk would always choose the
   highest-scoring disk, starving weak-but-alive and unknown disks
   of the writes they need to be scored at all. It also spreads
   SSD wear across disks with similar scores.

3. **Ascend NPU orthogonality**: scoring runs entirely on the host
   CPU (sysfs, smartctl, statvfs). The Ascend transfer path
   (`ascend_transport/`) is unaffected. The only NPU-environment
   concern is confirming that `smartctl` is available on the host
   — a deployment verification, not a design change.
