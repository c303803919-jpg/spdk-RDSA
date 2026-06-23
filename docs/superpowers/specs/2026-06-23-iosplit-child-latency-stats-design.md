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

---

# iosplit 子 IO 延时统计 — 设计（中文版）

日期：2026-06-23
分支：`iosplit`
模块：`lib/nvmf/iosplit.{c,h}`、`lib/nvmf/nvmf_rpc.c`、`scripts/rpc.py`、`scripts/rpc/nvmf.py`

## 目标

统计 iosplit 切分后产生的**子 IO**的平均延时，以便在运行时观测切分路径的
流水线 / 尾延时行为。

子 IO 的延时定义为其持有缓存的整个生命周期：计时从分配 chunk 缓存的那一刻
开始（此时 qdlimit 已经放行父命令），到子 IO 完成、释放缓存为止（读：bdev-read →
RDMA-write 收到 ACK；写：RDMA-read 拉取 → bdev-write）。

上报指标：子 IO 延时的**平均值、最小值、最大值**，单位为**微秒（us）**，
**读和写分别统计**，并各带一个样本计数。采集由一个**独立的配置开关**控制，
不需要统计时切分路径零计时开销。统计值通过 RPC 读取。

## 非目标

- 不做父命令（整命令）延时、不做直方图 / 分位数、不做滑动窗口。
- 不改动切分判定、子 IO 状态机或 CQE 路径。
- 不引入新的锁模型：累加方式与现有计数器一致（非原子）。

## 计时窗口

窗口直接落在现有子 IO 状态机上，无需改动结构：

- **开始** —— `iosplit_child_start()` 中 `get_chunk_buffer` 返回 0、
  `c->buf_held` 置为 true 的瞬间，记录 `c->start_tsc = spdk_get_ticks()`。
  缓存分配失败的子 IO 永远不会置 `buf_held`，因此不会被计时。
- **结束** —— `iosplit_child_finish()` 中，在 `c->buf_held` 仍为 true 时
  （`put_chunk_buffer` 之前）计算 `delta = spdk_get_ticks() - c->start_tsc`，
  并归入对应方向的桶。凡是持有过缓存的子 IO 都会被计入（无论成功或失败），
  因为“持有缓存”这一区间正是被测量的区间。

`struct iosplit_child` 新增字段：

```c
uint64_t start_tsc;   /* get_chunk_buffer 成功时的 TSC；未计时为 0 */
```

## 配置 —— 独立开关

`g_iosplit_cfg` 新增 `bool latency_enable`（默认 false）。配置 API 增加第 4 个参数：

```c
int  iosplit_set_config(bool enable, uint32_t chunk_size, uint32_t split_threshold,
                        bool latency_enable);
void iosplit_get_config(bool *enable, uint32_t *chunk_size, uint32_t *split_threshold,
                        bool *latency_enable);   /* 每个参数仍可传 NULL */
```

`latency_enable` 独立于 `enable`；校验逻辑（`chunk_size`/`threshold` 非零）不变。
该开关在 `iosplit_start()` 时**一次性**快照进 ctx，使同一条命令的所有子 IO
做出一致的“是否计时”决定，即便 RPC 在中途翻转开关也不受影响：

```c
struct iosplit_ctx { ...; bool latency_enabled; };
```

`iosplit_config_cleanup()` 将 `latency_enable` 复位为 false，并连同现有计数器
一起清零新增的统计字段。

## 统计 —— 按方向分别记录 平均/最小/最大

模块内只累加原始 **ticks**；ticks→微秒的换算放在 RPC 层完成（让 `iosplit.c`
不依赖 `spdk_get_ticks_hz()`，并保证计算逻辑可用 mock 时钟做单元测试）。

```c
struct iosplit_lat {
        uint64_t count;     /* 该方向被计时的子 IO 数 */
        uint64_t sum_tsc;   /* delta 之和（ticks） */
        uint64_t min_tsc;   /* 首个样本时填入（count==0 判定） */
        uint64_t max_tsc;   /* 首个样本前为 0 */
};

struct iosplit_stats {
        uint64_t commands_split;
        uint64_t sub_ios_issued;
        uint64_t sub_ios_completed;
        uint64_t commands_completed;
        struct iosplit_lat read_lat;    /* 新增 */
        struct iosplit_lat write_lat;   /* 新增 */
};
```

归并辅助函数，仅在 `ctx->latency_enabled` 且 `c->buf_held` 时从
`iosplit_child_finish()` 调用：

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

`count == 0` 判定在首个样本时给 `min_tsc` 播种，因此该结构作为零初始化的
静态变量（`g_iosplit_stats`）以及在 `iosplit_config_cleanup` 清零之后都能正确
工作，无需 `UINT64_MAX` 哨兵值。当 `count == 0` 时 RPC 上报 min/max 为 0。
累加为非原子操作——与现有计数器完全一致，因此沿用相同的多 poll-group 注意事项，
不引入新的竞态。

## RPC / Python / CLI 接口

`nvmf_iosplit_set_config`：新增**可选** bool 参数 `latency_enable`（解码器带
`true` 可选标志，与 `chunk_size` 相同）。省略时，处理函数先通过
`iosplit_get_config` 读出当前值以保持不变（与现有 `chunk_size`/`split_threshold`
的处理方式一致）。

`nvmf_iosplit_get_config`：输出 `latency_enable`。

`nvmf_iosplit_get_stats`：在现有四个计数器之外，为 `read` 和 `write` 各输出：

```
<dir>_latency_count   (uint64)
<dir>_latency_us_avg  (uint64，微秒)
<dir>_latency_us_min  (uint64，微秒；count==0 时为 0)
<dir>_latency_us_max  (uint64，微秒；count==0 时为 0)
```

RPC 处理函数内用 `hz = spdk_get_ticks_hz()` 换算：

```
avg_us = count ? (sum_tsc / count) * 1000000 / hz : 0;
min_us = count ? min_tsc * 1000000 / hz : 0;
max_us = count ? max_tsc * 1000000 / hz : 0;
```

（这样安排乘除顺序，使每个子 IO 的真实 ticks 乘法不会溢出 uint64。）

Python（`scripts/rpc/nvmf.py`）`nvmf_iosplit_set_config` 增加 `latency_enable`
关键字参数；`scripts/rpc.py` CLI 增加对应的 `--latency-enable` 参数。

## 测试

在 `test/unit/lib/nvmf/iosplit.c/iosplit_ut.c` 中新增：

- mock/stub `spdk_get_ticks` 返回脚本化的序列，使子 IO 开始/结束的 delta 确定。
- `test_latency_read`：开启延时统计，驱动多子 IO 的读切分，断言
  `read_lat.count == n_children`，`sum/min/max` 与脚本化 delta 吻合，且
  `write_lat.count == 0`。
- `test_latency_write`：对写切分做同样验证，归入 `write_lat`。
- `test_latency_disabled`：关闭延时统计 → 两个桶都保持为 0。
- `test_latency_excludes_alloc_failure`：`get_chunk_buffer` 失败的子 IO 不计入
  （count 只反映持有缓存的子 IO）。

无需改动现有 rxe 集成测试；延时字段是增量的且默认关闭。

## 改动文件

- `lib/nvmf/iosplit.h` —— 配置签名（+`latency_enable`）、`struct iosplit_lat`、
  `iosplit_stats` 扩展、`start_tsc` 文档。
- `lib/nvmf/iosplit.c` —— ctx 快照、开始/结束时间戳、归并辅助函数、
  cleanup 复位、`iosplit_set_config`/`get_config` 第 4 个参数。
- `lib/nvmf/nvmf_rpc.c` —— set/get_config 与 get_stats 处理函数。
- `scripts/rpc/nvmf.py`、`scripts/rpc.py` —— `latency_enable` 接入。
- `test/unit/lib/nvmf/iosplit.c/iosplit_ut.c` —— 四个延时测试。
