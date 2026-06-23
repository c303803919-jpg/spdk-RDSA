# iosplit per-child latency statistics — design

Date: 2026-06-23
Branch: `iosplit`
Module: `lib/nvmf/iosplit.{c,h}`, `lib/nvmf/nvmf_rpc.c`, `scripts/rpc.py`, `scripts/rpc/nvmf.py`

## Goal

Measure the average latency of the *children* IOs produced by iosplit, so the
pipelining/tail-latency behaviour of the split path can be observed at runtime.

A child's latency is its full lifetime under buffer ownership: timing starts the
moment a chunk buffer is allocated (immediately after qdlimit has admitted the
parent command) and ends when the child completes and its buffer is released
(read: bdev-read → RDMA-write ACK; write: RDMA-read pull → bdev-write).

Reported metrics: **average, min, max** child latency in **microseconds**, tracked
**separately for read and write** children, plus a sample count per direction.
Collection is gated by an **independent config toggle** so splitting can run with
zero timing cost when stats are not wanted. Values are read over RPC.

## Non-goals

- No per-command (parent) latency, no histograms/percentiles, no sliding window.
- No change to the split decision, the child state machine, or the CQE path.
- No new locking model: accumulation matches the existing non-atomic counters.

## Timing window

The window maps onto the existing child state machine with no structural change:

- **Start** — `iosplit_child_start()`, the instant `get_chunk_buffer` returns 0
  and `c->buf_held` is set true. Record `c->start_tsc = spdk_get_ticks()`.
  A child that fails buffer allocation never sets `buf_held` and is therefore
  never timed.
- **End** — `iosplit_child_finish()`, evaluated while `c->buf_held` is still true
  (before `put_chunk_buffer`). Compute `delta = spdk_get_ticks() - c->start_tsc`
  and fold it into the direction bucket. This covers every child that held a
  buffer, success or failure, because the buffer-held window is exactly the
  measured interval.

New field on `struct iosplit_child`:

```c
uint64_t start_tsc;   /* TSC at get_chunk_buffer success; 0 if never timed */
```

## Config — independent toggle

`g_iosplit_cfg` gains `bool latency_enable` (default false). The public config API
gains a 4th parameter:

```c
int  iosplit_set_config(bool enable, uint32_t chunk_size, uint32_t split_threshold,
                        bool latency_enable);
void iosplit_get_config(bool *enable, uint32_t *chunk_size, uint32_t *split_threshold,
                        bool *latency_enable);   /* NULL-tolerant per-arg, as today */
```

`latency_enable` is independent of `enable`: validation (`chunk_size`/`threshold`
non-zero) is unchanged. The flag is snapshotted **once** into the ctx at
`iosplit_start()` so every child of one command makes a consistent timed/not-timed
decision even if the RPC flips the flag mid-flight:

```c
struct iosplit_ctx { ...; bool latency_enabled; };
```

`iosplit_config_cleanup()` resets `latency_enable` to false and zeroes the new
stats fields along with the existing ones.

## Stats — avg/min/max per direction

Raw **ticks** are accumulated in the module; the tick→microsecond conversion is
done in the RPC layer (keeps `iosplit.c` free of `spdk_get_ticks_hz()` and keeps
the math unit-testable with a mocked clock).

```c
struct iosplit_lat {
        uint64_t count;     /* timed children in this direction */
        uint64_t sum_tsc;   /* sum of deltas (ticks) */
        uint64_t min_tsc;   /* seeded on first sample (count==0 guard) */
        uint64_t max_tsc;   /* 0 until first sample */
};

struct iosplit_stats {
        uint64_t commands_split;
        uint64_t sub_ios_issued;
        uint64_t sub_ios_completed;
        uint64_t commands_completed;
        struct iosplit_lat read_lat;    /* NEW */
        struct iosplit_lat write_lat;   /* NEW */
};
```

Fold helper, called from `iosplit_child_finish()` only when `ctx->latency_enabled`
and `c->buf_held`:

```c
static void
iosplit_lat_record(struct iosplit_lat *l, uint64_t delta)
{
        if (l->count == 0 || delta < l->min_tsc) { l->min_tsc = delta; }
        if (delta > l->max_tsc) { l->max_tsc = delta; }
        l->count++;
        l->sum_tsc += delta;
}
```

The `count == 0` guard seeds `min_tsc` on the first sample, so the struct works
correctly as a zero-initialised static (`g_iosplit_stats`) and after
`iosplit_config_cleanup` zeroes it — no `UINT64_MAX` sentinel needed. The RPC
reports min/max as 0 when `count == 0`. Accumulation is non-atomic — identical to the existing counters,
so the same multi-poll-group caveat applies and no new race is introduced.

## RPC / Python / CLI surface

`nvmf_iosplit_set_config`: new **optional** bool `latency_enable` (decoder with
`true` optional flag, like `chunk_size`). When omitted, the handler pre-reads the
current value via `iosplit_get_config` so it is preserved (same pattern already
used for `chunk_size`/`split_threshold`).

`nvmf_iosplit_get_config`: emit `latency_enable`.

`nvmf_iosplit_get_stats`: in addition to the four existing counters, for each of
`read` and `write` emit:

```
<dir>_latency_count   (uint64)
<dir>_latency_us_avg  (uint64, microseconds)
<dir>_latency_us_min  (uint64, microseconds; 0 when count==0)
<dir>_latency_us_max  (uint64, microseconds; 0 when count==0)
```

Conversion in the RPC handler using `hz = spdk_get_ticks_hz()`:

```
avg_us = count ? (sum_tsc / count) * 1000000 / hz : 0;
min_us = count ? min_tsc * 1000000 / hz : 0;
max_us = count ? max_tsc * 1000000 / hz : 0;
```

(Order chosen so the multiply stays within uint64 for realistic per-child ticks.)

Python (`scripts/rpc/nvmf.py`) `nvmf_iosplit_set_config` gains a `latency_enable`
kwarg; `scripts/rpc.py` CLI adds the matching `--latency-enable` argument.

## Testing

Add to `test/unit/lib/nvmf/iosplit.c/iosplit_ut.c`:

- Mock/stub `spdk_get_ticks` to return a scripted sequence so child start/finish
  deltas are deterministic.
- `test_latency_read`: enable latency, drive a multi-child read split, assert
  `read_lat.count == n_children`, `sum/min/max` match the scripted deltas, and
  `write_lat.count == 0`.
- `test_latency_write`: same for a write split into `write_lat`.
- `test_latency_disabled`: latency off → both buckets stay zero.
- `test_latency_excludes_alloc_failure`: a child whose `get_chunk_buffer` fails is
  not counted (count reflects only buffer-holding children).

No change to the existing rxe integration test is required; latency fields are
additive and default-off.

## Files changed

- `lib/nvmf/iosplit.h` — config signature (+`latency_enable`), `struct iosplit_lat`,
  `iosplit_stats` extension, `start_tsc` documented.
- `lib/nvmf/iosplit.c` — ctx snapshot, start/finish timestamps, fold helper,
  cleanup reset, `iosplit_set_config`/`get_config` 4th param.
- `lib/nvmf/nvmf_rpc.c` — set/get_config + get_stats handlers.
- `scripts/rpc/nvmf.py`, `scripts/rpc.py` — `latency_enable` plumbing.
- `test/unit/lib/nvmf/iosplit.c/iosplit_ut.c` — four latency tests.
