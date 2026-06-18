# iosplit (NVMe-oF/RDMA large-IO splitting + pipelining) — Design Spec

Date: 2026-06-18
Branch: `iosplit` (off the current `qdlimit` head, so both features coexist in-tree; iosplit has no code dependency on qdlimit — see §13)
Related: `2026-06-17-qdlimit-nvmf-rdma-design.md` (independent feature; ordered *before* iosplit, zero coupling — see §13)

## 1. Motivation

On the NVMe-oF/RDMA target, a single large read/write command today follows one monolithic
data path: at `NEED_BUFFER` it allocates **all** its data buffers from the shared pool in one
shot, runs **one** bdev IO over the whole scatter-gather list, and only then transfers data to
the host. For a large command this means the host sees no progress until the entire IO is
buffered, read/written, and (for reads) the full RDMA WRITE chain completes.

**Goal (latency / pipelining):** split a large command into N independent small IOs, each of
which independently allocates its own buffer, runs its own bdev sub-read/write, and runs its own
RDMA transfer — so chunks that finish early can be transferred to the host while later chunks are
still in flight. The host remains unaware: one SQE in, one CQE out.

**Explicit non-goal (peak-buffer reduction):** splitting alone does *not* lower the instantaneous
peak buffer footprint of a single command — only a concurrency window would, and that overlaps
with what `qdlimit` already owns at the pool/per-SSD level. We deliberately do **not** add a
window here (see §9). iosplit's single responsibility is *split + pipeline*; aggregate buffer-pool
protection stays with qdlimit.

Why not also chase bandwidth/parallelism: for a single backing bdev/namespace, splitting one large
sequential IO into many small ones generally *reduces* throughput (more `bdev_io`s, more WRs, more
completions, more CPU/byte) and gains no device parallelism (sub-IOs queue to the same device). The
win is latency + progressive buffer release, paid for with a little CPU/throughput. Granularity must
not be set so fine that this tradeoff goes negative.

## 2. Scope and Key Decisions

| Decision | Choice |
|----------|--------|
| What we improve | Large-IO **tail latency** via pipelining; progressive (use-and-free) buffer release |
| Peak-buffer bounding | **Out of scope** — owned by qdlimit; no concurrency window in iosplit (§9) |
| Architecture | **Approach A:** standalone `lib/nvmf/iosplit.{c,h}`, parent/child model, all RDMA/bdev specifics behind a `transport_ops` callback seam |
| Request model | One command = **one** `rdma_request` (parent); children are lightweight sub-IO structs |
| Split depth | **Full:** each child = own buffer + own bdev sub-read/write + own RDMA transfer + free-on-complete |
| Transport | **RDMA only** (`lib/nvmf/rdma.c`); TCP/FC out of scope |
| Read/write structure | **One module**, shared parent/child + bitmap/aggregation/teardown; a 2-entry per-direction op table swaps only the bdev-vs-RDMA stage order |
| Ordering vs qdlimit | qdlimit admits the **whole command first** (1 slot, unchanged); iosplit splits **after** admission. Zero coupling (§13) |
| Split granularity | **Configurable** `chunk_size`, default **16 KiB**; `split_threshold` default **2 × chunk_size** |
| Config scope | **Global** (not per-bdev) |
| Default | **Disabled (opt-in)** — zero behavior change unless configured |
| Decoupling level | **L2:** logic in standalone module; rdma.c gets only thin, marked hook points + one `transport_ops` instance |

Out of scope (v1): concurrency window / peak-buffer bounding (qdlimit's job); DIF/metadata,
fused commands, in-capsule data (ICD), admin/non-RW commands (all fall back to the native path);
TCP/FC; per-bdev config; config persistence across restarts; bandwidth/parallelism optimization.

## 3. Background: the RDMA data path (verified against source)

`nvmf_rdma_request_process` (`lib/nvmf/rdma.c`):

```
NEW
 └─ xfer != NONE → NEED_BUFFER, insert into group->pending_buf_queue
NEED_BUFFER
 ├─ nvmf_rdma_request_parse_sgl() → spdk_nvmf_request_get_buffers()   (allocates ALL buffers at once)
 └─ READY_TO_EXECUTE
READY_TO_EXECUTE → spdk_nvmf_request_exec()  → ctrlr → ONE bdev IO over the whole iovec (rdma.c:2214)
EXECUTING → (bdev done, external kick) → EXECUTED
EXECUTED → read: DATA_TRANSFER_TO_HOST_PENDING ; write/none: READY_TO_COMPLETE
READY_TO_COMPLETE → request_transfer_out() posts RDMA WRITE (data) + response SEND (CQE), CHAINED (rdma.c:2297, 1091)
 └─ TRANSFERRING_CONTROLLER_TO_HOST → COMPLETING → COMPLETED
       └─ _nvmf_rdma_request_free() → spdk_nvmf_request_free_buffers()  (rdma.c:2305, 1887)
write direction: request_transfer_in() posts RDMA READ to pull host data before exec (rdma.c:2136, 1062)
```

Verified facts that constrain the design:
- **Per-qpair resources are pre-allocated by `max_queue_depth`**: `reqs[]`, `recvs[]`, capsules,
  completions are all sized `max_queue_depth` (rdma.c:257–268). WR/CQ budget is
  `MAX_WR_PER_QP = queue_depth*3+2` (rdma.c:40); `max_send_depth ≈ queue_depth*2` (rdma.c:999),
  `current_send_depth` is tracked (rdma.c:1086,1150); RDMA READ is bounded by `max_read_depth`.
  → We must **not** spawn extra `rdma_request`s per command. The parent keeps one request; children
  reuse the **existing multi-WR-per-request machinery** (`data_wr_pool`, `num_outstanding_data_wr`).
- **The response SEND (CQE) is chained right after the data WR(s)** in `request_transfer_out`.
  → To emit a single CQE only after all children finish, the parent's transfer_out must post the
  response SEND with **no data WR** (children already transferred the data).

## 4. Architecture

A standalone `lib/nvmf/iosplit.{c,h}` module owns all orchestration: the split decision, the child
lifecycle, the completion bitmap/counter, error aggregation, and single-CQE gating. Everything that
touches RDMA, bdev, or buffers is reached through a `struct iosplit_transport_ops` callback table
that `rdma.c` fills in. This seam is what keeps the module (a) decoupled and portable across SPDK
versions — only the ops implementation in rdma.c changes — and (b) unit-testable without RDMA.

```
                 spdk_nvmf_request (parent, = one rdma_request)
                          │  iosplit_ctx*
                          ▼
   ┌──────────────────────────────────────────────────────────┐
   │ iosplit module (pure orchestration)                        │
   │   - should_split / split math (N children)                 │
   │   - per-child mini state machine (read/write op table)     │
   │   - completion bitmap + counter, error aggregation         │
   │   - single-CQE gate, teardown/drain                        │
   └───────────────┬────────────────────────────────────────────┘
                   │ struct iosplit_transport_ops (function pointers)
                   ▼
   rdma.c provides: get_chunk_buffer / put_chunk_buffer /
                    submit_child_bdev / post_child_rdma / finish_parent
```

## 5. Data structures

`struct iosplit_child` (lightweight sub-IO):
- `offset`, `length` — sub-range within the command's LBA range and within the host SGL
- buffer iov(s) for this chunk (from the shared `data_buf_pool`, sized to the chunk)
- one bdev_io context (child issues its own `spdk_bdev_readv/writev_blocks` on the sub-range)
- one RDMA data WR (from the existing `data_wr_pool`) for this chunk's transfer
- `index` — bit position in the parent bitmap
- per-child state (drives the op-table mini state machine)
- back-pointer to parent ctx

`struct iosplit_ctx` (parent, hung off `rdma_request`):
- parent `spdk_nvmf_request*`
- `n_children`
- completion bitmap + atomic counter (children that fully completed: data transferred + buffer freed)
- aggregated NVMe status (first error wins)
- direction (read/write) → selects op table
- `draining` flag for teardown
- host SGL base (remote addr + rkey) for sub-range computation

The `iosplit_ctx*` pointer lives on `rdma_request` (RDMA-only feature). The module reaches the
parent only through ops + the generic `spdk_nvmf_request`, mirroring qdlimit's testability stance.

## 6. Eligibility / split decision

`iosplit_should_split(req)` returns true only when:
- command is READ or WRITE, **not** fused, **not** admin/other;
- total transfer length `> split_threshold` (default `2 × chunk_size`);
- not in-capsule data;
- no DIF/metadata.

Otherwise → return false → rdma.c uses the **native path unchanged** (zero behavior change).
`N = ceil(total_len / chunk_size)`. Last chunk may be short.

## 7. Per-direction pipelines (op table)

Only the order of the bdev stage vs the RDMA stage differs; bitmap/aggregation/teardown are shared.

Read child:
1. `get_chunk_buffer` (data_buf_pool, chunk_size)
2. `submit_child_bdev` → `spdk_bdev_readv_blocks` on sub-range into the child buffer
3. on bdev completion → `post_child_rdma` posts RDMA **WRITE** of the chunk to the host sub-range
   (host addr base + offset, same rkey), signaled
4. on RDMA send completion (remote ACK) → `put_chunk_buffer`, set bitmap bit, decrement counter
5. counter == 0 → aggregate status → `finish_parent`

Write child:
1. `get_chunk_buffer`
2. `post_child_rdma` posts RDMA **READ** of the chunk from the host sub-range into the child buffer
3. on RDMA read completion → `submit_child_bdev` → `spdk_bdev_writev_blocks` on sub-range
4. on bdev completion → `put_chunk_buffer`, set bitmap bit, decrement counter
5. counter == 0 → aggregate status → `finish_parent`

`finish_parent` pushes the parent `rdma_request` to `READY_TO_COMPLETE` with `iovcnt = 0` / a flag so
`request_transfer_out` posts **only the response SEND** (no data WR — children already moved the data).

## 8. Hooks in rdma.c (thin, marked — mirrors qdlimit)

1. **NEED_BUFFER** (after qdlimit admit, before the native `get_buffers`):
   `if (iosplit_should_split(req)) { iosplit_start(req); return; }` — the parent then sits in an
   in-progress state until all children complete.
2. **`transport_ops` instance** (rdma.c implements, module calls):
   `get_chunk_buffer`, `put_chunk_buffer`, `submit_child_bdev` (resolves ns desc + io_channel and
   issues the sub-range bdev IO), `post_child_rdma` (posts a WRITE/READ WR for the sub-range,
   respecting send/read-depth budget — §9), `finish_parent`.
3. **Completion gate**: module calls `finish_parent` → single CQE.
4. **Abort/teardown**: at the same two sites qdlimit hooks its `abort_dequeue` (abort handler +
   qpair-error branch), call `iosplit_drain(req)` (§10).

Estimated rdma.c surface: ~1 split-entry hook, ~2 teardown hooks, one ops vtable instance, plus
the `iosplit_ctx*` field — comparable in spirit to qdlimit, somewhat larger because iosplit drives
per-child bdev exec + RDMA posting.

## 9. Send budget / why no window

Without a window, all N children may post WRs. They go through the **transport's existing send-depth
gating**: WRs over `max_send_depth` (writes) / `max_read_depth` (write-command RDMA READs) queue on
the existing pending queues and drain as budget frees. So the **QP-wide send budget** naturally caps
concurrent WRs across all IOs — a global guardrail, *not* a per-IO peak-buffer bound.

Per-IO peak buffer footprint therefore stays at N buffers momentarily at launch (= today's native
baseline, which also allocates all buffers at once) — but each child **frees its buffer as soon as its
own transfer completes**, so time-integrated occupancy and latency drop. Bounding the instantaneous
per-IO peak below N would require a concurrency window; that job belongs to qdlimit (per-SSD/pool
admission). qdlimit counts **requests, not buffers** (`qdlimit.c:283`, one `inflight++` per command),
so it cannot bound a single command's buffer burst — but the project accepts the native N baseline and
keeps the two modules orthogonal. A window can be added later as an optional iosplit knob without
touching qdlimit, if per-IO footprint bounding is ever required.

## 10. Teardown / abort drain

On qpair disconnect/error, the parent may have children with in-flight bdev_ios and RDMA WRs (which
cannot be cancelled mid-flight). `iosplit_drain(req)`:
- sets `draining` — no new children are launched;
- in-flight children's bdev/RDMA completion callbacks still fire, but when `draining` they only
  reclaim their own resources (buffer, WR) and decrement the counter; they do **not** advance the
  parent to completion;
- when the last in-flight child drains, the parent ctx and (via `_nvmf_rdma_request_free`) the qdlimit
  slot are released together.

Invariant: the parent ctx is never freed while any child still holds a bdev_io or WR.

## 11. Configuration / RPC

Global config (mirrors qdlimit's config-state pattern, guarded by a config lock):
- `enable` (bool), `chunk_size` (bytes, default 16384), `split_threshold` (bytes, default 32768).

RPCs (+ Python bindings + CLI, mirroring qdlimit):
- `nvmf_iosplit_set_config` (enable, chunk_size, split_threshold)
- `nvmf_iosplit_get_config`
- `nvmf_iosplit_get_stats` (commands split, sub-IOs issued, etc.)

Default disabled → no behavior change until configured.

## 12. Error handling

First child error wins; recorded as the parent's NVMe status code. Remaining in-flight children still
drain (cannot be un-issued). On all-done, the parent CQE carries the aggregated (error) status. A read
child whose bdev read fails skips its RDMA WRITE for that chunk. Buffer/WR accounting is reconciled on
every child completion path (success or error) so no leak occurs.

## 13. Relationship to qdlimit (ordering, zero coupling)

Order: `NEW → qdlimit_admit(whole command, 1 slot) → [admitted] → NEED_BUFFER → iosplit splits →
single CQE → _nvmf_rdma_request_free → qdlimit_release(1 slot)`.

- qdlimit sees one command = one slot; its semantics, RPCs, and stats are unchanged and it is unaware
  of iosplit.
- iosplit operates purely downstream of admission and is unaware of qdlimit.
- The rejected alternative — split first, then run each sub-IO through qdlimit — would turn qdlimit
  into a de-facto buffer-granularity window but would couple the two modules, change qdlimit's `depth`
  semantics (commands → buffers), and amplify tail latency via the shared per-SSD wait queue. Rejected
  to preserve the decoupling requirement.

## 14. Testing

- **Unit** (mirrors `test/unit/lib/nvmf/qdlimit.c`): mock `transport_ops`; cover split math, bitmap
  completion, error aggregation, op-table stage ordering (read vs write), drain/abort. The ops seam is
  what makes this possible without RDMA.
- **Integration** (rxe / soft-RoCE, mirrors qdlimit's harness): issue large IOs over malloc/null bdev;
  verify **data integrity** end-to-end and that splitting occurred (via `get_stats`); verify
  DIF/fused/ICD commands fall back to the native path.

## 15. Decoupling / version-migration notes

All logic is confined to `lib/nvmf/iosplit.{c,h}`; rdma.c changes are a small set of marked hooks plus
one `transport_ops` instance. Migrating to a new SPDK version means re-attaching the hooks and
re-implementing the (small) ops against that version's rdma.c — the orchestration core is untouched.
No changes to qdlimit, bdev, ctrlr, or the generic nvmf request layer.

---

# iosplit(NVMe-oF/RDMA 大 IO 切分 + 流水线）— 设计规格（中文版）

日期：2026-06-18
分支：`iosplit`（基于当前 `qdlimit` head，使两个特性在同一代码树共存；iosplit 对 qdlimit **无代码依赖**——见 §13）
相关：`2026-06-17-qdlimit-nvmf-rdma-design.md`（独立特性；在 iosplit **之前**排序，零耦合——见 §13）

## 1. 动机

在 NVMe-oF/RDMA target 上，一条大读/写命令今天走的是单一整体数据路径：在 `NEED_BUFFER`
阶段一次性从共享池申请**全部**数据 buffer，对整个 scatter-gather 列表下发**一个** bdev IO，
之后才把数据传给 host。对大命令而言，host 在整条 IO 完成缓冲、读/写、（读）整条 RDMA WRITE
链完成之前看不到任何进展。

**目标（时延 / 流水线）**：把一条大命令切分为 N 个独立小 IO，每个小 IO 独立申请自己的
buffer、独立下发自己的 bdev 子读/写、独立完成自己的 RDMA 传输——这样先完成的块可以在后续块
仍在飞时就传给 host。host 无感知：一进一 SQE，一出一 CQE。

**明确的非目标（降低峰值 buffer）**：单纯切分**不会**降低单条命令的瞬时峰值 buffer 占用——
只有并发窗口能做到，而那与 `qdlimit` 已在池/单 SSD 层面负责的职责重叠。我们在此**有意不做
窗口**（见 §9）。iosplit 的单一职责就是"切分 + 流水线"；总量/池保护仍归 qdlimit。

为何也不追求带宽/并行度：对单个后端 bdev/namespace，把一条大顺序 IO 切成许多小 IO 通常**降低**
吞吐（更多 `bdev_io`、更多 WR、更多完成、更高 CPU/字节），且拿不到设备并行（子 IO 仍排到同一
设备队列）。收益是时延 + 渐进式 buffer 释放，代价是少量 CPU/吞吐。粒度不可设得过细，否则该权衡
转为负收益。

## 2. 范围与关键决策

| 决策 | 选择 |
|------|------|
| 改善什么 | 大 IO **尾延**（流水线）；渐进式（用完即放）buffer 释放 |
| 峰值 buffer 限制 | **超出范围**——归 qdlimit；iosplit 不做并发窗口（§9） |
| 架构 | **方案 A**：独立 `lib/nvmf/iosplit.{c,h}`，父/子模型，所有 RDMA/bdev 细节藏在 `transport_ops` 回调缝之后 |
| 请求模型 | 一条命令 = **一个** `rdma_request`（父）；子 IO 是轻量结构 |
| 切分深度 | **全切分**：每个子 IO = 自有 buffer + 自有 bdev 子读写 + 自有 RDMA 传输 + 用完即放 |
| 传输 | **仅 RDMA**（`lib/nvmf/rdma.c`）；TCP/FC 超范围 |
| 读写结构 | **单模块**，共用父/子 + bitmap/聚合/teardown；2 项 per-direction op 表仅交换 bdev↔RDMA 阶段次序 |
| 与 qdlimit 顺序 | qdlimit **先按整条命令**准入（1 槽，不变）；iosplit 在**准入之后**切分。零耦合（§13） |
| 切分粒度 | **可配置** `chunk_size`，默认 **16 KiB**；`split_threshold` 默认 **2 × chunk_size** |
| 配置范围 | **全局**（非 per-bdev） |
| 默认 | **关闭（opt-in）**——未配置则零行为变化 |
| 解耦级别 | **L2**：逻辑在独立模块；rdma.c 仅得到少量打标记 hook + 一个 `transport_ops` 实例 |

超范围（v1）：并发窗口/峰值 buffer 限制（qdlimit 的活）；DIF/元数据、fused、in-capsule data
(ICD)、admin/非 RW 命令（全部回退原生路径）；TCP/FC；per-bdev 配置；配置持久化；带宽/并行优化。

## 3. 背景：RDMA 数据路径（已对源码校验）

`nvmf_rdma_request_process`（`lib/nvmf/rdma.c`）：

```
NEW
 └─ xfer != NONE → NEED_BUFFER，插入 group->pending_buf_queue
NEED_BUFFER
 ├─ nvmf_rdma_request_parse_sgl() → spdk_nvmf_request_get_buffers()   （一次性申请全部 buffer）
 └─ READY_TO_EXECUTE
READY_TO_EXECUTE → spdk_nvmf_request_exec() → ctrlr → 对整个 iovec 下发一个 bdev IO（rdma.c:2214）
EXECUTING →（bdev 完成，外部 kick）→ EXECUTED
EXECUTED → 读：DATA_TRANSFER_TO_HOST_PENDING；写/无：READY_TO_COMPLETE
READY_TO_COMPLETE → request_transfer_out() 发 RDMA WRITE（数据）+ 响应 SEND（CQE），二者链在一起（rdma.c:2297, 1091）
 └─ TRANSFERRING_CONTROLLER_TO_HOST → COMPLETING → COMPLETED
       └─ _nvmf_rdma_request_free() → spdk_nvmf_request_free_buffers()（rdma.c:2305, 1887）
写方向：request_transfer_in() 在 exec 前发 RDMA READ 拉 host 数据（rdma.c:2136, 1062）
```

约束设计的已校验事实：
- **每 qpair 的资源按 `max_queue_depth` 预分配**：`reqs[]`、`recvs[]`、capsule、completion 都按
  `max_queue_depth` 大小（rdma.c:257–268）。WR/CQ 预算 `MAX_WR_PER_QP = queue_depth*3+2`
  （rdma.c:40）；`max_send_depth ≈ queue_depth*2`（rdma.c:999），`current_send_depth` 实时记账
  （rdma.c:1086,1150）；RDMA READ 受 `max_read_depth` 限。
  → **不可**为每条命令另造 `rdma_request`。父保持一个请求；子 IO 复用**现有的多-WR-每请求机制**
  （`data_wr_pool`、`num_outstanding_data_wr`）。
- **响应 SEND（CQE）在 `request_transfer_out` 中紧跟数据 WR 链一起发出**。
  → 为了等所有子 IO 完成后只发一个 CQE，父的 transfer_out 必须发**不带数据 WR** 的响应 SEND
  （数据已由子 IO 传完）。

## 4. 架构

独立模块 `lib/nvmf/iosplit.{c,h}` 持有全部编排：切分判定、子 IO 生命周期、完成 bitmap/计数、
错误聚合、单 CQE 闸门。一切触及 RDMA、bdev、buffer 的操作都经由 `rdma.c` 填充的
`struct iosplit_transport_ops` 回调表完成。这条缝使模块（a）解耦且可跨 SPDK 版本移植——只有
rdma.c 里的 ops 实现随版本变；（b）脱离 RDMA 可单测。

```
                 spdk_nvmf_request（父，= 一个 rdma_request）
                          │  iosplit_ctx*
                          ▼
   ┌──────────────────────────────────────────────────────────┐
   │ iosplit 模块（纯编排）                                       │
   │   - should_split / 切分数学（N 个子 IO）                     │
   │   - per-child 迷你状态机（读/写 op 表）                       │
   │   - 完成 bitmap + 计数，错误聚合                             │
   │   - 单 CQE 闸门，teardown/排空                               │
   └───────────────┬────────────────────────────────────────────┘
                   │ struct iosplit_transport_ops（函数指针）
                   ▼
   rdma.c 提供：get_chunk_buffer / put_chunk_buffer /
                submit_child_bdev / post_child_rdma / finish_parent
```

## 5. 数据结构

`struct iosplit_child`（轻量子 IO）：
- `offset`、`length`——命令 LBA 范围内、host SGL 内的子区间
- 该 chunk 的 buffer iov（取自共享 `data_buf_pool`，按 chunk 大小）
- 一个 bdev_io 上下文（子 IO 自己对子区间发 `spdk_bdev_readv/writev_blocks`）
- 一个 RDMA 数据 WR（取自现有 `data_wr_pool`），用于该 chunk 传输
- `index`——父 bitmap 中的 bit 位
- per-child 状态（驱动 op 表迷你状态机）
- 指向父 ctx 的回指针

`struct iosplit_ctx`（父，挂在 `rdma_request` 上）：
- 父 `spdk_nvmf_request*`
- `n_children`
- 完成 bitmap + 原子计数（已完整完成的子 IO：数据已传 + buffer 已释放）
- 聚合 NVMe 状态（首错优先）
- 方向（读/写）→ 选 op 表
- teardown 用的 `draining` 标志
- 用于子区间计算的 host SGL 基址（远端 addr + rkey）

`iosplit_ctx*` 指针挂在 `rdma_request`（RDMA-only 特性）。模块仅通过 ops + 通用
`spdk_nvmf_request` 触达父，沿用 qdlimit 的可测性立场。

## 6. 切分判定（eligibility）

`iosplit_should_split(req)` 仅在以下条件全满足时为真：
- 命令是 READ 或 WRITE，**非** fused，**非** admin/其它；
- 总传输长度 `> split_threshold`（默认 `2 × chunk_size`）；
- 非 in-capsule data；
- 无 DIF/元数据。

否则 → 返回 false → rdma.c 走**原生路径不变**（零行为变化）。
`N = ceil(total_len / chunk_size)`，末块可短。

## 7. 读/写流水线（op 表）

仅 bdev 阶段与 RDMA 阶段的次序不同；bitmap/聚合/teardown 共用。

读子 IO：
1. `get_chunk_buffer`（data_buf_pool，chunk_size）
2. `submit_child_bdev` → 对子区间 `spdk_bdev_readv_blocks` 读入子 buffer
3. bdev 完成 → `post_child_rdma` 对 host 子区间发 RDMA **WRITE**（host addr 基址 + offset，同 rkey），signaled
4. RDMA 发送完成（远端 ACK）→ `put_chunk_buffer`，置 bitmap，计数--
5. 计数 == 0 → 聚合状态 → `finish_parent`

写子 IO：
1. `get_chunk_buffer`
2. `post_child_rdma` 对 host 子区间发 RDMA **READ** 读入子 buffer
3. RDMA 读完成 → `submit_child_bdev` → 对子区间 `spdk_bdev_writev_blocks`
4. bdev 完成 → `put_chunk_buffer`，置 bitmap，计数--
5. 计数 == 0 → 聚合状态 → `finish_parent`

`finish_parent` 把父 `rdma_request` 推到 `READY_TO_COMPLETE`，并以 `iovcnt = 0`/标志位令
`request_transfer_out` **只发响应 SEND**（无数据 WR——数据已由子 IO 搬完）。

## 8. rdma.c hook（薄、打标记——仿 qdlimit）

1. **NEED_BUFFER**（在 qdlimit admit 之后、原生 `get_buffers` 之前）：
   `if (iosplit_should_split(req)) { iosplit_start(req); return; }`——父随后停在执行中状态，
   直到所有子 IO 完成。
2. **`transport_ops` 实例**（rdma.c 实现，模块调用）：
   `get_chunk_buffer`、`put_chunk_buffer`、`submit_child_bdev`（解析 ns desc + io_channel 并对
   子区间下发 bdev IO）、`post_child_rdma`（按子区间发 WRITE/READ WR，遵守发送/读深度预算——§9）、
   `finish_parent`。
3. **完成闸门**：模块调 `finish_parent` → 单 CQE。
4. **abort/teardown**：在 qdlimit 挂 `abort_dequeue` 的同两处（abort handler + qpair-error 分支），
   调 `iosplit_drain(req)`（§10）。

预计 rdma.c 表面：约 1 个切分入口 hook、约 2 个 teardown hook、一个 ops vtable 实例，外加
`iosplit_ctx*` 字段——精神上与 qdlimit 相当，略大，因为 iosplit 要驱动 per-child 的 bdev exec 与
RDMA posting。

## 9. 发送预算 / 为何不做窗口

无窗口时 N 个子 IO 都可能发 WR。它们走**传输现有的发送深度门控**：超 `max_send_depth`（写）/
`max_read_depth`（写命令的 RDMA READ）的 WR 排到现有 pending 队列，预算释放后续发。于是 **QP 级
发送预算**天然限制全体 IO 的并发 WR 总量——这是全局护栏，**非**单 IO 峰值控制。

因此单 IO 瞬时峰值仍为发起瞬间的 N 个 buffer（= 今天原生基线，原生路径同样一次性申请全部 buffer）——
但每个子 IO **一传完就立即释放自己的 buffer**，故时间积分占用与时延下降。要把单 IO 瞬时峰值压到
N 以下需并发窗口；该职责归 qdlimit（单 SSD/池准入）。qdlimit 按**请求计费而非 buffer**
（`qdlimit.c:283`，每命令 `inflight++` 一次），故它拦不住单条命令的 buffer 突发——但本项目接受
原生 N 基线，并保持两模块正交。若将来确需单 IO footprint 限制，窗口可作为 iosplit 可选旋钮后加，
**不碰 qdlimit**。

## 10. Teardown / abort 排空

qpair 断开/出错时，父可能有在飞的子 IO（bdev_io 与 RDMA WR，均无法中途取消）。`iosplit_drain(req)`：
- 设 `draining`——不再起新子 IO；
- 在飞子 IO 的 bdev/RDMA 完成回调照常触发，但发现 `draining` 时只回收自身资源（buffer、WR）并
  计数--，**不**推进父到完成；
- 最后一个在飞子 IO 排空时，统一释放父 ctx，并（经 `_nvmf_rdma_request_free`）释放 qdlimit 槽。

不变量：父 ctx 绝不在任何子 IO 仍持有 bdev_io 或 WR 时释放。

## 11. 配置 / RPC

全局配置（仿 qdlimit 的配置状态模式，受配置锁保护）：
- `enable`（bool）、`chunk_size`（字节，默认 16384）、`split_threshold`（字节，默认 32768）。

RPC（+ Python 绑定 + CLI，仿 qdlimit）：
- `nvmf_iosplit_set_config`（enable, chunk_size, split_threshold）
- `nvmf_iosplit_get_config`
- `nvmf_iosplit_get_stats`（已切分命令数、已发子 IO 数等）

默认关闭 → 未配置则无行为变化。

## 12. 错误处理

首个子 IO 错误胜出，记为父的 NVMe 状态码。其余在飞子 IO 仍排空（无法撤回）。全完后父 CQE 带
聚合（错误）状态。读子 IO 的 bdev 读失败则跳过其 RDMA WRITE。每条子 IO 完成路径（成功或错误）
都对 buffer/WR 记账做对账，确保无泄漏。

## 13. 与 qdlimit 的关系（顺序、零耦合）

顺序：`NEW → qdlimit_admit(整条命令, 1 槽) → [放行] → NEED_BUFFER → iosplit 切分 →
单 CQE → _nvmf_rdma_request_free → qdlimit_release(1 槽)`。

- qdlimit 看到的是一条命令 = 1 槽；其语义、RPC、stats 全不变，且对 iosplit 毫不知情。
- iosplit 纯粹在准入下游工作，对 qdlimit 毫不知情。
- 被否决的备选——先切分、再让每个子 IO 各过 qdlimit——会把 qdlimit 变成事实上的 buffer 粒度
  窗口，但会耦合两模块、改变 qdlimit `depth` 语义（命令→buffer）、并经共享单 SSD 等待队列放大
  尾延。为保解耦而否决。

## 14. 测试

- **单测**（仿 `test/unit/lib/nvmf/qdlimit.c`）：mock `transport_ops`；覆盖切分数学、bitmap 完成、
  错误聚合、op 表阶段次序（读 vs 写）、drain/abort。ops 缝正是脱离 RDMA 可测的前提。
- **集成**（rxe / soft-RoCE，仿 qdlimit 的 harness）：在 malloc/null bdev 上跑大 IO；端到端校验
  **数据完整性**，并经 `get_stats` 确认确实切分；校验 DIF/fused/ICD 命令回退原生路径。

## 15. 解耦 / 跨版本迁移说明

全部逻辑收敛于 `lib/nvmf/iosplit.{c,h}`；rdma.c 改动是一小组打标记 hook 加一个 `transport_ops`
实例。迁移到新 SPDK 版本只需重接 hook、并针对该版本 rdma.c 重新实现（很小的）ops——编排核心不动。
不改 qdlimit、bdev、ctrlr 或通用 nvmf 请求层。
